// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// PS4 (0.3.0): what the GPU emulation holds in memory, and the flags of the memory work.
//
// The PS4 has one ~4.5 GiB pool of direct memory for everything: the emulated DRAM (committed
// 2 MiB at a time as the game touches it), RADV's buffer objects ("GPU memory" in the perf line)
// and the app heap's overflow. Zelda TotK ran it out at its loading screen (dmem 1 MiB free with
// 1740 MiB of DRAM and 2010 MiB of GPU memory). This header keeps the counters the texture cache's
// memory report prints (texture_cache.h PS4MemoryReport), filled in by the staging buffer pool
// and the texture cache. Header-only on purpose (no build-file change); does nothing off the PS4.
//
// Flags (files under /data/switch-emu/, read once at boot). Since 0.3.0-dev2 (TotK reached
// gameplay with all of them on, no regressions in Odyssey/MK8/Metroid/Rabbids/Boomerang Fu) the
// memory features are ON by default; these files turn them off:
//  mem-log-off       no "gpumem:" memory breakdown lines (every ~5 s)
//  staging-pow2      staging buffers rounded to the next power of two again. Default: big ones
//                    (> 16 MiB) are sized to 1 MiB (a 645 MiB upload took a 1 GiB buffer) and
//                    released every frame instead of every 64th
//  no-tc-budget      the texture cache's old thresholds. Default: GC driven by free direct memory
//                    with tighter thresholds. A file tc-budget can tune them: "<expected MiB>
//                    <critical MiB> <low free MiB> <critical free MiB>" (defaults 1024 1400 1024 512)
//  no-mem-guard      no low-memory guard. Default: free direct memory is checked between draws
//                    (every ~50 ms); below the guard threshold (256 MiB; a file mem-guard can hold
//                    another, in MiB) the texture cache collects right away and free staging
//                    buffers are released, instead of waiting for the next frame (TotK's loading
//                    screen presents every 1-2 s, the last 2 GiB went in under 4 s). A run that
//                    frees little backs off (re-runs only after free memory falls another 64 MiB
//                    or after 0.5-8 s)
//
// 0.4.0 (default on since the zmem4 A/B: flex 131 -> 259 MiB in TotK, guard quiet, no regressions;
// the files in brackets turn them off):
//  mem-guard2        [no-mem-guard2] the guard and the texture GC judge memory by what an eviction can actually
//                    give back. 0.3.0 used the largest free block of direct memory, and evicting a
//                    texture frees space inside a VMA block, not direct memory: TotK sat at 239 MiB
//                    "free" whatever was evicted, the GC ran aggressive every frame and the guard
//                    collected ~100 MiB of in-use textures every few seconds (evict, reload, repeat).
//                    With the flag: "available" = largest free block + VMA slack (bytes in VMA
//                    blocks no allocation uses); the guard fires below the trigger and evicts only
//                    up to the target (hysteresis), never textures used in the last N frames / T ms,
//                    at most once per 2 s, logs what it evicted and how much of it came back (a
//                    reload of a victim within 30 s); reloads double the protection age (to 8x).
//                    The file mem-guard2 can hold "<trigger MiB> <target MiB> <min age frames> <min age ms>"
//                    (defaults 256 448 60 4000).
//  gpu-pt-sparse     [gpu-pt-full] (common/multi_level_page_table.inc) the GPU address space's page table is a
//                    sparse region backed 2 MiB at a time on first touch instead of a 128 MiB
//                    anonymous mapping of flexible memory committed in full (saves ~120 MiB of
//                    flexible memory, which the JIT code caches need).
//  astc-rgba8 / astc-bc1  (yuzu_cmd/yuzu.cpp) ASTC textures decoded to RGBA8 (4 bytes per texel)
//                    or recompressed to BC1 (0.5) instead of the default BC3 (1): BC3 is 4x less
//                    GPU memory than RGBA8
//
// 0.5.0 (opt-in, agent W):
//  gpumem-report-async  the lines of this header's Trace() (the ~5 s memory report, guard lines)
//                    are written by a writer thread instead of the GPU thread: each boot-trace
//                    line costs ~25 ms in its kernel-log copy, the report froze presentation for
//                    ~115 ms every 5 s (Pico Park's idle stutter). See AsyncTrace below.

// 0.8.2 (agent M; Metroid Dread ran the app heap dry at 67 min with VMA holding 372 MiB of slack):
//  vma-trim          (opt-in since 0.8.2-dev5; flag file vma-trim) give empty VMA blocks back to direct memory when it is short:
//                    the largest free block under 1024 MiB, or the app heap was refused / had to
//                    dip below its 768 MiB reserve (ps4_heap_short_count). VMA keeps one empty
//                    block per memory type as a spare; this frees it (GPU thread, at most every
//                    1 s, backing off to 16 s when VMA keeps re-allocating; within ~100 ms when the
//                    heap asks). Only whole empty blocks: space inside used blocks can't be given
//                    back without moving live buffers. Line "memory: 0.8.2 vma-trim: ..." when it
//                    frees something.
//  vma-trim-always   (opt-in, A/B) the same every second whatever free memory is (= no spare block).
//  gpu-oom-relief    [gpu-oom-relief-off] (agent O; Metroid Dread died of VK_ERROR_OUT_OF_DEVICE_MEMORY at
//                    52 min with the app heap holding ~180 MiB of idle direct memory): when VMA can't
//                    get memory for a buffer or image (vulkan_memory_allocator.cpp), first free what can
//                    be freed at once and retry (twice) before throwing: free staging buffers and empty
//                    VMA blocks (GPU thread only: VMA is externally synchronised), the free ends of the
//                    app heap's overflow heaps (ps4_heap_trim, any thread), and the next draws' texture
//                    guard runs as in an emergency for 5 s (textures are only deleted frames later, so
//                    it can't help the failing call itself). Line "gpumem: 0.8.2 gpu-oom-relief: ...".
//  heap-trim         [heap-trim-off, heap-trim-periodic-off] (ps4_runtime.cpp) the overflow heaps'
//                    free ends go back to the kernel: on the GPU's out-of-memory path, and every >= 5 s
//                    from the GPU thread while the largest free block is under 1 GiB (MaybeTrimHeap).
//  vma-block-mb      (vulkan_common/vulkan_device.cpp) a number of MiB: VMA's block size for every heap.
//                    1.1.0: 16 MiB by default (TotK); the file sets another size; the file
//                    vma-block-mb-off brings back 64 MiB (128 MiB = 1/8 for the 1 GiB GTT heap).

// 1.1.0 (agent AI; TotK's opening movie ran direct memory out: emulated DRAM grew ~6 MiB/s while
// mem-guard2 counted 741 MiB of VMA slack as "available" and evicted nothing; ps4-logs/totk-crash-1225):
//  dram-guard        [dram-guard-off] (texture_cache.h PS4Guard2) DRAM-pressure mode: when the largest free
//                    block of direct memory is under kDramGuardTrigger (192 MiB), or a DRAM chunk
//                    commit failed (common/host_memory.cpp, dram-commit-wait) in the last 5 s, the
//                    guard evicts up to the target counting only the largest free block (slack
//                    can't hold emulated DRAM): images with their own VkDeviceMemory first (they
//                    give direct memory back once the GPU is done), then the usual oldest-first
//                    order, same protection rules; at the next run it frees VMA's empty blocks
//                    (the gpu-oom-relief code, vma_trim). Backs off (2 -> 16 s) while it doesn't help.
//  dram-commit-wait  [dram-commit-wait-off] (common/host_memory.cpp) a failed DRAM commit waits up to 3 s
//                    (50 ms steps, no lock held) for the guard instead of crashing at once.

