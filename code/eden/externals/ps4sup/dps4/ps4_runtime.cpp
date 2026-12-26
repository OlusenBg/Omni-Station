// PS4 runtime fixes, based on love-ps4 (src/common/ps4_heap.cpp and ps4.cpp), which runs on the
// test console:
//
// - The OpenOrbis libc creates its heap on the first malloc by mapping 2.5 GiB of system
//   flexible memory; that fails on retail consoles and malloc then crashes at address 0x38,
//   before main(). The malloc family is redirected here with the linker's --wrap
//   (toolchain/ps4-love-style.cmake).
// - The heap is dlmalloc (port/ps4_dlmalloc.c) over a block of memory mapped here. Sony's
//   sceLibcMspace (what love-ps4 uses) stopped returning memory in Dolphin's static
//   initialisation after ~800 small allocations; dlmalloc also checks for corruption and
//   foreign frees, which are logged with the caller.
// - libc++abi runs thread_local destructors through __cxa_thread_atexit_impl, which the PS4
//   libc lacks (and create-fself refuses unresolved imports).

#include <pthread.h>
#include <sched.h>
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <sys/types.h>

// Declared by hand: the toolchain headers give these the wrong (or no) prototypes.
extern "C" {
int32_t sceKernelDebugOutText(int32_t channel, const char* fmt, ...);
int32_t sceKernelAvailableFlexibleMemorySize(size_t* size);
int32_t sceKernelReserveVirtualRange(void** addr, size_t len, int32_t flags, size_t alignment);
int32_t sceKernelMunmap(void* addr, size_t len);
int32_t sceKernelMapNamedFlexibleMemory(void** addr, size_t len, int32_t prot, int32_t flags, const char* name);
int32_t sceKernelMapNamedSystemFlexibleMemory(void** addr, size_t len, int32_t prot, int32_t flags,
                                              const char* name);
size_t sceKernelGetDirectMemorySize(void);
int32_t sceKernelAllocateDirectMemory(off_t start, off_t end, size_t len, size_t align, int32_t type,
                                      off_t* physOut);
int32_t sceKernelMapDirectMemory(void** addr, size_t len, int32_t prot, int32_t flags, off_t phys,
                                 size_t align);
int32_t sceKernelMprotect(const void* addr, size_t len, int32_t prot);
int32_t sceKernelJitCreateSharedMemory(const char* name, size_t len, int32_t max_prot, int32_t* fd);
int32_t sceKernelJitCreateAliasOfSharedMemory(int32_t fd, int32_t max_prot, int32_t* alias_fd);
int32_t sceKernelClose(int32_t fd);
int32_t sceKernelQueryMemoryProtection(void* address, void** start, void** end, uint32_t* prot);
int32_t sceKernelAvailableDirectMemorySize(off_t start, off_t end, size_t alignment, off_t* out_start,
                                           size_t* out_size);
int32_t sceKernelReleaseDirectMemory(off_t start, size_t length);

// dlmalloc mspace API (port/ps4_dlmalloc.c).
typedef void* mspace;
mspace create_mspace_with_base(void* base, size_t capacity, int locked);
void* mspace_malloc(mspace msp, size_t bytes);
void mspace_free(mspace msp, void* mem);
void* mspace_calloc(mspace msp, size_t n_elements, size_t elem_size);
void* mspace_realloc(mspace msp, void* mem, size_t newsize);
void* mspace_memalign(mspace msp, size_t alignment, size_t bytes);
size_t mspace_usable_size(const void* mem);
size_t mspace_footprint(mspace msp);
size_t mspace_max_footprint(mspace msp);
// 0.8.2 heap-trim (port/ps4_dlmalloc.c): shrink / re-grow the end of an overflow heap.
size_t ps4_mspace_trim_tail(void* msp, size_t keep, size_t unit, size_t min_release);
int ps4_mspace_extend_tail(void* msp, void* expected_end, size_t add);
size_t ps4_mspace_top_free(void* msp, void** end_out);
void* memcpy(void* dst, const void* src, size_t n);

// port/ps4_crashlog.cpp (weak: a program may link without it).
__attribute__((weak)) void ps4_boot_trace(const char* stage);
int ps4_heap_ok(void* msp);  // port/ps4_dlmalloc.c

extern char __text_start[];  // OpenOrbis link.x: start of .text (ELF address 0)
void ps4_heap_census_dump(const char* why);  // below (0.8.2 heap-census)
}

namespace {

const size_t MB = 1024 * 1024;
const size_t PAGE = 16 * 1024;
// Regular flexible memory left for Piglet (OpenGL ES) when the heap has to come from there.
const size_t RESERVE_FOR_SYSTEM = 320 * MB;
const int32_t PROT_CPU_RW = 0x3;
const int32_t MAP_FIXED_FLAG = 0x10;

mspace g_heap = nullptr;
const char* g_heapPool = "none";
uintptr_t g_heapBase = 0;
size_t g_heapSize = 0;
bool g_jitBig = false;  // /data/switch-emu/jit-big honoured (createHeap): ps4_jit_big()

// sceKernelDebugOutText doesn't format its arguments; vsnprintf doesn't allocate.
__attribute__((format(printf, 1, 2))) void heapLog(const char* fmt, ...) {
    char line[256];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    sceKernelDebugOutText(0, line);
    if (ps4_boot_trace)
        ps4_boot_trace(line);
}

unsigned long long elf(const void* address) {
    return static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(address) -
                                           reinterpret_cast<uintptr_t>(__text_start));
}

// Logs the code addresses on the current stack (no frame pointers in release builds).
// Only as far as the stack's mapping goes: a thread near the top of its stack (the NVDEC thread,
// ~2 KiB from it) has nothing mapped above, and reading a fixed 4 KiB faulted - turning a failed
// allocation, which the caller could have handled, into a SIGSEGV (crash.log, run2).
void logStack() {
    const uintptr_t base = reinterpret_cast<uintptr_t>(__text_start);
    const auto* stack = static_cast<const uintptr_t*>(__builtin_frame_address(0));
    const uintptr_t from = reinterpret_cast<uintptr_t>(stack);
    // The frame's own (4 KiB) page is mapped; the mapping may say it goes further.
    uintptr_t end = (from + 4096) & ~uintptr_t(4095);
    void* map_start = nullptr;
    void* map_end = nullptr;
    uint32_t prot = 0;
    if (sceKernelQueryMemoryProtection(const_cast<uintptr_t*>(stack), &map_start, &map_end, &prot) == 0 &&
        reinterpret_cast<uintptr_t>(map_end) > end)
        end = reinterpret_cast<uintptr_t>(map_end);
    const size_t avail = (end - from) / sizeof(uintptr_t);
    const int words = avail < 512 ? static_cast<int>(avail) : 512;
    int found = 0;
    for (int i = 0; i < words && found < 16; i++) {
        if (stack[i] >= base && stack[i] < base + 0x1000000) {
            heapLog("[dolphin] heap:   stack elf 0x%llx\n", static_cast<unsigned long long>(stack[i] - base));
            found++;
        }
    }
}

mspace createMspace(const char* pool, void* base, size_t size) {
    mspace msp = create_mspace_with_base(base, size, 1);
    if (!msp) {
        heapLog("[dolphin] heap: create_mspace_with_base on %zu MiB of %s failed\n", size / MB, pool);
        return nullptr;
    }
    void* test = mspace_malloc(msp, 4096);
    if (!test) {
        heapLog("[dolphin] heap: %zu MiB of %s at %p: self-test allocation failed\n", size / MB, pool, base);
        return nullptr;
    }
    mspace_free(msp, test);
    g_heapPool = pool;
    g_heapBase = reinterpret_cast<uintptr_t>(base);
    g_heapSize = size;
    heapLog("[dolphin] heap: dlmalloc on %zu MiB of %s at %p\n", size / MB, pool, base);
    return msp;
}

// The PS4 kernel library allocates its own objects (pthread attributes, ...) at 0x200000000,
// where a kernel-placed reservation of ours also lands; those allocations wiped the heap's
// control block. Ask for an address well above that instead.
void* reserveAwayFromKernel(size_t size) {
    const uintptr_t hints[] = {0x1000000000ull, 0x800000000ull, 0x600000000ull};
    for (uintptr_t hint : hints) {
        void* address = reinterpret_cast<void*>(hint);
        if (sceKernelReserveVirtualRange(&address, size, 0, PAGE) == 0) {
            if (reinterpret_cast<uintptr_t>(address) >= 0x400000000ull)
                return address;
            heapLog("[dolphin] heap: reservation hint %p gave %p, trying another\n", reinterpret_cast<void*>(hint),
                    address);
        }
    }
    return nullptr;
}

mspace mapAndCreate(bool systemPool, size_t size) {
    // Reserve one extra page in front of the heap and leave it inaccessible: a stray write
    // just before the heap's control block then faults where it happens (see crash.log).
    void* guard = reserveAwayFromKernel(size + PAGE);
    if (!guard)
        return nullptr;
    void* base = static_cast<char*>(guard) + PAGE;
    int32_t ret = systemPool
                      ? sceKernelMapNamedSystemFlexibleMemory(&base, size, PROT_CPU_RW, MAP_FIXED_FLAG, "dolphin heap")
                      : sceKernelMapNamedFlexibleMemory(&base, size, PROT_CPU_RW, MAP_FIXED_FLAG, "dolphin heap");
    if (ret != 0) {
        heapLog("[dolphin] heap: mapping %zu MiB of %s flexible memory failed (0x%x)\n", size / MB,
                systemPool ? "system" : "regular", ret);
        return nullptr;  // the leaked VA reservation doesn't matter in a 47-bit address space
    }
    return createMspace(systemPool ? "system flexible memory" : "flexible memory", base, size);
}

// Last resort (PSChrome's heap): direct memory.
mspace createDirectHeap(size_t size) {
    off_t phys = 0;
    if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), size, 2 * MB, 0, &phys) != 0)
        return nullptr;
    void* base = nullptr;
    if (sceKernelMapDirectMemory(&base, size, PROT_CPU_RW, 0, phys, 2 * MB) != 0)
        return nullptr;
    return createMspace("direct memory", base, size);
}

mspace createHeap() {
    size_t available = 0;
    int32_t ret = sceKernelAvailableFlexibleMemorySize(&available);
    heapLog("[dolphin] heap: flexible memory available %zu MiB (0x%x)\n", available / MB, ret);
    // Where does the kernel library put its own objects? (8 bytes reserved even if the
    // headers' pthread_mutexattr_t is the 4-byte musl one.)
    void* attr[2] = {nullptr, nullptr};
    if (pthread_mutexattr_init(reinterpret_cast<pthread_mutexattr_t*>(attr)) == 0) {
        heapLog("[dolphin] heap: kernel pthread objects live around %p\n", attr[0]);
        pthread_mutexattr_destroy(reinterpret_cast<pthread_mutexattr_t*>(attr));
    }
    // Preferred: the system flexible memory pool, leaving regular flexible memory to Piglet.
    // Not all of it: the kernel's own objects ("ScePthread internal memory") and the system libc
    // heap that Sony modules (Piglet's shader compiler) grow on demand come from the same pool.
    // With a 1 GiB heap, compiling Dolphin's larger shaders ran the system out of memory.
    //
    // /data/switch-emu/jit-big (0.1.8 A/B, off by default): start at 384 MiB, leaving 128 MiB of
    // the pool to the JIT's code caches (64/64/64/16 MiB instead of 48/48/48/16, see
    // arm_dynarmic_64.cpp). The main heap is full a second after boot either way and overflows
    // into direct memory (below), so the smaller start costs little.
    struct stat flag_st;
    const bool jit_big = stat("/data/switch-emu/jit-big", &flag_st) == 0;
    const size_t systemSizes[] = {512 * MB, 384 * MB, 256 * MB, 192 * MB, 128 * MB};
    for (size_t size : systemSizes) {
        if (jit_big && size > 384 * MB)
            continue;
        if (mspace msp = mapAndCreate(true, size)) {
            // Bigger code caches only when the heap really left system flexible memory free.
            g_jitBig = jit_big;
            if (jit_big)
                heapLog("[dolphin] heap: jit-big: %zu MiB heap, JIT code caches 64/64/64/16 MiB\n", size / MB);
            return msp;
        }
    }
    if (jit_big)
        heapLog("[dolphin] heap: jit-big: no system flexible heap, JIT code caches stay 48/48/48/16 MiB\n");
    size_t size = 0;
    if (ret == 0 && available > RESERVE_FOR_SYSTEM + 32 * MB)
        size = (available - RESERVE_FOR_SYSTEM) & ~(PAGE - 1);
    for (; size >= 32 * MB; size = (size / 2) & ~(PAGE - 1)) {
        if (mspace msp = mapAndCreate(false, size))
            return msp;
    }
    const size_t directSizes[] = {256 * MB, 128 * MB};
    for (size_t direct : directSizes) {
        if (mspace msp = createDirectHeap(direct))
            return msp;
    }
    heapLog("[dolphin] heap: could not create a heap, out of memory\n");
    return nullptr;
}

bool g_creatingHeap = false;
void censusInit();  // 0.8.2 heap-census, below

// /data/switch-emu/heap-check (0.1.9, off by default): the per-call heap debugging - control
// block check before every operation (checkHeap) and the thread-local "operation in progress"
// (t_op/t_caller, two emulated-TLS calls) for corruption reports. Read once when the heap is
// created (the first allocation, before any threads exist). Off: malloc/free skip all of it.
bool g_heapCheck = false;
// 0.5.0 malloc-fast-tls (opt-in flag file; agent W): under -femulated-tls every thread_local read
// is a __emutls_get_address call, and malloc/calloc/realloc/memalign read t_arena (below) on every
// call. Eden never gives a thread a private arena (ps4_heap_private_arena has no caller; the busy
// thread names are Dolphin's), so with the flag that read is skipped while no arena exists
// (g_arenaCount == 0, one plain atomic load). Read once with heap-check.
bool g_mallocFastTls = false;

inline mspace getHeap() {
    // The first allocation happens in a static constructor, before any threads exist. While the
    // heap is being created, nested allocations (if a kernel call allocates) just fail.
    if (g_heap == nullptr && !g_creatingHeap) {
        g_creatingHeap = true;
        struct stat check_st;
        g_heapCheck = stat("/data/switch-emu/heap-check", &check_st) == 0;
        g_mallocFastTls = stat("/data/switch-emu/malloc-fast-tls", &check_st) == 0;
        g_heap = createHeap();
        if (g_heap)
            censusInit();
        heapLog("[dolphin] heap: heap-check %s\n", g_heapCheck ? "ON (per-call checks)" : "off");
        heapLog("[dolphin] heap: 0.5.0 malloc-fast-tls %s\n",
                g_mallocFastTls ? "on (no thread_local read per malloc while no thread has a private arena)"
                                : "off (flag file malloc-fast-tls)");
        g_creatingHeap = false;
    }
    return g_heap;
}

