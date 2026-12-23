// SPDX-FileCopyrightText: 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include "common/assert.h"
#include "common/multi_level_page_table.h"

#ifdef __OPENORBIS__
#include <cstdio>
#include <sys/stat.h>
extern "C" __attribute__((weak)) void ps4_boot_trace(const char* stage); // externals/ps4sup/crashlog.cpp
extern "C" int32_t sceKernelAvailableFlexibleMemorySize(size_t* size);
#endif

namespace Common {

#ifdef __OPENORBIS__
// common/sparse_large_vector.cpp
void* AllocateSparseMemoryPages(std::size_t size) noexcept;
void FreeMemoryPages(void* base, std::size_t size) noexcept;
#endif

template <typename BaseAddr>
MultiLevelPageTable<BaseAddr>::MultiLevelPageTable(std::size_t address_space_bits_, std::size_t first_level_bits_, std::size_t page_bits_)
    : address_space_bits{address_space_bits_}
    , first_level_bits{first_level_bits_}
    , page_bits{page_bits_}
{
    if (page_bits == 0) {
        return;
    }
    first_level_shift = address_space_bits - first_level_bits;
    first_level_chunk_size = (1ULL << (first_level_shift - page_bits)) * sizeof(BaseAddr);
    alloc_size = (1ULL << (address_space_bits - page_bits)) * sizeof(BaseAddr);
    std::size_t first_level_size = 1ULL << first_level_bits;
    first_level_map.resize(first_level_size, nullptr);
#ifdef _WIN32
    void* base{VirtualAlloc(nullptr, alloc_size, MEM_RESERVE, PAGE_READWRITE)};
#elif defined(__OPENORBIS__)
    // A PS4 anonymous mmap is committed in full (128 MiB of flexible memory for a GPU address
    // space, almost all of it never touched). At boot there is room and that is what happens.
    // Later (a library applet starting next to the game, its JIT caches having taken most of
    // what was left) a sparse "void" region is used instead, backed 2 MiB at a time on first
    // touch: also when the mmap would leave too little regular flexible memory, which the
    // fault handler needs to back void regions (both processes' CPU page tables). Before, the
    // mmap failed, base_ptr stayed null and the first GPU map wrote through it (SIGSEGV at
    // 0x10000 on nvservices).
    //
    // 0.4.0 gpu-pt-sparse (default on; /data/switch-emu/gpu-pt-full turns it off): big tables (>= 16 MiB, i.e. the
    // GPU address space's) are always sparse. TotK: 128 MiB of flexible memory for a table that
    // touches a few 2 MiB pieces; the JIT code caches compete for the same flexible memory.
    constexpr std::size_t KeepFlexible = 64ull << 20;
    std::size_t available = 0;
    void* base = nullptr;
    struct stat flag_st;
    const bool force_sparse = alloc_size >= (16ull << 20) && stat("/data/switch-emu/gpu-pt-full", &flag_st) != 0;
    if (ps4_boot_trace && alloc_size >= (16ull << 20)) {
        char line[160];
        snprintf(line, sizeof(line), "page table: 0.4.0 gpu-pt-sparse %s for a %zu MiB table",
                 force_sparse ? "on (default; off: gpu-pt-full; sparse, backed 2 MiB at a time on first touch)"
                              : "off (gpu-pt-full)",
                 alloc_size >> 20);
        ps4_boot_trace(line);
    }
    if (force_sparse) {
        sceKernelAvailableFlexibleMemorySize(&available); // for the log line; the sparse region below
    } else if (sceKernelAvailableFlexibleMemorySize(&available) != 0 || available >= alloc_size + KeepFlexible) {
        base = mmap(nullptr, alloc_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (base == MAP_FAILED)
            base = nullptr;
    }
    if (!base) {
        base = AllocateSparseMemoryPages(alloc_size);
        sparse_alloc = base != nullptr;
        if (ps4_boot_trace) {
            char line[160];
            snprintf(line, sizeof(line), "page table: %zu KiB as a sparse region (%zu MiB flexible left): %s at %p",
                     alloc_size >> 10, available >> 20, base ? "ok" : "FAILED", base);
            ps4_boot_trace(line);
        }
        if (!base && force_sparse) {
            // No void region left: the old full mapping after all.
            base = mmap(nullptr, alloc_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (base == MAP_FAILED)
                base = nullptr;
        }
    }
#else
    void* base{mmap(nullptr, alloc_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)};
    if (base == MAP_FAILED)
        base = nullptr;
#endif
    ASSERT_MSG(base, "MultiLevelPageTable: could not allocate {:#x} bytes", alloc_size);
    base_ptr = reinterpret_cast<BaseAddr*>(base);
}

template <typename BaseAddr>
MultiLevelPageTable<BaseAddr>::~MultiLevelPageTable() noexcept {
    if (!base_ptr) {
        return;
    }
#ifdef _WIN32
    ASSERT(VirtualFree(base_ptr, 0, MEM_RELEASE));
#else
#ifdef __OPENORBIS__
    if (sparse_alloc) {
        FreeMemoryPages(base_ptr, alloc_size);
        return;
    }
#endif
    ASSERT(munmap(base_ptr, alloc_size) == 0);
#endif
}

template <typename BaseAddr>
void MultiLevelPageTable<BaseAddr>::ReserveRange(u64 start, std::size_t size) {
    const u64 new_start = start >> first_level_shift;
    const u64 new_end = (start + size) >> first_level_shift;
    for (u64 i = new_start; i <= new_end; i++)
        if (!first_level_map[i])
            AllocateLevel(i);
}

template <typename BaseAddr>
void MultiLevelPageTable<BaseAddr>::AllocateLevel(u64 index) {
    void* ptr = reinterpret_cast<char *>(base_ptr) + index * first_level_chunk_size;
#ifdef _WIN32
    void* base = VirtualAlloc(ptr, first_level_chunk_size, MEM_COMMIT, PAGE_READWRITE);
    ASSERT(base);
#else
    void* base = ptr;
#endif
    first_level_map[index] = base;
}

} // namespace Common