// 1.1.0 (agent AK; TotK crashed when gameplay started: its 1024x1024 x 121-layer ASTC 8x8 array, 171 MiB as
// BC3, had been evicted by dram-guard and could not be created again, the largest free block being 168 MiB;
// ps4-logs/totk-crash-1225b):
//  tex-oom-skip      [tex-oom-skip-off] (texture_cache.h JoinImages, vk_texture_cache.cpp Image) a SAMPLED
//                    texture (TIC, CreateImageView) whose image can't get GPU memory even after gpu-oom-relief
//                    is skipped: the shader sees the null texture (black) instead of the GPU thread aborting
//                    on VK_ERROR_OUT_OF_DEVICE_MEMORY. Retried at the next table refresh after 2 s, the wait
//                    doubling to 32 s while it keeps failing (each try can stall ~0.4 s in the relief).
//                    Render targets, blits and DMA images still abort as before (they have no safe stand-in).
//                    Line "gpumem: 1.1.0 tex-oom-skip: ..." (format, size, layers, levels, guest/host bytes).

// 1.1.0 (agent AM; TotK dev6 played ~40 min, then a texture upload's 17 MiB staging buffer found no
// contiguous direct memory and aborted the GPU thread; dev5 aborted on the Vulkan worker when
// vkQueueSubmit returned out-of-memory; ps4-logs/totk-dev6-ingame/MEMORY.md):
//  upload-oom-skip   [upload-oom-skip-off] (texture_cache.h RefreshContents, vk_texture_cache.cpp
//                    PS4TryUploadStagingBuffer) a texture upload whose staging buffer can't get GPU memory
//                    even after gpu-oom-relief is skipped: the image keeps its old contents (layout made
//                    valid), stays marked CPU-modified and is uploaded at a later use. For 2 s (doubling to
//                    16 s while it keeps failing) uploads at least as big as the smallest one that failed
//                    are skipped without trying, so the ~0.4 s relief stall is not paid on every draw.
//  submit-oom-wait   [submit-oom-wait-off] (renderer_vulkan/vk_scheduler.cpp) vkQueueSubmit returning
//                    out-of-memory: give back the app heap's free ends, ask the texture guard for an
//                    emergency run and submit the same command buffers again every 100 ms for up to 3 s
//                    (the spec leaves them untouched by a failed submit), then fail as before.
//  dram-decommit     [dram-decommit-off] (common/host_memory.cpp PS4Arena::DecommitFreeRange, called from
//                    core/hle/kernel/k_page_heap.cpp) whole 2 MiB chunks of emulated DRAM that the guest
//                    kernel's page heap has freed go back to direct memory (not while the fastmem view maps
//                    them); the next access commits a fresh zeroed chunk, as on first use.
//  vma-block-mb      16 MiB by default now (see the 0.8.2 entry above).

// 1.1.0 (agent AS; TotK's outdoor save crashed while loading: ~300 MiB / 3300 GPU allocations in 6 s
// on a loading screen presenting a frame every 1-4 s, so the per-frame guards barely ran, and the
// 209 MiB the guard did evict sat in the frame-based destruction ring until the abort;
// ps4-logs/profile-110b/totkB-totk):
//  alloc-guard       [alloc-guard-off] (needs mem-guard2) every 16 MiB of GPU allocations (and on any
//                    allocation of 8 MiB or more) vulkan_memory_allocator.cpp reads the largest free block
//                    of direct memory NOW (not the 500 ms cached figure). Below the trigger it flags
//                    pressure; the next draw or compute dispatch (TextureCache::PS4AllocPressurePoint,
//                    before any view is gathered) evicts old textures (mem-guard2's protection rules) and
//                    then makes the evictions real at once: waits for the GPU (Finish), destroys what the
//                    destruction rings hold, frees idle staging buffers and VMA's spare empty blocks.
//                    Rate limit by MiB, not frames: the next run needs another 32 MiB allocated (doubling
//                    to 256 MiB while runs find nothing), or the largest free block 32 MiB lower; in an
//                    emergency (< 64 MiB) a quarter of that. Line "memory: 1.1.0 alloc-guard: ...".
//  alloc-rate-scale  [alloc-rate-scale-off] the trigger is 192 MiB (dram-guard's), 384 MiB while the last
//                    2-4 s allocated 64 MiB or more (a load burst gives the guard time to act).
//  oom-drain         [oom-drain-off] last resort before an out-of-memory throw (after gpu-oom-relief's 2
//                    retries, GPU thread only): wait for the GPU, destroy the destruction rings, free idle
//                    staging buffers (those handed out but not yet used are kept), spare VMA blocks and the
//                    app heap's free ends, retry; then retry every 100 ms for up to 1.5 s. This covers the
//                    buffer cache's buffers too (they have no other stand-in). Line "gpumem: 1.1.0 oom-drain".

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#ifdef __OPENORBIS__
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <sys/stat.h>
#endif

#ifdef __OPENORBIS__
extern "C" __attribute__((weak)) void ps4_dmem_free_walk(unsigned long long* total, unsigned long long* largest,
                                                         unsigned* blocks, int* complete); // common/host_memory.cpp
extern "C" __attribute__((weak)) void ps4_boot_trace(const char* line);               // externals/ps4sup/crashlog.cpp
extern "C" __attribute__((weak)) unsigned long long ps4_direct_memory_free();        // externals/ps4sup/stub.cpp
extern "C" __attribute__((weak)) void ps4_dram_commit_stats(size_t* total, size_t* jit, size_t* map,
                                                             size_t* host);          // common/host_memory.cpp
extern "C" __attribute__((weak)) void ps4_dram_host_commit_threads(char* out, size_t size); // common/host_memory.cpp
extern "C" __attribute__((weak)) void ac_ps4_get_stats(uint64_t* submitted, uint64_t* completed, uint64_t* bo_bytes,
                                                       uint64_t* bo_count);           // Mesa's PS4 winsys
extern "C" __attribute__((weak)) void ps4_heap_usage(unsigned long long* main_used, unsigned long long* main_size,
                                                     unsigned long long* overflow_used,
                                                     unsigned long long* overflow_size); // externals/ps4sup
extern "C" __attribute__((weak)) unsigned ps4_heap_short_count(); // externals/ps4sup/dps4/ps4_runtime.cpp (0.8.2)
extern "C" __attribute__((weak)) unsigned long long ps4_heap_trim(int urgent); // ps4_runtime.cpp (0.8.2 heap-trim)
extern "C" __attribute__((weak)) unsigned long long ps4_dram_commit_failures(); // common/host_memory.cpp (1.1.0)
extern "C" __attribute__((weak)) unsigned long long ps4_direct_memory_free_now(); // externals/ps4sup/stub.cpp (1.1.0)
#endif