// Overflow heaps: direct memory, mapped the first time the main heap can't serve a request.
// Spider-Man 2 fills most of the 512 MiB main heap; a save state then needed one 99 MiB block
// (148 MiB in Mario Kart: Double Dash!!), the allocation failed and the app crashed. Direct
// memory is a separate 4.5 GiB pool (the GPU's); with FOOTERS, free and realloc find the owning
// heap from the chunk itself, whichever overflow heap it is in.
//
// The first overflow heap is 512 MiB. When it is full too (Animal Crossing: main heap full ~40 s
// in, overflow at 429 of 512 MiB after 13 min, then a VP9 cutscene's 16 MiB VIC buffer and the
// decoder's frame pool failed), another one is added - 256 MiB, else 128 or 64 - while at least
// DMEM_RESERVE of direct memory stays free after it, counted over all free ranges: the largest
// free block alone halves when one 2 MiB DRAM chunk lands in its middle (Zelda TotK: 2018 ->
// 1190 MiB "free" in a second, growth refused with ~2 GiB free, the heaps ran dry and the GPU
// thread died of std::bad_alloc). The same pool backs the emulated DRAM, committed in 2 MiB chunks
// on first touch (a failed commit is fatal for the guest), and all GPU memory; the texture cache
// starts trimming itself below 768 MiB in the largest free block (texture_cache.h).
//
// Huge requests (HUGE_REQUEST and up) the heaps can't serve get a direct memory mapping of their
// own, given back to the kernel when freed. Heaps never shrink: Metroid Dread's ~1.8 GiB program
// image (mostly .bss, a std::vector in the NSO loader, freed once copied into guest memory) made
// a 1836 MiB overflow heap that stayed mapped and ~90% empty for the rest of the run; the DRAM
// then ran out of direct memory four minutes in (SIGSEGV on the FS thread writing guest memory).
// 0.4.0 heap-small-steps (default on; /data/switch-emu/heap-big-steps turns it off): the overflow heaps grow in
// smaller steps (first 256 MiB, then 128), up to 16 of them, instead of 512 then 256 (up to 8).
// Heaps never shrink, so the unused part of the newest one stays held: Zelda TotK sat with
// ~250 MiB of its 768 MiB of overflow heaps unused while the GPU and the DRAM were short.
constexpr int MAX_OVERFLOW_HEAPS = 16;
constexpr size_t DMEM_RESERVE = 768 * MB;
constexpr size_t HUGE_REQUEST = 64 * MB;
constexpr size_t DMEM_GRANULE = 2 * MB;
// 0.6.0 heap-low-reserve (agent M; default on, /data/switch-emu/heap-low-reserve-off turns it off):
// when DMEM_RESERVE refuses a new overflow heap, a small one (64 or 32 MiB, just big enough for the
// request) may still be added while DMEM_LOW_RESERVE stays free after it, up to
// LOW_RESERVE_BUDGET in all. Zelda TotK (reg060) crashed with 814 MiB of direct memory free: the
// 64 MiB step missed the 768 MiB rule by 18 MiB and a 30.5 MiB JIT table allocation failed. Its
// good runs end with ~390-410 MiB free after the emulated DRAM has grown its last ~200 MiB, so
// 128 MiB more for the heaps down to a 512 MiB floor still leaves the DRAM room; the texture
// cache trims itself below 768 MiB (largest block) as before.
constexpr size_t DMEM_LOW_RESERVE = 512 * MB;
constexpr size_t LOW_RESERVE_BUDGET = 128 * MB;
// 0.8.2 heap-last-resort (agent L; default on, /data/switch-emu/heap-last-resort-off turns it off):
// when both rules above refuse, the allocation fails and the app dies of std::bad_alloc for
// certain. A last 32 or 64 MiB overflow heap may still be added while DMEM_LAST_RESORT_FLOOR stays
// free after it, up to LAST_RESORT_BUDGET in all. Metroid Dread (2026-12-12, 67 min) died with
// 501 MiB of direct memory free: 768 and 512 MiB rules both refused a 1.2 MiB FS buffer while the
// emulated DRAM had not grown for an hour. A certain crash now against a possible one later.
constexpr size_t DMEM_LAST_RESORT_FLOOR = 384 * MB;
constexpr size_t LAST_RESORT_BUDGET = 64 * MB;
// 0.8.3 heap-final-step (agent W; default on, /data/switch-emu/heap-final-step-off turns it off):
// when the last-resort rule refuses too, one more 16 or 32 MiB overflow heap may be added while
// DMEM_FINAL_STEP_FLOOR stays free after it, FINAL_STEP_BUDGET more in all (counted with the
// last-resort pieces, so heap-trim refunds it the same way). Super Mario Odyssey (tester,
// 2026-12-13 8-14pm, 0.8.2) died of std::bad_alloc for a 10 MiB block with 168 MiB of direct
// memory free (largest 105) - the GPU side by then allocated from ~700 MiB of slack inside its VMA
// blocks, not from free direct memory. Again a certain crash now against a possible one later.
constexpr size_t DMEM_FINAL_STEP_FLOOR = 128 * MB;
constexpr size_t FINAL_STEP_BUDGET = 64 * MB;

struct OverflowHeap {
    mspace msp;
    uintptr_t base;
    size_t size;
};
// Entries are written once, before g_overflowCount publishes them (release); readers load the
// count (acquire) and then read only entries below it, without a lock.
OverflowHeap g_overflows[MAX_OVERFLOW_HEAPS];
std::atomic<int> g_overflowCount{0};
std::atomic<size_t> g_overflowTotal{0};
// Serialises growth and huge-block mapping. Allocations from inside either (a log line, ...) on
// that thread don't wait for it (t_growing): they just fail.
std::atomic_flag g_growLock = ATOMIC_FLAG_INIT;
__attribute__((tls_model("initial-exec"))) thread_local bool t_growing = false;
long long g_growDeniedAtMs = 0;  // under g_growLock
size_t g_lowReserveTaken = 0;    // under g_growLock: overflow heaps added under heap-low-reserve
size_t g_lastResortTaken = 0;    // under g_growLock: overflow heaps added under heap-last-resort
// 0.8.2 vma-trim (agent M): bumped whenever growth was refused or had to dip below the 768 MiB
// reserve (heap-low-reserve / heap-last-resort step). The GPU thread polls it (ps4_heap_short_count,
// texture_cache/ps4_memory.h) and frees empty VMA blocks soon after. Nothing is called from here:
// VMA isn't thread-safe and its frees may allocate, so the heap only raises the flag.
std::atomic<unsigned> g_heapShort{0};
// 0.8.2 heap-trim (agent O; default on, /data/switch-emu/heap-trim-off turns all of it off,
// /data/switch-emu/heap-trim-periodic-off only the periodic part): the free END of an overflow heap
// (dlmalloc's top chunk) is given back to the kernel - the mapping becomes a reservation (the
// address range stays the heap's), the direct memory is released. Metroid Dread (2026-12-12,
// 52 min) died of VK_ERROR_OUT_OF_DEVICE_MEMORY with the overflow heaps holding 416 MiB of direct
// memory and using 236. Callers: the GPU's out-of-memory path (ps4_heap_trim(1), keeps 2 MiB per
// heap) and the GPU thread every >= 5 s while the largest free block is under 1 GiB
// (ps4_heap_trim(0), keeps 16 MiB per heap, skipped for 30 s after any growth). A trimmed heap is
// grown back at its end (regrow, before a new heap is added) under the same rules as new heaps,
// plus a "trim credit": what trims gave back may be taken again down to the last-resort floor.
// Under g_growLock; dlmalloc's state changes under the heap's own lock (ps4_mspace_trim_tail).
// Each heap's direct memory is a list of pieces (the first mapping, then one per regrow).
constexpr int MAX_PIECES = 24;
constexpr size_t REGROW_STEP = 32 * MB;
struct HeapPiece {
    uintptr_t va;
    off_t phys;
    size_t len;
    int rule;  // 0 the 768 MiB reserve, 1 heap-low-reserve, 2 heap-last-resort, 3 trim credit
};
struct HeapExtent {
    uintptr_t end;      // mapped (and part of the dlmalloc segment) below this
    bool holeReserved;  // [end, base + size) is our reservation (else: possibly unmapped)
    int pieceCount;     // 0: not tracked (never trimmed)
    HeapPiece pieces[MAX_PIECES];
};
HeapExtent g_extent[MAX_OVERFLOW_HEAPS];  // under g_growLock
std::atomic<unsigned> g_growGen{0};       // bumped on every new heap or regrow (fromOverflow rescans)
long long g_lastGrowMs = 0;               // under g_growLock
long long g_lastRegrowMs = -1000000;      // under g_growLock (1.1.0 heap-trim-short)
size_t g_trimCredit = 0;                  // under g_growLock
bool g_trimBroken = false;                // under g_growLock: a kernel call failed, trimming stopped
bool g_regrowBroken = false;              // under g_growLock
int g_trimFlag = -1, g_trimPeriodicFlag = -1;
unsigned long long g_trimRuns = 0, g_trimBytes = 0, g_regrowCount = 0, g_regrowBytes = 0;  // under g_growLock
bool g_growDenied = false;       // under g_growLock
int g_growDenials = 0;           // under g_growLock (log lines)
int g_hugeLogs = 0;              // under g_growLock (log lines)

// Huge blocks: one direct memory mapping per allocation. A slot is claimed (base set, release)
// only under g_growLock; any thread frees it by swapping base back to 0, then unmapping.
// Lookups (free, realloc, usable size) cost one atomic load while no huge block is live.
// 1.1.0 heap-mid-map (agent AP; default on, /data/switch-emu/heap-mid-map-off turns it off): requests
// of MID_REQUEST up to HUGE_REQUEST that no heap can hold get such a mapping too (at most MID_SLOTS
// of the slots), instead of growing the heaps. TotK dev6's 256 MiB heap surge at 1534 s was exactly
// this: the 121-layer ASTC array's chunked decode (tex-astc-chunked) mallocs a 41 MiB input buffer
// (64 MiB heap step) and six ~15 MiB part buffers (six 32 MiB steps: 64 + 6 x 32 = 256 MiB), all
// alive together while the game loads; afterwards the heaps held them as free holes that heap-trim
// can't give back. A mapping goes back to the kernel the moment it is freed. Allowed while
// DMEM_LAST_RESORT_FLOOR stays free after it; otherwise the heaps grow under their rules as before.
constexpr int MAX_HUGE_BLOCKS = 32;
constexpr int MID_SLOTS = 24;
constexpr size_t MID_REQUEST = 8 * MB;
struct HugeBlock {
    std::atomic<uintptr_t> base{0};
    std::atomic<size_t> size{0};
    std::atomic<off_t> phys{0};
    std::atomic<bool> mid{false};
};
HugeBlock g_huge[MAX_HUGE_BLOCKS];
std::atomic<int> g_hugeLive{0};
std::atomic<size_t> g_hugeTotal{0};
std::atomic<int> g_hugeFreeLogs{0};
std::atomic<int> g_midLive{0};
std::atomic<size_t> g_midTotal{0};
std::atomic<unsigned long long> g_midMaps{0}, g_midBytes{0}, g_midRefused{0};
std::atomic<int> g_midLogs{0};
std::atomic<bool> g_hugeUnaligned{false};  // a mapping not 2 MiB aligned (never expected): free scans always
int g_midFlag = -1;  // under g_growLock
int midMapOn() {
    if (g_midFlag < 0) {
        struct stat st;
        g_midFlag = stat("/data/switch-emu/heap-mid-map-off", &st) == 0 ? 0 : 1;
        heapLog("[dolphin] heap: 1.1.0 heap-mid-map %s\n",
                g_midFlag ? "on (default; off: heap-mid-map-off): 8-64 MiB blocks no heap can hold get a direct "
                            "memory mapping of their own, given back when freed"
                          : "off (heap-mid-map-off)");
    }
    return g_midFlag;
}

void backoff(unsigned& pauses);

long long nowMs() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<long long>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

// Free direct memory over all free ranges (whole 2 MiB granules) and the largest of them.
// sceKernelAvailableDirectMemorySize reports one free range of the span it is given; the span is
// split around it and both sides asked again. Bounded: with more fragments than that it
// undercounts, the safe direction.
size_t freeDirectMemory(size_t* largest_out) {
    struct Span {
        off_t start, end;
    };
    Span spans[32];
    int depth = 0;
    spans[depth++] = Span{0, static_cast<off_t>(sceKernelGetDirectMemorySize())};
    size_t total = 0, largest = 0;
    for (int calls = 0; depth > 0 && calls < 64; calls++) {
        const Span s = spans[--depth];
        if (s.end - s.start < static_cast<off_t>(DMEM_GRANULE))
            continue;
        off_t at = 0;
        size_t size = 0;
        if (sceKernelAvailableDirectMemorySize(s.start, s.end, DMEM_GRANULE, &at, &size) != 0 || size == 0)
            continue;
        if (at < s.start || at + static_cast<off_t>(size) > s.end)  // not what we asked: stop splitting
            break;
        total += size;
        if (size > largest)
            largest = size;
        if (depth + 2 <= 32) {
            spans[depth++] = Span{s.start, at};
            spans[depth++] = Span{at + static_cast<off_t>(size), s.end};
        }
    }
    if (largest_out)
        *largest_out = largest;
    return total;
}

// 1.1.0 dmem-top (agent AP; OPT-IN, flag file /data/switch-emu/dmem-top): placement.
// The kernel hands out direct memory first-fit from the lowest address of the search range (seen in
// radv-ps4.log: freed BOs are reused, small BOs fill holes below bigger ones). Everybody searched
// [0, total), so the emulated DRAM's 2 MiB chunks, the overflow heaps and the GPU's VMA blocks /
// dedicated allocations were interleaved, and every freed GPU range was cut up by the next DRAM
// commits (TotK dev6: 350-450 MiB free in ~20 pieces, largest 52-60 MiB, a 17 MiB staging buffer
// failed). Now the long-lived small users (DRAM chunks, overflow heaps and their regrow pieces,
// the large vectors / JIT tables) take memory from the TOP: they search 32 MiB bands from the top
// down and take the highest band with room. GPU memory (RADV) and short-lived blocks keep the
// kernel's first-fit from the BOTTOM. The idea: free space stays one run in the middle.
// Why opt-in: a host simulation (first-fit kernel model, 4608 MiB, DRAM 2 MiB chunks growing in
// phases with decommits, GPU 16 MiB blocks + 9-69/171 MiB dedicated churning, 20 seeds) gave 2-3x
// MORE failed GPU allocations with DRAM from the top than with plain first-fit: the GPU's own
// churn fragments the bottom, and first-fit DRAM chunks were filling those small holes. Heaps from
// the top alone were neutral. Kept for a hardware A/B (the report below shows the free blocks'
// offsets), not as a default.
// The band to start at is remembered per size class (`hint`); every 32nd call starts at the top
// again, so space freed above (dram-decommit, heap-trim) is found. Signal-safe (DRAM commits run
// in the fault handler): kernel calls and atomics only, plus one log line on first use.
constexpr off_t TOP_BAND = 32 * MB;
constexpr int32_t DMEM_NO_MEMORY = static_cast<int32_t>(0x80020023);  // what a full range returns
std::atomic<int> g_topOn{-1};  // -1 not read yet, 0 off, 1 on
std::atomic<unsigned> g_topHint[2];
std::atomic<unsigned> g_topTick{0};
std::atomic<unsigned long long> g_topPlaced{0}, g_topBytes{0}, g_topCalls{0}, g_topFallbacks{0};
std::atomic<long long> g_topLowest{-1};  // lowest offset a top placement got (MiB report)
std::atomic<int32_t> g_topError{0};

int dmemTopOn() {
    int on = g_topOn.load(std::memory_order_relaxed);
    if (on >= 0)
        return on;
    struct stat st;
    const int value = stat("/data/switch-emu/dmem-top", &st) == 0 ? 1 : 0;
    int expected = -1;
    if (g_topOn.compare_exchange_strong(expected, value, std::memory_order_relaxed))
        heapLog("[dolphin] heap: 1.1.0 dmem-top %s\n",
                value ? "ON (opt-in flag file dmem-top): emulated DRAM, overflow heaps and large vectors take "
                        "direct memory from the top, the GPU from the bottom"
                      : "off (default; opt-in: flag file dmem-top): first-fit from the bottom, as before");
    return g_topOn.load(std::memory_order_relaxed);
}

// sceKernelAllocateDirectMemory(0, total, ...) for a long-lived block, placed as high as it fits.
int32_t allocDirectTop(size_t len, size_t align, int32_t type, off_t* phys_out) {
    const off_t total = static_cast<off_t>(sceKernelGetDirectMemorySize());
    if (dmemTopOn() > 0 && len > 0 && static_cast<off_t>(len) <= total && total >= TOP_BAND) {
        const int cls = len <= 2 * MB ? 0 : 1;
        // Small blocks search exactly one band (a 2 MiB-aligned chunk never straddles two); bigger
        // ones a window that overlaps the next band by their size, so any free run is in one window.
        const off_t window = cls == 0 ? TOP_BAND
                                      : TOP_BAND + ((static_cast<off_t>(len) + TOP_BAND - 1) / TOP_BAND) * TOP_BAND;
        const unsigned bands = static_cast<unsigned>(total / TOP_BAND);
        unsigned k = (g_topTick.fetch_add(1, std::memory_order_relaxed) & 31) == 0
                         ? 0
                         : g_topHint[cls].load(std::memory_order_relaxed);
        if (k >= bands)
            k = 0;
        for (; k < bands; k++) {
            const off_t hi = total - static_cast<off_t>(k) * TOP_BAND;
            const off_t lo = hi > window ? hi - window : 0;
            g_topCalls.fetch_add(1, std::memory_order_relaxed);
            const int32_t r = sceKernelAllocateDirectMemory(lo, hi, len, align, type, phys_out);
            if (r == 0) {
                g_topHint[cls].store(k, std::memory_order_relaxed);
                g_topPlaced.fetch_add(1, std::memory_order_relaxed);
                g_topBytes.fetch_add(len, std::memory_order_relaxed);
                long long low = g_topLowest.load(std::memory_order_relaxed);
                while ((low < 0 || *phys_out < low) &&
                       !g_topLowest.compare_exchange_weak(low, *phys_out, std::memory_order_relaxed)) {
                }
                return 0;
            }
            if (r != DMEM_NO_MEMORY) {
                // Not the semantics assumed (a range the kernel refuses?): the old way from now on.
                g_topError.store(r, std::memory_order_relaxed);
                g_topOn.store(0, std::memory_order_relaxed);
                break;
            }
            if (lo == 0)
                break;
        }
    }
    g_topFallbacks.fetch_add(1, std::memory_order_relaxed);
    return sceKernelAllocateDirectMemory(0, total, len, align, type, phys_out);
}

// Whether `size` more bytes of direct memory can go to the host heap: it fits in a free range
// and DMEM_RESERVE stays free for the emulated DRAM and the GPU.
bool dmemAllows(size_t size, size_t total, size_t largest) {
    return largest >= size && total >= size + DMEM_RESERVE;
}

