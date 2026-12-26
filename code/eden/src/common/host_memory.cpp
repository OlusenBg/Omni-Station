// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef _WIN32

#include <iterator>
#include "common/container/unordered_map.h"
#include <boost/icl/separate_interval_set.hpp>
#include <windows.h>
#include "common/dynamic_library.h"

#else // ^^^ Windows ^^^ vvv POSIX vvv

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <boost/icl/interval_set.hpp>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include "common/scope_exit.h"

#if defined(__linux__)
#include <sys/random.h>
#elif defined(__APPLE__)
#include <sys/types.h>
#include <sys/random.h>
#include <mach/vm_map.h>
#include <mach/mach.h>
#elif defined(__FreeBSD__)
#include <sys/shm.h>
#elif defined(__OPENORBIS__)
#include <orbis/libkernel.h>
#include <signal.h>
#include <sys/stat.h>
#include <x86intrin.h>
#include <atomic>
#include <cstdarg>
#include <ctime>
#include <cstring>
#include <vector>
#include <cstdio>
#include <unordered_map>
#endif

// FreeBSD
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif
// Solaris 11 and illumos
#ifndef MAP_ALIGNED_SUPER
#define MAP_ALIGNED_SUPER 0
#endif
// macOS
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

#endif // ^^^ POSIX ^^^

#include <algorithm>
#include <mutex>
#include <random>

#include "common/alignment.h"
#include "common/assert.h"
#include "common/free_region_manager.h"
#include "common/host_memory.h"
#include "common/logging.h"

#if defined(__ANDROID__) && __ANDROID_API__ < 30
#include <sys/syscall.h>
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
static int memfd_create(const char* name, unsigned int flags) {
    return syscall(__NR_memfd_create, name, flags);
}
#endif

namespace Common {

[[maybe_unused]] constexpr size_t PageAlignment = 0x1000;
[[maybe_unused]] constexpr size_t HugePageSize = 0x200000;

#ifdef _WIN32

// Manually imported for MinGW compatibility
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_COALESCE_PLACEHOLDERS
#define MEM_COALESCE_PLACEHOLDERS 0x00000001
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif

using PFN_CreateFileMapping2 = _Ret_maybenull_ HANDLE(WINAPI*)(
    _In_ HANDLE File, _In_opt_ SECURITY_ATTRIBUTES* SecurityAttributes, _In_ ULONG DesiredAccess,
    _In_ ULONG PageProtection, _In_ ULONG AllocationAttributes, _In_ ULONG64 MaximumSize,
    _In_opt_ PCWSTR Name,
    _Inout_updates_opt_(ParameterCount) MEM_EXTENDED_PARAMETER* ExtendedParameters,
    _In_ ULONG ParameterCount);

using PFN_VirtualAlloc2 = _Ret_maybenull_ PVOID(WINAPI*)(
    _In_opt_ HANDLE Process, _In_opt_ PVOID BaseAddress, _In_ SIZE_T Size,
    _In_ ULONG AllocationType, _In_ ULONG PageProtection,
    _Inout_updates_opt_(ParameterCount) MEM_EXTENDED_PARAMETER* ExtendedParameters,
    _In_ ULONG ParameterCount);

using PFN_MapViewOfFile3 = _Ret_maybenull_ PVOID(WINAPI*)(
    _In_ HANDLE FileMapping, _In_opt_ HANDLE Process, _In_opt_ PVOID BaseAddress,
    _In_ ULONG64 Offset, _In_ SIZE_T ViewSize, _In_ ULONG AllocationType, _In_ ULONG PageProtection,
    _Inout_updates_opt_(ParameterCount) MEM_EXTENDED_PARAMETER* ExtendedParameters,
    _In_ ULONG ParameterCount);

using PFN_UnmapViewOfFile2 = BOOL(WINAPI*)(_In_ HANDLE Process, _In_ PVOID BaseAddress,
                                           _In_ ULONG UnmapFlags);

template <typename T>
static void GetFuncAddress(Common::DynamicLibrary& dll, const char* name, T& pfn) {
    if (!dll.GetSymbol(name, &pfn)) {
        LOG_CRITICAL(HW_Memory, "Failed to load {}", name);
    }
}

class HostMemory::Impl {
public:
    explicit Impl(size_t backing_size_, size_t virtual_size_)
        : backing_size{backing_size_}
        , virtual_size{virtual_size_}
        , process{GetCurrentProcess()}
        , kernelbase_dll("Kernelbase")
    {}