namespace VideoCommon::PS4Mem {

inline bool Flag(const char* name) {
#ifdef __OPENORBIS__
    char path[96];
    std::snprintf(path, sizeof(path), "/data/switch-emu/%s", name);
    struct stat st;
    return stat(path, &st) == 0;
#else
    (void)name;
    return false;
#endif
}

#if defined(__GNUC__) || defined(__clang__)
#define PS4MEM_PRINTF_FORMAT __attribute__((format(printf, 1, 2)))
#else
#define PS4MEM_PRINTF_FORMAT
#endif

#ifdef __OPENORBIS__
/// 0.5.0 gpumem-report-async (opt-in flag file /data/switch-emu/gpumem-report-async; agent W):
/// ps4_boot_trace costs ~25 ms a line on the PS4, nearly all of it in its sceKernelDebugOutText
/// copy of the line (Zelda profile 153321: 401 of 405 GPU-thread samples under ps4_boot_trace sit
/// on that call). The memory report below writes 4-5 lines every 5 s from TickFrame on the GPU
/// thread: a ~115 ms freeze every 5 s ("frame: 115 ms gap before present", Pico Park 185711),
/// which the user sees as a ~10 fps spike. With the flag, these lines go to a writer thread.
/// Lines keep their order; their timestamps are the writer's (a few ms later). At most 256 are
/// queued; beyond that they are dropped and counted.
class AsyncTrace {
public:
    static bool On() {
        static const bool on = [] {
            struct stat st;
            const bool present = stat("/data/switch-emu/gpumem-report-async", &st) == 0;
            if (ps4_boot_trace) {
                ps4_boot_trace(present ? "memory: 0.5.0 gpumem-report-async on (memory report lines written by a "
                                         "writer thread, not the GPU thread)"
                                       : "memory: 0.5.0 gpumem-report-async off (flag file gpumem-report-async)");
            }
            return present;
        }();
        return on;
    }

    static void Push(const char* line) {
        static AsyncTrace* const instance = new AsyncTrace(); // never destroyed: the thread outlives exit
        instance->Enqueue(line);
    }

private:
    AsyncTrace() {
        std::thread([this] { Run(); }).detach();
    }

    void Enqueue(const char* line) {
        {
            std::scoped_lock lock{mutex};
            if (queue.size() >= 256) {
                ++dropped;
                return;
            }
            queue.emplace_back(line);
        }
        cv.notify_one();
    }