// Maps `size` bytes of direct memory; on any failure gives back what it took.
// 1.1.0 dmem-top: `top` for long-lived mappings (overflow heaps); short-lived ones (huge blocks)
// stay first-fit from the bottom with the GPU's.
void* mapDirect(size_t size, off_t* phys_out, const char* what, bool top = false) {
    off_t phys = 0;
    const int32_t got = top ? allocDirectTop(size, DMEM_GRANULE, 0, &phys)
                            : sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), size, DMEM_GRANULE, 0,
                                                            &phys);
    if (got != 0)
        return nullptr;
    // A hint well above 0x200000000, where the kernel library puts its own objects.
    void* base = reinterpret_cast<void*>(0x1800000000ull);
    const int32_t ret = sceKernelMapDirectMemory(&base, size, PROT_CPU_RW, 0, phys, DMEM_GRANULE);
    if (ret != 0 || reinterpret_cast<uintptr_t>(base) < 0x400000000ull) {
        heapLog("[dolphin] heap: %s: mapping %zu MiB of direct memory failed (0x%x, %p)\n", what, size / MB, ret,
                base);
        if (ret == 0)
            sceKernelMunmap(base, size);
        sceKernelReleaseDirectMemory(phys, size);
        return nullptr;
    }
    *phys_out = phys;
    return base;
}

// Maps `size` bytes of direct memory as a new dlmalloc heap; on any failure gives back what it took.
mspace mapOverflowHeap(size_t size, uintptr_t* base_out, off_t* phys_out = nullptr) {
    off_t phys = 0;
    void* base = mapDirect(size, &phys, "overflow heap", true);
    if (!base)
        return nullptr;
    mspace msp = create_mspace_with_base(base, size, 1);
    if (!msp) {
        sceKernelMunmap(base, size);
        sceKernelReleaseDirectMemory(phys, size);
        return nullptr;
    }
    *base_out = reinterpret_cast<uintptr_t>(base);
    if (phys_out)
        *phys_out = phys;
    return msp;
}

void lockGrowth() {
    unsigned pauses = 0;
    while (g_growLock.test_and_set(std::memory_order_acquire))
        backoff(pauses);
}
void unlockGrowth() { g_growLock.clear(std::memory_order_release); }

// 0.6.0 heap-low-reserve / 0.8.2 heap-last-resort flags, read on first use (under g_growLock).
int g_lowReserveFlag = -1, g_lastResortFlag = -1, g_finalStepFlag = -1;
size_t g_finalStepTaken = 0;  // under g_growLock: of g_lastResortTaken, added by heap-final-step (log only)
int lowReserveOn() {
    if (g_lowReserveFlag < 0) {
        struct stat st;
        g_lowReserveFlag = stat("/data/switch-emu/heap-low-reserve-off", &st) == 0 ? 0 : 1;
        heapLog("[dolphin] heap: 0.6.0 heap-low-reserve %s\n",
                g_lowReserveFlag ? "on (default; off: heap-low-reserve-off): 64/32 MiB overflow heaps down to 512 MiB "
                                   "of direct memory free, 128 MiB at most"
                                 : "off (heap-low-reserve-off)");
    }
    return g_lowReserveFlag;
}
int lastResortOn() {
    if (g_lastResortFlag < 0) {
        struct stat st;
        g_lastResortFlag = stat("/data/switch-emu/heap-last-resort-off", &st) == 0 ? 0 : 1;
        heapLog("[dolphin] heap: 0.8.2 heap-last-resort %s\n",
                g_lastResortFlag ? "on (default; off: heap-last-resort-off): 32/64 MiB overflow heaps down to 384 MiB "
                                   "of direct memory free, 64 MiB at most, when the other rules refuse"
                                 : "off (heap-last-resort-off)");
    }
    return g_lastResortFlag;
}
int finalStepOn() {
    if (g_finalStepFlag < 0) {
        struct stat st;
        g_finalStepFlag = stat("/data/switch-emu/heap-final-step-off", &st) == 0 ? 0 : 1;
        heapLog("[dolphin] heap: 0.8.3 heap-final-step %s\n",
                g_finalStepFlag ? "on (default; off: heap-final-step-off): 16/32 MiB overflow heaps down to 128 MiB "
                                  "of direct memory free, 64 MiB more at most, when heap-last-resort refuses too"
                                : "off (heap-final-step-off)");
    }
    return g_finalStepFlag;
}

// 0.8.2 heap-trim (see MAX_PIECES): the kernel side. All under g_growLock.
const char* const kRuleName[] = {"768 MiB reserve", "heap-low-reserve", "heap-last-resort", "trim credit"};

// The trim credit never exceeds what the heaps could still grow back (their trimmed holes).
void clampCredit() {
    size_t holes = 0;
    const int count = g_overflowCount.load(std::memory_order_relaxed);
    for (int i = 0; i < count; i++) {
        if (g_extent[i].pieceCount > 0)
            holes += g_overflows[i].base + g_overflows[i].size - g_extent[i].end;
    }
    if (g_trimCredit > holes)
        g_trimCredit = holes;
}

// Which rule lets `s` more bytes of direct memory go back to a trimmed heap; -1: none.
int regrowRule(size_t s, size_t total, size_t largest) {
    if (largest < s)
        return -1;
    if (total >= s + DMEM_RESERVE)
        return 0;
    if (g_trimCredit >= s && total >= s + DMEM_LAST_RESORT_FLOOR)
        return 3;
    if (lowReserveOn() && g_lowReserveTaken + s <= LOW_RESERVE_BUDGET && total >= s + DMEM_LOW_RESERVE)
        return 1;
    if (lastResortOn() && g_lastResortTaken + s <= LAST_RESORT_BUDGET && total >= s + DMEM_LAST_RESORT_FLOOR)
        return 2;
    return -1;
}

// Turns [va, va + len) - our own direct mapping - into a reservation. A fixed reservation replaces
// the mapping in one call; if the kernel refuses, unmap and reserve by hint (never replaces a
// mapping that isn't ours). False: the range is unmapped but not reserved.
bool replaceWithReservation(uintptr_t va, size_t len) {
    void* hole = reinterpret_cast<void*>(va);
    if (sceKernelReserveVirtualRange(&hole, len, MAP_FIXED_FLAG, DMEM_GRANULE) == 0) {
        if (hole == reinterpret_cast<void*>(va))
            return true;
        sceKernelMunmap(hole, len);  // not where asked (can't happen with MAP_FIXED)
    }
    sceKernelMunmap(reinterpret_cast<void*>(va), len);
    hole = reinterpret_cast<void*>(va);
    if (sceKernelReserveVirtualRange(&hole, len, 0, DMEM_GRANULE) == 0) {
        if (hole == reinterpret_cast<void*>(va))
            return true;
        sceKernelMunmap(hole, len);
    }
    return false;
}

// Maps direct memory `phys` at va. Over our own reservation a fixed mapping replaces it in one
// call; otherwise (or if refused) by hint only, checked: never over a mapping that isn't ours.
bool mapAtEnd(uintptr_t va, size_t len, off_t phys, bool reserved) {
    void* at = reinterpret_cast<void*>(va);
    if (reserved) {
        if (sceKernelMapDirectMemory(&at, len, PROT_CPU_RW, MAP_FIXED_FLAG, phys, DMEM_GRANULE) == 0) {
            if (at == reinterpret_cast<void*>(va))
                return true;
            sceKernelMunmap(at, len);
        }
        sceKernelMunmap(reinterpret_cast<void*>(va), len);  // our reservation
    }
    at = reinterpret_cast<void*>(va);
    if (sceKernelMapDirectMemory(&at, len, PROT_CPU_RW, 0, phys, DMEM_GRANULE) == 0) {
        if (at == reinterpret_cast<void*>(va))
            return true;
        sceKernelMunmap(at, len);
    }
    return false;
}

// Gives the free end of overflow heap i back to the kernel, keeping `keep` bytes free in it;
// nothing below `minRelease`. Returns the bytes given back.
size_t trimHeapLocked(int i, size_t keep, size_t minRelease) {
    HeapExtent& ext = g_extent[i];
    if (ext.pieceCount <= 0 || g_trimBroken)
        return 0;
    mspace const msp = g_overflows[i].msp;
    const size_t cut = ps4_mspace_trim_tail(msp, keep, DMEM_GRANULE, minRelease);
    if (cut == 0)
        return 0;
    // dlmalloc no longer uses [newEnd, oldEnd): give it back piece by piece, from the end.
    const uintptr_t oldEnd = ext.end, newEnd = oldEnd - cut;
    uintptr_t end = oldEnd;
    while (end > newEnd && ext.pieceCount > 0) {
        HeapPiece& p = ext.pieces[ext.pieceCount - 1];
        if (p.va + p.len != end) {  // bookkeeping out of step: stop for good
            heapLog("[dolphin] heap: 0.8.2 heap-trim: heap #%d piece table out of step, trimming stopped\n", i + 1);
            g_trimBroken = true;
            break;
        }
        const uintptr_t from = p.va > newEnd ? p.va : newEnd;
        const size_t len = end - from;
        const off_t phys = p.phys + off_t(from - p.va);
        const bool reserved = replaceWithReservation(from, len);
        if (!reserved)
            ext.holeReserved = false;
        const int rr = sceKernelReleaseDirectMemory(phys, len);
        if (rr != 0) {
            // Keep it: map it again (the heap gets it back below), stop trimming for this run.
            const bool back = mapAtEnd(from, len, phys, reserved);
            heapLog("[dolphin] heap: 0.8.2 heap-trim: releasing %zu MiB of direct memory failed (0x%x), %s; "
                    "trimming stopped\n",
                    len / MB, rr, back ? "mapped again" : "COULD NOT MAP IT AGAIN (kept out of the heap)");
            g_trimBroken = true;
            if (!back) {
                p.len -= len;  // leaked; the heap ends below it
                if (p.len == 0)
                    ext.pieceCount--;
                end = from;
            }
            break;
        }
        if (p.rule == 1)
            g_lowReserveTaken -= len < g_lowReserveTaken ? len : g_lowReserveTaken;
        else if (p.rule == 2)
            g_lastResortTaken -= len < g_lastResortTaken ? len : g_lastResortTaken;
        else
            g_trimCredit += len;
        p.len -= len;
        if (p.len == 0)
            ext.pieceCount--;
        end = from;
    }
    if (end > newEnd && !ps4_mspace_extend_tail(msp, reinterpret_cast<void*>(newEnd), end - newEnd)) {
        // Can't happen (we hold g_growLock); the mapped rest stays outside the heap, no regrow.
        heapLog("[dolphin] heap: 0.8.2 heap-trim: heap #%d could not take back %zu MiB\n", i + 1,
                (end - newEnd) / MB);
        ext.pieceCount = 0;
    }
    ext.end = end;
    clampCredit();
    const size_t given = oldEnd - end;
    if (given)
        g_overflowTotal.fetch_sub(given, std::memory_order_relaxed);
    return given;
}

// Grows a trimmed overflow heap back at its end by enough for `want` bytes (in REGROW_STEP steps
// where the rules allow). True when one grew.
bool regrowLocked(size_t want, size_t total, size_t largest, int count) {
    if (g_regrowBroken)
        return false;
    for (int i = count - 1; i >= 0; i--) {
        HeapExtent& ext = g_extent[i];
        const uintptr_t limit = g_overflows[i].base + g_overflows[i].size;
        if (ext.pieceCount <= 0 || ext.pieceCount >= MAX_PIECES || ext.end >= limit || limit - ext.end < want)
            continue;
        const size_t hole = limit - ext.end;
        const size_t step = want > REGROW_STEP ? want : REGROW_STEP;
        const size_t tries[2] = {step < hole ? step : hole, want};
        for (int t = 0; t < 2; t++) {
            const size_t s = tries[t];
            if (t == 1 && s == tries[0])
                break;
            const int rule = regrowRule(s, total, largest);
            if (rule < 0)
                continue;
            off_t phys = 0;
            if (allocDirectTop(s, DMEM_GRANULE, 0, &phys) != 0)  // 1.1.0 dmem-top: long-lived, from the top
                continue;
            const uintptr_t at = ext.end;
            if (!mapAtEnd(at, s, phys, ext.holeReserved)) {
                sceKernelReleaseDirectMemory(phys, s);
                heapLog("[dolphin] heap: 0.8.2 heap-trim: mapping %zu MiB at the end of heap #%d (%p) failed; "
                        "no more regrows (new heaps instead)\n",
                        s / MB, i + 1, reinterpret_cast<void*>(at));
                g_regrowBroken = true;
                return false;
            }
            if (!ps4_mspace_extend_tail(g_overflows[i].msp, reinterpret_cast<void*>(at), s)) {
                replaceWithReservation(at, s);
                sceKernelReleaseDirectMemory(phys, s);
                heapLog("[dolphin] heap: 0.8.2 heap-trim: heap #%d refused to grow at %p; no more regrows\n", i + 1,
                        reinterpret_cast<void*>(at));
                g_regrowBroken = true;
                return false;
            }
            // One piece per kernel allocation (never merged: a release must not span two of them).
            ext.pieces[ext.pieceCount++] = HeapPiece{at, phys, s, rule};
            if (rule == 1)
                g_lowReserveTaken += s;
            else if (rule == 2)
                g_lastResortTaken += s;
            else if (rule == 3)
                g_trimCredit -= s;
            ext.end = at + s;
            clampCredit();
            const size_t heaps = g_overflowTotal.fetch_add(s, std::memory_order_relaxed) + s;
            g_regrowCount++;
            g_regrowBytes += s;
            g_lastRegrowMs = nowMs();
            if (rule != 0)
                g_heapShort.fetch_add(1, std::memory_order_relaxed);  // as for a low-reserve / last-resort step
            if (g_regrowCount <= 16 || (g_regrowCount & 63) == 0)
                heapLog("[dolphin] heap: 0.8.2 heap-trim: overflow heap #%d grown back by %zu MiB at %p (%s; "
                        "overflow heaps %zu MiB, direct memory free %zu MiB before, largest block %zu MiB; "
                        "%llu regrows so far)\n",
                        i + 1, s / MB, reinterpret_cast<void*>(at), kRuleName[rule], heaps / MB, total / MB,
                        largest / MB, g_regrowCount);
            return true;
        }
    }
    return false;
}