    bool Init() {
        if (!kernelbase_dll.IsOpen()) {
            LOG_CRITICAL(HW_Memory, "Failed to load Kernelbase.dll");
            return false;
        }
        GetFuncAddress(kernelbase_dll, "CreateFileMapping2", pfn_CreateFileMapping2);
        GetFuncAddress(kernelbase_dll, "VirtualAlloc2", pfn_VirtualAlloc2);
        GetFuncAddress(kernelbase_dll, "MapViewOfFile3", pfn_MapViewOfFile3);
        GetFuncAddress(kernelbase_dll, "UnmapViewOfFile2", pfn_UnmapViewOfFile2);

        if (!pfn_CreateFileMapping2 || !pfn_VirtualAlloc2 || !pfn_MapViewOfFile3 || !pfn_UnmapViewOfFile2) {
            LOG_CRITICAL(HW_Memory, "Failed to find functions for virtual allocs");
            return false;
        }

        // Allocate backing file map
        backing_handle = pfn_CreateFileMapping2(INVALID_HANDLE_VALUE, nullptr, FILE_MAP_WRITE | FILE_MAP_READ, PAGE_READWRITE, SEC_COMMIT, backing_size, nullptr, nullptr, 0);
        if (!backing_handle) {
            LOG_CRITICAL(HW_Memory, "Failed to allocate {} MiB of backing memory", backing_size >> 20);
            return false;
        }
        // Allocate a virtual memory for the backing file map as placeholder
        backing_base = static_cast<u8*>(pfn_VirtualAlloc2(process, nullptr, backing_size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
        if (!backing_base) {
            Release();
            LOG_CRITICAL(HW_Memory, "Failed to reserve {} MiB of virtual memory", backing_size >> 20);
            return false;
        }
        // Map backing placeholder
        void* const ret = pfn_MapViewOfFile3(backing_handle, process, backing_base, 0, backing_size, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
        if (ret != backing_base) {
            Release();
            LOG_CRITICAL(HW_Memory, "Failed to map {} MiB of virtual memory", backing_size >> 20);
            return false;
        }
        // Allocate virtual address placeholder
        virtual_base = static_cast<u8*>(pfn_VirtualAlloc2(process, nullptr, virtual_size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
        if (!virtual_base) {
            Release();
            LOG_CRITICAL(HW_Memory, "Failed to reserve {} GiB of virtual memory", virtual_size >> 30);
            return false;
        }
        return true;
    }

    ~Impl() {
        Release();
    }

    void* Allocate(size_t size) {
        auto* ptr = VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (ptr == nullptr) {
            LOG_CRITICAL(HW_Memory, "Failed to allocate fallback buffer with size {:#x}, error {}", size, GetLastError());
        }
        return ptr;
    }

    void Map(size_t virtual_offset, size_t host_offset, size_t length, MemoryPermission perms) {
        std::unique_lock lock{placeholder_mutex};
        if (!IsNiechePlaceholder(virtual_offset, length)) {
            Split(virtual_offset, length);
        }
        ASSERT(placeholders.find({virtual_offset, virtual_offset + length}) == placeholders.end());
        TrackPlaceholder(virtual_offset, host_offset, length);

        MapView(virtual_offset, host_offset, length);
    }

    void Unmap(size_t virtual_offset, size_t length) {
        std::scoped_lock lock{placeholder_mutex};

        // Unmap until there are no more placeholders
        while (UnmapOnePlaceholder(virtual_offset, length)) {
        }
    }

    void Protect(size_t virtual_offset, size_t length, bool read, bool write, bool execute) {
        DWORD new_flags{};
        if (read && write) {
            new_flags = PAGE_READWRITE;
        } else if (read && !write) {
            new_flags = PAGE_READONLY;
        } else if (!read && !write) {
            new_flags = PAGE_NOACCESS;
        } else {
            UNIMPLEMENTED_MSG("Protection flag combination read={} write={}", read, write);
        }
        const size_t virtual_end = virtual_offset + length;

        std::scoped_lock lock{placeholder_mutex};
        auto [it, end] = placeholders.equal_range({virtual_offset, virtual_end});
        while (it != end) {
            const size_t offset = (std::max)(it->lower(), virtual_offset);
            const size_t protect_length = (std::min)(it->upper(), virtual_end) - offset;
            DWORD old_flags{};
            if (!VirtualProtect(virtual_base + offset, protect_length, new_flags, &old_flags)) {
                LOG_CRITICAL(HW_Memory, "Failed to change virtual memory protect rules");
            }
            ++it;
        }
    }

    void EnableDirectMappedAddress() {
        // TODO
        UNREACHABLE();
    }

    const size_t backing_size; ///< Size of the backing memory in bytes
    const size_t virtual_size; ///< Size of the virtual address placeholder in bytes

    u8* backing_base{};
    u8* virtual_base{};

private:
    /// Release all resources in the object
    void Release() {
        if (!placeholders.empty()) {
            for (const auto& placeholder : placeholders) {
                if (!pfn_UnmapViewOfFile2(process, virtual_base + placeholder.lower(),
                                          MEM_PRESERVE_PLACEHOLDER)) {
                    LOG_CRITICAL(HW_Memory, "Failed to unmap virtual memory placeholder");
                }
            }
            Coalesce(0, virtual_size);
        }
        if (virtual_base) {
            if (!VirtualFree(virtual_base, 0, MEM_RELEASE)) {
                LOG_CRITICAL(HW_Memory, "Failed to free virtual memory");
            }
        }
        if (backing_base) {
            if (!pfn_UnmapViewOfFile2(process, backing_base, MEM_PRESERVE_PLACEHOLDER)) {
                LOG_CRITICAL(HW_Memory, "Failed to unmap backing memory placeholder");
            }
            if (!VirtualFreeEx(process, backing_base, 0, MEM_RELEASE)) {
                LOG_CRITICAL(HW_Memory, "Failed to free backing memory");
            }
        }
        if (!CloseHandle(backing_handle)) {
            LOG_CRITICAL(HW_Memory, "Failed to free backing memory file handle");
        }
    }

    /// Unmap one placeholder in the given range (partial unmaps are supported)
    /// Return true when there are no more placeholders to unmap
    bool UnmapOnePlaceholder(size_t virtual_offset, size_t length) {
        const auto it = placeholders.find({virtual_offset, virtual_offset + length});
        const auto begin = placeholders.begin();
        const auto end = placeholders.end();
        if (it == end) {
            return false;
        }
        const size_t placeholder_begin = it->lower();
        const size_t placeholder_end = it->upper();
        const size_t unmap_begin = (std::max)(virtual_offset, placeholder_begin);
        const size_t unmap_end = (std::min)(virtual_offset + length, placeholder_end);
        ASSERT(unmap_begin >= placeholder_begin && unmap_begin < placeholder_end);
        ASSERT(unmap_end <= placeholder_end && unmap_end > placeholder_begin);

        const auto host_pointer_it = placeholder_host_pointers.find(placeholder_begin);
        ASSERT(host_pointer_it != placeholder_host_pointers.end());
        const size_t host_offset = host_pointer_it->second;

        const bool split_left = unmap_begin > placeholder_begin;
        const bool split_right = unmap_end < placeholder_end;

        if (!pfn_UnmapViewOfFile2(process, virtual_base + placeholder_begin,
                                  MEM_PRESERVE_PLACEHOLDER)) {
            LOG_CRITICAL(HW_Memory, "Failed to unmap placeholder");
        }
        // If we have to remap memory regions due to partial unmaps, we are in a data race as
        // Windows doesn't support remapping memory without unmapping first. Avoid adding any extra
        // logic within the panic region described below.

        // Panic region, we are in a data race right now
        if (split_left || split_right) {
            Split(unmap_begin, unmap_end - unmap_begin);
        }
        if (split_left) {
            MapView(placeholder_begin, host_offset, unmap_begin - placeholder_begin);
        }
        if (split_right) {
            MapView(unmap_end, host_offset + unmap_end - placeholder_begin,
                    placeholder_end - unmap_end);
        }
        // End panic region

        size_t coalesce_begin = unmap_begin;
        if (!split_left) {
            // Try to coalesce pages to the left
            coalesce_begin = it == begin ? 0 : std::prev(it)->upper();
            if (coalesce_begin != placeholder_begin) {
                Coalesce(coalesce_begin, unmap_end - coalesce_begin);
            }
        }
        if (!split_right) {
            // Try to coalesce pages to the right
            const auto next = std::next(it);
            const size_t next_begin = next == end ? virtual_size : next->lower();
            if (placeholder_end != next_begin) {
                // We can coalesce to the right
                Coalesce(coalesce_begin, next_begin - coalesce_begin);
            }
        }
        // Remove and reinsert placeholder trackers
        UntrackPlaceholder(it);
        if (split_left) {
            TrackPlaceholder(placeholder_begin, host_offset, unmap_begin - placeholder_begin);
        }
        if (split_right) {
            TrackPlaceholder(unmap_end, host_offset + unmap_end - placeholder_begin,
                             placeholder_end - unmap_end);
        }
        return true;
    }

    void MapView(size_t virtual_offset, size_t host_offset, size_t length) {
        if (!pfn_MapViewOfFile3(backing_handle, process, virtual_base + virtual_offset, host_offset,
                                length, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0)) {
            LOG_CRITICAL(HW_Memory, "Failed to map placeholder");
        }
    }

    void Split(size_t virtual_offset, size_t length) {
        if (!VirtualFreeEx(process, reinterpret_cast<LPVOID>(virtual_base + virtual_offset), length,
                           MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            LOG_CRITICAL(HW_Memory, "Failed to split placeholder");
        }
    }

    void Coalesce(size_t virtual_offset, size_t length) {
        if (!VirtualFreeEx(process, reinterpret_cast<LPVOID>(virtual_base + virtual_offset), length,
                           MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS)) {
            LOG_CRITICAL(HW_Memory, "Failed to coalesce placeholders");
        }
    }

    void TrackPlaceholder(size_t virtual_offset, size_t host_offset, size_t length) {
        placeholders.insert({virtual_offset, virtual_offset + length});
        placeholder_host_pointers.emplace(virtual_offset, host_offset);
    }

    void UntrackPlaceholder(boost::icl::separate_interval_set<size_t>::iterator it) {
        placeholder_host_pointers.erase(it->lower());
        placeholders.erase(it);
    }

    /// Return true when a given memory region is a "nieche" and the placeholders don't have to be
    /// split.
    bool IsNiechePlaceholder(size_t virtual_offset, size_t length) const {
        const auto it = placeholders.upper_bound({virtual_offset, virtual_offset + length});
        if (it != placeholders.end() && it->lower() == virtual_offset + length) {
            return it == placeholders.begin() ? virtual_offset == 0
                                              : std::prev(it)->upper() == virtual_offset;
        }
        return false;
    }

    HANDLE process{};        ///< Current process handle
    HANDLE backing_handle{}; ///< File based backing memory

    DynamicLibrary kernelbase_dll;
    PFN_CreateFileMapping2 pfn_CreateFileMapping2{};
    PFN_VirtualAlloc2 pfn_VirtualAlloc2{};
    PFN_MapViewOfFile3 pfn_MapViewOfFile3{};
    PFN_UnmapViewOfFile2 pfn_UnmapViewOfFile2{};

    std::mutex placeholder_mutex;                                 ///< Mutex for placeholders
    boost::icl::separate_interval_set<size_t> placeholders;       ///< Mapped placeholders
    ::Common::unordered_map<size_t, size_t> placeholder_host_pointers; ///< Placeholder backing offset
};

#elif defined(__OPENORBIS__) || defined(__managarm__)
// None of the luxuries of POSIX, all of the suffering
// For managarm: see https://github.com/managarm/managarm/issues/1370
#else // ^^^ Windows ^^^ vvv POSIX vvv

#ifndef MAP_NOCORE
#define MAP_NOCORE 0
#endif

#ifdef ARCHITECTURE_arm64

static void* ChooseVirtualBase(size_t virtual_size) {
    constexpr uintptr_t Map39BitSize = (1ULL << 39);
    constexpr uintptr_t Map36BitSize = (1ULL << 36);

    // This is not a cryptographic application, we just want something random.
    std::mt19937_64 rng;

    // We want to ensure we are allocating at an address aligned to the L2 block size.
    // For Qualcomm devices, we must also allocate memory above 36 bits.
    const size_t lower = Map36BitSize / HugePageSize;
    const size_t upper = (Map39BitSize - virtual_size) / HugePageSize;
    const size_t range = upper - lower;

    // Try up to 64 times to allocate memory at random addresses in the range.
    for (int i = 0; i < 64; i++) {
        // Calculate a possible location.
        uintptr_t hint_address = ((rng() % range) + lower) * HugePageSize;

        // Try to map.
        // Note: we may be able to take advantage of MAP_FIXED_NOREPLACE here.
        void* map_pointer =
            mmap(reinterpret_cast<void*>(hint_address), virtual_size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_NOCORE, -1, 0);

        // If we successfully mapped, we're done.
        if (reinterpret_cast<uintptr_t>(map_pointer) == hint_address) {
            return map_pointer;
        }

        // Unmap if necessary, and try again.
        if (map_pointer != MAP_FAILED) {
            munmap(map_pointer, virtual_size);
        }
    }

    return MAP_FAILED;
}

#else

static void* ChooseVirtualBase(size_t virtual_size) {
#if defined(__FreeBSD__) || defined(__DragonFly__) || defined(__OpenBSD__) || defined(__sun__) || defined(__HAIKU__) || defined(__managarm__) || defined(__AIX__)
    void* virtual_base = mmap(nullptr, virtual_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_ALIGNED_SUPER | MAP_NOCORE, -1, 0);
    if (virtual_base != MAP_FAILED)
        return virtual_base;
#endif
    return mmap(nullptr, virtual_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_NOCORE, -1, 0);
}

#endif

#if defined(__sun__) || defined(__HAIKU__) || defined(__NetBSD__) || defined(__DragonFly__)
/// Most Unices don't have a portable shm_open (AIX, OpenBSD, NetBSD, Solaris 11, OpenIndiana)
/// Portable implementation of shm_open(SHM_ANON, ...) - roughly equivalent but without
/// OS support - may fail sporadically, beware!
static int shm_open_anon(int flags, mode_t mode) {
    char name[16] = "/shm-";
    char *const limit = name + sizeof(name) - 1;
    *limit = '\0';
    char *start = name + strlen(name);
    for (int tries = 0; tries < 4; tries++) {
        struct timespec tv;
        clock_gettime(CLOCK_REALTIME, &tv);
        unsigned long r = (unsigned long)tv.tv_sec + (unsigned long)tv.tv_nsec;
        for (char *fill = start; fill < limit; r /= 8)
            *fill++ = '0' + (r % 8);
        int fd = shm_open(name, flags, mode);
        if (fd != -1) {
            if (shm_unlink(name) == -1) {
                int tmp = errno;
                close(fd);
                errno = tmp;
                return -1;
            }
            return fd;
        }
        if (errno != EEXIST)
            break;
    }
    return -1;
}
#elif defined(__OpenBSD__)
/// Except OpenBSD which explicitly uses shm_mkstemp instead (as a more secure alternative)
static int shm_open_anon(int flags, mode_t mode) {
    char name[16] = "/shm-XXXXXXXXXX";
    int fd;
    if ((fd = shm_mkstemp(name)) == -1)
        return -1;
    if (shm_unlink(name) == -1) {
        int tmp = errno;
        close(fd);
        errno = tmp;
        return -1;
    }
    return fd;
}
#endif

class HostMemory::Impl {
public:
    explicit Impl(size_t backing_size_, size_t virtual_size_)
        : backing_size{backing_size_}
        , virtual_size{virtual_size_}
    {}

    bool Init() {
        long page_size = sysconf(_SC_PAGESIZE);
        ASSERT_MSG(page_size == 0x1000, "page size {:#x} is incompatible with 4K paging", page_size);
        // Backing memory initialization
#if defined(__sun__) || defined(__HAIKU__) || defined(__NetBSD__) || defined(__DragonFly__)
        fd = shm_open_anon(O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
#elif defined(__OpenBSD__)
        fd = shm_open_anon(O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
#elif defined(__FreeBSD__)
        fd = shm_open(SHM_ANON, O_RDWR, 0600);
#elif defined(__APPLE__) || defined(__managarm__)
        // macOS doesn't have memfd_create, use anonymous temporary file
        char template_path[] = "/tmp/eden_mem_XXXXXX";
        fd = mkstemp(template_path);
        if (fd >= 0) {
            unlink(template_path);
        }
#else
        fd = memfd_create("HostMemory", 0);
#endif
        bool use_anon = false;
        if (fd <= 0) {
            LOG_WARNING(Common_Memory, "memfd_create: {}", strerror(errno));
            use_anon = true;
        }
        if (!use_anon) {
            // Defined to extend the file with zeros
            int ret = ftruncate(fd, backing_size);
            if (ret != 0) {
                LOG_WARNING(Common_Memory, "ftruncate: {} (likely out-of-emory)", strerror(errno));
                use_anon = true;
            }
        }
        if (use_anon) {
            LOG_WARNING(Common_Memory, "Using private mappings instead of shared ones");
            backing_base = static_cast<u8*>(mmap(nullptr, backing_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_NOCORE, -1, 0));
            if (fd > 0) {
                fd = -1;
                close(fd);
            }
        } else {
            backing_base = static_cast<u8*>(mmap(nullptr, backing_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NOCORE, fd, 0));
        }
        if (backing_base == MAP_FAILED) {
            LOG_CRITICAL(HW_Memory, "mmap failed: {}", strerror(errno));
            return false;
        }

        // Virtual memory initialization
        virtual_base = virtual_map_base = static_cast<u8*>(ChooseVirtualBase(virtual_size));
        if (virtual_base == MAP_FAILED) {
            LOG_CRITICAL(HW_Memory, "mmap failed: {}", strerror(errno));
            return false;
        }
#if defined(__linux__)
        madvise(virtual_base, virtual_size, MADV_HUGEPAGE);
#endif
        free_manager.SetAddressSpace(virtual_base, virtual_size);
        return true;
    }

    ~Impl() {
        Release();
    }

    void* Allocate(size_t size) {
        auto* ptr = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        if (ptr == MAP_FAILED) {
            LOG_CRITICAL(HW_Memory, "Failed to allocate fallback buffer with size {:#x}, {}", size, strerror(errno));
        }
        return ptr;
    }

    void Map(size_t virtual_offset, size_t host_offset, size_t length, MemoryPermission perms) {
        // Intersect the range with our address space.
        AdjustMap(&virtual_offset, &length);

        // We are removing a placeholder.
        free_manager.AllocateBlock(virtual_base + virtual_offset, length);

        // Deduce mapping protection flags.
        int prot_flags = PROT_NONE;
        if (True(perms & MemoryPermission::Read))
            prot_flags |= PROT_READ;
        if (True(perms & MemoryPermission::Write))
            prot_flags |= PROT_WRITE;
#ifdef ARCHITECTURE_arm64
        if (True(perms & MemoryPermission::Execute))
            prot_flags |= PROT_EXEC;
#endif
        int flags = (fd >= 0 ? MAP_SHARED : MAP_PRIVATE) | MAP_FIXED;
        void* ret = mmap(virtual_base + virtual_offset, length, prot_flags, flags, fd, host_offset);
        ASSERT_MSG(ret != MAP_FAILED, "mmap: {} {}", strerror(errno), fd);
    }

    void Unmap(size_t virtual_offset, size_t length) {
        // The method name is wrong. We're still talking about the virtual range.
        // We don't want to unmap, we want to reserve this memory.

        // Intersect the range with our address space.
        AdjustMap(&virtual_offset, &length);

        // Merge with any adjacent placeholder mappings.
        auto [merged_pointer, merged_size] =
            free_manager.FreeBlock(virtual_base + virtual_offset, length);

        void* ret = mmap(merged_pointer, merged_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        ASSERT_MSG(ret != MAP_FAILED, "mmap: {}", strerror(errno));
    }

    void Protect(size_t virtual_offset, size_t length, bool read, bool write, bool execute) {
        // Intersect the range with our address space.
        AdjustMap(&virtual_offset, &length);

        int flags = PROT_NONE;
        if (read) {
            flags |= PROT_READ;
        }
        if (write) {
            flags |= PROT_WRITE;
        }
#ifdef HAS_NCE
        if (execute) {
            flags |= PROT_EXEC;
        }
#endif
        int ret = mprotect(virtual_base + virtual_offset, length, flags);
        ASSERT_MSG(ret == 0, "mprotect failed: {}", strerror(errno));
    }

    void EnableDirectMappedAddress() {
        virtual_base = nullptr;
    }

    const size_t backing_size; ///< Size of the backing memory in bytes
    const size_t virtual_size; ///< Size of the virtual address placeholder in bytes

    u8* backing_base{reinterpret_cast<u8*>(MAP_FAILED)};
    u8* virtual_base{reinterpret_cast<u8*>(MAP_FAILED)};
    u8* virtual_map_base{reinterpret_cast<u8*>(MAP_FAILED)};

private:
    /// Release all resources in the object
    void Release() {
        if (virtual_map_base != MAP_FAILED) {
            int ret = munmap(virtual_map_base, virtual_size);
            ASSERT_MSG(ret == 0, "munmap failed: {}", strerror(errno));
        }

        if (backing_base != MAP_FAILED) {
            int ret = munmap(backing_base, backing_size);
            ASSERT_MSG(ret == 0, "munmap failed: {}", strerror(errno));
        }

        if (fd != -1) {
            int ret = close(fd);
            ASSERT_MSG(ret == 0, "close failed: {}", strerror(errno));
        }
    }

    void AdjustMap(size_t* virtual_offset, size_t* length) {
        if (virtual_base != nullptr) {
            return;
        }

        // If we are direct mapped, we want to make sure we are operating on a region
        // that is in range of our virtual mapping.
        size_t intended_start = *virtual_offset;
        size_t intended_end = intended_start + *length;
        size_t address_space_start = reinterpret_cast<size_t>(virtual_map_base);
        size_t address_space_end = address_space_start + virtual_size;

        if (address_space_start > intended_end || intended_start > address_space_end) {
            *virtual_offset = 0;
            *length = 0;
        } else {
            *virtual_offset = (std::max)(intended_start, address_space_start);
            *length = (std::min)(intended_end, address_space_end) - *virtual_offset;
        }
    }

    int fd{-1}; // memfd file descriptor, -1 is the error value of memfd_create
    FreeRegionManager free_manager{};
};

#endif // ^^^ POSIX ^^^

#ifdef __OPENORBIS__
extern "C" __attribute__((weak)) void ps4_boot_trace(const char* stage); // externals/ps4sup/crashlog.cpp
extern "C" int32_t sceKernelEnableDmemAliasing(); // libkernel; not in the OpenOrbis headers
// 0.1.9 fault diagnostics (externals/ps4sup/stub.cpp; the "jit: fault detail" boot-trace line):
// what kind of fastmem view memory a fault hit (see PS4Arena::NoteFault), with the TSC ticks the
// handler waited for the arena lock; and the measured cost of one signal round trip.
extern "C" __attribute__((weak)) void ps4_fastmem_fault_class(int kind, unsigned long long lock_ticks);
extern "C" __attribute__((weak)) void ps4_fault_bench_result(double us_per_fault);
// The calling thread's name as Common::SetCurrentThreadName registered it, or nullptr; a lock-free
// lookup, safe in the fault handler (externals/ps4sup/sampler.cpp).
extern "C" __attribute__((weak)) const char* ps4_sampler_thread_name();
// 1.1.0 dmem-top (externals/ps4sup/dps4/ps4_runtime.cpp): long-lived direct memory from the top
// (the GPU takes it from the bottom); same contract as sceKernelAllocateDirectMemory(0, total, ...).
extern "C" __attribute__((weak)) int32_t ps4_dmem_alloc_top(size_t len, size_t align, int32_t type, off_t* phys_out);

namespace {
// 0.3.0 (agent N): the kind (PS4Arena::NoteFault) of this thread's last fastmem fault the arena
// passed on to the JIT, read once by dynarmic's fault callback (ps4_fastmem_take_fault_kind) for
// /data/switch-emu/jit-unmappable-block. Initial-exec TLS: nothing is allocated in the handler.
__attribute__((tls_model("initial-exec"))) thread_local int t_ps4_last_fault_kind = -1;

// 1.1.0 dram-commit-wait (agent AI; off: /data/switch-emu/dram-commit-wait-off). TotK ran direct
// memory out during its opening movie: a DRAM chunk commit failed (0x80020023) in the fault
// handler and the access then faulted for real. Now a thread whose commit fails, holding no arena
// lock, sleeps 50 ms and retries the access (it faults again and tries again), for up to 3 s,
// while the texture guard (texture_cache.h PS4Guard2, which reads the failure count below as a
// "DRAM emergency") frees GPU memory. Then it fails exactly as before. Runs in the SIGSEGV
// handler: initial-exec TLS, atomics, clock_gettime and nanosleep only; never a lock held while
// sleeping. This thread's wait (0 = none) and its last retry, CLOCK_MONOTONIC ns:
__attribute__((tls_model("initial-exec"))) thread_local uint64_t t_dram_wait_start_ns = 0;
__attribute__((tls_model("initial-exec"))) thread_local uint64_t t_dram_wait_last_ns = 0;
/// Failed DRAM chunk commits so far (every attempt, waiting or not): the guard's emergency signal.
std::atomic<uint64_t> g_dram_commit_failures{0};
/// Wait lines written so far (at most 32 per session).
std::atomic<unsigned> g_dram_wait_lines{0};
constexpr uint64_t kDramWaitMaxNs = 3000000000ULL;   ///< give up after 3 s, as before
constexpr uint64_t kDramWaitStepNs = 50000000ULL;    ///< retry every 50 ms
constexpr uint64_t kDramWaitGapNs = 500000000ULL;    ///< no retry for this long: that wait is over

uint64_t DramWaitNowNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ULL + uint64_t(ts.tv_nsec);
}

/// One line per wait (signal-safe enough: snprintf into the stack and ps4_boot_trace's single
/// write, as the crash handler does; no LOG_*, no allocation).
void EndDramWait(uint64_t end_ns, const char* how) {
    const uint64_t waited_ms = (end_ns - t_dram_wait_start_ns) / 1000000ULL;
    t_dram_wait_start_ns = 0;
    if (!ps4_boot_trace || g_dram_wait_lines.fetch_add(1, std::memory_order_relaxed) >= 32)
        return;
    const char* const name = ps4_sampler_thread_name ? ps4_sampler_thread_name() : nullptr;
    char line[200];
    snprintf(line, sizeof(line), "host memory: 1.1.0 dram-commit-wait: %s waited %llu ms for direct memory: %s",
             name ? name : "unnamed thread", (unsigned long long)waited_ms, how);
    ps4_boot_trace(line);
}

// 0.1.9: the signal round-trip benchmark (PS4Arena::FaultBench). The handler only skips the
// faulting 6-byte store; anything else goes to the handler that was there before.
volatile uintptr_t g_bench_page = 0;
volatile uint64_t g_bench_rip = 0;
volatile uint64_t g_bench_err = 0;
volatile bool g_bench_broken = false;
struct sigaction g_bench_old_segv {}, g_bench_old_bus {};

void FaultBenchHandler(int sig, siginfo_t* info, void* raw) {
    const uintptr_t page = g_bench_page;
    if (page != 0 && uintptr_t(info->si_addr) - page < 0x4000) {
        // The PS4 ucontext has its (FreeBSD amd64) mcontext at +0x40 (see dynarmic's context.h);
        // mc_rip is at +0xa0 in it, mc_err just before. If that doesn't hold, the page is made
        // writable so the store completes, and the result is reported as broken.
        char* const mctx = static_cast<char*>(raw) + 0x40;
        uint64_t* const rip = reinterpret_cast<uint64_t*>(mctx + 0xa0);
        if (*rip == g_bench_rip) {
            g_bench_err = *reinterpret_cast<uint64_t*>(mctx + 0x98);
            *rip += 6;
            return;
        }
        g_bench_broken = true;
        mprotect(reinterpret_cast<void*>(page), 0x4000, PROT_READ | PROT_WRITE);
        return;
    }
    struct sigaction* const old = sig == SIGSEGV ? &g_bench_old_segv : &g_bench_old_bus;
    if (old->sa_flags & SA_SIGINFO) {
        old->sa_sigaction(sig, info, raw);
        return;
    }
    if (old->sa_handler == SIG_DFL || old->sa_handler == SIG_IGN) {
        signal(sig, SIG_DFL);
        return;
    }
    old->sa_handler(sig);
}
} // namespace

/// Emulated DRAM and fastmem on the PS4.
///
/// Backing: direct memory (the ~4.5 GiB pool the GPU also uses); anonymous mappings top out
/// around 1 GiB and only ~384 MiB of flexible memory is free (seen on hardware). The 4 GiB backing
/// range is only reserved: 2 MiB chunks of direct memory are allocated and mapped into it the
/// first time something touches them (ps4_dram_fault, called first by dynarmic's and the swap
/// fault handlers) or a fastmem mapping needs them. Backing all 4 GiB up front left ~500 MiB for
/// RADV and ran it out of memory in deko3d's examples.
///
/// Fastmem: the guest address space is a reserved virtual range; guest mappings become direct
/// memory mappings of the backing into it (direct memory aliasing). The PS4 maps memory in 16 KiB
/// pages, guest pages are 4 KiB: a 16 KiB block is mapped only when its four guest pages map four
/// consecutive, 16 KiB aligned backing pages with the same permissions - the usual case. Any other
/// block stays unmapped; dynarmic's fault handler then sends those accesses down the slow path
/// (the page table), which handles them correctly. Read-only guest pages (rasterizer-cached
/// memory) are mapped read-only, so writes fault and take the slow path too.
class HostMemory::PS4Arena {
public:
    static constexpr size_t GuestPage = 0x1000, HostPage = 0x4000, Sub = HostPage / GuestPage;
    static constexpr int32_t ProtRead = 0x1, ProtReadWrite = 0x3, MapFixed = 0x10, WbOnion = 0;

    PS4Arena(size_t backing_size, size_t virtual_size) {
        constexpr size_t Align = 0x200000;
        backing_size = (backing_size + Align - 1) & ~(Align - 1);
        const size_t total = sceKernelGetDirectMemorySize();
        off_t largest_at = 0;
        size_t largest = 0;
        // <orbis/libkernel.h> declares the two outputs as values; they are pointers.
        using AvailableFn = int32_t (*)(off_t, off_t, size_t, off_t*, size_t*);
        reinterpret_cast<AvailableFn>(&sceKernelAvailableDirectMemorySize)(0, off_t(total), Align, &largest_at, &largest);
        Trace("host memory: %zu MiB emulated DRAM; direct memory %zu MiB total, largest free %zu MiB",
              backing_size >> 20, total >> 20, largest >> 20);

        // Mapping the same direct memory twice (backing + fastmem view) needs aliasing enabled.
        const int32_t alias = sceKernelEnableDmemAliasing();
        // Above where libkernel places its own objects (DolphinPS4: 0x200000000 collided).
        void* addr = reinterpret_cast<void*>(0x2000000000ULL);
        int32_t result = sceKernelReserveVirtualRange(&addr, backing_size, MapFixed, Align);
        Trace("host memory: backing range %s (%#x) at %p, committed in %zu KiB chunks on use, aliasing %#x",
              result == 0 ? "reserved" : "FAILED", unsigned(result), addr, Chunk >> 10, unsigned(alias));
        if (result != 0) {
            ASSERT_MSG(false, "Could not reserve {} MiB for emulated DRAM", backing_size >> 20);
            return;
        }
        backing_base = static_cast<u8*>(addr);
        backing_bytes = backing_size;
        chunk_phys.assign(backing_size / Chunk, -1);
        chunk_source.assign(backing_size / Chunk, 0);
        chunk_mapped.assign(backing_size / Chunk, 0);
        {
            // 1.1.0 dram-decommit (default on): read once, before the kernel frees any page.
            struct stat decommit_st;
            decommit_on = stat("/data/switch-emu/dram-decommit-off", &decommit_st) != 0;
            Trace("host memory: 1.1.0 dram-decommit %s (default; off: dram-decommit-off; 2 MiB chunks of emulated "
                  "DRAM the guest kernel has freed completely go back to direct memory)",
                  decommit_on ? "on" : "off");
        }
        {
            // 1.1.0 dram-commit-wait (default on): read once, before any fault can reach Commit.
            struct stat wait_st;
            commit_wait = stat("/data/switch-emu/dram-commit-wait-off", &wait_st) != 0;
            Trace("host memory: 1.1.0 dram-commit-wait %s (default; off: dram-commit-wait-off; a failed DRAM "
                  "commit waits up to 3 s for the texture guard to free memory before failing)",
                  commit_wait ? "on" : "off");
        }
        // 1.1.0 dmem-top: its on/off line comes from ps4_runtime.cpp on first use (opt-in flag dmem-top).
        Trace("host memory: 1.1.0 DRAM chunks are placed %s",
              ps4_dmem_alloc_top ? "through dmem-top (from the top only with the opt-in flag file dmem-top)" : "first-fit (no dmem-top)");
        g_dram.store(this);
        MeasureBandwidth();
        FaultBench();

        struct stat st;
        if (stat("/data/switch-emu/no-fastmem", &st) == 0) {
            Trace("fastmem: off (/data/switch-emu/no-fastmem)");
            return;
        }
        if (alias != 0) {
            Trace("fastmem: off (no direct memory aliasing)");
            return;
        }
        if (stat("/data/switch-emu/eager-fastmem", &st) == 0) {
            lazy_map = false;
            Trace("fastmem: lazy mapping off (/data/switch-emu/eager-fastmem)");
        }
        // The whole 39-bit guest space (512 GiB) is refused (0x8002000c on hardware): take the
        // largest power of two the kernel gives. dynarmic then bounds-checks against it and sends
        // accesses above it down the slow path (ArmDynarmic64/32 set fastmem_address_space_bits).
        //
        // Better: a high address with nothing mapped in the whole guest span after it. Then a guest
        // address above the arena lands on unmapped host memory and faults into the slow path by
        // itself, and the JIT needs no bounds check on every access (as on a PC, whose arena
        // covers the whole span).
        for (const uintptr_t candidate : {uintptr_t(0x10000000000ULL), uintptr_t(0x20000000000ULL),
                                          uintptr_t(0x8000000000ULL)}) {
            if (!SpanIsEmpty(candidate, virtual_size))
                continue;
            for (size_t size = virtual_size; size >= (size_t(8) << 30) && !virtual_base; size /= 2) {
                void* fixed = reinterpret_cast<void*>(candidate);
                if (sceKernelReserveVirtualRange(&fixed, size, MapFixed, Align) == 0) {
                    if (fixed == reinterpret_cast<void*>(candidate)) {
                        virtual_base = static_cast<u8*>(fixed);
                        arena_size = size;
                        reserved_bytes = size;
                        unchecked = true;
                    } else {
                        sceKernelMunmap(fixed, size);
                    }
                }
            }
            if (virtual_base)
                break;
        }
        for (size_t size = virtual_size; size >= (size_t(8) << 30) && !virtual_base; size /= 2) {
            void* reserved = nullptr;
            result = sceKernelReserveVirtualRange(&reserved, size, 0, Align);
            if (result == 0) {
                virtual_base = static_cast<u8*>(reserved);
                arena_size = size;
                reserved_bytes = size;
                break;
            }
        }
        // One call tops out at 16 GiB, but reservations right after it may work: grow the arena
        // while they do (the JIT's window is the largest power of two that fits), so more of
        // the guest space (the kernel map region starts at 12 GiB) gets fastmem.
        if (virtual_base) {
            const size_t step = arena_size;
            while (reserved_bytes + step <= virtual_size) {
                // A hint, not MAP_FIXED: a fixed reservation would replace whatever is mapped there.
                void* const want = virtual_base + reserved_bytes;
                void* next = want;
                if (sceKernelReserveVirtualRange(&next, step, 0, Align) != 0)
                    break;
                if (next != want) { // placed elsewhere: give it back, stop growing
                    sceKernelMunmap(next, step);
                    break;
                }
                reserved_bytes += step;
            }
            while (arena_size * 2 <= reserved_bytes)
                arena_size *= 2;
        }
        Trace("fastmem: %s %zu GiB arena at %p (%zu GiB reserved, guest space %zu GiB), %s",
              virtual_base ? "reserved" : "could not reserve", arena_size >> 30, static_cast<void*>(virtual_base),
              reserved_bytes >> 30, virtual_size >> 30,
              unchecked ? "no bounds checks (nothing mapped in the guest span after it)" : "bounds-checked");
    }

    ~PS4Arena() {
        // Eden re-creates DeviceMemory when core settings change (e.g. multi-core): give the
        // direct memory back, or the next 4 GiB allocation fails.
        if (virtual_base)
            sceKernelMunmap(virtual_base, reserved_bytes);
        if (backing_base) {
            g_dram.store(nullptr);
            sceKernelMunmap(backing_base, backing_bytes);
            for (const off_t chunk : chunk_phys)
                if (chunk >= 0)
                    sceKernelReleaseDirectMemory(chunk, Chunk);
        }
    }

    /// ClearBackingRegion: zero-filling a chunk nobody has touched yet is a no-op (it's zeroed
    /// when committed). The kernel clears every heap it hands out - libnx homebrew takes nearly
    /// all free memory as heap - which otherwise committed ~3 GiB at once on hardware.
    void Clear(size_t offset, size_t length, u32 fill_value) {
        while (length != 0) {
            const size_t chunk = offset / Chunk;
            const size_t n = std::min(length, (chunk + 1) * Chunk - offset);
            bool skip = false;
            if (fill_value == 0) {
                std::scoped_lock lk{commit_mutex};
                skip = chunk_phys[chunk] < 0;
            }
            if (!skip)
                std::memset(backing_base + offset, int(fill_value), n);
            offset += n;
            length -= n;
        }
    }

    /// Fault on the backing range: commit the chunk and retry. False for any other address.
    bool HandleFault(uintptr_t address) {
        const uintptr_t offset = address - uintptr_t(backing_base);
        if (backing_base && offset < backing_bytes) {
            if (Commit(offset / Chunk, SourceHost) >= 0) {
                if (t_dram_wait_start_ns != 0)
                    EndDramWait(DramWaitNowNs(), "recovered");
                return true;
            }
            return WaitForDram(); // 1.1.0: no lock held here (Commit released commit_mutex)
        }
        return HandleDeferredFault(address);
    }

    /// 1.1.0 dram-commit-wait (see t_dram_wait_start_ns): a commit just failed on a thread that
    /// holds no arena lock. True: slept 50 ms, retry the access; false: give up as before (flag
    /// off, the GPU thread - the guard that frees memory runs there - or 3 s gone).
    bool WaitForDram() {
        if (!commit_wait)
            return false;
        const char* const name = ps4_sampler_thread_name ? ps4_sampler_thread_name() : nullptr;
        if (name && std::strcmp(name, "GPU") == 0)
            return false;
        const uint64_t now = DramWaitNowNs();
        if (t_dram_wait_start_ns != 0 && now - t_dram_wait_last_ns > kDramWaitGapNs)
            EndDramWait(t_dram_wait_last_ns, "recovered (the access went through)");
        if (t_dram_wait_start_ns == 0)
            t_dram_wait_start_ns = now;
        if (now - t_dram_wait_start_ns >= kDramWaitMaxNs) {
            EndDramWait(now, "gave up, failing the access as before");
            return false;
        }
        t_dram_wait_last_ns = now;
        timespec step{0, long(kDramWaitStepNs)};
        nanosleep(&step, nullptr);
        return true;
    }

    /// A JIT access to a deferred block of the fastmem view: commit its chunk and map every
    /// deferred block backed by that chunk, then retry. (Runs in the SIGSEGV handler on a thread
    /// in JIT code, which holds neither lock; takes them in Update's order and allocates nothing.)
    bool HandleDeferredFault(uintptr_t address) {
        const uintptr_t offset = address - uintptr_t(virtual_base);
        if (!virtual_base || offset >= arena_size)
            return false;
        const u64 lock_start = __rdtsc();
        std::unique_lock lk{mutex}; // 1.1.0: unique_lock, released before a dram-commit-wait sleep
        const u64 lock_ticks = __rdtsc() - lock_start;
        const auto it = blocks.find(offset / HostPage);
        if (!lazy_map || it == blocks.end() || !it->second.deferred) {
            // Not a lazy mapping: a fastmem fault the JIT handles (slow path). Count its kind.
            NoteFault(it == blocks.end() ? nullptr : &it->second, offset, lock_ticks);
            return false;
        }
        const size_t chunk_index = size_t(it->second.applied_page - 1) * GuestPage / Chunk;
        const off_t phys = Commit(chunk_index, SourceJit);
        if (phys < 0) {
            lk.unlock(); // 1.1.0 dram-commit-wait: never sleep holding the arena lock
            return WaitForDram();
        }
        if (t_dram_wait_start_ns != 0)
            EndDramWait(DramWaitNowNs(), "recovered");
        // Blocks are mapped in runs: consecutive guest blocks on consecutive backing with the same
        // protection become one kernel call (a heap's blocks usually are - one call per chunk).
        u64 run_index = 0, run_count = 0;
        size_t run_host = 0;
        u8 run_prot = 0;
        const auto flush = [&] {
            if (run_count == 0)
                return;
            void* addr = virtual_base + run_index * HostPage;
            sceKernelMunmap(addr, run_count * HostPage); // the reservation
            void* target = addr;
            const int32_t r = sceKernelMapDirectMemory(&target, run_count * HostPage, run_prot, MapFixed,
                                                       phys + off_t(run_host % Chunk), HostPage);
            if (r != 0 && failures++ < 16)
                Trace("fastmem: deferred map of %llu KiB at %p failed (%#x)",
                      (unsigned long long)(run_count * HostPage >> 10), addr, unsigned(r));
            run_count = 0;
        };
        const auto map_deferred = [&](u64 index, Block& b) {
            const size_t host_offset = size_t(b.applied_page - 1) * GuestPage;
            if (!b.deferred || host_offset / Chunk != chunk_index)
                return; // remapped or unmapped since
            if (run_count != 0 && index == run_index + run_count &&
                host_offset == run_host + run_count * HostPage && b.applied_prot == run_prot) {
                run_count++;
            } else {
                flush();
                run_index = index;
                run_host = host_offset;
                run_prot = b.applied_prot;
                run_count = 1;
            }
            AccountMapped(b, -1);
            b.deferred = false;
            AccountMapped(b, +1); // 1.1.0 dram-decommit: now a real mapping of the chunk
            deferred_blocks--;
            deferred_mapped++;
        };
        map_deferred(it->first, it->second); // the faulting block first, list or not
        flush();
        if (const auto list = deferred_by_chunk.find(chunk_index); list != deferred_by_chunk.end()) {
            for (const u64 index : list->second)
                if (const auto bit = blocks.find(index); bit != blocks.end())
                    map_deferred(index, bit->second);
            flush();
            list->second.clear(); // keeps its storage: nothing is freed in the signal handler
        }
        return true;
    }


    /// 1.1.0 dram-decommit (agent AM; off: /data/switch-emu/dram-decommit-off). Emulated DRAM
    /// was committed 2 MiB at a time and never given back: TotK's DRAM only grew (2.7 GiB) until
    /// direct memory ran out. The guest kernel's page heap calls this (k_page_heap.cpp FreeBlock,
    /// through ps4_dram_free_range) with a range of at least 2 MiB that just became free in it,
    /// holding the pool lock - so no allocation can hand those pages out until this returns.
    /// Every whole committed chunk in the range goes back to direct memory and its backing range
    /// becomes a reserved hole again, exactly as before its first use: a later access by anyone
    /// (a stale host pointer, the GPU thread, a new owner of the pages) faults and HandleFault
    /// commits a fresh, zeroed chunk. The one mapping that can't re-fault that way is the fastmem
    /// view (a direct alias of the physical memory, which another user could get after the
    /// release): a chunk any fastmem block still maps (chunk_mapped, kept under `mutex`, which
    /// this takes first) is left alone. The kernel unmaps before it frees (Operate's Unmap closes
    /// its page group on exit), so that should not happen; it is counted. Lock order: kernel pool
    /// lock -> mutex -> commit_mutex, the same order Update and HandleDeferredFault use (the arena
    /// never calls into the kernel). Not called from a signal handler.
    void DecommitFreeRange(size_t offset, size_t length) {
        if (!decommit_on || !backing_base || offset >= backing_bytes)
            return;
        length = std::min(length, backing_bytes - offset);
        const size_t first = (offset + Chunk - 1) / Chunk, end = (offset + length) / Chunk;
        if (first >= end)
            return;
        std::scoped_lock lk{mutex};
        std::scoped_lock commit_lk{commit_mutex};
        size_t freed = 0;
        for (size_t chunk = first; chunk < end; chunk++) {
            if (chunk_phys[chunk] < 0)
                continue;
            if (virtual_base && chunk_mapped[chunk] != 0) {
                decommit_skipped_mapped++;
                continue;
            }
            void* const addr = backing_base + chunk * Chunk;
            // Same steps as an Update unmap: drop the mapping, keep the range reserved.
            if (sceKernelMunmap(addr, Chunk) != 0) {
                decommit_failed++; // still mapped and committed: leave it as it is
                continue;
            }
            void* hole = addr;
            sceKernelReserveVirtualRange(&hole, Chunk, MapFixed, Chunk);
            if (sceKernelReleaseDirectMemory(chunk_phys[chunk], Chunk) != 0)
                decommit_failed++; // unmapped but not released: lost, as if it had stayed committed
            const u8 source = u8(chunk_source[chunk] & ~DecommittedBit);
            if (source < 4 && committed_by[source] != 0)
                committed_by[source]--;
            chunk_source[chunk] = DecommittedBit;
            chunk_phys[chunk] = -1;
            committed_chunks--;
            decommitted_chunks++;
            freed++;
        }
        // A line per 64 MiB given back (at most 32): totals, and how much came back into use.
        if (freed != 0 && decommitted_chunks - decommit_reported >= 32 && decommit_lines < 32) {
            decommit_lines++;
            decommit_reported = decommitted_chunks;
            Trace("host memory: 1.1.0 dram-decommit: %zu MiB of freed emulated DRAM given back so far (%zu MiB "
                  "used again since), %zu MiB committed now; skipped %zu chunks still in the fastmem view, %zu "
                  "kernel errors",
                  decommitted_chunks * Chunk >> 20, recommitted_chunks * Chunk >> 20, committed_chunks * Chunk >> 20,
                  decommit_skipped_mapped, decommit_failed);
        }
    }

    u8* backing_base{};
    u8* virtual_base{};

    void Map(size_t virtual_offset, size_t host_offset, size_t length, MemoryPermission perms) {
        std::scoped_lock lk{mutex};
        if (logged_maps < 24) {
            logged_maps++;
            Trace("fastmem: map guest %#zx -> backing %#zx, %zu KiB, perm %u (%s)", virtual_offset, host_offset,
                  length >> 10, unsigned(perms),
                  ((virtual_offset ^ host_offset) & (HostPage - 1)) == 0 ? "16K-congruent" : "NOT congruent");
        }
        if (!Clip(virtual_offset, length))
            return;
        for (size_t i = 0; i < length; i += GuestPage) {
            Block& b = blocks[(virtual_offset + i) / HostPage];
            const size_t sub = ((virtual_offset + i) / GuestPage) % Sub;
            b.page[sub] = u32((host_offset + i) / GuestPage) + 1;
            b.perm[sub] = u8(perms);
        }
        Update(virtual_offset, length);
    }

    void Unmap(size_t virtual_offset, size_t length) {
        std::scoped_lock lk{mutex};
        if (!Clip(virtual_offset, length))
            return;
        for (size_t i = 0; i < length; i += GuestPage) {
            const auto it = blocks.find((virtual_offset + i) / HostPage);
            if (it != blocks.end())
                it->second.page[((virtual_offset + i) / GuestPage) % Sub] = 0;
        }
        Update(virtual_offset, length);
    }

    void Protect(size_t virtual_offset, size_t length, MemoryPermission perms) {
        std::scoped_lock lk{mutex};
        if (!Clip(virtual_offset, length))
            return;
        for (size_t i = 0; i < length; i += GuestPage) {
            const auto it = blocks.find((virtual_offset + i) / HostPage);
            if (it != blocks.end())
                it->second.perm[((virtual_offset + i) / GuestPage) % Sub] = u8(perms);
        }
        Update(virtual_offset, length);
    }

    size_t ArenaSize() const {
        return arena_size;
    }
    bool Unchecked() const {
        return unchecked;
    }

private:
    /// 0.1.9: what one fault costs on this console without any emulator work: a store to a
    /// read-only page whose handler only steps over it (signal delivery, the handler call and
    /// sigreturn). Runs once at boot, before the JIT exists; /data/switch-emu/no-fault-bench skips
    /// it. (The JIT's own handler time is measured on top, in the "jit: fault detail" lines.)
    static void FaultBench() {
        struct stat st;
        if (stat("/data/switch-emu/no-fault-bench", &st) == 0)
            return;
        void* const page = mmap(nullptr, 0x4000, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (page == MAP_FAILED || page == nullptr) {
            Trace("fault bench: no page");
            return;
        }
        (void)*static_cast<volatile const u8*>(page); // fault it in
        struct sigaction sa {};
        sa.sa_sigaction = &FaultBenchHandler;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGSEGV, &sa, &g_bench_old_segv) != 0) {
            munmap(page, 0x4000);
            Trace("fault bench: sigaction failed");
            return;
        }
        if (sigaction(SIGBUS, &sa, &g_bench_old_bus) != 0) {
            sigaction(SIGSEGV, &g_bench_old_segv, nullptr);
            munmap(page, 0x4000);
            Trace("fault bench: sigaction failed");
            return;
        }
        g_bench_page = uintptr_t(page);
        constexpr int kFaults = 2000;
        const u64 start = __rdtsc();
        for (int i = 0; i < kFaults && !g_bench_broken; i++) {
            // movl $1, (%rdi): c7 07 01 00 00 00 - 6 bytes, which the handler skips.
            asm volatile("lea 1f(%%rip), %%rax\n\t"
                         "movq %%rax, %0\n\t"
                         "1: .byte 0xc7, 0x07, 0x01, 0x00, 0x00, 0x00\n\t"
                         : "=m"(g_bench_rip)
                         : "D"(page)
                         : "rax", "memory");
        }
        const u64 ticks = __rdtsc() - start;
        g_bench_page = 0;
        sigaction(SIGBUS, &g_bench_old_bus, nullptr);
        sigaction(SIGSEGV, &g_bench_old_segv, nullptr);
        munmap(page, 0x4000);
        if (g_bench_broken) {
            Trace("fault bench: the handler could not step over the store (ucontext layout?) - no result");
            return;
        }
        const double us = double(ticks) / double(sceKernelGetTscFrequency()) * 1e6 / kFaults;
        Trace("fault bench: one fault round trip (signal + empty handler + return) = %.2f us (%d faults, "
              "page-fault error code %#llx)",
              us, kFaults, (unsigned long long)g_bench_err);
        if (ps4_fault_bench_result)
            ps4_fault_bench_result(us);
    }

    /// True when nothing is mapped in [start, start + length).
    static bool SpanIsEmpty(uintptr_t start, size_t length) {
        OrbisKernelVirtualQueryInfo info{};
        constexpr int32_t FindNext = 1; // the mapping at or after the address
        if (sceKernelVirtualQuery(reinterpret_cast<const void*>(start), FindNext, &info, sizeof(info)) != 0)
            return true; // nothing at or after it
        return reinterpret_cast<uintptr_t>(info.unk01) >= start + length;
    }

    /// Limits a guest range to the arena; false when nothing of it is inside.
    bool Clip(size_t offset, size_t& length) const {
        if (offset >= arena_size)
            return false;
        length = std::min(length, arena_size - offset);
        return length != 0;
    }

    struct Block {
        u32 page[Sub]{};   ///< backing 4 KiB page index + 1 per guest page; 0 = unmapped
        u8 perm[Sub]{};    ///< MemoryPermission per guest page
        u32 applied_page{}; ///< first backing page index + 1 currently mapped here; 0 = none
        u8 applied_prot{};
        /// Mapping wanted (applied_page/prot) but not made yet: its DRAM chunk is uncommitted.
        /// The first access faults; HandleFault commits the chunk and maps it then.
        bool deferred{};
    };

    /// What a block should be: the backing page index + 1 of its first guest page and the
    /// protection, or {0, 0} when it can't be mapped as one 16 KiB host page.
    /// Pages with different permissions (one of them write-protected because the GPU caches
    /// it, say) map with what they all allow: read-only rather than not at all, so reads of the
    /// whole block stay fast and writes fault into the slow path, which checks each page. (Not
    /// mapped at all, every access to all four pages faulted and its code was recompiled to the
    /// slow path for good - on a PC only that one page's writes do.)
    static std::pair<u32, u8> Desired(const Block& b) {
        if (b.page[0] == 0 || (b.page[0] - 1) % Sub != 0)
            return {0, 0};
        u8 perm = b.perm[0];
        for (size_t i = 1; i < Sub; i++) {
            if (b.page[i] != b.page[0] + i)
                return {0, 0};
            perm &= b.perm[i];
        }
        const bool read = (perm & u8(MemoryPermission::Read)) != 0;
        const bool write = (perm & u8(MemoryPermission::Write)) != 0;
        if (!read)
            return {0, 0};
        return {b.page[0], u8(write ? ProtReadWrite : ProtRead)};
    }

    /// 0.1.9: what a fault in the fastmem view (not a lazy mapping) hit, for the boot trace:
    /// 0 = no guest page there; 1 = a write to a guest page that is itself write-protected (memory
    /// the GPU caches; on a PC it faults too); 2 = a write to a writable guest page whose 16 KiB
    /// host page is read-only because a neighbouring 4 KiB page is protected (PS4 only); 3 = the
    /// block is writable by now (it changed since the fault); 4 = a mapped guest page in a block
    /// that can't be one 16 KiB host page (misaligned or partly mapped - PS4 only).
    void NoteFault(const Block* b, uintptr_t offset, u64 lock_ticks) const {
        const size_t sub = (offset / GuestPage) % Sub;
        int kind;
        if (!b || b->page[sub] == 0)
            kind = 0;
        else if (b->applied_page == 0 || b->deferred)
            kind = 4;
        else if (b->applied_prot == ProtReadWrite)
            kind = 3;
        else
            kind = (b->perm[sub] & u8(MemoryPermission::Write)) ? 2 : 1;
        t_ps4_last_fault_kind = kind;
        if (ps4_fastmem_fault_class)
            ps4_fastmem_fault_class(kind, lock_ticks);
    }

    /// Brings the host mappings of the blocks covering [offset, offset + length) in line with
    /// their guest pages. Consecutive blocks needing the same action become one kernel call.
    void Update(size_t offset, size_t length) {
        const u64 update_start = __rdtsc();
        enum class Action { None, Map, Unmap, Protect };
        const u64 first = offset / HostPage, last = (offset + length - 1) / HostPage;
        Action run_action = Action::None;
        u64 run_start = 0, run_count = 0;
        u32 run_page = 0;
        u8 run_prot = 0;
        const auto flush = [&] {
            if (run_count == 0)
                return;
            const u64 kernel_start = __rdtsc();
            void* addr = virtual_base + run_start * HostPage;
            const size_t size = run_count * HostPage;
            int32_t r = 0;
            switch (run_action) {
            case Action::Map: {
                // Replace whatever is there (the arena's reservation or an older mapping).
                sceKernelMunmap(addr, size);
                void* target = addr;
                const size_t host_offset = size_t(run_page - 1) * GuestPage;
                const size_t chunk_index = host_offset / Chunk;
                bool committed = true;
                if (lazy_map) {
                    std::scoped_lock lk{commit_mutex};
                    committed = chunk_phys[chunk_index] >= 0;
                }
                if (!committed) {
                    // Nothing has used this DRAM yet: don't commit it just to map it (mapping a
                    // game's whole heap committed ~3 GiB of direct memory at boot, leaving little
                    // for the GPU). Keep the range reserved; the first access commits and maps it.
                    void* hole = addr;
                    r = sceKernelReserveVirtualRange(&hole, size, MapFixed, HostPage);
                    for (u64 i = 0; i < run_count; i++) {
                        Block& deferred_block = blocks[run_start + i];
                        AccountMapped(deferred_block, -1); // 1.1.0 dram-decommit: a hole, not a mapping
                        deferred_block.deferred = true;
                        deferred_by_chunk[chunk_index].push_back(run_start + i);
                    }
                    deferred_blocks += run_count;
                    break;
                }
                const off_t chunk = Commit(chunk_index, SourceMap);
                r = chunk < 0 ? -1
                              : sceKernelMapDirectMemory(&target, size, run_prot, MapFixed,
                                                         chunk + off_t(host_offset % Chunk), HostPage);
                break;
            }
            case Action::Unmap: {
                sceKernelMunmap(addr, size);
                // Keep the hole reserved so nothing else gets mapped inside the arena.
                void* hole = addr;
                r = sceKernelReserveVirtualRange(&hole, size, MapFixed, HostPage);
                break;
            }
            case Action::Protect:
                r = sceKernelMprotect(addr, size, run_prot);
                break;
            case Action::None:
                break;
            }
            kernel_ticks += __rdtsc() - kernel_start;
            if (r != 0 && failures++ < 16)
                Trace("fastmem: action %d on %zu KiB at %p failed (%#x)", int(run_action), size >> 10, addr, unsigned(r));
            calls++;
            run_count = 0;
        };
        for (u64 index = first; index <= last; index++) {
            const auto it = blocks.find(index);
            if (it == blocks.end()) {
                flush();
                continue;
            }
            Block& b = it->second;
            AccountMapped(b, -1); // 1.1.0 dram-decommit: re-counted below, after the change
            const auto [page, prot] = Desired(b);
            Action action = Action::None;
            if (page == 0 && b.applied_page != 0)
                action = Action::Unmap;
            else if (page != 0 && page != b.applied_page)
                action = Action::Map;
            else if (page != 0 && prot != b.applied_prot)
                action = Action::Protect;
            if (b.deferred) {
                // Not mapped yet: a new protection only needs remembering; mapping elsewhere or
                // unmapping replaces the deferral (the range is a reserved hole either way).
                if (action == Action::Protect) {
                    b.applied_prot = prot;
                    action = Action::None;
                } else if (action != Action::None) {
                    b.deferred = false;
                    deferred_blocks--;
                }
            }
            if (action == Action::None) {
                flush();
            } else {
                const bool extends = run_count != 0 && action == run_action && index == run_start + run_count &&
                                     (action == Action::Unmap ||
                                      (prot == run_prot && (action == Action::Protect ||
                                                            (page == run_page + run_count * Sub &&
                                                             ChunkOf(page) == ChunkOf(run_page)))));
                if (!extends) {
                    flush();
                    run_action = action;
                    run_start = index;
                    run_page = page;
                    run_prot = prot;
                }
                run_count++;
                if (b.applied_page == 0 && page != 0)
                    mapped_blocks++;
                else if (b.applied_page != 0 && page == 0)
                    mapped_blocks--;
                b.applied_page = page;
                b.applied_prot = prot;
            }
            AccountMapped(b, +1);
            if (b.applied_page == 0 && b.page[0] == 0 && b.page[1] == 0 && b.page[2] == 0 && b.page[3] == 0)
                blocks.erase(it);
        }
        flush();
        update_ticks += __rdtsc() - update_start;
        if (++updates % 4096 == 0) {
            // What keeping the fastmem view in step costs: CPU time in these updates (and in their
            // kernel calls) per second since the last line.
            const u64 now = __rdtsc();
            const double tsc = double(sceKernelGetTscFrequency());
            const double span = last_report_tsc ? double(now - last_report_tsc) / tsc : 0;
            Trace("fastmem: %llu updates, %llu kernel calls, %llu blocks (%llu MiB) mapped, %zu tracked; "
                  "%.1f ms in updates (%.1f ms of it in the kernel) over the last %.1f s",
                  (unsigned long long)updates, (unsigned long long)calls, (unsigned long long)mapped_blocks,
                  (unsigned long long)(mapped_blocks * HostPage >> 20), blocks.size(), double(update_ticks) / tsc * 1e3,
                  double(kernel_ticks) / tsc * 1e3, span);
            update_ticks = kernel_ticks = 0;
            last_report_tsc = now;
        }
    }

public:
    /// Summary for the boot trace, with why tracked blocks aren't mapped.
    void Report(const char* when) {
        std::scoped_lock lk{mutex};
        size_t incomplete = 0, misaligned = 0, mixed = 0, no_read = 0;
        // 0.8.2 write-tracking audit (agent R): a block whose host mapping is not what its guest
        // pages want (a failed kernel call), and the dangerous case: mapped writable while one of
        // its 4 KiB pages is write-protected (GPU-cached) - JIT stores there would not fault, so
        // the GPU caches would never see them.
        size_t audit_mismatch = 0, audit_writable_over_protected = 0;
        for (const auto& [index, b] : blocks) {
            if (b.applied_page != 0 && !b.deferred) {
                const auto [want_page, want_prot] = Desired(b);
                if (want_page != b.applied_page || want_prot != b.applied_prot)
                    audit_mismatch++;
                if (b.applied_prot == ProtReadWrite) {
                    for (size_t i = 0; i < Sub; i++) {
                        if (b.page[i] != 0 && (b.perm[i] & u8(MemoryPermission::Write)) == 0) {
                            audit_writable_over_protected++;
                            break;
                        }
                    }
                }
            }
            if (b.applied_page != 0)
                continue;
            bool complete = true, contiguous = true, same = true;
            for (size_t i = 0; i < Sub; i++) {
                complete &= b.page[i] != 0;
                contiguous &= i == 0 || b.page[i] == b.page[0] + i;
                same &= b.perm[i] == b.perm[0];
            }
            if (!complete)
                incomplete++;
            else if (!contiguous || (b.page[0] - 1) % Sub != 0)
                misaligned++;
            else if (!same)
                mixed++;
            else
                no_read++;
        }
        Trace("fastmem (%s): %llu updates, %llu kernel calls, %llu blocks (%llu MiB) mapped, %zu tracked; "
              "unmapped: %zu incomplete, %zu misaligned, %zu mixed perms, %zu no read",
              when, (unsigned long long)updates, (unsigned long long)calls, (unsigned long long)mapped_blocks,
              (unsigned long long)(mapped_blocks * HostPage >> 20), blocks.size(), incomplete, misaligned, mixed,
              no_read);
        Trace("fastmem (%s): lazy mapping %s: %llu blocks (%llu MiB) waiting for first use, %llu mapped on use; "
              "%zu MiB of emulated DRAM committed",
              when, lazy_map ? "on" : "off", (unsigned long long)deferred_blocks,
              (unsigned long long)(deferred_blocks * HostPage >> 20), (unsigned long long)deferred_mapped,
              committed_chunks * Chunk >> 20);
        Trace("fastmem (%s): 0.8.2 write-tracking audit: %zu blocks mapped unlike their guest pages, %zu writable "
              "over a write-protected (GPU-cached) page (both should be 0)",
              when, audit_mismatch, audit_writable_over_protected);
    }

private:
    __attribute__((format(printf, 1, 2))) static void Trace(const char* fmt, ...) {
        char line[256];
        va_list args;
        va_start(args, fmt);
        vsnprintf(line, sizeof(line), fmt, args);
        va_end(args);
        LOG_INFO(HW_Memory, "{}", line);
        if (ps4_boot_trace)
            ps4_boot_trace(line);
    }

    static constexpr size_t Chunk = 0x200000;

    /// MB/s copying `bytes` from src to dst a few times (both already mapped).
    static double CopySpeed(u8* dst, const u8* src, size_t bytes) {
        timespec t0, t1;
        std::memcpy(dst, src, bytes); // warm up / fault in
        clock_gettime(CLOCK_MONOTONIC, &t0);
        constexpr int kRounds = 8;
        for (int i = 0; i < kRounds; i++)
            std::memcpy(dst, src, bytes);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        const double seconds = double(t1.tv_sec - t0.tv_sec) + double(t1.tv_nsec - t0.tv_nsec) / 1e9;
        return seconds > 0 ? double(bytes) * kRounds / seconds / 1e6 : 0;
    }

    /// Guest memory copies ran ~60x slower than on a PC (vs ~5x for integer code). Times host
    /// copies in each kind of memory Eden uses, to see whether the emulated DRAM is the slow part:
    /// flexible memory (malloc), fresh direct memory, the DRAM backing, and a second (aliased)
    /// mapping of it as fastmem uses.
    void MeasureBandwidth() {
        constexpr size_t kBytes = 4u << 20;
        u8* flex = static_cast<u8*>(std::malloc(kBytes * 2));
        double flex_speed = 0, direct_speed = 0, backing_speed = 0, alias_speed = 0, mixed_speed = 0;
        if (flex)
            flex_speed = CopySpeed(flex + kBytes, flex, kBytes);
        off_t phys = 0;
        void* direct = nullptr;
        if (sceKernelAllocateDirectMemory(0, off_t(sceKernelGetDirectMemorySize()), kBytes * 2, Chunk, WbOnion, &phys) == 0) {
            if (sceKernelMapDirectMemory(&direct, kBytes * 2, ProtReadWrite, 0, phys, Chunk) == 0) {
                auto* d = static_cast<u8*>(direct);
                direct_speed = CopySpeed(d + kBytes, d, kBytes);
                sceKernelMunmap(direct, kBytes * 2);
            }
            sceKernelReleaseDirectMemory(phys, kBytes * 2);
        }
        // The backing's first chunks (committed now; the guest gets them anyway).
        const off_t c0 = Commit(0), c1 = Commit(1), c2 = Commit(2);
        if (c0 >= 0 && c1 >= 0 && c2 >= 0) {
            backing_speed = CopySpeed(backing_base + 2 * Chunk, backing_base, 2 * Chunk);
            if (flex)
                mixed_speed = CopySpeed(flex, backing_base, 2 * Chunk);
            void* alias = nullptr;
            if (sceKernelMapDirectMemory(&alias, Chunk, ProtReadWrite, 0, c0, Chunk) == 0) {
                alias_speed = CopySpeed(backing_base + 2 * Chunk, static_cast<u8*>(alias), Chunk);
                sceKernelMunmap(alias, Chunk);
            }
        }
        std::free(flex);
        Trace("host memory: copy speed MB/s - flexible %.0f, direct %.0f, DRAM backing %.0f, backing->flexible %.0f, "
              "aliased view %.0f",
              flex_speed, direct_speed, backing_speed, mixed_speed, alias_speed);
    }

    static size_t ChunkOf(u32 page) {
        return size_t(page - 1) * GuestPage / Chunk;
    }

    /// 1.1.0 dram-decommit: chunk_mapped bookkeeping around a change of a block's applied_page /
    /// deferred (call with -1 before, +1 after; caller holds mutex). A block counts while it
    /// really maps its chunk or is about to (applied_page set, not deferred) - an over-count at
    /// worst (a failed kernel map), never an under-count, so DecommitFreeRange stays safe.
    void AccountMapped(const Block& b, int delta) {
        if (b.applied_page == 0 || b.deferred)
            return;
        const size_t chunk = ChunkOf(b.applied_page);
        if (chunk < chunk_mapped.size())
            chunk_mapped[chunk] += u32(delta);
    }

    /// Direct memory offset of a backing chunk, allocating, mapping and zeroing it on first use;
    /// -1 when direct memory is exhausted. Safe in a signal handler: nothing here touches
    /// uncommitted backing, so the thread holding the lock never faults into it.
    off_t Commit(size_t chunk, int source = SourceOther) {
        std::scoped_lock lk{commit_mutex};
        if (chunk_phys[chunk] >= 0)
            return chunk_phys[chunk];
        off_t phys = 0;
        // 1.1.0 dmem-top (opt-in flag file dmem-top; off = the same call as before): DRAM chunks from the top
        // (for an A/B; the host simulation found it worse than first-fit, see ps4_runtime.cpp).
        int32_t r = ps4_dmem_alloc_top
                        ? ps4_dmem_alloc_top(Chunk, Chunk, WbOnion, &phys)
                        : sceKernelAllocateDirectMemory(0, off_t(sceKernelGetDirectMemorySize()), Chunk, Chunk,
                                                        WbOnion, &phys);
        void* addr = backing_base + chunk * Chunk;
        if (r == 0) {
            // Fresh DRAM reads as zero, as with Eden's memfd backing. Zero it through a mapping of
            // its own before it appears in the backing view: zeroing it there afterwards raced with
            // other threads (CPU cores, the GPU, services) that wrote to it the moment it was mapped,
            // and wiped what they wrote (freezes while a game loaded).
            void* scratch = nullptr;
            r = sceKernelMapDirectMemory(&scratch, Chunk, ProtReadWrite, 0, phys, Chunk);
            if (r == 0) {
                std::memset(scratch, 0, Chunk);
                sceKernelMunmap(scratch, Chunk);
                sceKernelMunmap(addr, Chunk); // the reservation
                void* target = addr;
                r = sceKernelMapDirectMemory(&target, Chunk, ProtReadWrite, MapFixed, phys, Chunk);
            }
            if (r != 0) {
                sceKernelReleaseDirectMemory(phys, Chunk);
                void* hole = addr;
                sceKernelReserveVirtualRange(&hole, Chunk, MapFixed, Chunk);
            }
        }
        if (r != 0) {
            g_dram_commit_failures.fetch_add(1, std::memory_order_relaxed); // 1.1.0: the guard's emergency
            // Retries of a dram-commit-wait don't use up the 8 lines (and LOG_* in the handler).
            if (t_dram_wait_start_ns == 0 && commit_failures++ < 8)
                Trace("host memory: committing DRAM chunk at %p failed (%#x), %zu MiB committed", addr, unsigned(r),
                      committed_chunks * Chunk >> 20);
            return -1;
        }
        chunk_phys[chunk] = phys;
        committed_by[source]++;
        if (chunk_source[chunk] & DecommittedBit)
            recommitted_chunks++; // 1.1.0 dram-decommit: used again after it was given back
        chunk_source[chunk] = u8(source);
        if (source == SourceHost) {
            // Which host thread (0.3.0-dev2: TotK had 1632 of 1852 MiB committed by host code).
            const char* const name = ps4_sampler_thread_name ? ps4_sampler_thread_name() : nullptr;
            const char* const key = name ? name : "unnamed";
            size_t slot = 0;
            for (; slot < HostThreadSlots - 1; slot++) {
                if (host_threads[slot].name == nullptr) {
                    host_threads[slot].name = key;
                    break;
                }
                if (host_threads[slot].name == key || std::strcmp(host_threads[slot].name, key) == 0)
                    break;
            } // slot HostThreadSlots - 1: "other threads"
            host_threads[slot].chunks++;
        }
        // (1.1.0: committed_chunks can fall now - dram-decommit - so the line marks new highs only.)
        if (++committed_chunks > committed_high && (committed_high = committed_chunks) % 128 == 0)
            // 0.3.0: by whom - "host" is the GPU thread, services or the FS reading or writing
            // DRAM nobody touched before (a texture upload of never-written memory commits it).
            Trace("host memory: %zu MiB of emulated DRAM committed (by guest code %zu, fastmem mapping %zu, "
                  "host code %zu, other %zu MiB)",
                  committed_chunks * Chunk >> 20, committed_by[SourceJit] * Chunk >> 20,
                  committed_by[SourceMap] * Chunk >> 20, committed_by[SourceHost] * Chunk >> 20,
                  committed_by[SourceOther] * Chunk >> 20);
        return phys;
    }

public:
    /// 0.3.0 memory breakdown (texture cache's PS4 memory report): committed DRAM, by source.
    void CommitStats(size_t* total, size_t* jit, size_t* map, size_t* host) {
        std::scoped_lock lk{commit_mutex};
        *total = committed_chunks * Chunk;
        *jit = committed_by[SourceJit] * Chunk;
        *map = committed_by[SourceMap] * Chunk;
        *host = committed_by[SourceHost] * Chunk;
    }

    /// "name N MiB, ..." of the host threads that committed DRAM (CommitStats' host figure).
    void HostThreadStats(char* out, size_t size) {
        std::scoped_lock lk{commit_mutex};
        size_t used = 0;
        out[0] = 0;
        for (size_t i = 0; i < HostThreadSlots && used + 1 < size; i++) {
            if (host_threads[i].chunks == 0)
                continue;
            const char* const name = i == HostThreadSlots - 1 ? "other threads" : host_threads[i].name;
            const int n = snprintf(out + used, size - used, "%s%s %zu MiB", used ? ", " : "", name,
                                   host_threads[i].chunks * Chunk >> 20);
            if (n < 0)
                break;
            used += size_t(n);
        }
    }

private:
    enum : int { SourceOther = 0, SourceJit = 1, SourceMap = 2, SourceHost = 3 };
    size_t committed_by[4]{};
    static constexpr size_t HostThreadSlots = 12; ///< the last one counts every thread past the others
    struct HostThread {
        const char* name; ///< ps4sup's registry string (lives as long as the app), or "unnamed"
        size_t chunks;
    };
    HostThread host_threads[HostThreadSlots]{};

public:
    static inline std::atomic<PS4Arena*> g_dram{};

private:
    std::mutex commit_mutex;
    bool commit_wait{true}; ///< 1.1.0 dram-commit-wait (flag file dram-commit-wait-off turns it off)
    std::vector<off_t> chunk_phys; ///< direct memory offset per backing chunk; -1 = not committed
    /// 1.1.0 dram-decommit (under commit_mutex): who committed each chunk (Source*, for the
    /// committed_by figures), | DecommittedBit once it has been given back.
    std::vector<u8> chunk_source;
    static constexpr u8 DecommittedBit = 0x80;
    /// 1.1.0 dram-decommit (under mutex): fastmem view blocks that really map each chunk
    /// (applied_page set, not deferred). Never lower than the true count while mutex is free.
    std::vector<u32> chunk_mapped;
    bool decommit_on{true};          ///< 1.1.0 dram-decommit (file dram-decommit-off turns it off)
    size_t committed_high{};         ///< highest committed_chunks so far (the 128-chunk trace lines)
    size_t decommitted_chunks{}, recommitted_chunks{}, decommit_skipped_mapped{}, decommit_failed{};
    size_t decommit_reported{};      ///< decommitted_chunks at the last trace line
    unsigned decommit_lines{};
    size_t committed_chunks{};
    unsigned commit_failures{};
    size_t reserved_bytes{}; ///< fastmem reservation (arena_size rounded down to a power of two)
    bool unchecked{};       ///< nothing mapped in the guest span after the arena: no bounds checks
    size_t backing_bytes{};
    size_t arena_size{};
    std::mutex mutex;
    std::unordered_map<u64, Block> blocks;
    /// Deferred blocks per DRAM chunk (indices; stale entries are skipped).
    std::unordered_map<size_t, std::vector<u64>> deferred_by_chunk;
    /// Map fastmem blocks of uncommitted DRAM on first access instead of committing it to map
    /// it. /data/switch-emu/eager-fastmem turns it off.
    bool lazy_map{true};
    u64 deferred_blocks{}, deferred_mapped{};
    u64 updates{}, calls{}, mapped_blocks{}, failures{};
    u64 update_ticks{}, kernel_ticks{}, last_report_tsc{}; // TSC ticks: time in Update / in its kernel calls
    int logged_maps{};
};

/// 1.1.0 dram-commit-wait: failed DRAM chunk commits so far (texture_cache.h PS4Guard2 treats a
/// change as a DRAM emergency). Lock-free.
extern "C" unsigned long long ps4_dram_commit_failures() {
    return g_dram_commit_failures.load(std::memory_order_relaxed);
}

/// 1.1.0 dram-decommit: [offset, offset + size) of the emulated DRAM (backing offsets) just became
/// free in the guest kernel's page heap (k_page_heap.cpp, pool lock held). Gives back the whole
/// 2 MiB chunks in it that are committed (PS4Arena::DecommitFreeRange).
extern "C" void ps4_dram_free_range(unsigned long long offset, unsigned long long size) {
    if (HostMemory::PS4Arena* const arena = HostMemory::PS4Arena::g_dram.load())
        arena->DecommitFreeRange(size_t(offset), size_t(size));
}

/// Called first by the SIGSEGV/SIGBUS handlers (dynarmic's, sparse_large_vector's swap handler):
/// true when the fault was on uncommitted emulated DRAM, now committed - retry the access.
extern "C" bool ps4_dram_fault(uintptr_t address) {
    HostMemory::PS4Arena* const arena = HostMemory::PS4Arena::g_dram.load();
    return arena && arena->HandleFault(address);
}

/// 0.3.0 (agent N): the kind of this thread's last fastmem fault (see PS4Arena::NoteFault; 4 = a
/// guest page in a 16 KiB block the fastmem view can't map: every access to it faults), then -1.
extern "C" int ps4_fastmem_take_fault_kind() {
    const int kind = t_ps4_last_fault_kind;
    t_ps4_last_fault_kind = -1;
    return kind;
}

/// 0.3.0: emulated DRAM committed so far (bytes), and how much of it by guest code (JIT faults),
/// fastmem mapping and host code (GPU thread, services: faults on the backing range).
extern "C" void ps4_dram_commit_stats(size_t* total, size_t* jit, size_t* map, size_t* host) {
    *total = *jit = *map = *host = 0;
    if (HostMemory::PS4Arena* const arena = HostMemory::PS4Arena::g_dram.load())
        arena->CommitStats(total, jit, map, host);
}

/// 0.3.0-dev2: the host code figure by thread, "name N MiB, ..." (empty when none).
extern "C" void ps4_dram_host_commit_threads(char* out, size_t size) {
    if (size == 0)
        return;
    out[0] = 0;
    if (HostMemory::PS4Arena* const arena = HostMemory::PS4Arena::g_dram.load())
        arena->HostThreadStats(out, size);
}

/// 0.4.0: free direct memory in total, not only the largest block (what ps4_direct_memory_free
/// and the "dmem" prefix give). sceKernelAvailableDirectMemorySize returns the largest free block
/// of a range; splitting the range around that block and asking again walks the free blocks,
/// biggest first. Pieces under 2 MiB are not followed (DRAM is committed in 2 MiB chunks, RADV's
/// blocks are bigger). At most 48 kernel calls; *complete is 0 when that cap cut the walk short.
/// For the memory report and the texture cache's guard (every few seconds), not for hot paths.
extern "C" void ps4_dmem_free_walk(unsigned long long* total, unsigned long long* largest, unsigned* blocks,
                                   int* complete) {
    // <orbis/libkernel.h> declares the two outputs as values; they are pointers (see PS4Arena).
    using AvailableFn = int32_t (*)(off_t, off_t, size_t, off_t*, size_t*);
    const auto available = reinterpret_cast<AvailableFn>(&sceKernelAvailableDirectMemorySize);
    constexpr off_t MinPiece = off_t(2) << 20;
    struct Range {
        off_t lo, hi;
    };
    Range stack[64];
    int top = 0;
    stack[top++] = {0, off_t(sceKernelGetDirectMemorySize())};
    int calls = 0;
    *total = *largest = 0;
    *blocks = 0;
    *complete = 1;
    while (top > 0) {
        const Range r = stack[--top];
        if (r.hi - r.lo < MinPiece)
            continue;
        if (calls++ >= 48) {
            *complete = 0;
            break;
        }
        off_t at = 0;
        size_t size = 0;
        if (available(r.lo, r.hi, 16 * 1024, &at, &size) != 0 || off_t(size) < MinPiece)
            continue;
        if (at < r.lo || at + off_t(size) > r.hi) {
            *complete = 0; // not the semantics assumed: don't loop on it
            continue;
        }
        *total += size;
        *blocks += 1;
        if (size > *largest)
            *largest = size;
        if (top + 2 <= 64) {
            stack[top++] = {r.lo, at};
            stack[top++] = {at + off_t(size), r.hi};
        } else {
            *complete = 0;
        }
    }
}
#endif

HostMemory::HostMemory(size_t backing_size_, size_t virtual_size_)
    : backing_size(backing_size_)
    , virtual_size(virtual_size_)
{
#if defined(__OPENORBIS__)
    ps4_arena = std::make_unique<PS4Arena>(backing_size, virtual_size);
    backing_base = ps4_arena->backing_base;
    virtual_base = ps4_arena->virtual_base;
#elif defined(__managarm__)
    LOG_WARNING(HW_Memory, "Platform doesn't support fastmem");
    backing_base = static_cast<u8*>(mmap(nullptr, backing_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    virtual_base = nullptr;
#else
    // Try to allocate a fastmem arena.
    impl = std::make_unique<HostMemory::Impl>(AlignUp(backing_size, PageAlignment), AlignUp(virtual_size, PageAlignment) + HugePageSize);
    if (impl->Init()) {
        backing_base = impl->backing_base;
        virtual_base = impl->virtual_base;
        if (virtual_base) {
            // Ensure the virtual base is aligned to the L2 block size.
            virtual_base = reinterpret_cast<u8*>(Common::AlignUp(uintptr_t(virtual_base), HugePageSize));
            virtual_base_offset = virtual_base - impl->virtual_base;
        }
    } else {
        LOG_WARNING(HW_Memory, "Platform can support fastmem, but can't create it");
        fallback_buffer = true;
        backing_base = static_cast<u8*>(impl->Allocate(backing_size));
        virtual_base = nullptr;
        impl.reset();
    }
#endif
}

HostMemory::~HostMemory() {
#ifdef _WIN32
    if (fallback_buffer) {
        VirtualFree(backing_base, backing_size, MEM_RELEASE);
    }
#else
    if (fallback_buffer) {
        munmap(backing_base, backing_size);
    }
#endif
}

HostMemory::HostMemory(HostMemory&&) noexcept = default;

HostMemory& HostMemory::operator=(HostMemory&&) noexcept = default;

void HostMemory::Map(size_t virtual_offset, size_t host_offset, size_t length, MemoryPermission perms, bool separate_heap) {
#if defined(__OPENORBIS__)
    if (ps4_arena && virtual_base && length != 0)
        ps4_arena->Map(virtual_offset, host_offset, length, perms);
#elif !defined(__managarm__)
    ASSERT(virtual_offset % PageAlignment == 0);
    ASSERT(host_offset % PageAlignment == 0);
    ASSERT(length % PageAlignment == 0);
    ASSERT(virtual_offset + length <= virtual_size);
    ASSERT(host_offset + length <= backing_size);
    if (length == 0 || !virtual_base || !impl) {
        return;
    }
    impl->Map(virtual_offset + virtual_base_offset, host_offset, length, perms);
#endif
}

void HostMemory::Unmap(size_t virtual_offset, size_t length, bool separate_heap) {
#if defined(__OPENORBIS__)
    if (ps4_arena && virtual_base && length != 0)
        ps4_arena->Unmap(virtual_offset, length);
#elif !defined(__managarm__)
    ASSERT(virtual_offset % PageAlignment == 0);
    ASSERT(length % PageAlignment == 0);
    ASSERT(virtual_offset + length <= virtual_size);
    if (length == 0 || !virtual_base || !impl) {
        return;
    }
    impl->Unmap(virtual_offset + virtual_base_offset, length);
#endif
}

void HostMemory::Protect(size_t virtual_offset, size_t length, MemoryPermission perm) {
#if defined(__OPENORBIS__)
    if (ps4_arena && virtual_base && length != 0)
        ps4_arena->Protect(virtual_offset, length, perm);
#elif !defined(__managarm__)
    ASSERT(virtual_offset % PageAlignment == 0);
    ASSERT(length % PageAlignment == 0);
    ASSERT(virtual_offset + length <= virtual_size);
    if (length == 0 || !virtual_base || !impl) {
        return;
    }
    const bool read = True(perm & MemoryPermission::Read);
    const bool write = True(perm & MemoryPermission::Write);
    const bool execute = True(perm & MemoryPermission::Execute);
    impl->Protect(virtual_offset + virtual_base_offset, length, read, write, execute);
#endif
}

bool HostMemory::FastmemUnchecked() const noexcept {
#ifdef __OPENORBIS__
    return ps4_arena && virtual_base && ps4_arena->Unchecked();
#else
    return true;
#endif
}

size_t HostMemory::FastmemArenaSize() const noexcept {
#ifdef __OPENORBIS__
    return ps4_arena && virtual_base ? ps4_arena->ArenaSize() : 0;
#else
    return virtual_base ? virtual_size : 0;
#endif
}

void HostMemory::LogFastmemStats([[maybe_unused]] const char* when) {
#ifdef __OPENORBIS__
    if (ps4_arena && virtual_base)
        ps4_arena->Report(when);
#endif
}

void HostMemory::ClearBackingRegion(size_t physical_offset, size_t length, u32 fill_value) {
#ifdef __OPENORBIS__
    if (ps4_arena) {
        ps4_arena->Clear(physical_offset, length, fill_value);
        return;
    }
#endif
    std::memset(backing_base + physical_offset, fill_value, length);
}

void HostMemory::EnableDirectMappedAddress() {
#if !(defined(__OPENORBIS__) || defined(__managarm__))
    if (impl) {
        impl->EnableDirectMappedAddress();
        virtual_size += reinterpret_cast<uintptr_t>(virtual_base);
    }
#endif
}

} // namespace Common