    void Run() {
        std::unique_lock lock{mutex};
        for (;;) {
            cv.wait(lock, [this] { return !queue.empty(); });
            std::string line = std::move(queue.front());
            queue.pop_front();
            const uint64_t lost = dropped;
            dropped = 0;
            lock.unlock();
            if (lost != 0) {
                char note[96];
                std::snprintf(note, sizeof(note), "memory: gpumem-report-async: %llu lines dropped (queue full)",
                              (unsigned long long)lost);
                ps4_boot_trace(note);
            }
            ps4_boot_trace(line.c_str());
            lock.lock();
        }
    }

    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::string> queue;
    uint64_t dropped = 0;
};
#endif

/// One line in boot-trace.log (with the [dmem] prefix) on the PS4.
PS4MEM_PRINTF_FORMAT inline void Trace(const char* fmt, ...) {
#ifdef __OPENORBIS__
    if (!ps4_boot_trace) {
        return;
    }
    char line[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    if (AsyncTrace::On()) {
        AsyncTrace::Push(line);
        return;
    }
    ps4_boot_trace(line);
#else
    (void)fmt;
#endif
}

/// Free direct memory in bytes; ~0 when unknown (not a PS4).
inline uint64_t DirectMemoryFree() {
#ifdef __OPENORBIS__
    if (ps4_direct_memory_free) {
        return ps4_direct_memory_free();
    }
#endif
    return ~uint64_t{0};
}

/// 1.1.0 alloc-guard: the largest free block read now (one kernel call; also refreshes the cached
/// value DirectMemoryFree returns). ~0 when unknown.
inline uint64_t DirectMemoryFreeNow() {
#ifdef __OPENORBIS__
    if (ps4_direct_memory_free_now) {
        return ps4_direct_memory_free_now();
    }
#endif
    return DirectMemoryFree();
}

/// 0.4.0: free direct memory in total, not only the largest block (common/host_memory.cpp walks
/// the free blocks of 2 MiB or more). For the memory report and the guard, not for hot paths.
struct DirectMemoryFreeInfo {
    uint64_t total = ~uint64_t{0};
    uint64_t largest = ~uint64_t{0};
    uint32_t blocks = 0;
    bool complete = false;
};
inline DirectMemoryFreeInfo DirectMemoryFreeWalk() {
    DirectMemoryFreeInfo info;
#ifdef __OPENORBIS__
    if (ps4_dmem_free_walk) {
        unsigned long long total = 0, largest = 0;
        unsigned blocks = 0;
        int complete = 0;
        ps4_dmem_free_walk(&total, &largest, &blocks, &complete);
        info.total = total;
        info.largest = largest;
        info.blocks = blocks;
        info.complete = complete != 0;
    }
#endif
    return info;
}

/// 0.4.0: VMA's own view, summed over the heaps: bytes in its device memory blocks (what RADV
/// allocated: the "Vulkan usage") and the bytes allocations use in them. The difference ("slack")
/// is free space that new textures and buffers reuse without new direct memory; it is what a
/// texture eviction produces. Filled through a callback the Vulkan staging buffer pool installs.
struct VmaInfo {
    uint64_t block_bytes = 0;
    uint64_t allocation_bytes = 0;
    uint64_t block_count = 0;
    uint64_t allocation_count = 0;
    bool valid = false;
    uint64_t Slack() const {
        return block_bytes > allocation_bytes ? block_bytes - allocation_bytes : 0;
    }
};
inline void (*vma_stats)(void* allocator, VmaInfo* out) = nullptr;
inline void* vma_allocator = nullptr;
inline VmaInfo GetVmaInfo() {
    VmaInfo info;
    if (vma_stats && vma_allocator) {
        vma_stats(vma_allocator, &info);
    }
    return info;
}

/// 0.8.2 vma-trim: what one trim did (filled by the callback the Vulkan staging buffer pool installs).
struct VmaTrimResult {
    uint64_t blocks_before = 0, bytes_before = 0; ///< VMA's VkDeviceMemory objects before the trim
    uint64_t blocks_freed = 0, bytes_freed = 0;
    uint32_t types_tried = 0;
};
inline void (*vma_trim)(void* allocator, VmaTrimResult* out) = nullptr;
/// 0.8.2: one line of VMA's numbers by memory type (heap, flags, blocks, use, largest free range)
/// for the 30 s report; written into `out` by the staging buffer pool's callback.
inline void (*vma_type_report)(void* allocator, char* out, size_t size) = nullptr;

/// Staging buffers by MemoryUsage kind as the pool uses them: 0 device local, 1 upload,
/// 2 download, 3 other. Bytes and count of live buffers (the stream buffer not included).
struct Counters {
    std::atomic<uint64_t> staging_bytes[4]{};
    std::atomic<uint64_t> staging_count[4]{};
    std::atomic<uint64_t> staging_largest{};
    std::atomic<uint64_t> stream_bytes{};
    /// Requests that would have rounded up to a power of two, and the bytes that saved.
    std::atomic<uint64_t> staging_exact_saved{};
    /// Texture cache: registered images and their estimated host size (the cache's own estimate,
    /// as RegisterImage counts it), the largest, and the low-memory guard's work.
    std::atomic<uint64_t> tex_bytes{};
    std::atomic<uint64_t> tex_count{};
    std::atomic<uint64_t> tex_largest{};
    std::atomic<uint64_t> guard_runs{};
    std::atomic<uint64_t> guard_freed{};
};
inline Counters counters;

/// Called by the low-memory guard (texture cache) to drop free cached staging buffers; set by
/// the Vulkan staging buffer pool. Runs on the GPU thread (the pool's own thread).
inline void (*release_free_staging)(void* pool) = nullptr;
inline void* release_free_staging_pool = nullptr;

struct Flags {
    bool log = true;
    bool staging_exact = false;
    bool tc_budget = false;
    bool guard = false;
    uint64_t expected = 1024ull << 20;      ///< texture cache "expected" (high priority GC) usage
    uint64_t critical = 1400ull << 20;      ///< texture cache "critical" (aggressive GC) usage
    uint64_t low_free = 1024ull << 20;      ///< free direct memory below which GC runs as if over budget
    uint64_t critical_free = 512ull << 20;  ///< ... and aggressively
    uint64_t guard_free = 256ull << 20;     ///< the low-memory guard's trigger
    // 0.4.0 mem-guard2 (see the top of this file)
    bool guard2 = false;
    uint64_t guard2_trigger = 256ull << 20; ///< available (largest free block + VMA slack) below this: evict
    uint64_t guard2_target = 448ull << 20;  ///< ... until this much is available
    uint64_t guard2_min_frames = 60;        ///< textures used in the last N frames are never evicted
    uint64_t guard2_min_ms = 4000;          ///< ... nor those used in the last T ms
    // 0.8.2 vma-trim (see the top of this file)
    bool vma_trim = false;
    bool vma_trim_always = false;
    // 0.8.2 gpu-oom-relief (see the top of this file)
    bool oom_relief = false;
    // 1.1.0 dram-guard (see the top of this file)
    bool dram_guard = false;
    // 1.1.0 tex-oom-skip (see the top of this file)
    bool tex_oom_skip = false;
    // 1.1.0 upload-oom-skip, submit-oom-wait (see the top of this file)
    bool upload_oom_skip = false;
    bool submit_oom_wait = false;
    // 1.1.0 alloc-guard, alloc-rate-scale, oom-drain (see the top of this file)
    bool alloc_guard = false;
    bool alloc_rate_scale = false;
    bool oom_drain = false;
    // 1.1.0 staging-split, staging-burst (texture_cache/ps4_staging_split.h, vk_staging_buffer_pool.cpp)
    bool staging_split = false;
    bool staging_burst = false;
};

/// 1.1.0 dram-guard: below this largest free block of direct memory the guard works in DRAM-pressure
/// mode. TotK's movie took it from 234 to 1 MiB in ~35 s (~6 MiB/s of DRAM growth): 192 MiB gives the
/// guard ~30 s, enough for a few runs whose deletions are delayed by the frame ring. Gameplay that
/// sits above it (TotK cave ~435, Dread ~837, Odyssey ~1634) never enters this mode.
inline constexpr uint64_t kDramGuardTrigger = 192ull << 20;

/// 0.4.0 mem-guard2 state. Everything here is used on the GPU thread only (the texture cache's).
struct Guard2State {
    /// Wall time (ms) at the end of each frame tick, by tick & 1023: how old a texture's last use is.
    uint64_t frame_ms[1024]{};
    /// Recent evictions by GPU address (hashed, overwritten), to count reloads: an image registered
    /// again at the same address within 30 s of being evicted.
    struct Victim {
        uint64_t gpu_addr;
        uint64_t ms;
        uint64_t bytes;
        bool by_guard;
    };
    Victim victims[2048]{};
    /// Protection age multiplier (1..8): doubled when most of what the guard evicts comes back.
    uint64_t protect_scale = 1;
    bool in_guard = false;       ///< RunGarbageCollector called from the guard (counts as guard evictions)
    bool short_state = false;    ///< TickFrame's hysteresis: "short of memory" (high priority GC)
    bool critical_state = false; ///< ... and "critically short" (aggressive GC)
    // Since the last log line (guard line every <= 10 s; GC line every ~5 s with the report).
    uint64_t guard_runs = 0, guard_evicted = 0, guard_evicted_bytes = 0, guard_skipped_download = 0, guard_nothing = 0, guard_largest_bytes = 0, guard_largest_format = 0;
    uint64_t guard_oldest_ms = 0, guard_youngest_ms = ~uint64_t{0};
    uint64_t gc_evicted = 0, gc_evicted_bytes = 0;
    uint64_t guard_reloads = 0, guard_reload_bytes = 0, gc_reloads = 0, gc_reload_bytes = 0;
    uint64_t frames_normal = 0, frames_high = 0, frames_aggressive = 0;
    // Totals for the guard's reload ratio (reset whenever the ratio is applied).
    uint64_t ratio_evicted_bytes = 0, ratio_reload_bytes = 0;

    static size_t Slot(uint64_t gpu_addr) {
        return size_t((gpu_addr >> 12) ^ (gpu_addr >> 23)) & 2047;
    }
    void NoteEvicted(uint64_t gpu_addr, uint64_t bytes, uint64_t now_ms, bool guard) {
        victims[Slot(gpu_addr)] = Victim{gpu_addr, now_ms, bytes, guard};
        if (guard) {
            guard_evicted += 1;
            guard_evicted_bytes += bytes;
            ratio_evicted_bytes += bytes;
        } else {
            gc_evicted += 1;
            gc_evicted_bytes += bytes;
        }
    }
    void NoteRegistered(uint64_t gpu_addr, uint64_t now_ms) {
        Victim& v = victims[Slot(gpu_addr)];
        if (v.gpu_addr != gpu_addr || v.ms == 0) {
            return;
        }
        if (now_ms - v.ms <= 30000) {
            if (v.by_guard) {
                guard_reloads += 1;
                guard_reload_bytes += v.bytes;
                ratio_reload_bytes += v.bytes;
            } else {
                gc_reloads += 1;
                gc_reload_bytes += v.bytes;
            }
        }
        v = Victim{};
    }
};
inline Guard2State guard2;

/// 1.1.0 tex-oom-skip state (see the top of this file). GPU thread only (the texture cache's).
struct TexOomSkipState {
    bool scope = false;   ///< CreateImageView (a sampled texture, TIC) is finding/creating the image
    bool skipped = false; ///< the last JoinImages inside the scope skipped its image
    /// Recent failures by GPU address: no new try before retry_ms (backoff 2 s doubling to 32 s).
    struct Entry {
        uint64_t gpu_addr;
        uint32_t format;
        uint64_t retry_ms;
        uint64_t backoff_ms;
    };
    Entry recent[8]{};
    unsigned next = 0;
    uint64_t failures = 0, skips = 0;
    int lines = 0;

    Entry* Find(uint64_t gpu_addr, uint32_t format) {
        for (Entry& e : recent) {
            if (e.gpu_addr == gpu_addr && e.format == format && e.retry_ms != 0) {
                return &e;
            }
        }
        return nullptr;
    }
    /// A failed allocation for (gpu_addr, format) at now: the next try waits 2 s, then 4, 8, 16, 32.
    void NoteFailure(uint64_t gpu_addr, uint32_t format, uint64_t now) {
        Entry* e = Find(gpu_addr, format);
        if (!e) {
            e = &recent[next++ & 7];
            *e = Entry{gpu_addr, format, 0, 0};
        }
        e->backoff_ms = e->backoff_ms == 0 ? 2000 : (std::min<uint64_t>)(e->backoff_ms * 2, 32000);
        e->retry_ms = now + e->backoff_ms;
        failures += 1;
    }
    /// True while (gpu_addr, format) is waiting out its backoff.
    bool Waiting(uint64_t gpu_addr, uint32_t format, uint64_t now) {
        const Entry* e = Find(gpu_addr, format);
        return e && now < e->retry_ms;
    }
    void NoteSuccess(uint64_t gpu_addr, uint32_t format) {
        if (Entry* e = Find(gpu_addr, format)) {
            *e = Entry{};
        }
    }
};
inline TexOomSkipState tex_oom_skip;

/// 1.1.0 upload-oom-skip state (see the top of this file). GPU thread only (the texture cache's).
struct UploadOomSkipState {
    uint64_t until_ms = 0;    ///< no new try of a big upload before this (NowMs)
    uint64_t backoff_ms = 0;  ///< 2 s, doubling to 16 s while tries keep failing; 0 after a success
    uint64_t min_failed = 0;  ///< smallest upload that failed in this backoff: bigger ones wait too
    uint64_t failures = 0, skips = 0;
    int lines = 0;

    /// True: skip an upload of `bytes` now without trying (a recent one of this size failed).
    bool Waiting(uint64_t bytes, uint64_t now) const {
        return min_failed != 0 && now < until_ms && bytes >= min_failed;
    }
    void NoteFailure(uint64_t bytes, uint64_t now) {
        backoff_ms = backoff_ms == 0 ? 2000 : (std::min<uint64_t>)(backoff_ms * 2, 16000);
        until_ms = now + backoff_ms;
        min_failed = min_failed == 0 ? bytes : (std::min)(min_failed, bytes);
        failures += 1;
    }
    void NoteSuccess(uint64_t bytes) {
        if (min_failed != 0 && bytes >= min_failed) {
            backoff_ms = 0;
            min_failed = 0;
            until_ms = 0;
        }
    }
};
inline UploadOomSkipState upload_oom_skip;

/// 1.1.0 staging-split / staging-burst counters (agent BH). Written on the GPU thread, read by the
/// 5 s memory report (texture_cache.h), which prints what changed since its last line.
struct StagingSplitStats {
    std::atomic<uint64_t> image_uploads{}, image_downloads{}, buffer_uploads{}, buffer_downloads{};
    std::atomic<uint64_t> chunks{};      ///< staging requests the splits made
    std::atomic<uint64_t> split_bytes{}; ///< bytes moved through split requests
    std::atomic<uint64_t> oversize{};    ///< pieces still over 8 MiB (one block row / slab alone)
    std::atomic<uint64_t> fallback{};    ///< > 8 MiB requests the split could not cut (whole buffer)
    std::atomic<uint64_t> largest_request{}; ///< biggest staging request since the last report
    std::atomic<uint64_t> created[4]{};  ///< staging buffers created by kind (0 device local, 1 upload, 2 download)
    std::atomic<uint64_t> burst_served{}, burst_bytes{}, burst_created{}, burst_live{}, burst_full{};
    void NoteRequest(uint64_t bytes) {
        uint64_t prev = largest_request.load(std::memory_order_relaxed);
        while (bytes > prev && !largest_request.compare_exchange_weak(prev, bytes, std::memory_order_relaxed)) {
        }
    }
};
inline StagingSplitStats staging_split;

inline uint64_t NowMs() {
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
}

inline const Flags& GetFlags() {
    static const Flags flags = [] {
        Flags f;
        f.log = !Flag("mem-log-off");
        f.staging_exact = !Flag("staging-pow2");
        f.tc_budget = !Flag("no-tc-budget");
        f.guard = !Flag("no-mem-guard");
#ifdef __OPENORBIS__
        if (f.tc_budget) {
            if (FILE* file = std::fopen("/data/switch-emu/tc-budget", "r")) {
                unsigned long long v[4] = {};
                const int n = std::fscanf(file, "%llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3]);
                std::fclose(file);
                if (n >= 1 && v[0] > 0) f.expected = v[0] << 20;
                if (n >= 2 && v[1] > 0) f.critical = v[1] << 20;
                if (n >= 3 && v[2] > 0) f.low_free = v[2] << 20;
                if (n >= 4 && v[3] > 0) f.critical_free = v[3] << 20;
            }
            if (f.critical < f.expected) {
                f.critical = f.expected;
            }
            if (f.low_free < f.critical_free) {
                f.low_free = f.critical_free;
            }
        }
        if (FILE* file = std::fopen("/data/switch-emu/mem-guard", "r")) {
            unsigned long long v = 0;
            if (std::fscanf(file, "%llu", &v) == 1 && v > 0) f.guard_free = v << 20;
            std::fclose(file);
        }
        f.guard2 = !Flag("no-mem-guard2"); // 0.4.0: default on (A/B zmem4)
        if (f.guard2) {
            if (FILE* file = std::fopen("/data/switch-emu/mem-guard2", "r")) {
                unsigned long long v[4] = {};
                const int n = std::fscanf(file, "%llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3]);
                std::fclose(file);
                if (n >= 1 && v[0] > 0) f.guard2_trigger = v[0] << 20;
                if (n >= 2 && v[1] > 0) f.guard2_target = v[1] << 20;
                if (n >= 3 && v[2] > 0) f.guard2_min_frames = v[2];
                if (n >= 4 && v[3] > 0) f.guard2_min_ms = v[3];
            }
            if (f.guard2_target < f.guard2_trigger + (64ull << 20)) {
                f.guard2_target = f.guard2_trigger + (64ull << 20);
            }
        }
#endif
        // 0.8.2-dev5 (PM): opt-in. Dread showed exploding geometry on dev4 near a trim; the gain is small.
        f.vma_trim = Flag("vma-trim");               // 0.8.2: opt-in (was default on with vma-trim-off)
        f.vma_trim_always = Flag("vma-trim-always"); // 0.8.2: opt-in (A/B)
        Trace("memory: 0.8.2 vma-trim %s (opt-in: flag file vma-trim; frees empty VMA blocks when the largest free "
              "block is under 1024 MiB or the app heap is short), vma-trim-always %s (opt-in: every second)",
              f.vma_trim ? "on" : "off", f.vma_trim_always ? "on" : "off");
        f.oom_relief = !Flag("gpu-oom-relief-off"); // 0.8.2: default on
        Trace("memory: 0.8.2 gpu-oom-relief %s (default; off: gpu-oom-relief-off; a failed GPU allocation frees "
              "staging buffers, empty VMA blocks and idle app-heap memory, then retries twice before giving up)",
              f.oom_relief ? "on" : "off");
        f.dram_guard = f.guard2 && !Flag("dram-guard-off"); // 1.1.0: default on (part of mem-guard2)
        Trace("memory: 1.1.0 dram-guard %s (default; off: dram-guard-off; largest free block under %llu MiB or a "
              "failed DRAM commit: evict by the largest free block alone, dedicated images first, then free empty "
              "VMA blocks)",
              f.dram_guard ? "on" : "off", (unsigned long long)(kDramGuardTrigger >> 20));
#ifdef __OPENORBIS__
        f.tex_oom_skip = !Flag("tex-oom-skip-off"); // 1.1.0: default on
#endif
        Trace("memory: 1.1.0 tex-oom-skip %s (default; off: tex-oom-skip-off; a sampled texture that can't get GPU "
              "memory after gpu-oom-relief is skipped (drawn black, retried later) instead of aborting)",
              f.tex_oom_skip ? "on" : "off");
#ifdef __OPENORBIS__
        f.upload_oom_skip = !Flag("upload-oom-skip-off"); // 1.1.0: default on
        f.submit_oom_wait = !Flag("submit-oom-wait-off"); // 1.1.0: default on
#endif
        Trace("memory: 1.1.0 upload-oom-skip %s (default; off: upload-oom-skip-off; a texture upload whose staging "
              "buffer can't get GPU memory is skipped and done later), submit-oom-wait %s (default; off: "
              "submit-oom-wait-off; vkQueueSubmit out of memory retries for up to 3 s)",
              f.upload_oom_skip ? "on" : "off", f.submit_oom_wait ? "on" : "off");
#ifdef __OPENORBIS__
        f.alloc_guard = f.guard2 && !Flag("alloc-guard-off");          // 1.1.0: default on
        f.alloc_rate_scale = f.alloc_guard && !Flag("alloc-rate-scale-off"); // 1.1.0: default on
        f.oom_drain = !Flag("oom-drain-off");                          // 1.1.0: default on
#endif
        Trace("memory: 1.1.0 alloc-guard %s (default with mem-guard2; off: alloc-guard-off; every 16 MiB of GPU "
              "allocations checks the largest free block now and evicts at the next draw, then waits for the GPU "
              "and frees at once), alloc-rate-scale %s (off: alloc-rate-scale-off; trigger 192 MiB, 384 MiB after "
              "64 MiB in 2-4 s), oom-drain %s (off: oom-drain-off; before an out-of-memory abort: wait for the GPU, "
              "free what is pending, retry for up to 1.5 s)",
              f.alloc_guard ? "on" : "off", f.alloc_rate_scale ? "on" : "off", f.oom_drain ? "on" : "off");
#ifdef __OPENORBIS__
        f.staging_split = !Flag("staging-split-off"); // 1.1.0: default on
        f.staging_burst = !Flag("staging-burst-off"); // 1.1.0: default on
#endif
        Trace("memory: 1.1.0 staging-split %s (default; off: staging-split-off; texture and buffer uploads/downloads "
              "over 8 MiB use staging chunks of at most 8 MiB, no dedicated contiguous allocation), staging-burst %s "
              "(default; off: staging-burst-off; while the stream buffer is busy, small uploads share pooled 8 MiB "
              "buffers instead of one new buffer each)",
              f.staging_split ? "on" : "off", f.staging_burst ? "on" : "off");
        Trace("memory: 0.4.0 mem-guard2 %s (default; off: no-mem-guard2; trigger %llu MiB available = largest free block + VMA slack, target %llu "
              "MiB, textures used in the last %llu frames / %llu ms kept; replaces mem-guard and the GC's free-memory "
              "test when on)",
              f.guard2 ? "on" : "off", (unsigned long long)(f.guard2_trigger >> 20),
              (unsigned long long)(f.guard2_target >> 20), (unsigned long long)f.guard2_min_frames,
              (unsigned long long)f.guard2_min_ms);
        Trace("memory: 0.3.0 flags: breakdown log %s (mem-log-off), staging-exact %s (staging-pow2), tc-budget %s "
              "(no-tc-budget; expected %llu MiB, critical %llu MiB, collect below %llu MiB free, aggressively below "
              "%llu MiB), mem-guard %s (no-mem-guard; below %llu MiB free)",
              f.log ? "on" : "off", f.staging_exact ? "on" : "off", f.tc_budget ? "on" : "off",
              (unsigned long long)(f.expected >> 20), (unsigned long long)(f.critical >> 20),
              (unsigned long long)(f.low_free >> 20), (unsigned long long)(f.critical_free >> 20),
              f.guard ? "on" : "off", (unsigned long long)(f.guard_free >> 20));
        return f;
    }();
    return flags;
}

#ifdef __OPENORBIS__
/// 0.8.2 gpu-oom-relief: the GPU thread (the texture cache's, which owns VMA), recorded by
/// MaybeTrimVma on its first call. VMA work in the relief only happens on that thread.
inline std::atomic<std::thread::id> gpu_thread_id{};
/// Until when (NowMs) the texture guard behaves as in an emergency after a GPU out-of-memory event.
inline std::atomic<uint64_t> oom_emergency_until{0};
#endif

/// 0.8.2 gpu-oom-relief: true for 5 s after a failed GPU allocation (texture_cache.h PS4Guard2:
/// evict as in an emergency at the next draws, outside the failing call).
inline bool OomEmergency(uint64_t now) {
#ifdef __OPENORBIS__
    return now < oom_emergency_until.load(std::memory_order_relaxed);
#else
    (void)now;
    return false;
#endif
}

/// 1.1.0 dram-guard: true for 5 s after a DRAM chunk commit failed (common/host_memory.cpp counts
/// them; a thread may be waiting in dram-commit-wait right now). GPU thread only (PS4Guard2).
inline bool DramCommitFailing(uint64_t now) {
#ifdef __OPENORBIS__
    static uint64_t seen = 0, until = 0;
    if (ps4_dram_commit_failures) {
        const uint64_t failures = ps4_dram_commit_failures();
        if (failures != seen) {
            seen = failures;
            until = now + 5000;
        }
    }
    return now < until;
#else
    (void)now;
    return false;
#endif
}

/// 0.8.2 heap-trim, periodic part (ps4_runtime.cpp ps4_heap_trim(0), which also rate-limits:
/// >= 5 s apart, not within 30 s of heap growth). GPU thread, from MaybeTrimVma.
inline void MaybeTrimHeap(uint64_t now) {
#ifdef __OPENORBIS__
    static uint64_t last = 0;
    if (!ps4_heap_trim || now - last < 5000) {
        return;
    }
    last = now;
    if (DirectMemoryFree() < (1024ull << 20)) { // largest free block, cached by ps4sup (<= 500 ms)
        ps4_heap_trim(0);
    }
#else
    (void)now;
#endif
}

/// 1.1.0 alloc-guard / oom-drain (see the top of this file).
inline constexpr uint64_t kAllocGuardTrigger = 192ull << 20;     ///< largest free block below this: pressure
inline constexpr uint64_t kAllocGuardTriggerFast = 384ull << 20; ///< ... while allocating fast (alloc-rate-scale)
inline constexpr uint64_t kAllocFastBytes = 64ull << 20;         ///< "fast": this much in the last 2-4 s
inline constexpr uint64_t kAllocCheckStep = 16ull << 20;         ///< a fresh direct-memory check every this much
inline constexpr uint64_t kAllocRunStep = 32ull << 20;           ///< MiB rate limit between runs (doubles to 256)

/// Allocation kinds for NoteGpuAlloc (and the "allocated since the last line" counts).
enum AllocKind : int { kAllocImage = 0, kAllocBufferDevice = 1, kAllocBufferUpload = 2, kAllocBufferOther = 3,
                       kAllocCommit = 4, kAllocKinds = 5 };

struct AllocPressure {
    std::atomic<uint64_t> since_check{0};        ///< bytes allocated since the last direct-memory check
    std::atomic<uint64_t> since_run{0};          ///< bytes allocated since the last guard run
    std::atomic<uint64_t> run_step{kAllocRunStep}; ///< bytes needed before the next run (MiB rate limit)
    std::atomic<uint64_t> last_run_largest{0};   ///< largest free block after the last run (0 = no run yet)
    std::atomic<uint64_t> window_start{0}, window_bytes{0}, prev_window_bytes{0}; ///< 2 s windows (rate)
    std::atomic<int> pending{0};                 ///< 1 pressure, 2 emergency: the next draw/dispatch runs the guard
    std::atomic<uint64_t> pending_largest{0};
    std::atomic<uint64_t> checks{0}, triggers{0};
    std::atomic<uint64_t> kind_count[kAllocKinds]{}, kind_bytes[kAllocKinds]{}; ///< since the last alloc-guard line
    std::atomic<uint64_t> total_count[kAllocKinds]{}, total_bytes[kAllocKinds]{}; ///< since boot (5 s report deltas)
};
inline AllocPressure alloc_pressure;

/// Bytes allocated in the last 2-4 s (two 2 s windows; races only blur the figure).
inline uint64_t RecentAllocBytes(uint64_t now) {
    auto& a = alloc_pressure;
    uint64_t start = a.window_start.load(std::memory_order_relaxed);
    if (start == 0) {
        a.window_start.compare_exchange_strong(start, now, std::memory_order_relaxed);
    } else if (now - start >= 2000 && a.window_start.compare_exchange_strong(start, now, std::memory_order_relaxed)) {
        const uint64_t current = a.window_bytes.exchange(0, std::memory_order_relaxed);
        a.prev_window_bytes.store(now - start < 4000 ? current : 0, std::memory_order_relaxed);
    }
    return a.window_bytes.load(std::memory_order_relaxed) + a.prev_window_bytes.load(std::memory_order_relaxed);
}

/// The largest-free-block trigger now: 192 MiB, 384 MiB after a fast burst (alloc-rate-scale).
inline uint64_t AllocGuardTrigger(uint64_t now) {
    if (GetFlags().alloc_rate_scale && RecentAllocBytes(now) >= kAllocFastBytes) {
        return kAllocGuardTriggerFast;
    }
    return kAllocGuardTrigger;
}

/// 1.1.0 alloc-guard: called by vulkan_memory_allocator.cpp after every successful VMA allocation (any
/// thread; nothing here touches VMA or the caches). Only flags pressure; the guard itself runs at the
/// next draw or dispatch (TextureCache::PS4AllocPressurePoint), where evicting is safe.
inline void NoteGpuAlloc(int kind, uint64_t bytes) {
#ifdef __OPENORBIS__
    if (!GetFlags().alloc_guard) {
        return;
    }
    auto& a = alloc_pressure;
    a.kind_count[kind].fetch_add(1, std::memory_order_relaxed);
    a.kind_bytes[kind].fetch_add(bytes, std::memory_order_relaxed);
    a.total_count[kind].fetch_add(1, std::memory_order_relaxed);
    a.total_bytes[kind].fetch_add(bytes, std::memory_order_relaxed);
    a.window_bytes.fetch_add(bytes, std::memory_order_relaxed);
    const uint64_t since_run = a.since_run.fetch_add(bytes, std::memory_order_relaxed) + bytes;
    const uint64_t since = a.since_check.fetch_add(bytes, std::memory_order_relaxed) + bytes;
    if (since < kAllocCheckStep && bytes < (8ull << 20)) {
        return;
    }
    a.since_check.store(0, std::memory_order_relaxed);
    const uint64_t now = NowMs();
    const uint64_t largest = DirectMemoryFreeNow();
    a.checks.fetch_add(1, std::memory_order_relaxed);
    if (largest >= AllocGuardTrigger(now)) {
        return;
    }
    const bool emergency = largest < (64ull << 20);
    const uint64_t last = a.last_run_largest.load(std::memory_order_relaxed);
    // Emergency: a quarter of the step (8 MiB, up to 64 MiB while runs give nothing back).
    const uint64_t step = a.run_step.load(std::memory_order_relaxed) / (emergency ? 4 : 1);
    if (last != 0 && since_run < step && largest + (32ull << 20) > last) {
        return; // MiB rate limit: not enough allocated since the last run and memory didn't fall further
    }
    a.pending_largest.store(largest, std::memory_order_relaxed);
    int expected = a.pending.load(std::memory_order_relaxed);
    const int level = emergency ? 2 : 1;
    while (expected < level && !a.pending.compare_exchange_weak(expected, level, std::memory_order_relaxed)) {
    }
    a.triggers.fetch_add(1, std::memory_order_relaxed);
#else
    (void)kind;
    (void)bytes;
#endif
}

/// 1.1.0 alloc-guard / oom-drain: installed by the texture cache (GPU thread): wait for the GPU, then
/// destroy everything its destruction rings hold and free idle staging buffers and spare VMA blocks.
inline void (*drain_fn)(void* ctx) = nullptr;
inline void* drain_ctx = nullptr;
/// Installed by the Vulkan staging buffer pool: the scheduler's current tick, and after a Finish the
/// re-stamp of the staging buffers / stream buffer regions handed out in the context that Finish
/// submitted (tick >= old_tick) to the new context, where their copies will still be recorded.
inline uint64_t (*scheduler_tick)(void* pool) = nullptr;
inline void (*staging_restamp)(void* pool, uint64_t old_tick) = nullptr;

#ifdef __OPENORBIS__
/// 1.1.0 alloc-guard / oom-drain: set while a drain (TextureCache::PS4DrainDeferred) runs on this
/// thread: its Finish may allocate, fail and come back here, and must not start a nested drain.
inline thread_local bool oom_drain_busy = false;
struct DrainBusyScope {
    DrainBusyScope() {
        oom_drain_busy = true;
    }
    ~DrainBusyScope() {
        oom_drain_busy = false;
    }
    DrainBusyScope(const DrainBusyScope&) = delete;
    DrainBusyScope& operator=(const DrainBusyScope&) = delete;
};
#endif

/// 1.1.0 oom-drain: last resort in vulkan_memory_allocator.cpp after gpu-oom-relief gave up. `retry`
/// tries the allocation again and returns true on success. GPU thread only (the rings, VMA and the
/// staging pool are the GPU thread's); false (throw as before) when off, elsewhere or re-entered.
template <typename Retry>
inline bool OomDrainAndRetry(const char* what, uint64_t bytes, Retry&& retry) {
#ifdef __OPENORBIS__
    if (!GetFlags().oom_drain || !drain_fn || !drain_ctx) {
        return false;
    }
    if (gpu_thread_id.load(std::memory_order_relaxed) != std::this_thread::get_id()) {
        return false;
    }
    if (oom_drain_busy) {
        return false; // an allocation inside a drain's own Finish: no nested drain, throw as before
    }
    oom_emergency_until.store(NowMs() + 5000, std::memory_order_relaxed);
    alloc_pressure.pending.store(2, std::memory_order_relaxed); // the next draw evicts as in an emergency
    const DirectMemoryFreeInfo before = DirectMemoryFreeWalk();
    const uint64_t start = NowMs();
    drain_fn(drain_ctx);
    if (ps4_heap_trim) {
        ps4_heap_trim(1);
    }
    bool ok = retry();
    const DirectMemoryFreeInfo after = DirectMemoryFreeWalk();
    int tries = 1;
    while (!ok && NowMs() - start < 1500) {
        // Nothing more to free on this thread: give other threads (DRAM decommit, async decodes,
        // the app heap) 100 ms, then try again.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (ps4_heap_trim) {
            ps4_heap_trim(1);
        }
        ok = retry();
        ++tries;
    }
    static int lines = 0;
    if (lines < 32) {
        ++lines;
        Trace("gpumem: 1.1.0 oom-drain: %s of %llu KiB %s after %d tries in %llu ms; drain: direct memory free %llu -> "
              "%llu MiB (largest %llu -> %llu)",
              what, (unsigned long long)(bytes >> 10), ok ? "succeeded" : "STILL FAILED", tries,
              (unsigned long long)(NowMs() - start), (unsigned long long)(before.total >> 20),
              (unsigned long long)(after.total >> 20), (unsigned long long)(before.largest >> 20),
              (unsigned long long)(after.largest >> 20));
    }
    return ok;
#else
    (void)what;
    (void)bytes;
    (void)retry;
    return false;
#endif
}

/// 0.8.2 gpu-oom-relief (see the top of this file): called by vulkan_memory_allocator.cpp when an
/// allocation of `bytes` (0 = unknown) for `what` failed with `vk_result`, before retry `attempt`
/// (1, 2). Frees what can be freed at once. False: off (or not the PS4) - throw as before.
inline bool RelieveGpuMemoryPressure(const char* what, uint64_t bytes, int attempt, int vk_result) {
#ifdef __OPENORBIS__
    if (!GetFlags().oom_relief) {
        return false;
    }
    static thread_local bool busy = false; // a free below must not re-enter (it doesn't allocate)
    if (busy) {
        return false;
    }
    busy = true;
    const uint64_t now = NowMs();
    oom_emergency_until.store(now + 5000, std::memory_order_relaxed);
    const bool gpu_thread = gpu_thread_id.load(std::memory_order_relaxed) == std::this_thread::get_id();
    const DirectMemoryFreeInfo before = DirectMemoryFreeWalk();
    const auto staging_total = [] {
        return uint64_t(counters.staging_bytes[0] + counters.staging_bytes[1] + counters.staging_bytes[2] +
                        counters.staging_bytes[3]);
    };
    const uint64_t staging_before = staging_total();
    if (gpu_thread && release_free_staging) {
        release_free_staging(release_free_staging_pool); // whole free staging buffers (GPU done with them)
    }
    const uint64_t staging_after = staging_total();
    VmaTrimResult vr;
    if (gpu_thread && vma_trim && vma_allocator) {
        vma_trim(vma_allocator, &vr); // empty VMA blocks (RADV gives them back once the GPU is past them)
    }
    const unsigned long long heap = ps4_heap_trim ? ps4_heap_trim(1) : 0;
    const DirectMemoryFreeInfo after = DirectMemoryFreeWalk();
    const VmaInfo vma = GetVmaInfo();
    Trace("gpumem: 0.8.2 gpu-oom-relief: %s of %llu KiB failed (VkResult %d), retry %d: freed staging %llu MiB, "
          "%llu empty VMA blocks %llu MiB%s, app heap %llu MiB; direct memory free %llu -> %llu MiB (largest %llu -> "
          "%llu); VMA %llu MiB in %llu blocks, %llu used",
          what, (unsigned long long)(bytes >> 10), vk_result, attempt,
          (unsigned long long)((staging_before > staging_after ? staging_before - staging_after : 0) >> 20),
          (unsigned long long)vr.blocks_freed, (unsigned long long)(vr.bytes_freed >> 20),
          gpu_thread ? "" : " (not the GPU thread: no VMA work)", heap >> 20,
          (unsigned long long)(before.total >> 20), (unsigned long long)(after.total >> 20),
          (unsigned long long)(before.largest >> 20), (unsigned long long)(after.largest >> 20),
          (unsigned long long)(vma.block_bytes >> 20), (unsigned long long)vma.block_count,
          (unsigned long long)(vma.allocation_bytes >> 20));
    busy = false;
    return true;
#else
    (void)what;
    (void)bytes;
    (void)attempt;
    (void)vk_result;
    return false;
#endif
}

/// 0.8.2 vma-trim (see the top of this file). GPU thread only (the texture cache's: the same thread
/// that creates and frees VMA memory; the allocator is externally synchronised). Called between
/// draws (PS4LowMemoryGuard, every >= 50 ms) and once a frame (TickFrame).
inline void MaybeTrimVma(uint64_t now) {
#ifdef __OPENORBIS__
    static const bool recorded = [] { // 0.8.2 gpu-oom-relief: this is the thread that owns VMA
        gpu_thread_id.store(std::this_thread::get_id(), std::memory_order_relaxed);
        return true;
    }();
    (void)recorded;
    MaybeTrimHeap(now); // 0.8.2 heap-trim (periodic; off: heap-trim-off / heap-trim-periodic-off)
    const Flags& flags = GetFlags();
    if ((!flags.vma_trim && !flags.vma_trim_always) || !vma_trim || !vma_allocator) {
        return;
    }
    static uint64_t last_trim = 0;
    static uint64_t interval = 1000;      // ms between pressure trims: 1 s, doubled to 16 s on churn
    static uint64_t bytes_after_last = 0; // VMA block bytes right after the last trim that freed
    static unsigned heap_seen = 0;
    static uint64_t log_last = 0, log_runs = 0, log_blocks = 0, log_bytes = 0;
    static uint64_t total_runs = 0, total_blocks = 0, total_bytes = 0;
    const unsigned heap_short = ps4_heap_short_count ? ps4_heap_short_count() : 0;
    const bool heap_asked = heap_short != heap_seen;
    if (now - last_trim < (heap_asked ? 100 : interval)) {
        return;
    }
    const uint64_t largest = DirectMemoryFree(); // largest free block, cached by ps4sup (<= 500 ms)
    const bool low = largest < (1024ull << 20);
    if (!heap_asked && !low && !flags.vma_trim_always) {
        return;
    }
    // Nothing to give back without some slack (VMA's smallest block: 1/8 of the block size, 8 MiB by default).
    const VmaInfo info = GetVmaInfo();
    if (info.valid && info.Slack() < (2ull << 20)) {
        heap_seen = heap_short;
        return;
    }
    heap_seen = heap_short;
    last_trim = now;
    // Churn: VMA made new blocks since the last trim that freed some: trim less often.
    if (bytes_after_last != 0) {
        interval = info.block_bytes > bytes_after_last ? (std::min<uint64_t>)(interval * 2, 16000)
                                                       : (std::max<uint64_t>)(interval / 2, 1000);
        bytes_after_last = 0;
    }
    VmaTrimResult r;
    vma_trim(vma_allocator, &r);
    ++total_runs;
    ++log_runs;
    if (r.blocks_freed == 0) {
        return;
    }
    bytes_after_last = r.bytes_before - r.bytes_freed;
    total_blocks += r.blocks_freed;
    total_bytes += r.bytes_freed;
    log_blocks += r.blocks_freed;
    log_bytes += r.bytes_freed;
    // A boot-trace line costs ~25 ms on the GPU thread: one every 10 s at most (sooner if the heap asked).
    if (log_last == 0 || now - log_last >= 10000 || (heap_asked && now - log_last >= 2000)) {
        Trace("memory: 0.8.2 vma-trim: freed %llu empty VMA blocks, %llu MiB (now %llu blocks, %llu MiB; %s; "
              "largest free block %llu MiB before, given back once the GPU is done); since the last line %llu "
              "runs freed %llu blocks %llu MiB; so far %llu runs, %llu blocks, %llu MiB; next interval %llu ms",
              (unsigned long long)r.blocks_freed, (unsigned long long)(r.bytes_freed >> 20),
              (unsigned long long)(r.blocks_before - r.blocks_freed),
              (unsigned long long)((r.bytes_before - r.bytes_freed) >> 20),
              heap_asked ? "the app heap asked" : (low ? "direct memory low" : "vma-trim-always"),
              (unsigned long long)(largest >> 20), (unsigned long long)log_runs,
              (unsigned long long)log_blocks, (unsigned long long)(log_bytes >> 20),
              (unsigned long long)total_runs, (unsigned long long)total_blocks,
              (unsigned long long)(total_bytes >> 20), (unsigned long long)interval);
        log_last = now;
        log_runs = log_blocks = log_bytes = 0;
    }
#else
    (void)now;
#endif
}

} // namespace VideoCommon::PS4Mem