// Adds an overflow heap (or, 0.8.2 heap-trim, grows a trimmed one back) that can hold `need` bytes,
// unless another thread grew the heaps since the caller read `gen` (g_growGen). True: look again.
bool growOverflow(unsigned gen, size_t need) {
    if (t_growing || need >= HUGE_REQUEST)  // nested in growth, or a request for a huge block
        return false;
    lockGrowth();
    if (g_growGen.load(std::memory_order_relaxed) != gen) {  // grown meanwhile
        unlockGrowth();
        return true;
    }
    int count = g_overflowCount.load(std::memory_order_relaxed);
    static int smallSteps = -1;  // under g_growLock
    if (smallSteps < 0) {
        struct stat st;
        smallSteps = stat("/data/switch-emu/heap-big-steps", &st) == 0 ? 0 : 1;
        heapLog("[dolphin] heap: 0.4.0 heap-small-steps %s (overflow heaps %s)\n",
                smallSteps ? "on (default; off: heap-big-steps)" : "off (heap-big-steps)",
                smallSteps ? "256 MiB then 128, up to 16" : "512 MiB then 256, up to 8");
    }
    const int maxHeaps = smallSteps ? MAX_OVERFLOW_HEAPS : 8;
    // Refused recently: don't ask the kernel again on every failing allocation.
    const long long now = nowMs();
    if (g_growDenied && now - g_growDeniedAtMs < 1000) {
        unlockGrowth();
        return false;
    }
    t_growing = true;
    // Room for dlmalloc's own state and the request's alignment (need < HUGE_REQUEST <= 64 MiB).
    const size_t want = (need + MB + DMEM_GRANULE - 1) & ~(DMEM_GRANULE - 1);
    size_t largest = 0;
    size_t total = freeDirectMemory(&largest);
    // 0.8.2 heap-trim: a trimmed heap grows back at its end before a new heap is added.
    if (count > 0 && regrowLocked(want, total, largest, count)) {
        g_growDenied = false;
        g_lastGrowMs = now;
        g_growGen.fetch_add(1, std::memory_order_release);
        t_growing = false;
        unlockGrowth();
        return true;
    }
    if (count >= maxHeaps) {
        g_growDenied = true;
        g_growDeniedAtMs = now;
        t_growing = false;
        unlockGrowth();
        return false;
    }
    mspace msp = nullptr;
    uintptr_t base = 0;
    size_t size = 0;
    off_t phys = 0;
    int rule = 0;
    // The first one is 512 MiB when direct memory allows (it has always come early, with plenty
    // free); later ones 256 MiB. Smaller ones rather than none when direct memory is short.
    static const size_t firstSizes[] = {512 * MB, 384 * MB, 256 * MB, 128 * MB, 64 * MB};
    static const size_t laterSizes[] = {256 * MB, 128 * MB, 64 * MB};
    static const size_t smallFirstSizes[] = {256 * MB, 128 * MB, 64 * MB};
    static const size_t smallLaterSizes[] = {128 * MB, 64 * MB};
    const size_t* sizes = smallSteps ? (count == 0 ? smallFirstSizes : smallLaterSizes)
                                     : (count == 0 ? firstSizes : laterSizes);
    const int n = smallSteps ? (count == 0 ? 3 : 2) : (count == 0 ? 5 : 3);
    for (int i = 0; i < n && !msp; i++) {
        if (sizes[i] < want || !dmemAllows(sizes[i], total, largest))
            continue;
        if ((msp = mapOverflowHeap(sizes[i], &base, &phys)))
            size = sizes[i];
    }
    // 0.6.0 heap-low-reserve (see DMEM_LOW_RESERVE): a small step down to the lower floor.
    int lowReserve = g_lowReserveFlag;
    bool lowStep = false;
    if (!msp && count > 0) {
        lowReserve = lowReserveOn();
        static const size_t lowSizes[] = {32 * MB, 64 * MB};  // the smallest that fits first
        for (int i = 0; i < 2 && !msp && lowReserve; i++) {
            const size_t s = lowSizes[i];
            if (s < want || g_lowReserveTaken + s > LOW_RESERVE_BUDGET || largest < s ||
                total < s + DMEM_LOW_RESERVE)
                continue;
            if ((msp = mapOverflowHeap(s, &base, &phys))) {
                size = s;
                lowStep = true;
                rule = 1;
                g_lowReserveTaken += s;
            }
        }
    }
    // 0.8.2 heap-last-resort (see DMEM_LAST_RESORT_FLOOR): the step before a certain bad_alloc.
    int lastResort = g_lastResortFlag;
    bool lastStep = false;
    if (!msp && count > 0) {
        lastResort = lastResortOn();
        static const size_t lastSizes[] = {32 * MB, 64 * MB};  // the smallest that fits first
        for (int i = 0; i < 2 && !msp && lastResort; i++) {
            const size_t s = lastSizes[i];
            if (s < want || g_lastResortTaken + s > LAST_RESORT_BUDGET || largest < s ||
                total < s + DMEM_LAST_RESORT_FLOOR)
                continue;
            if ((msp = mapOverflowHeap(s, &base, &phys))) {
                size = s;
                lastStep = true;
                rule = 2;
                g_lastResortTaken += s;
            }
        }
    }
    // 0.8.3 heap-final-step (see DMEM_FINAL_STEP_FLOOR): below the last-resort floor, small steps only.
    int finalStep = g_finalStepFlag;
    bool finalStepTaken = false;
    if (!msp && count > 0 && lastResort > 0) {
        finalStep = finalStepOn();
        static const size_t finalSizes[] = {16 * MB, 32 * MB};  // the smallest that fits first
        for (int i = 0; i < 2 && !msp && finalStep; i++) {
            const size_t s = finalSizes[i];
            if (s < want || g_lastResortTaken + s > LAST_RESORT_BUDGET + FINAL_STEP_BUDGET || largest < s ||
                total < s + DMEM_FINAL_STEP_FLOOR)
                continue;
            if ((msp = mapOverflowHeap(s, &base, &phys))) {
                size = s;
                lastStep = true;
                finalStepTaken = true;
                rule = 2;  // a last-resort piece: heap-trim refunds g_lastResortTaken
                g_lastResortTaken += s;
                g_finalStepTaken += s;
            }
        }
    }
    if (!msp || lowStep || lastStep)
        g_heapShort.fetch_add(1, std::memory_order_relaxed);  // 0.8.2 vma-trim: ask the GPU for its empty blocks
    if (msp) {
        g_overflows[count] = OverflowHeap{msp, base, size};
        g_extent[count].end = base + size;  // 0.8.2 heap-trim bookkeeping
        g_extent[count].holeReserved = true;  // nothing past the end yet
        g_extent[count].pieces[0] = HeapPiece{base, phys, size, rule};
        g_extent[count].pieceCount = 1;
        g_lastGrowMs = now;
        const size_t heaps = g_overflowTotal.fetch_add(size, std::memory_order_relaxed) + size;
        g_overflowCount.store(count + 1, std::memory_order_release);
        g_growGen.fetch_add(1, std::memory_order_release);
        g_growDenied = false;
        total = freeDirectMemory(&largest);
        heapLog("[dolphin] heap: %s: overflow heap #%d, %zu MiB of direct memory at %p (overflow heaps %zu MiB, "
                "direct memory free %zu MiB, largest block %zu MiB)%s\n",
                count == 0 ? "main heap full" : "overflow heaps full", count + 1, size / MB,
                reinterpret_cast<void*>(base), heaps / MB, total / MB, largest / MB,
                lowStep          ? " - heap-low-reserve step (below the 768 MiB reserve, 512 MiB floor)"
                : finalStepTaken ? " - 0.8.3 heap-final-step (below the 384 MiB floor, 128 MiB floor)"
                : lastStep       ? " - heap-last-resort step (below the 512 MiB floor, 384 MiB floor)"
                                 : "");
        count++;
    } else {
        g_growDenied = true;
        g_growDeniedAtMs = now;
        if (g_growDenials++ < 8)
            heapLog("[dolphin] heap: heaps full, no overflow heap added for %zu bytes: direct memory free %zu MiB "
                    "(largest block %zu MiB), %zu MiB kept for emulated DRAM and the GPU (overflow heaps %zu MiB; "
                    "heap-low-reserve %s, %zu of %zu MiB used; heap-last-resort %s, %zu of %zu MiB used; "
                    "heap-final-step %s, %zu MiB taken so far)\n",
                    need, total / MB, largest / MB, DMEM_RESERVE / MB,
                    g_overflowTotal.load(std::memory_order_relaxed) / MB, lowReserve > 0 ? "on" : "off",
                    g_lowReserveTaken / MB, LOW_RESERVE_BUDGET / MB, lastResort > 0 ? "on" : "off",
                    g_lastResortTaken / MB, LAST_RESORT_BUDGET / MB, finalStep > 0 ? "on" : "off",
                    g_finalStepTaken / MB);
    }
    t_growing = false;
    unlockGrowth();
    return msp != nullptr;
}

// Callers pass block starts (what malloc returned). 1.1.0: a huge / mid-size block starts 2 MiB
// aligned (mapDirect's alignment), so other pointers skip the slot scan - account() runs this on
// every malloc and free, and with heap-mid-map a block may be live most of the time.
int findHuge(const void* p) {
    if (g_hugeLive.load(std::memory_order_acquire) == 0)
        return -1;
    const uintptr_t address = reinterpret_cast<uintptr_t>(p);
    if ((address & (DMEM_GRANULE - 1)) != 0 && !g_hugeUnaligned.load(std::memory_order_relaxed))
        return -1;
    for (int i = 0; i < MAX_HUGE_BLOCKS; i++) {
        const uintptr_t base = g_huge[i].base.load(std::memory_order_acquire);
        if (base && address >= base && address < base + g_huge[i].size.load(std::memory_order_relaxed))
            return i;
    }
    return -1;
}

size_t hugeUsable(int i, const void* p) {
    return g_huge[i].base.load(std::memory_order_relaxed) + g_huge[i].size.load(std::memory_order_relaxed) -
           reinterpret_cast<uintptr_t>(p);
}

// A mapping of its own for one huge allocation (see above), if direct memory allows.
// mid (1.1.0 heap-mid-map): an 8-64 MiB request, under its own rule and slot limit (see MID_SLOTS).
void* hugeAlloc(size_t size, size_t alignment, bool zero, bool mid = false) {
    if (t_growing || alignment > DMEM_GRANULE || size > (size_t(4) << 30))
        return nullptr;
    const size_t len = (size + DMEM_GRANULE - 1) & ~(DMEM_GRANULE - 1);
    lockGrowth();
    t_growing = true;  // before midMapOn's first log line: allocations nested in it just fail
    if (mid && (midMapOn() <= 0 || g_midLive.load(std::memory_order_relaxed) >= MID_SLOTS)) {
        t_growing = false;
        unlockGrowth();
        return nullptr;
    }
    size_t largest = 0;
    const size_t total = freeDirectMemory(&largest);
    int slot = -1;
    for (int i = 0; i < MAX_HUGE_BLOCKS && slot < 0; i++) {
        if (g_huge[i].base.load(std::memory_order_relaxed) == 0)
            slot = i;  // stays free: only this function (under g_growLock) claims slots
    }
    void* base = nullptr;
    off_t phys = 0;
    const bool allowed = mid ? largest >= len && total >= len + DMEM_LAST_RESORT_FLOOR : dmemAllows(len, total, largest);
    if (slot >= 0 && allowed)
        base = mapDirect(len, &phys, mid ? "mid-size block" : "huge block");
    if (base) {
        if (reinterpret_cast<uintptr_t>(base) & (DMEM_GRANULE - 1))
            g_hugeUnaligned.store(true, std::memory_order_relaxed);
        g_huge[slot].size.store(len, std::memory_order_relaxed);
        g_huge[slot].phys.store(phys, std::memory_order_relaxed);
        g_huge[slot].mid.store(mid, std::memory_order_relaxed);
        g_huge[slot].base.store(reinterpret_cast<uintptr_t>(base), std::memory_order_release);
        g_hugeLive.fetch_add(1, std::memory_order_release);
        g_hugeTotal.fetch_add(len, std::memory_order_relaxed);
    }
    if (mid) {
        if (base) {
            g_midLive.fetch_add(1, std::memory_order_relaxed);
            g_midTotal.fetch_add(len, std::memory_order_relaxed);
            g_midMaps.fetch_add(1, std::memory_order_relaxed);
            g_midBytes.fetch_add(len, std::memory_order_relaxed);
        } else {
            g_midRefused.fetch_add(1, std::memory_order_relaxed);
        }
        if (g_midLogs.fetch_add(1, std::memory_order_relaxed) < 8)
            heapLog("[dolphin] heap: 1.1.0 heap-mid-map: %s for %zu bytes (direct memory free %zu MiB, largest "
                    "block %zu MiB%s)\n",
                    base ? "own mapping" : "no mapping, the heaps grow instead", size, total / MB, largest / MB,
                    slot < 0 ? ", no free slot" : "");
    } else if (g_hugeLogs < 16) {
        g_hugeLogs++;
        if (base)
            heapLog("[dolphin] heap: %zu MiB of direct memory at %p for one allocation of %zu bytes, given back "
                    "when freed (direct memory free %zu MiB before)\n",
                    len / MB, base, size, total / MB);
        else
            heapLog("[dolphin] heap: no direct memory mapping for an allocation of %zu bytes: direct memory free "
                    "%zu MiB (largest block %zu MiB), %zu MiB kept for emulated DRAM and the GPU%s\n",
                    size, total / MB, largest / MB, DMEM_RESERVE / MB, slot < 0 ? ", no free slot" : "");
    }
    t_growing = false;
    unlockGrowth();
    if (base && zero)
        memset(base, 0, size);
    return base;
}

void hugeFree(int i) {
    uintptr_t base = g_huge[i].base.load(std::memory_order_acquire);
    if (!base)
        return;
    // Read before the slot is released (1.1.0: after it, hugeAlloc may already reuse the slot).
    const size_t len = g_huge[i].size.load(std::memory_order_relaxed);
    const off_t phys = g_huge[i].phys.load(std::memory_order_relaxed);
    const bool mid = g_huge[i].mid.load(std::memory_order_relaxed);
    if (!g_huge[i].base.compare_exchange_strong(base, 0, std::memory_order_acq_rel))
        return;  // freed twice: the first one won
    sceKernelMunmap(reinterpret_cast<void*>(base), len);
    sceKernelReleaseDirectMemory(phys, len);
    g_hugeTotal.fetch_sub(len, std::memory_order_relaxed);
    if (mid) {
        g_midTotal.fetch_sub(len, std::memory_order_relaxed);
        g_midLive.fetch_sub(1, std::memory_order_relaxed);
    }
    g_hugeLive.fetch_sub(1, std::memory_order_release);
    if (!mid && g_hugeFreeLogs.fetch_add(1, std::memory_order_relaxed) < 16)
        heapLog("[dolphin] heap: freed: %zu MiB of direct memory at %p given back\n", len / MB,
                reinterpret_cast<void*>(base));
}

// The main heap (and the thread's arena) couldn't serve `size` bytes (aligned to `alignment`, 0 for
// the default): tries the overflow heaps, newest first, adding one if they are full and direct
// memory allows; huge requests get a mapping of their own instead of a new heap.
template <class Alloc>
void* fromOverflow(size_t size, size_t alignment, bool zero, Alloc alloc) {
    const size_t need = size > SIZE_MAX - alignment ? SIZE_MAX : size + alignment;
    // Growth twice at most: a heap another thread just added (or grew back) may be too small or
    // already taken. After growth all heaps are tried again (0.8.2: a regrow adds no new heap).
    for (int round = 0;; round++) {
        const unsigned gen = g_growGen.load(std::memory_order_acquire);
        const int count = g_overflowCount.load(std::memory_order_acquire);
        for (int i = count - 1; i >= 0; i--) {
            if (void* p = alloc(g_overflows[i].msp))
                return p;
        }
        if (need >= HUGE_REQUEST)
            return hugeAlloc(size, alignment, zero);
        // 1.1.0 heap-mid-map: an 8-64 MiB block gets a mapping of its own before the heaps grow.
        if (round == 0 && need >= MID_REQUEST)
            if (void* p = hugeAlloc(size, alignment, zero, true))
                return p;
        if (round == 2 || !growOverflow(gen, need))
            return nullptr;
    }
}

bool inMainHeap(uintptr_t address) { return address >= g_heapBase && address < g_heapBase + g_heapSize; }

bool ownsPointer(const void* p) {
    const uintptr_t address = reinterpret_cast<uintptr_t>(p);
    if (inMainHeap(address))
        return true;
    const int count = g_overflowCount.load(std::memory_order_acquire);
    for (int i = 0; i < count; i++) {
        if (address >= g_overflows[i].base && address < g_overflows[i].base + g_overflows[i].size)
            return true;
    }
    return false;
}

// Usable size of a block the wrappers handed out.
size_t usableSize(const void* p) {
    const int huge = findHuge(p);
    return huge >= 0 ? hugeUsable(huge, p) : mspace_usable_size(p);
}

// The operation in progress, for error reports (thread-local: allocations happen on any thread).
// initial-exec: the executable's own TLS, so access never goes through __tls_get_addr.
__attribute__((tls_model("initial-exec"))) thread_local const char* t_op = "?";
__attribute__((tls_model("initial-exec"))) thread_local const void* t_caller = nullptr;
int g_errors = 0;

// Per-thread arenas. One locked heap made Dolphin's busy threads (CPU, video, Vulkan submission,
// shader compilers) contend: dlmalloc's spin lock then yields to the kernel, and in Ultimate
// Spider-Man the video thread spent ~9% (likely more) of its time there. Each of those threads
// gets a private dlmalloc arena carved out of the main heap; with FOOTERS every chunk records
// its arena, so free/realloc from any thread return memory to the right one. A full arena falls
// back to the main heap.
constexpr size_t ARENA_SIZE = 8 * MB;
constexpr int MAX_ARENAS = 12;
__attribute__((tls_model("initial-exec"))) thread_local mspace t_arena = nullptr;
std::atomic<int> g_arenaCount{0};
// The calling thread's private arena; with malloc-fast-tls, no thread_local read while none exists.
inline mspace threadArena() {
    if (g_mallocFastTls && g_arenaCount.load(std::memory_order_relaxed) == 0)
        return nullptr;
    return t_arena;
}
// Arenas of threads that have exited, for the next busy thread (the audio thread is recreated
// every time the in-game menu closes, the shader compilers when their count changes): without
// reuse each restart took a fresh 8 MiB until MAX_ARENAS ran out.
mspace g_freeArenas[MAX_ARENAS];
int g_freeArenaCount = 0;
std::atomic_flag g_freeArenaLock = ATOMIC_FLAG_INIT;
pthread_key_t g_arenaKey;
std::atomic<bool> g_arenaKeyReady{false};

// A spin wait's pause: sched_yield() only gives the core to threads of the same or higher
// priority, so a lower-priority holder could wait forever behind higher-priority spinners (see
// ps4_dlmalloc.c). Every 8th pause sleeps, which lets any thread run.
void backoff(unsigned& pauses) {
    if ((++pauses & 7) == 0) {
        const timespec rest = {0, 50000};
        nanosleep(&rest, nullptr);
    } else {
        sched_yield();
    }
}

void lockFreeArenas() {
    unsigned pauses = 0;
    while (g_freeArenaLock.test_and_set(std::memory_order_acquire))
        backoff(pauses);
}
void unlockFreeArenas() { g_freeArenaLock.clear(std::memory_order_release); }

// Thread exit (pthread key destructor): its arena goes back on the free list. Chunks other
// threads still hold stay valid - FOOTERS returns them to this arena when freed.
void releaseArena(void* arena) {
    if (!arena)
        return;
    lockFreeArenas();
    if (g_freeArenaCount < MAX_ARENAS)
        g_freeArenas[g_freeArenaCount++] = static_cast<mspace>(arena);
    unlockFreeArenas();
}

// Checks the heap's control block before every operation; the first time it is found
// overwritten, logs when (operation number, current and previous caller) and what it now holds.
unsigned long long g_ops = 0;
const char* g_prevOp = "none";
const void* g_prevCaller = nullptr;
bool g_heapBroken = false;

void checkHeap(const char* op, const void* caller) {
    g_ops++;
    if (g_heap && !g_heapBroken && !ps4_heap_ok(g_heap)) {
        g_heapBroken = true;
        heapLog("[dolphin] heap: CONTROL BLOCK OVERWRITTEN, noticed at operation #%llu (%s from elf 0x%llx); "
                "previous operation %s from elf 0x%llx\n",
                g_ops, op, elf(caller), g_prevOp, elf(g_prevCaller));
        const auto* words = reinterpret_cast<const unsigned long long*>(g_heapBase);
        for (int i = 0; i < 16; i += 4)
            heapLog("[dolphin] heap:   +0x%02x: %016llx %016llx %016llx %016llx\n", i * 8, words[i], words[i + 1],
                    words[i + 2], words[i + 3]);
        logStack();
    }
    g_prevOp = op;
    g_prevCaller = caller;
}

// The per-call debugging, only with heap-check (see g_heapCheck).
__attribute__((noinline)) void debugEnter(const char* op, const void* caller) {
    t_op = op;
    t_caller = caller;
    checkHeap(op, caller);
}
#define HEAP_DEBUG_ENTER(op, caller)                                                               \
    do {                                                                                           \
        if (__builtin_expect(g_heapCheck, 0))                                                      \
            debugEnter(op, caller);                                                                \
    } while (0)

// 0.8.2 heap-census (agent N; opt-in flag file /data/switch-emu/heap-census): what holds the app
// heap. Metroid Dread's heap held ~880 MiB (main 504 + overflow 375) and we could only see the
// totals. With the flag:
//  - live bytes and blocks by size class (12 classes, x4 apart), for every allocation: two relaxed
//    atomic adds per malloc/free;
//  - for blocks of at least 256 KiB (the file may hold another threshold in KiB, 4 or more): the
//    allocating call site. No frame pointers in release builds, so the "site" is the first 8
//    return addresses found on the stack (words that point into the eboot right after a call
//    instruction - the real callers plus some stale ones; the same path gives the same set).
//    One kernel call (stack mapping) + a scan of at most 3 KiB of stack per such block.
//  - every 30 s (yuzu.cpp, after the "heap:" line) and at the first failed allocation: lines
//    "heap-census: ..." with the classes and the top 20 sites by live bytes (with the change
//    since the previous dump). Symbolize the elf addresses with llvm-symbolizer.
// No deadlock inside malloc: the only lock (a spin flag) guards a few table writes, nothing in it
// allocates or calls the kernel; a thread that can't get it within ~64 pauses skips the record
// (counted as "dropped"). Its tables (~1.6 MiB) come straight from the main heap at boot, only
// with the flag. Off: one predictable branch per malloc/free.
bool g_census = false;
size_t g_censusMin = 256 * 1024;
uintptr_t g_censusTextEnd = 0;  // end of the readable code from __text_start (0: no callers)
constexpr int CENSUS_CLASSES = 12;  // <64 B, <256, <1K, <4K, <16K, <64K, <256K, <1M, <4M, <16M, <64M, more
std::atomic<long long> g_classBytes[CENSUS_CLASSES];
std::atomic<long long> g_classCount[CENSUS_CLASSES];
constexpr int CENSUS_FRAMES = 8;
constexpr int CENSUS_SITES = 2048;   // power of two; slot 0 = "other" (table full)
constexpr int CENSUS_PTRS = 65536;   // power of two; live tracked blocks
struct CensusSite {
    uint64_t hash;  // 0 = empty
    uint32_t pc[CENSUS_FRAMES];
    long long live, peak, last;
    long long blocks;
    unsigned long long allocs;
};
struct CensusPtr {
    uintptr_t p;  // 0 = empty
    size_t size;
    int site;
};
CensusSite* g_sites = nullptr;
CensusPtr* g_ptrs = nullptr;
int g_ptrCount = 0;                       // under g_censusLock
long long g_trackedBytes = 0;             // under g_censusLock
std::atomic_flag g_censusLock = ATOMIC_FLAG_INIT;
std::atomic_flag g_censusDumping = ATOMIC_FLAG_INIT;
std::atomic<unsigned> g_censusDropped{0}, g_censusFull{0}, g_censusUntracked{0};

int censusClass(size_t size) {
    int c = 0;
    size_t limit = 64;
    while (c < CENSUS_CLASSES - 1 && size >= limit) {
        c++;
        limit <<= 2;
    }
    return c;
}

// Is r the return address of a call in the eboot? (as sampler.cpp isCallReturn)
bool censusIsCallReturn(uint64_t r, uintptr_t text) {
    if (r < text + 8 || r >= g_censusTextEnd)
        return false;
    const auto* p = reinterpret_cast<const uint8_t*>(r);
    if (p[-5] == 0xE8) {  // call rel32
        int32_t rel;
        memcpy(&rel, p - 4, sizeof(rel));
        const uint64_t target = r + uint64_t(int64_t(rel));
        return target >= text && target < g_censusTextEnd;
    }
    if (p[-2] == 0xFF && (p[-1] & 0xF8) == 0xD0)  // call reg
        return true;
    if (p[-3] == 0xFF && (p[-2] & 0xF8) == 0x50 && p[-2] != 0x54)  // call [reg+disp8]
        return true;
    if (p[-6] == 0xFF && (p[-5] == 0x15 || ((p[-5] & 0xF8) == 0x90 && p[-5] != 0x94)))  // call [rip/reg+disp32]
        return true;
    return false;
}

__attribute__((noinline)) int censusCallers(uint32_t* out) {
    if (!g_censusTextEnd)
        return 0;
    const uint64_t* stack;
    asm volatile("mov %%rsp, %0" : "=r"(stack));
    // Only as far as the stack's mapping goes (a thread near the top of its stack, see logStack).
    int words = 384;
    void* map_start = nullptr;
    void* map_end = nullptr;
    uint32_t prot = 0;
    const uint64_t sp = reinterpret_cast<uint64_t>(stack);
    if (sceKernelQueryMemoryProtection(const_cast<uint64_t*>(stack), &map_start, &map_end, &prot) != 0 ||
        reinterpret_cast<uint64_t>(map_end) <= sp)
        return 0;
    const uint64_t avail = (reinterpret_cast<uint64_t>(map_end) - sp) / 8;
    if (avail < uint64_t(words))
        words = int(avail);
    const uintptr_t text = reinterpret_cast<uintptr_t>(__text_start);
    int k = 0;
    for (int i = 0; i < words && k < CENSUS_FRAMES; i++) {
        if (censusIsCallReturn(stack[i], text))
            out[k++] = uint32_t(stack[i] - text);
    }
    return k;
}

bool censusLock() {
    unsigned pauses = 0;
    while (g_censusLock.test_and_set(std::memory_order_acquire)) {
        if (pauses >= 64)
            return false;
        backoff(pauses);
    }
    return true;
}
void censusUnlock() { g_censusLock.clear(std::memory_order_release); }

inline unsigned censusPtrSlot(uintptr_t p) {
    return unsigned(((p >> 4) * 0x9E3779B97F4A7C15ull) >> 48) & (CENSUS_PTRS - 1);
}

// Under the lock.
int censusSite(const uint32_t* pc) {
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < CENSUS_FRAMES; i++)
        h = (h ^ pc[i]) * 1099511628211ull;
    h |= 1;
    unsigned slot = unsigned(h >> 20) & (CENSUS_SITES - 1);
    for (int probe = 0; probe < 64; probe++, slot = (slot + 1) & (CENSUS_SITES - 1)) {
        if (slot == 0)
            continue;
        CensusSite& s = g_sites[slot];
        if (s.hash == h && memcmp(s.pc, pc, sizeof(s.pc)) == 0)
            return int(slot);
        if (s.hash == 0) {
            s.hash = h;
            memcpy(s.pc, pc, sizeof(s.pc));
            return int(slot);
        }
    }
    return 0;
}

// Under the lock: the block at slot i is gone (backward-shift deletion, no tombstones).
void censusErase(unsigned i) {
    CensusPtr& e = g_ptrs[i];
    CensusSite& s = g_sites[e.site];
    s.live -= static_cast<long long>(e.size);
    s.blocks--;
    g_trackedBytes -= static_cast<long long>(e.size);
    g_ptrCount--;
    unsigned j = i;
    for (;;) {
        j = (j + 1) & (CENSUS_PTRS - 1);
        if (g_ptrs[j].p == 0)
            break;
        const unsigned k = censusPtrSlot(g_ptrs[j].p);
        const bool stays = i <= j ? (i < k && k <= j) : (i < k || k <= j);
        if (stays)
            continue;
        g_ptrs[i] = g_ptrs[j];
        i = j;
    }
    g_ptrs[i].p = 0;
}

__attribute__((noinline)) void censusNote(const void* ptr, size_t size, long long sign) {
    const int c = censusClass(size);
    g_classBytes[c].fetch_add(sign * static_cast<long long>(size), std::memory_order_relaxed);
    g_classCount[c].fetch_add(sign, std::memory_order_relaxed);
    if (size < g_censusMin || !g_ptrs)
        return;
    const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    uint32_t pc[CENSUS_FRAMES] = {};
    if (sign > 0)
        censusCallers(pc);
    if (!censusLock()) {
        g_censusDropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    unsigned i = censusPtrSlot(p);
    while (g_ptrs[i].p != 0 && g_ptrs[i].p != p)
        i = (i + 1) & (CENSUS_PTRS - 1);
    if (g_ptrs[i].p == p) {
        // A free; or an allocation whose free was dropped: forget the stale block first.
        censusErase(i);
        if (sign < 0) {
            censusUnlock();
            return;
        }
        i = censusPtrSlot(p);
        while (g_ptrs[i].p != 0)
            i = (i + 1) & (CENSUS_PTRS - 1);
    } else if (sign < 0) {
        censusUnlock();
        g_censusUntracked.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (g_ptrCount >= CENSUS_PTRS * 3 / 4) {
        censusUnlock();
        g_censusFull.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const int site = censusSite(pc);
    g_ptrs[i] = CensusPtr{p, size, site};
    g_ptrCount++;
    g_trackedBytes += static_cast<long long>(size);
    CensusSite& s = g_sites[site];
    s.live += static_cast<long long>(size);
    s.blocks++;
    s.allocs++;
    if (s.live > s.peak)
        s.peak = s.live;
    censusUnlock();
}

// Called from getHeap() once the main heap exists (before any allocation is handed out).
void censusInit() {
    struct stat st;
    if (stat("/data/switch-emu/heap-census", &st) != 0)
        return;
    // Optional threshold in KiB in the file.
    if (st.st_size > 0) {
        const int fd = open("/data/switch-emu/heap-census", O_RDONLY);
        if (fd >= 0) {
            char buf[16] = {};
            const ssize_t got = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (got > 0) {
                const long kib = strtol(buf, nullptr, 10);
                if (kib >= 4 && kib <= 1024 * 1024)
                    g_censusMin = size_t(kib) * 1024;
            }
        }
    }
    g_sites = static_cast<CensusSite*>(mspace_calloc(g_heap, CENSUS_SITES, sizeof(CensusSite)));
    g_ptrs = static_cast<CensusPtr*>(mspace_calloc(g_heap, CENSUS_PTRS, sizeof(CensusPtr)));
    if (!g_sites || !g_ptrs) {
        g_ptrs = nullptr;  // classes only
    }
    // The readable code from __text_start, mapping by mapping (as sampler.cpp).
    const uintptr_t text = reinterpret_cast<uintptr_t>(__text_start);
    uintptr_t at = text, end = 0;
    while (at < text + 0x4000000) {
        void* map_start = nullptr;
        void* map_end = nullptr;
        uint32_t prot = 0;
        if (sceKernelQueryMemoryProtection(reinterpret_cast<void*>(at), &map_start, &map_end, &prot) != 0 ||
            (prot & 1) == 0 || reinterpret_cast<uintptr_t>(map_start) > at)
            break;
        end = reinterpret_cast<uintptr_t>(map_end);
        at = end;
    }
    g_censusTextEnd = end > text + 0x1000 ? end : 0;
    g_census = true;
    heapLog("[dolphin] heap: 0.8.2 heap-census on: size classes for every block, call sites for blocks of %zu KiB "
            "or more (%s), report every 30 s\n",
            g_censusMin / 1024,
            !g_ptrs ? "OFF: no memory for the tables"
                    : g_censusTextEnd ? "callers on" : "code not readable: no callers");
}

void censusTrace(const char* line) {
    sceKernelDebugOutText(0, line);
    if (ps4_boot_trace)
        ps4_boot_trace(line);
}

std::atomic<unsigned> g_allocFailures{0}; // 0.7.0 (agent C): for the out-of-memory screen

void reportFailure(const char* what, size_t size, const void* caller) {
    // 0.8.2 heap-census: what held the heap when it first ran out.
    if (g_allocFailures.fetch_add(1, std::memory_order_relaxed) == 0 && g_census)
        ps4_heap_census_dump("allocation failed");
    if (g_errors++ < 8) {
        heapLog("[dolphin] heap: %s(%zu) failed, caller elf 0x%llx\n", what, size, elf(caller));
        logStack();
    }
}

struct ThreadDtor {
    void (*dtor)(void*);
    void* obj;
    ThreadDtor* next;
};
pthread_key_t g_threadDtorKey;
pthread_once_t g_threadDtorOnce = PTHREAD_ONCE_INIT;

void runThreadDtors(void* p) {
    auto* head = static_cast<ThreadDtor*>(p);
    while (head) {
        ThreadDtor* next = head->next;
        head->dtor(head->obj);
        free(head);
        head = next;
    }
}

void createThreadDtorKey() { pthread_key_create(&g_threadDtorKey, runThreadDtors); }

// Bytes handed out by the wrappers, by heap: what the main heap and the overflow heap (direct
// memory, shared with the GPU and the emulated DRAM) actually hold. Two atomic adds per call.
std::atomic<long long> g_main_used{0}, g_overflow_used{0};
void account(const void* p, long long sign) {
    if (!p)
        return;
    const size_t usable = usableSize(p);
    if (__builtin_expect(g_census, 0))
        censusNote(p, usable, sign);
    const long long size = sign * static_cast<long long>(usable);
    // Everything the wrappers hand out is from the main heap, an overflow heap or a huge block.
    if (inMainHeap(reinterpret_cast<uintptr_t>(p)))
        g_main_used.fetch_add(size, std::memory_order_relaxed);
    else
        g_overflow_used.fetch_add(size, std::memory_order_relaxed);
}

// 1.1.0 jit-arena (agent AO; default on, /data/switch-emu/jit-arena-off turns it off): a small-block
// cache per thread, used only while that thread's JIT compiles a block. dynarmic calls
// ps4_heap_jit_scope(1/0) around translate + optimise + emit (a64/a32_interface.cpp GetBlock). TotK's
// open world spends ~40% of the time in compile storms, and there malloc/free plus the contended
// dlmalloc spin lock (sched_yield system calls) were ~15-20% of the compile time: Xbyak's forward-jump
// label nodes (opJmp / LabelManager::define_inner), the std::function of every memory access's slow
// path (EmitMemoryRead/Write, EmitVAddrLookup), the EmitContext vectors, IR::Block::Reset. Those are
// freed and allocated again for every block, from the three core threads and the GPU thread at once.
// Inside the scope a free of a block up to JC_CLASSES * 16 bytes puts it on this thread's list for its
// usable size, and a malloc of that size class takes one back without touching dlmalloc. A cached block
// is an ordinary dlmalloc chunk that simply stays allocated (and counted in account(), as it was) while
// it waits, so it is exactly a block malloc could have returned; free, realloc and usable_size work on
// it as on any other, from any thread. Outside the scope nothing changes. At most JC_MAX_BYTES per
// thread; given back at thread exit. Off with heap-check (that wants every call checked).
constexpr size_t JC_GRAIN = 16;
constexpr size_t JC_CLASSES = 64;  // usable sizes 16 .. 1024 bytes
constexpr unsigned JC_MAX_PER_CLASS = 256;
constexpr size_t JC_MAX_BYTES = 256 * 1024;
struct JitCache {
    void* head[JC_CLASSES + 1];
    unsigned count[JC_CLASSES + 1];
    size_t bytes;
    unsigned long long hits, misses;
    bool reported;
};
// The cache while this thread is inside a compile scope, else null (one TLS read in malloc/free).
__attribute__((tls_model("initial-exec"))) thread_local JitCache* t_jitActive = nullptr;
__attribute__((tls_model("initial-exec"))) thread_local JitCache* t_jitCache = nullptr;
__attribute__((tls_model("initial-exec"))) thread_local int t_jitDepth = 0;
std::atomic<int> g_jitArena{-1};  // -1 not read yet, 0 off, 1 on

bool jitArenaOn() {
    int on = g_jitArena.load(std::memory_order_acquire);
    if (on >= 0)
        return on != 0;
    struct stat st;
    const bool off = stat("/data/switch-emu/jit-arena-off", &st) == 0;
    on = (!off && !g_heapCheck) ? 1 : 0;
    int expected = -1;
    if (g_jitArena.compare_exchange_strong(expected, on, std::memory_order_acq_rel))
        heapLog("[dolphin] heap: 1.1.0 jit-arena %s\n",
                on ? "on (small-block cache per thread while the JIT compiles; flag file jit-arena-off)"
                   : off ? "off (flag file jit-arena-off)" : "off (heap-check)");
    return g_jitArena.load(std::memory_order_acquire) != 0;
}

inline void* jitCachePop(JitCache* jc, size_t size) {
    const size_t c = size == 0 ? 1 : (size + JC_GRAIN - 1) / JC_GRAIN;
    if (c > JC_CLASSES)
        return nullptr;
    void* const p = jc->head[c];
    if (!p) {
        jc->misses++;
        return nullptr;
    }
    jc->head[c] = *static_cast<void**>(p);
    jc->count[c]--;
    jc->bytes -= c * JC_GRAIN;
    jc->hits++;
    return p;
}

// ptr is a live block of one of the heaps (the caller checked).
inline bool jitCachePush(JitCache* jc, void* ptr) {
    const size_t c = mspace_usable_size(ptr) / JC_GRAIN;  // serves requests up to c * 16 bytes
    if (c == 0 || c > JC_CLASSES || jc->count[c] >= JC_MAX_PER_CLASS || jc->bytes + c * JC_GRAIN > JC_MAX_BYTES)
        return false;
    *static_cast<void**>(ptr) = jc->head[c];
    jc->head[c] = ptr;
    jc->count[c]++;
    jc->bytes += c * JC_GRAIN;
    return true;
}

}  // namespace

extern "C" void __wrap_free(void* ptr);  // below
extern "C" void* __wrap_calloc(size_t nelem, size_t size);

namespace {

// Thread exit (__cxa_thread_atexit_impl): the cached blocks go back to dlmalloc.
void jitCacheRelease(void* p) {
    auto* jc = static_cast<JitCache*>(p);
    t_jitActive = nullptr;
    t_jitCache = nullptr;
    for (size_t c = 0; c <= JC_CLASSES; c++) {
        while (void* b = jc->head[c]) {
            jc->head[c] = *static_cast<void**>(b);
            __wrap_free(b);
        }
    }
    __wrap_free(jc);
}

}  // namespace

extern "C" {

// dlmalloc found a corrupted heap (corruption = 1) or was asked to free/realloc something it
// didn't allocate (corruption = 0).
void ps4_heap_error(void* msp, void* chunk, int corruption) {
    heapLog("[dolphin] heap: %s during %s from elf 0x%llx (chunk %p)\n",
            corruption ? "CORRUPTION DETECTED" : "invalid pointer",
            g_heapCheck ? t_op : "? (create /data/switch-emu/heap-check to record it)", elf(t_caller), chunk);
    logStack();
    if (corruption)
        abort();
}

// 0.7.0 (agent C): allocations the heaps refused so far (error_screen.cpp: a crash after one is
// reported as running out of memory). Signal-safe (an atomic load).
unsigned ps4_heap_failures() {
    return g_allocFailures.load(std::memory_order_relaxed);
}

// 0.8.2 vma-trim (agent M): times the heap was short of direct memory (see g_heapShort).
unsigned ps4_heap_short_count() {
    return g_heapShort.load(std::memory_order_relaxed);
}

// 0.8.2 heap-trim (agent O; see MAX_PIECES): gives the free ends of the overflow heaps back to the
// kernel. urgent = 1: the GPU could not get memory (keeps 2 MiB per heap, waits for the growth
// lock, always logs); 0: periodic (keeps 16 MiB per heap, gives back >= 8 MiB pieces, at most every
// 5 s, not within 30 s of any growth, skipped if the growth lock is busy, a line at most every
// 30 s). Any thread; takes g_growLock, then each heap's own lock briefly. Returns bytes given back.
unsigned long long ps4_heap_trim(int urgent) {
    if (t_growing)
        return 0;
    if (urgent) {
        lockGrowth();
    } else if (g_growLock.test_and_set(std::memory_order_acquire)) {
        return 0;
    }
    if (g_trimFlag < 0) {
        struct stat st;
        g_trimFlag = stat("/data/switch-emu/heap-trim-off", &st) == 0 ? 0 : 1;
        g_trimPeriodicFlag = g_trimFlag && stat("/data/switch-emu/heap-trim-periodic-off", &st) != 0 ? 1 : 0;
        heapLog("[dolphin] heap: 0.8.2 heap-trim %s, periodic %s (off: heap-trim-off, heap-trim-periodic-off): "
                "free ends of overflow heaps back to the kernel when the GPU is short / direct memory low\n",
                g_trimFlag ? "on" : "off", g_trimPeriodicFlag ? "on" : "off");
    }
    const long long now = nowMs();
    static long long lastPeriodic = 0, lastLog = 0;
    static unsigned long long sinceLogBytes = 0, sinceLogRuns = 0;
    // 1.1.0 heap-trim-short (agent AP; default on, /data/switch-emu/heap-trim-short-off turns it off):
    // while the largest free block of direct memory is under 256 MiB, the periodic trim keeps 16 MiB
    // free only in the newest heap (the one new blocks try first) and 2 MiB in the others, gives back
    // pieces from 2 MiB, and waits 10 s after growth instead of 30. TotK dev6 had 9-10 small overflow
    // heaps: 16 MiB kept in each held up to ~150 MiB. Not within 60 s of a regrow (no trim/regrow
    // cycle: a regrow means the heaps really wanted that memory back).
    static int shortFlag = -1;  // under g_growLock
    if (shortFlag < 0 && g_trimFlag) {
        struct stat st;
        shortFlag = stat("/data/switch-emu/heap-trim-short-off", &st) == 0 ? 0 : 1;
        heapLog("[dolphin] heap: 1.1.0 heap-trim-short %s\n",
                shortFlag ? "on (default; off: heap-trim-short-off): below 256 MiB in the largest free block the "
                            "periodic trim keeps 2 MiB in older heaps, 16 in the newest"
                          : "off (heap-trim-short-off)");
    }
    bool shortMode = false;
    if (!urgent && shortFlag > 0 && g_trimFlag && !g_trimBroken && g_trimPeriodicFlag && now - lastPeriodic >= 5000 &&
        now - g_lastGrowMs >= 10000 && now - g_lastRegrowMs >= 60000) {
        size_t largest = 0;
        freeDirectMemory(&largest);
        shortMode = largest < 256 * MB;
    }
    if (!g_trimFlag || g_trimBroken || (!urgent && !g_trimPeriodicFlag) ||
        (!urgent && (now - lastPeriodic < 5000 || (!shortMode && now - g_lastGrowMs < 30000)))) {
        unlockGrowth();
        return 0;
    }
    if (!urgent)
        lastPeriodic = now;
    t_growing = true;
    const int count = g_overflowCount.load(std::memory_order_relaxed);
    const size_t keep = urgent ? 2 * MB : 16 * MB;
    const size_t minRelease = urgent || shortMode ? DMEM_GRANULE : 8 * MB;
    size_t given = 0;
    int heaps = 0;
    for (int i = count - 1; i >= 0; i--) {
        const size_t keepHere = shortMode && i != count - 1 ? 2 * MB : keep;
        if (const size_t g = trimHeapLocked(i, keepHere, minRelease)) {
            given += g;
            heaps++;
        }
    }
    if (given) {
        g_trimRuns++;
        g_trimBytes += given;
        sinceLogRuns++;
        sinceLogBytes += given;
    }
    if (urgent || (given && (lastLog == 0 || now - lastLog >= 30000))) {
        size_t largest = 0;
        const size_t total = freeDirectMemory(&largest);
        // Two lines: heapLog cuts at 255 characters.
        heapLog("[dolphin] heap: 0.8.2 heap-trim (%s%s): gave back %zu MiB from %d heaps (%llu runs %llu MiB since the "
                "last line); overflow heaps %zu MiB mapped, %lld MiB in use\n",
                urgent ? "GPU short" : "periodic", shortMode ? ", 1.1.0 short" : "", given / MB, heaps, sinceLogRuns, sinceLogBytes / MB,
                g_overflowTotal.load(std::memory_order_relaxed) / MB,
                g_overflow_used.load(std::memory_order_relaxed) / (long long)MB);
        heapLog("[dolphin] heap: 0.8.2 heap-trim: direct memory free %zu MiB, largest %zu; credit %zu MiB, "
                "low-reserve %zu/%zu, last-resort %zu/%zu MiB; so far %llu runs %llu MiB, %llu regrows %llu MiB\n",
                total / MB, largest / MB, g_trimCredit / MB, g_lowReserveTaken / MB, LOW_RESERVE_BUDGET / MB,
                g_lastResortTaken / MB, LAST_RESORT_BUDGET / MB, g_trimRuns, g_trimBytes / MB, g_regrowCount,
                g_regrowBytes / MB);
        lastLog = now;
        sinceLogRuns = sinceLogBytes = 0;
    }
    t_growing = false;
    unlockGrowth();
    return given;
}

// 1.1.0 dmem-top (see allocDirectTop): direct memory for a long-lived block, placed as high as it
// fits (common/host_memory.cpp DRAM chunks, common/sparse_large_vector.cpp). Same arguments and
// result as sceKernelAllocateDirectMemory(0, total, len, align, type, phys_out). Signal-safe.
int32_t ps4_dmem_alloc_top(size_t len, size_t align, int32_t type, off_t* phys_out) {
    return allocDirectTop(len, align, type, phys_out);
}

// 1.1.0 dmem-top / heap-mid-map report (yuzu.cpp, every 30 s): what was placed where, and the free
// blocks with their offsets - with the policy working, the largest one sits between the GPU's
// memory (bottom) and the DRAM / heaps (top). Two lines (heapLog cuts at 255 characters).
void ps4_dmem_top_report(const char* why) {
    struct Span {
        off_t start, end;
    };
    struct Free {
        off_t at;
        size_t size;
    };
    Span spans[32];
    Free best[4] = {};
    int depth = 0, blocks = 0;
    size_t total = 0;
    spans[depth++] = Span{0, static_cast<off_t>(sceKernelGetDirectMemorySize())};
    for (int calls = 0; depth > 0 && calls < 64; calls++) {
        const Span s = spans[--depth];
        if (s.end - s.start < static_cast<off_t>(DMEM_GRANULE))
            continue;
        off_t at = 0;
        size_t size = 0;
        if (sceKernelAvailableDirectMemorySize(s.start, s.end, DMEM_GRANULE, &at, &size) != 0 || size == 0)
            continue;
        if (at < s.start || at + static_cast<off_t>(size) > s.end)
            break;
        total += size;
        blocks++;
        for (int i = 0; i < 4; i++) {
            if (size > best[i].size) {
                for (int j = 3; j > i; j--)
                    best[j] = best[j - 1];
                best[i] = Free{at, size};
                break;
            }
        }
        if (depth + 2 <= 32) {
            spans[depth++] = Span{s.start, at};
            spans[depth++] = Span{at + static_cast<off_t>(size), s.end};
        }
    }
    const long long lowest = g_topLowest.load(std::memory_order_relaxed);
    heapLog("[dolphin] heap: 1.1.0 dmem-top (%s): %s; %llu blocks %llu MiB placed from the top (lowest at %lld MiB), "
            "%llu kernel calls, %llu bottom-first (off/none fit)%s\n",
            why ? why : "", g_topOn.load(std::memory_order_relaxed) > 0 ? "on" : "off",
            g_topPlaced.load(std::memory_order_relaxed), g_topBytes.load(std::memory_order_relaxed) / MB,
            lowest < 0 ? -1ll : static_cast<long long>(lowest / static_cast<off_t>(MB)),
            g_topCalls.load(std::memory_order_relaxed), g_topFallbacks.load(std::memory_order_relaxed),
            g_topError.load(std::memory_order_relaxed) ? " - kernel refused a band, policy stopped" : "");
    heapLog("[dolphin] heap: 1.1.0 dmem-top: free %zu MiB in %d blocks; largest at MiB %lld+%zu, %lld+%zu, %lld+%zu, "
            "%lld+%zu; heap-mid-map %llu maps %llu MiB, %d live %zu MiB, %llu refused\n",
            total / MB, blocks, static_cast<long long>(best[0].at / static_cast<off_t>(MB)), best[0].size / MB,
            static_cast<long long>(best[1].at / static_cast<off_t>(MB)), best[1].size / MB,
            static_cast<long long>(best[2].at / static_cast<off_t>(MB)), best[2].size / MB,
            static_cast<long long>(best[3].at / static_cast<off_t>(MB)), best[3].size / MB,
            g_midMaps.load(std::memory_order_relaxed), g_midBytes.load(std::memory_order_relaxed) / MB,
            g_midLive.load(std::memory_order_relaxed), g_midTotal.load(std::memory_order_relaxed) / MB,
            g_midRefused.load(std::memory_order_relaxed));
}

// How full the app's heaps are, in bytes (see account()).
void ps4_heap_usage(unsigned long long* main_used, unsigned long long* main_size, unsigned long long* overflow_used,
                    unsigned long long* overflow_size) {
    *main_used = static_cast<unsigned long long>(g_main_used.load(std::memory_order_relaxed));
    *main_size = g_heapSize;
    *overflow_used = static_cast<unsigned long long>(g_overflow_used.load(std::memory_order_relaxed));
    // All overflow heaps and huge blocks.
    *overflow_size = g_overflowTotal.load(std::memory_order_relaxed) + g_hugeTotal.load(std::memory_order_relaxed);
}

// 0.8.2 heap-census (agent N): the report, see censusInit. Any thread (yuzu.cpp every 30 s, the
// first failed allocation); one at a time; trace lines are written outside the census lock.
void ps4_heap_census_dump(const char* why) {
    if (!g_census || g_censusDumping.test_and_set(std::memory_order_acquire))
        return;
    constexpr int TOP = 20;
    struct Top {
        long long live, peak, delta, blocks;
        unsigned long long allocs;
        uint32_t pc[CENSUS_FRAMES];
    };
    static Top top[TOP];  // only the dumping thread touches it (g_censusDumping)
    int n = 0, sites = 0, blocks = 0;
    long long tracked = 0;
    bool locked = false;
    for (int tries = 0; g_ptrs && tries < 100 && !(locked = censusLock()); tries++) {
    }
    if (locked) {
        for (int i = 0; i < CENSUS_SITES; i++) {
            CensusSite& s = g_sites[i];
            if (s.hash == 0 && s.allocs == 0)
                continue;
            sites++;
            const long long delta = s.live - s.last;
            s.last = s.live;
            if (s.live <= 0 && delta == 0)
                continue;
            // Keep the TOP largest by live bytes (insertion, largest first).
            int at = n < TOP ? n : TOP;
            while (at > 0 && top[at - 1].live < s.live)
                at--;
            if (at >= TOP)
                continue;
            const int last = n < TOP ? n : TOP - 1;
            for (int k = last; k > at; k--)
                top[k] = top[k - 1];
            top[at] = Top{s.live, s.peak, delta, s.blocks, s.allocs, {}};
            memcpy(top[at].pc, s.pc, sizeof(s.pc));
            if (n < TOP)
                n++;
        }
        tracked = g_trackedBytes;
        blocks = g_ptrCount;
        censusUnlock();
    }
    static const char* const kClass[CENSUS_CLASSES] = {"<64B", "<256B", "<1K", "<4K", "<16K", "<64K",
                                                       "<256K", "<1M", "<4M", "<16M", "<64M", ">=64M"};
    char line[1900];
    int len = snprintf(line, sizeof(line), "heap-census (%s): live MiB/blocks by size:", why ? why : "");
    for (int c = 0; c < CENSUS_CLASSES && len < int(sizeof(line)); c++)
        len += snprintf(line + len, sizeof(line) - len, " %s %.1f/%lld", kClass[c],
                        double(g_classBytes[c].load(std::memory_order_relaxed)) / double(MB),
                        g_classCount[c].load(std::memory_order_relaxed));
    if (len < int(sizeof(line)))
        snprintf(line + len, sizeof(line) - len,
                 "; sites (blocks >= %zu KiB): %.1f MiB in %d blocks, %d sites%s; dropped %u, table full %u, "
                 "untracked frees %u\n",
                 g_censusMin / 1024, double(tracked) / double(MB), blocks, sites,
                 g_ptrs ? (locked ? "" : " (busy, not read)") : " (no tables)",
                 g_censusDropped.load(std::memory_order_relaxed), g_censusFull.load(std::memory_order_relaxed),
                 g_censusUntracked.load(std::memory_order_relaxed));
    censusTrace(line);
    // Four sites per line (each trace line costs ~25 ms of kernel-log copy).
    for (int i = 0; i < n; i += 4) {
        len = snprintf(line, sizeof(line), "heap-census: top");
        for (int k = i; k < n && k < i + 4 && len < int(sizeof(line)); k++) {
            const Top& t = top[k];
            len += snprintf(line + len, sizeof(line) - len, " #%d %.1f MiB (%+.1f) %lld blk peak %.1f %llu allocs at",
                            k + 1, double(t.live) / double(MB), double(t.delta) / double(MB), t.blocks,
                            double(t.peak) / double(MB), t.allocs);
            for (int f = 0; f < CENSUS_FRAMES && t.pc[f] && len < int(sizeof(line)); f++)
                len += snprintf(line + len, sizeof(line) - len, " 0x%x", t.pc[f]);
            if (len < int(sizeof(line)))
                len += snprintf(line + len, sizeof(line) - len, ";");
        }
        if (len < int(sizeof(line)) - 1) {
            line[len] = '\n';
            line[len + 1] = 0;
        }
        censusTrace(line);
    }
    g_censusDumping.clear(std::memory_order_release);
}

void* __wrap_malloc(size_t size) {
    // 1.1.0 jit-arena: inside a JIT compile scope, a block this thread freed there (see JitCache).
    if (JitCache* const jc = t_jitActive) {
        if (void* const cached = jitCachePop(jc, size))
            return cached;
    }
    const void* const caller = __builtin_return_address(0);
    HEAP_DEBUG_ENTER("malloc", caller);
    mspace const arena = threadArena();
    void* p = arena ? mspace_malloc(arena, size) : nullptr;
    if (!p)
        p = mspace_malloc(getHeap(), size);
    if (!p)
        p = fromOverflow(size, 0, false, [size](mspace m) { return mspace_malloc(m, size); });
    if (!p)
        reportFailure("malloc", size, caller);
    account(p, 1);
    return p;
}

void __wrap_free(void* ptr) {
    if (!ptr)
        return;
    const void* const caller = __builtin_return_address(0);
    HEAP_DEBUG_ENTER("free", caller);
    if (const int huge = findHuge(ptr); huge >= 0) {
        account(ptr, -1);
        hugeFree(huge);
        return;
    }
    if (!ownsPointer(ptr)) {
        if (g_errors++ < 8) {
            heapLog("[dolphin] heap: free(%p) of memory not from this heap, caller elf 0x%llx (ignored)\n", ptr,
                    elf(caller));
            logStack();
        }
        return;
    }
    // 1.1.0 jit-arena: inside a JIT compile scope, small blocks wait for this thread's next malloc.
    if (JitCache* const jc = t_jitActive; jc && jitCachePush(jc, ptr))
        return;
    account(ptr, -1);
    mspace_free(getHeap(), ptr);
}

void* __wrap_calloc(size_t nelem, size_t size) {
    const void* const caller = __builtin_return_address(0);
    HEAP_DEBUG_ENTER("calloc", caller);
    mspace const arena = threadArena();
    void* p = arena ? mspace_calloc(arena, nelem, size) : nullptr;
    if (!p)
        p = mspace_calloc(getHeap(), nelem, size);
    if (!p) {
        size_t total = 0;
        if (__builtin_mul_overflow(nelem, size, &total))
            total = SIZE_MAX;
        p = fromOverflow(total, 0, true, [nelem, size](mspace m) { return mspace_calloc(m, nelem, size); });
    }
    if (!p)
        reportFailure("calloc", nelem * size, caller);
    account(p, 1);
    return p;
}

void* __wrap_realloc(void* ptr, size_t size) {
    const void* const caller = __builtin_return_address(0);
    HEAP_DEBUG_ENTER("realloc", caller);
    if (const int huge = ptr ? findHuge(ptr) : -1; huge >= 0) {
        // A huge block (its own mapping): keep it if it is big enough, else move it.
        const size_t old_size = hugeUsable(huge, ptr);
        if (size == 0) {
            account(ptr, -1);
            hugeFree(huge);
            return nullptr;
        }
        if (size <= old_size)
            return ptr;
        void* p = __wrap_malloc(size);
        if (!p)
            return nullptr;
        memcpy(p, ptr, old_size);
        account(ptr, -1);
        hugeFree(huge);
        return p;
    }
    if (ptr && !ownsPointer(ptr)) {
        heapLog("[dolphin] heap: realloc(%p) of memory not from this heap, caller elf 0x%llx\n", ptr,
                elf(caller));
        logStack();
        return nullptr;
    }
    if (ptr && size == 0) {
        account(ptr, -1);
        mspace_free(getHeap(), ptr);
        return nullptr;
    }
    account(ptr, -1); // added back below (or, if the realloc fails, the old block still is)
    // With FOOTERS this grows the chunk inside the arena it came from (the mspace argument is
    // only used for new allocations); when that arena is full, move it to this thread's.
    void* p = ptr ? mspace_realloc(getHeap(), ptr, size) : nullptr;
    if (!p) {
        {
            mspace const arena = threadArena();
            p = arena ? mspace_malloc(arena, size) : nullptr;
        }
        if (!p)
            p = mspace_malloc(getHeap(), size);
        if (!p)
            p = fromOverflow(size, 0, false, [size](mspace m) { return mspace_malloc(m, size); });
        if (p && ptr) {
            const size_t old_size = mspace_usable_size(ptr);
            memcpy(p, ptr, old_size < size ? old_size : size);
            mspace_free(getHeap(), ptr);
        }
    }
    if (!p) {
        reportFailure("realloc", size, caller);
        account(ptr, 1);
    }
    account(p, 1);
    return p;
}

void* __wrap_memalign(size_t alignment, size_t size) {
    const void* const caller = __builtin_return_address(0);
    HEAP_DEBUG_ENTER("memalign", caller);
    mspace const arena = threadArena();
    void* p = arena ? mspace_memalign(arena, alignment, size) : nullptr;
    if (!p)
        p = mspace_memalign(getHeap(), alignment, size);
    if (!p)
        p = fromOverflow(size, alignment, false,
                         [alignment, size](mspace m) { return mspace_memalign(m, alignment, size); });
    if (!p)
        reportFailure("memalign", size, caller);
    account(p, 1);
    return p;
}

// Gives the calling thread a private arena if it is one of Dolphin's busy threads (called when
// a thread names itself: Common::SetCurrentThreadName -> ps4_watch_thread).
void ps4_heap_private_arena(const char* name) {
    static const char* const busy[] = {"CPU thread", "CPU-GPU thread", "Video thread",
                                       "VK submission thread", "AsyncShaderCompiler Worker",
                                       "DVD thread", "Audio thread - PS4"};
    if (t_arena || !name || !getHeap())
        return;
    bool wanted = false;
    for (const char* b : busy)
        wanted |= strcmp(name, b) == 0;
    if (!wanted)
        return;
    if (!g_arenaKeyReady.load(std::memory_order_acquire)) {
        static std::atomic_flag s_creating = ATOMIC_FLAG_INIT;
        if (!s_creating.test_and_set()) {
            pthread_key_create(&g_arenaKey, releaseArena);
            g_arenaKeyReady.store(true, std::memory_order_release);
        }
        unsigned pauses = 0;
        while (!g_arenaKeyReady.load(std::memory_order_acquire))
            backoff(pauses);
    }
    // An exited thread's arena first.
    lockFreeArenas();
    if (g_freeArenaCount > 0)
        t_arena = g_freeArenas[--g_freeArenaCount];
    unlockFreeArenas();
    if (t_arena) {
        pthread_setspecific(g_arenaKey, t_arena);
        heapLog("[dolphin] heap: reused arena for '%s'\n", name);
        return;
    }
    if (g_arenaCount.fetch_add(1) >= MAX_ARENAS)
        return;
    void* block = mspace_malloc(getHeap(), ARENA_SIZE);
    if (!block)
        return;
    t_arena = create_mspace_with_base(block, ARENA_SIZE, 1);
    if (t_arena)
        pthread_setspecific(g_arenaKey, t_arena);
    heapLog("[dolphin] heap: private %zu MiB arena for '%s'%s\n", ARENA_SIZE / MB, name,
            t_arena ? "" : " FAILED");
}

// 1.1.0 jit-arena (see JitCache): dynarmic's GetBlock calls this with 1 before it translates a block
// and with 0 after it emitted it (nesting allowed). The first call on a thread creates its cache.
int __cxa_thread_atexit_impl(void (*dtor)(void*), void* obj, void* dso_symbol);  // below
void ps4_heap_jit_scope(int enter) {
    if (!enter) {
        if (t_jitDepth > 0 && --t_jitDepth == 0)
            t_jitActive = nullptr;
        return;
    }
    if (t_jitDepth++ > 0)
        return;
    JitCache* jc = t_jitCache;
    if (!jc) {
        if (!jitArenaOn())
            return;
        jc = static_cast<JitCache*>(__wrap_calloc(1, sizeof(JitCache)));
        if (!jc)
            return;
        if (__cxa_thread_atexit_impl(jitCacheRelease, jc, nullptr) != 0) {
            __wrap_free(jc);
            return;
        }
        t_jitCache = jc;
    }
    // One line per thread once it has done 1M small mallocs in scopes: is the cache doing its job?
    if (!jc->reported && jc->hits + jc->misses >= (1ull << 20)) {
        jc->reported = true;
        heapLog("[dolphin] heap: jit-arena: a JIT thread served %llu of %llu small mallocs from its cache "
                "(%zu KiB cached now)\n",
                jc->hits, jc->hits + jc->misses, jc->bytes / 1024);
    }
    t_jitActive = jc;
}

// posix_memalign and aligned_alloc in libc.a are built on __memalign.
void* __wrap___memalign(size_t alignment, size_t size) { return __wrap_memalign(alignment, size); }

// System libc malloc replacement (port/ps4_crt1.S, _sceLibcMallocReplace): the system libc
// forwards every malloc of the process here - Sony's system modules too (Piglet, its shader
// compiler) - instead of serving it from its own ~12.7 MiB heap, which they exhausted.
int ps4_replace_malloc_init(void) {
    getHeap();
    return 0;
}
int ps4_replace_malloc_finalize(void) { return 0; }
void* ps4_replace_malloc(size_t size) { return __wrap_malloc(size); }
void ps4_replace_free(void* ptr) { __wrap_free(ptr); }
void* ps4_replace_calloc(size_t nelem, size_t size) { return __wrap_calloc(nelem, size); }
void* ps4_replace_realloc(void* ptr, size_t size) { return __wrap_realloc(ptr, size); }
void* ps4_replace_memalign(size_t boundary, size_t size) { return __wrap_memalign(boundary, size); }
void* ps4_replace_reallocalign(void* ptr, size_t size, size_t boundary) {
    if (!ptr)
        return __wrap_memalign(boundary, size);
    if (size == 0) {
        __wrap_free(ptr);
        return nullptr;
    }
    void* p = __wrap_memalign(boundary, size);
    if (!p)
        return nullptr;
    const size_t old_size = usableSize(ptr);
    memcpy(p, ptr, old_size < size ? old_size : size);
    __wrap_free(ptr);
    return p;
}
int ps4_replace_posix_memalign(void** out, size_t boundary, size_t size) {
    void* p = __wrap_memalign(boundary, size);
    if (!p)
        return 12;  // ENOMEM
    *out = p;
    return 0;
}
// SceLibcMallocManagedSize: u16 size, u16 version, u32 reserved, then 4 sizes. Report the heap.
struct MallocManagedSize {
    uint16_t size;
    uint16_t version;
    uint32_t reserved;
    size_t max_system_size, current_system_size, max_inuse_size, current_inuse_size;
};
int ps4_replace_malloc_stats(void* out) {
    auto* stats = static_cast<MallocManagedSize*>(out);
    if (!stats)
        return 0x80020016;  // EINVAL
    const size_t footprint = mspace_footprint(getHeap());
    stats->max_system_size = mspace_max_footprint(getHeap());
    stats->current_system_size = footprint;
    stats->max_inuse_size = footprint;
    stats->current_inuse_size = footprint;
    return 0;
}
int ps4_replace_malloc_stats_fast(void* out) { return ps4_replace_malloc_stats(out); }
size_t ps4_replace_malloc_usable_size(void* ptr) { return ptr ? usableSize(ptr) : 0; }

// Large anonymous mmaps (--wrap=mmap): Dolphin's JIT code buffers, DSP ARAM, FIFO, ... would
// otherwise come out of the regular flexible memory pool (255 MiB), which Piglet (OpenGL ES)
// needs for all GPU memory - it ran out of it entirely. Take them from the system flexible pool
// (like the heap) instead; fall back to a normal mmap if that fails (e.g. for executable memory).
// Port switches, set by the app before emulation starts (DolphinPS4 ps4.ini).
int ps4_jit_in_system_pool = 1;           // executable mappings from the system pool too
unsigned long long ps4_fault_count = 0;   // fastmem faults seen by Dolphin's handler

void* __real_mmap(void* addr, size_t len, int prot, int flags, int fd, off_t offset);

// Executable memory for the JIT. Jailbreaks differ in what they let a homebrew app map as code it
// writes itself: a plain read/write/execute mmap works on some, others refuse it (seen on PS4 Pro
// consoles on firmware 11.00) but may allow it another way. ps4_exec_probe() tries each way once
// at startup (a 6-byte function run under a fault handler); the mmap wrapper then maps every
// executable request the way that worked.
int ps4_exec_method = 0;  // 0 mmap, 1 mmap + mprotect, 2 flexible, 3 system flexible, 4 JIT shm

namespace {
const char* const EXEC_METHOD_NAMES[] = {"mmap", "mmap+mprotect", "flexible memory",
                                         "system flexible memory", "JIT shared memory"};
const int32_t PROT_CPU_RWX = 0x7;
static int g_execError = 0;  // why the last mapExec failed (errno or SCE error)

void* mapExec(int method, size_t len) {
    g_execError = 0;
    switch (method) {
    case 0:
    case 1: {
        void* p = __real_mmap(nullptr, len, method == 0 ? PROT_CPU_RWX : PROT_CPU_RW, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (p == MAP_FAILED) {
            g_execError = errno;
            return nullptr;
        }
        if (method == 1) {
            const int32_t ret = sceKernelMprotect(p, len, PROT_CPU_RWX);
            if (ret != 0) {
                g_execError = ret;
                sceKernelMunmap(p, len);
                return nullptr;
            }
        }
        return p;
    }
    case 2:
    case 3: {
        void* base = reserveAwayFromKernel(len);
        if (!base) {
            g_execError = -1;
            return nullptr;
        }
        const int32_t ret =
            method == 2 ? sceKernelMapNamedFlexibleMemory(&base, len, PROT_CPU_RWX, MAP_FIXED_FLAG, "dolphin jit")
                        : sceKernelMapNamedSystemFlexibleMemory(&base, len, PROT_CPU_RWX, MAP_FIXED_FLAG, "dolphin jit");
        if (ret != 0) {
            g_execError = ret;
            sceKernelMunmap(base, len);
            return nullptr;
        }
        return base;
    }
    case 4: {
        int32_t shm = -1;
        int32_t ret = sceKernelJitCreateSharedMemory(nullptr, len, PROT_CPU_RWX, &shm);
        if (ret != 0) {
            g_execError = ret;
            return nullptr;
        }
        void* p = __real_mmap(nullptr, len, PROT_CPU_RWX, MAP_SHARED, shm, 0);
        if (p == MAP_FAILED)
            g_execError = errno;
        sceKernelClose(shm);  // the mapping keeps the memory
        return p == MAP_FAILED ? nullptr : p;
    }
    }
    return nullptr;
}

static sigjmp_buf g_execJump;
void execFault(int) { siglongjmp(g_execJump, 1); }

// Runs `mov eax, 0x1234; ret` at `code`: true if it came back with that value.
bool runs(void* code) {
    struct sigaction fault = {}, old_segv = {}, old_bus = {};
    fault.sa_handler = execFault;
    sigemptyset(&fault.sa_mask);
    sigaction(SIGSEGV, &fault, &old_segv);
    sigaction(SIGBUS, &fault, &old_bus);
    volatile int result = 0;
    if (sigsetjmp(g_execJump, 1) == 0)
        result = reinterpret_cast<int (*)()>(code)();
    sigaction(SIGSEGV, &old_segv, nullptr);
    sigaction(SIGBUS, &old_bus, nullptr);
    return result == 0x1234;
}

const unsigned char EXEC_TEST_CODE[] = {0xB8, 0x34, 0x12, 0x00, 0x00, 0xC3};

// Only logged: Sony's own way (one read/execute view and a read/write alias of the same memory),
// which Dolphin's JIT can't use yet - it writes its code where it runs it.
void probeJitAlias() {
    int32_t shm = -1, alias = -1;
    int32_t ret = sceKernelJitCreateSharedMemory(nullptr, PAGE, PROT_CPU_RWX, &shm);
    if (ret != 0) {
        heapLog("[dolphin] exec: JIT alias: shared memory refused (%#x)\n", ret);
        return;
    }
    ret = sceKernelJitCreateAliasOfSharedMemory(shm, PROT_CPU_RW, &alias);
    void* exec = ret == 0 ? __real_mmap(nullptr, PAGE, PROT_READ | PROT_EXEC, MAP_SHARED, shm, 0) : MAP_FAILED;
    void* write = ret == 0 ? __real_mmap(nullptr, PAGE, PROT_CPU_RW, MAP_SHARED, alias, 0) : MAP_FAILED;
    if (ret != 0)
        heapLog("[dolphin] exec: JIT alias: alias refused (%#x)\n", ret);
    else if (exec == MAP_FAILED || write == MAP_FAILED)
        heapLog("[dolphin] exec: JIT alias: mapping refused (exec %s, write %s, errno %d)\n",
                exec == MAP_FAILED ? "no" : "ok", write == MAP_FAILED ? "no" : "ok", errno);
    else {
        memcpy(write, EXEC_TEST_CODE, sizeof(EXEC_TEST_CODE));
        heapLog("[dolphin] exec: JIT alias (separate write and execute views): %s\n",
                runs(exec) ? "works" : "faults");
    }
    if (exec != MAP_FAILED)
        sceKernelMunmap(exec, PAGE);
    if (write != MAP_FAILED)
        sceKernelMunmap(write, PAGE);
    if (alias >= 0)
        sceKernelClose(alias);
    sceKernelClose(shm);
}

// 0.1.8: executable direct memory. The JIT's code caches come from system flexible memory, which
// is full (dlmalloc heap + 160 MiB of code caches); direct memory has 1-3 GB free. Logged at every
// start (probeDirectExec); used for the code caches only with /data/switch-emu/jit-dmem and only
// when the read/write/execute test below worked (mapDirectExec, from __wrap_mmap).
// /data/switch-emu/no-dmem-probe skips the probe (in case it ever misbehaves on some jailbreak).
const size_t DMEM_EXEC_ALIGN = 64 * 1024;
bool g_dmemExecOk = false;   // direct memory mapped read/write/execute runs code
bool g_jitDmem = false;      // jit-dmem present and g_dmemExecOk: code caches from direct memory

// Direct memory mappings made executable for the JIT, so their memory can be given back when the
// JIT frees them (ps4_exec_release, from dynarmic's PS4ExecAllocator).
constexpr int MAX_DMEM_EXEC = 32;
struct DmemExec {
    std::atomic<uintptr_t> base{0};
    size_t size = 0;
    off_t phys = 0;
};
DmemExec g_dmemExec[MAX_DMEM_EXEC];

bool flagFile(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

// Read/write/execute direct memory of `len` bytes (a multiple of DMEM_EXEC_ALIGN), or nullptr.
void* mapDirectExec(size_t len, off_t* phys_out) {
    off_t phys = 0;
    int32_t ret = sceKernelAllocateDirectMemory(0, static_cast<off_t>(sceKernelGetDirectMemorySize()), len,
                                                DMEM_EXEC_ALIGN, 0, &phys);
    if (ret != 0) {
        g_execError = ret;
        return nullptr;
    }
    void* base = nullptr;
    ret = sceKernelMapDirectMemory(&base, len, PROT_CPU_RWX, 0, phys, DMEM_EXEC_ALIGN);
    if (ret != 0) {
        g_execError = ret;
        sceKernelReleaseDirectMemory(phys, len);
        return nullptr;
    }
    *phys_out = phys;
    return base;
}

void probeDirectExec() {
    if (flagFile("/data/switch-emu/no-dmem-probe")) {
        heapLog("[dolphin] exec: direct memory probe skipped (no-dmem-probe)\n");
        return;
    }
    const size_t len = DMEM_EXEC_ALIGN;
    // 1. One read/write/execute mapping (what the JIT needs: it writes code where it runs it).
    off_t phys = 0;
    void* rwx = mapDirectExec(len, &phys);
    if (!rwx) {
        heapLog("[dolphin] exec: direct memory RWX refused (%#x)\n", static_cast<unsigned>(g_execError));
    } else {
        memcpy(rwx, EXEC_TEST_CODE, sizeof(EXEC_TEST_CODE));
        g_dmemExecOk = runs(rwx);
        heapLog("[dolphin] exec: direct memory RWX: %s\n", g_dmemExecOk ? "works" : "maps, but running code faults");
        sceKernelMunmap(rwx, len);
        sceKernelReleaseDirectMemory(phys, len);
    }
    // 2. W^X: the same direct memory mapped twice, read/write and read/execute (logged only).
    phys = 0;
    int32_t ret = sceKernelAllocateDirectMemory(0, static_cast<off_t>(sceKernelGetDirectMemorySize()), len,
                                                DMEM_EXEC_ALIGN, 0, &phys);
    if (ret != 0) {
        heapLog("[dolphin] exec: direct memory W^X: allocation refused (%#x)\n", static_cast<unsigned>(ret));
        return;
    }
    void* write = nullptr;
    void* exec = nullptr;
    const int32_t ret_w = sceKernelMapDirectMemory(&write, len, PROT_CPU_RW, 0, phys, DMEM_EXEC_ALIGN);
    const int32_t ret_x = sceKernelMapDirectMemory(&exec, len, PROT_READ | PROT_EXEC, 0, phys, DMEM_EXEC_ALIGN);
    if (ret_w != 0 || ret_x != 0) {
        heapLog("[dolphin] exec: direct memory W^X: mapping refused (write %#x, execute %#x)\n",
                static_cast<unsigned>(ret_w), static_cast<unsigned>(ret_x));
    } else {
        memcpy(write, EXEC_TEST_CODE, sizeof(EXEC_TEST_CODE));
        heapLog("[dolphin] exec: direct memory W^X (separate write and execute views): %s\n",
                runs(exec) ? "works" : "faults");
    }
    if (ret_w == 0)
        sceKernelMunmap(write, len);
    if (ret_x == 0)
        sceKernelMunmap(exec, len);
    sceKernelReleaseDirectMemory(phys, len);
}
}  // namespace

// The first way of mapping executable memory that works (also stored in ps4_exec_method), or -1.
// A plain mmap is tried first and, when it works, no other method is (the usual case). Then the
// direct memory probe (0.1.8, logged only unless jit-dmem).
int ps4_exec_probe_methods();
int ps4_exec_probe() {
    const int method = ps4_exec_probe_methods();
    probeDirectExec();
    g_jitDmem = g_dmemExecOk && flagFile("/data/switch-emu/jit-dmem");
    if (g_jitDmem)
        heapLog("[dolphin] exec: jit-dmem: JIT code caches from direct memory (64/64/64/16 MiB)\n");
    else if (flagFile("/data/switch-emu/jit-dmem"))
        heapLog("[dolphin] exec: jit-dmem ignored: direct memory can't run code here\n");
    return method;
}

// 0.1.8: direct memory for the JIT's code caches is in use (jit-dmem, probe passed): bigger caches
// (arm_dynarmic_*.cpp).
int ps4_jit_dmem(void) { return g_jitDmem ? 1 : 0; }

// dynarmic's PS4ExecAllocator::free: gives back a code cache that mapDirectExec made (unmap and
// release the direct memory). Returns 0 for any other mapping (the caller munmaps it).
int ps4_exec_release(void* p, size_t len) {
    const uintptr_t base = reinterpret_cast<uintptr_t>(p);
    if (base == 0)
        return 0;
    for (DmemExec& slot : g_dmemExec) {
        uintptr_t expected = base;
        if (slot.base.load(std::memory_order_acquire) == base &&
            slot.base.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
            const size_t size = slot.size;
            const off_t phys = slot.phys;
            sceKernelMunmap(p, size);
            sceKernelReleaseDirectMemory(phys, size);
            slot.base.store(0, std::memory_order_release);
            heapLog("[dolphin] mmap: %zu KiB executable direct memory at %p given back\n", size / 1024, p);
            return 1;
        }
    }
    (void)len;
    return 0;
}

int ps4_exec_probe_methods() {
    for (int method = 0; method < 5; method++) {
        void* page = mapExec(method, PAGE);
        if (!page) {
            heapLog("[dolphin] exec: %s refused (%#x)\n", EXEC_METHOD_NAMES[method],
                    static_cast<unsigned>(g_execError));
            continue;
        }
        memcpy(page, EXEC_TEST_CODE, sizeof(EXEC_TEST_CODE));
        const bool ok = runs(page);
        sceKernelMunmap(page, PAGE);
        if (ok) {
            ps4_exec_method = method;
            if (method != 0)
                heapLog("[dolphin] exec: executable memory from %s\n", EXEC_METHOD_NAMES[method]);
            return method;
        }
        heapLog("[dolphin] exec: %s maps, but running code there faults\n", EXEC_METHOD_NAMES[method]);
    }
    probeJitAlias();
    ps4_exec_method = -1;
    return -1;
}

void* __wrap_mmap(void* addr, size_t len, int prot, int flags, int fd, off_t offset) {
    const bool anonymous = fd == -1 && (flags & MAP_ANON) && !(flags & MAP_FIXED);
    if (anonymous && (prot & PROT_EXEC) && ps4_exec_method > 0) {
        // The way the startup probe found (a plain mmap is refused on this console).
        void* p = mapExec(ps4_exec_method, (len + PAGE - 1) & ~(PAGE - 1));
        if (p) {
            heapLog("[dolphin] mmap: %zu KiB executable from %s at %p\n", len / 1024,
                    EXEC_METHOD_NAMES[ps4_exec_method], p);
            return p;
        }
        heapLog("[dolphin] mmap: %zu KiB executable from %s failed (%#x)\n", len / 1024,
                EXEC_METHOD_NAMES[ps4_exec_method], static_cast<unsigned>(g_execError));
        errno = ENOMEM;
        return MAP_FAILED;
    }
    if (anonymous && (prot & PROT_EXEC) && g_jitDmem && len >= MB) {
        // jit-dmem: a JIT code cache from direct memory; on any failure, the usual way below.
        const size_t size = (len + DMEM_EXEC_ALIGN - 1) & ~(DMEM_EXEC_ALIGN - 1);
        for (DmemExec& slot : g_dmemExec) {
            uintptr_t expected = 0;
            if (!slot.base.compare_exchange_strong(expected, 1, std::memory_order_acq_rel))
                continue;  // in use (1 = being set up or given back)
            off_t phys = 0;
            void* p = mapDirectExec(size, &phys);
            if (!p) {
                slot.base.store(0, std::memory_order_release);
                heapLog("[dolphin] mmap: %zu KiB executable from direct memory failed (%#x), falling back\n",
                        size / 1024, static_cast<unsigned>(g_execError));
                break;
            }
            slot.size = size;
            slot.phys = phys;
            slot.base.store(reinterpret_cast<uintptr_t>(p), std::memory_order_release);
            heapLog("[dolphin] mmap: %zu KiB executable from direct memory at %p\n", size / 1024, p);
            return p;
        }
    }
    const bool allowed = !(prot & PROT_EXEC) || ps4_jit_in_system_pool;
    if (anonymous && allowed && len >= MB) {
        const size_t size = (len + PAGE - 1) & ~(PAGE - 1);
        void* base = reserveAwayFromKernel(size);
        if (base) {
            const int32_t ret = sceKernelMapNamedSystemFlexibleMemory(&base, size, prot & 0x7, MAP_FIXED_FLAG,
                                                                      "dolphin mmap");
            if (ret == 0) {
                heapLog("[dolphin] mmap: %zu KiB prot %d from system flexible memory at %p, caller elf 0x%llx\n",
                        size / 1024, prot, base, elf(__builtin_return_address(0)));
                return base;
            }
            heapLog("[dolphin] mmap: %zu KiB prot %d not possible from system flexible memory (0x%x)\n",
                    size / 1024, prot, ret);
            sceKernelMunmap(base, size);
        }
    }
    void* result = __real_mmap(addr, len, prot, flags, fd, offset);
    if (anonymous && len >= MB) {
        size_t available = 0;
        sceKernelAvailableFlexibleMemorySize(&available);
        heapLog("[dolphin] mmap: %zu KiB prot %d from regular flexible memory = %p, caller elf 0x%llx, "
                "%zu MiB flexible left\n",
                len / 1024, prot, result, elf(__builtin_return_address(0)), available / MB);
    }
    return result;
}

// clock_gettime for every caller (--wrap): CLOCK_MONOTONIC from the CPU's time stamp counter.
// The kernel's clock_gettime is a system call (FreeBSD 9 has no user-space time page), and
// Dolphin reads the monotonic clock thousands of times a second on both emulation threads
// (CoreTiming's throttle, std::chrono timeouts, the port's wait timers): ~6-9% of each thread in
// FIFA Street 2. The counter is invariant on the PS4's Jaguar cores; it is anchored to the
// kernel's clock on first use, so absolute times from both agree. Other clocks go to the kernel.
int __real_clock_gettime(clockid_t id, struct timespec* ts);
uint64_t sceKernelGetTscFrequency_ps4() __asm__("sceKernelGetTscFrequency");
unsigned long long ps4_clock_reads;  // DolphinNoGUI monitor (approximate, unsynchronised)

int __wrap_clock_gettime(clockid_t id, struct timespec* ts) {
    if (id != CLOCK_MONOTONIC)
        return __real_clock_gettime(id, ts);
    struct Anchor {
        uint64_t tsc = 0, ns = 0, mult = 0;  // ns per tick as 32.32 fixed point
        bool ok = false;
    };
    static const Anchor anchor = [] {
        Anchor a;
        const uint64_t freq = static_cast<uint64_t>(sceKernelGetTscFrequency_ps4());
        struct timespec now;
        if (freq < 1000000 || __real_clock_gettime(CLOCK_MONOTONIC, &now) != 0)
            return a;
        a.tsc = __builtin_ia32_rdtsc();
        a.ns = static_cast<uint64_t>(now.tv_sec) * 1000000000ull + static_cast<uint64_t>(now.tv_nsec);
        a.mult = (1000000000ull << 32) / freq;
        a.ok = true;
        return a;
    }();
    if (!anchor.ok)
        return __real_clock_gettime(id, ts);
    ps4_clock_reads++;
    const uint64_t ticks = __builtin_ia32_rdtsc() - anchor.tsc;
    const uint64_t ns =
        anchor.ns + static_cast<uint64_t>((static_cast<unsigned __int128>(ticks) * anchor.mult) >> 32);
    ts->tv_sec = static_cast<time_t>(ns / 1000000000ull);
    ts->tv_nsec = static_cast<long>(ns % 1000000000ull);
    return 0;
}

// pthread_once for every caller (--wrap): the kernel's (FreeBSD) version treats pthread_once_t
// as a 16-byte struct, but the OpenOrbis headers - and the prebuilt libc.a (newlocale,
// call_once, ...) - use a 4-byte int, which it overflowed. This one only uses those 4 bytes:
// 0 = not run (PTHREAD_ONCE_INIT), 1 = running, 2 = done.
int __wrap_pthread_once(pthread_once_t* once, void (*init)(void)) {
    auto* state = reinterpret_cast<int*>(once);
    if (__atomic_load_n(state, __ATOMIC_ACQUIRE) == 2)
        return 0;
    int expected = 0;
    if (__atomic_compare_exchange_n(state, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        init();
        __atomic_store_n(state, 2, __ATOMIC_RELEASE);
        return 0;
    }
    unsigned pauses = 0;
    while (__atomic_load_n(state, __ATOMIC_ACQUIRE) != 2)
        backoff(pauses);
    return 0;
}

int __cxa_thread_atexit_impl(void (*dtor)(void*), void* obj, void* /*dso_symbol*/) {
    pthread_once(&g_threadDtorOnce, createThreadDtorKey);
    auto* entry = static_cast<ThreadDtor*>(malloc(sizeof(ThreadDtor)));
    if (!entry)
        return -1;
    // Destructors run in reverse order of registration, so push to the front.
    entry->dtor = dtor;
    entry->obj = obj;
    entry->next = static_cast<ThreadDtor*>(pthread_getspecific(g_threadDtorKey));
    pthread_setspecific(g_threadDtorKey, entry);
    return 0;
}

// 0.1.8 A/B: /data/switch-emu/jit-big was present when the heap was created and the heap took at
// most 384 MiB of system flexible memory: the JIT may use 64 MiB code caches (arm_dynarmic_*.cpp).
int ps4_jit_big(void) {
    getHeap();
    return g_jitBig ? 1 : 0;
}

// Diagnostics.
const char* ps4rt_heap_source(void) {
    getHeap();
    return g_heapPool;
}
size_t ps4rt_heap_size(void) {
    getHeap();
    return g_heapSize;
}

}  // extern "C"
