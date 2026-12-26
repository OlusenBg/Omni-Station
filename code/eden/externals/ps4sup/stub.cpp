// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <errno.h>
#include <stddef.h>
#include <stdio.h>

#define STUB_WEAK(name) \
    extern "C" void name() { \
        printf("called " #name); \
        asm volatile("ud2"); \
    }

#define STUB_ZERO(name) \
    extern "C" int name() { \
        printf("called " #name " = ret zero"); \
        return 0; \
    }


// __cxa_thread_atexit_impl: real implementation in dps4/ps4_runtime.cpp.

// getentropy(): referenced weakly (so not pulled in automatically) and missing from the OpenOrbis
// libc, which create-fself rejects as an unresolved import. Backed by the system RNG, which
// returns at most 64 bytes per call.
extern "C" int sceRandomGetRandomNumber(void* buf, size_t size);
extern "C" int getentropy(void* buffer, size_t length) {
    if (length > 256) {
        errno = EIO;
        return -1;
    }
    auto* out = static_cast<unsigned char*>(buffer);
    while (length > 0) {
        const size_t chunk = length < 64 ? length : 64;
        if (sceRandomGetRandomNumber(out, chunk) != 0) {
            errno = EIO;
            return -1;
        }
        out += chunk;
        length -= chunk;
    }
    return 0;
}

STUB_WEAK(ZSTD_trace_compress_begin)
STUB_WEAK(ZSTD_trace_compress_end)
STUB_WEAK(ZSTD_trace_decompress_begin)
STUB_WEAK(ZSTD_trace_decompress_end)

extern "C" thread_local struct {
    char pad[512];
} _ThreadRuneLocale = {};
extern "C" struct {
    char pad[512];
} __h_errno = {};

FILE* __stderrp = stdout;
FILE* __stdinp = stdin;

#undef STUB_WEAK

// THIS MAKES STD::COUT AND SUCH WORK :)
#include <iostream>
std::ios_base::Init init;

// Lag spike diagnostics (vk_swapchain.cpp reports them with long frames): fastmem faults that
// dynarmic handled, and new pipelines built by the Vulkan pipeline cache.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <time.h>
#include <sys/stat.h>
std::atomic<unsigned long long> ps4_fastmem_faults{0};
std::atomic<unsigned long long> ps4_pipelines_built{0};
extern "C" void ps4_count_fastmem_fault() {
    ps4_fastmem_faults.fetch_add(1, std::memory_order_relaxed);
}

// dynarmic: a core's code cache filled up and is thrown away (everything recompiles: a hitch).
extern "C" void ps4_boot_trace(const char* stage);
extern "C" void ps4_jit_cache_full(unsigned core, unsigned long long size) {
    static std::atomic<unsigned> count{0};
    char line[128];
    snprintf(line, sizeof(line), "jit: core %u code cache full (%llu MiB), cleared - %u so far", core,
             size >> 20, count.fetch_add(1, std::memory_order_relaxed) + 1);
    ps4_boot_trace(line);
}

// dynarmic (backend/x64/ps4_fastmem_share.h, 0.1.8): the fastmem fallback after a fault. Event 0 = a
// block newly marked no-fastmem (shared by all cores), 1 = a block invalidated to recompile after a
// fault, 2 = a fault in a block another core had already marked. Called from the fault handler
// (synchronous, from JIT code); at most one "jit: fastmem fallback" line every 5 s, and only while
// faults happen. Next to the perf: lines' "fastmem faults": with jit-fault-legacy, marks and stale
// stay 0 and recompiles = faults that recompiled.
// 0.1.9 additions (all rate-limited into the same 5 s report):
// events 3-8 (ps4_fastmem_share.h): stale old copy / stale other core / site patched / site too
// short / block dropped by another core's mark (jit-xcore) / fault that really invalidated;
// ps4_fastmem_fault_class (common/host_memory.cpp NoteFault): kind of memory a fault hit and the
// arena lock wait; ps4_fault_handler_stat (dynarmic exception_handler_posix.cpp): TSC ticks in the
// JIT fault handler; ps4_jit_compile_stat (dynarmic a64/a32_interface.cpp): ticks per block
// compile; ps4_fault_bench_result: the boot-time signal round trip (us).
extern "C" uint64_t sceKernelGetTscFrequency();
static std::atomic<unsigned long long> g_fault_kind[5];
static std::atomic<unsigned long long> g_fault_lock_ticks{0}, g_fault_classified{0};
static std::atomic<unsigned long long> g_fault_handler_ticks{0}, g_fault_handled{0};
static std::atomic<unsigned long long> g_compile_ticks{0}, g_compiles{0};
static std::atomic<double> g_bench_us{0.0};
static void ps4_fault_report_maybe();
extern "C" void ps4_fastmem_fault_class(int kind, unsigned long long lock_ticks) {
    if (kind < 0 || kind > 4)
        return;
    g_fault_kind[kind].fetch_add(1, std::memory_order_relaxed);
    g_fault_lock_ticks.fetch_add(lock_ticks, std::memory_order_relaxed);
    g_fault_classified.fetch_add(1, std::memory_order_relaxed);
}
extern "C" void ps4_fault_handler_stat(unsigned long long ticks) {
    g_fault_handler_ticks.fetch_add(ticks, std::memory_order_relaxed);
    g_fault_handled.fetch_add(1, std::memory_order_relaxed);
}
extern "C" void ps4_jit_compile_stat(unsigned long long ticks) {
    g_compile_ticks.fetch_add(ticks, std::memory_order_relaxed);
    g_compiles.fetch_add(1, std::memory_order_relaxed);
    ps4_fault_report_maybe();
}
extern "C" void ps4_fault_bench_result(double us) {
    g_bench_us.store(us, std::memory_order_relaxed);
}
// 1.1.0 (agent AG): running totals for the frame profile (sampler.cpp, logs/frametime.log):
// [0] us compiling JIT blocks, [1] blocks compiled, [2] us in the JIT fault handler, [3] faults it
// handled, [4] fastmem faults counted, [5] Vulkan pipelines built, [6] the boot-time signal round
// trip in ns (0: not measured). Plain loads: cheap, from the sampler thread once a second.
extern "C" void ps4_profile_jit_counters(unsigned long long* out, int n) {
    static const double tsc_us = double(sceKernelGetTscFrequency()) / 1e6;
    const unsigned long long v[7] = {
        tsc_us > 0 ? (unsigned long long)(double(g_compile_ticks.load(std::memory_order_relaxed)) / tsc_us) : 0,
        g_compiles.load(std::memory_order_relaxed),
        tsc_us > 0 ? (unsigned long long)(double(g_fault_handler_ticks.load(std::memory_order_relaxed)) / tsc_us) : 0,
        g_fault_handled.load(std::memory_order_relaxed),
        ps4_fastmem_faults.load(std::memory_order_relaxed),
        ps4_pipelines_built.load(std::memory_order_relaxed),
        (unsigned long long)(g_bench_us.load(std::memory_order_relaxed) * 1000.0)};
    for (int i = 0; i < n && i < 7; i++)
        out[i] = v[i];
}

// 0.4.0 (agent R, /data/switch-emu/jit-fault-regions, off by default): which guest memory the JIT
// faults hit - per 1 MiB region, all kinds and "unmappable-16K" (kind 4) - printed with the fault
// detail line as the top regions of the window. Lock-free open addressing (the faults come from
// signal handlers on several threads); the window's table is cleared after each report (a race
// there only loses a count). Compare the regions with the guest's mappings (thread stacks are
// svcMapMemory aliases in the stack region).
namespace {
constexpr int kRegionSlots = 512;
struct RegionSlot {
    std::atomic<unsigned long long> key{0}; // (guest address >> 20) + 1; 0 = free
    std::atomic<unsigned> all{0}, unmappable{0};
    std::atomic<unsigned long long> first{0}; // the first faulting address seen in it
};
RegionSlot g_regions[kRegionSlots];
std::atomic<unsigned> g_regions_dropped{0};
bool FaultRegionsOn() {
    static const int on = [] {
        struct stat st; // (stat, not fopen: the first call may come from the fault handler)
        const bool f = stat("/data/switch-emu/jit-fault-regions", &st) == 0;
        ps4_boot_trace(f ? "jit: fault regions on (jit-fault-regions): top guest 1 MiB regions per 5 s window"
                         : "jit: fault regions off");
        return f ? 1 : 0;
    }();
    return on != 0;
}
} // namespace

extern "C" void ps4_fault_region_note(unsigned long long guest_address, int kind) {
    if (!FaultRegionsOn())
        return;
    const unsigned long long key = (guest_address >> 20) + 1;
    unsigned idx = unsigned((key * 0x9E3779B97F4A7C15ull) >> 55) % kRegionSlots;
    for (int probe = 0; probe < 32; probe++, idx = (idx + 1) % kRegionSlots) {
        RegionSlot& slot = g_regions[idx];
        unsigned long long cur = slot.key.load(std::memory_order_relaxed);
        if (cur == 0 && slot.key.compare_exchange_strong(cur, key, std::memory_order_relaxed)) {
            slot.first.store(guest_address, std::memory_order_relaxed);
            cur = key;
        }
        if (cur == key) {
            slot.all.fetch_add(1, std::memory_order_relaxed);
            if (kind == 4)
                slot.unmappable.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    g_regions_dropped.fetch_add(1, std::memory_order_relaxed);
}

static void ps4_fault_regions_report() {
    struct Top {
        unsigned long long key, first;
        unsigned all, unmappable;
    };
    Top top[8] = {};
    int used = 0;
    for (auto& slot : g_regions) {
        const unsigned long long key = slot.key.load(std::memory_order_relaxed);
        if (key == 0)
            continue;
        const Top t{key, slot.first.load(std::memory_order_relaxed), slot.all.exchange(0, std::memory_order_relaxed),
                    slot.unmappable.exchange(0, std::memory_order_relaxed)};
        slot.key.store(0, std::memory_order_relaxed);
        used++;
        int at = 8;
        while (at > 0 && top[at - 1].all < t.all)
            at--;
        if (at < 8) {
            for (int i = 7; i > at; i--)
                top[i] = top[i - 1];
            top[at] = t;
        }
    }
    const unsigned dropped = g_regions_dropped.exchange(0, std::memory_order_relaxed);
    if (used == 0)
        return;
    char line[768];
    int at = snprintf(line, sizeof(line), "jit: fault regions (%d MiB regions hit, %u not counted):", used, dropped);
    for (int i = 0; i < 8 && top[i].all != 0 && at < int(sizeof(line)) - 80; i++)
        at += snprintf(line + at, sizeof(line) - size_t(at), " %#llx %u (%u unmappable, first %#llx)%s",
                       (top[i].key - 1) << 20, top[i].all, top[i].unmappable, top[i].first, i < 7 ? ";" : "");
    ps4_boot_trace(line);
}

// 1.1.0 (agent AU): which guest blocks fault, per 5 s window - the faulting block's guest PC (the
// "jit: 1.1.0 fault blocks" line next to the fault detail line). Always on: it only runs on JIT
// faults. Lock-free open addressing like the region table (signal handlers on several threads);
// cleared after each report (a race there only loses a count).
namespace {
constexpr int kPcSlots = 1024;
struct PcSlot {
    std::atomic<unsigned long long> key{0}; // guest PC + 1; 0 = free
    std::atomic<unsigned> all{0}, marked{0}, old_copy{0}, invalidated{0}, unmappable{0};
    std::atomic<unsigned long long> first{0}; // the first guest address that faulted in it
};
PcSlot g_pcs[kPcSlots];
std::atomic<unsigned> g_pcs_dropped{0};
} // namespace

extern "C" void ps4_fault_pc_note(unsigned long long guest_pc, unsigned long long guest_address, int kind, int what) {
    const unsigned long long key = guest_pc + 1;
    unsigned idx = unsigned((key * 0x9E3779B97F4A7C15ull) >> 54) % kPcSlots;
    for (int probe = 0; probe < 32; probe++, idx = (idx + 1) % kPcSlots) {
        PcSlot& slot = g_pcs[idx];
        unsigned long long cur = slot.key.load(std::memory_order_relaxed);
        if (cur == 0 && slot.key.compare_exchange_strong(cur, key, std::memory_order_relaxed)) {
            slot.first.store(guest_address, std::memory_order_relaxed);
            cur = key;
        }
        if (cur == key) {
            slot.all.fetch_add(1, std::memory_order_relaxed);
            if (what & 1)
                slot.marked.fetch_add(1, std::memory_order_relaxed);
            if (what & 2)
                slot.old_copy.fetch_add(1, std::memory_order_relaxed);
            if (what & 4)
                slot.invalidated.fetch_add(1, std::memory_order_relaxed);
            if (kind == 4)
                slot.unmappable.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    g_pcs_dropped.fetch_add(1, std::memory_order_relaxed);
}

static void ps4_fault_pcs_report() {
    struct Top {
        unsigned long long key, first;
        unsigned all, marked, old_copy, invalidated, unmappable;
    };
    constexpr int kTop = 6;
    Top top[kTop] = {};
    int used = 0;
    for (auto& slot : g_pcs) {
        const unsigned long long key = slot.key.load(std::memory_order_relaxed);
        if (key == 0)
            continue;
        const Top t{key,
                    slot.first.load(std::memory_order_relaxed),
                    slot.all.exchange(0, std::memory_order_relaxed),
                    slot.marked.exchange(0, std::memory_order_relaxed),
                    slot.old_copy.exchange(0, std::memory_order_relaxed),
                    slot.invalidated.exchange(0, std::memory_order_relaxed),
                    slot.unmappable.exchange(0, std::memory_order_relaxed)};
        slot.key.store(0, std::memory_order_relaxed);
        used++;
        int at = kTop;
        while (at > 0 && top[at - 1].all < t.all)
            at--;
        if (at < kTop) {
            for (int i = kTop - 1; i > at; i--)
                top[i] = top[i - 1];
            top[at] = t;
        }
    }
    const unsigned dropped = g_pcs_dropped.exchange(0, std::memory_order_relaxed);
    if (used == 0)
        return;
    char line[900];
    int at = snprintf(line, sizeof(line),
                      "jit: 1.1.0 fault blocks (%d blocks faulted, %u not counted); top guest PCs: faults (new marks / in old "
                      "copies / invalidations / unmappable), first guest address:",
                      used, dropped);
    for (int i = 0; i < kTop && top[i].all != 0 && at < int(sizeof(line)) - 110; i++)
        at += snprintf(line + at, sizeof(line) - size_t(at), " %#llx %u (%u/%u/%u/%u) %#llx%s", top[i].key - 1, top[i].all,
                       top[i].marked, top[i].old_copy, top[i].invalidated, top[i].unmappable, top[i].first,
                       i < kTop - 1 ? ";" : "");
    ps4_boot_trace(line);
}

static std::atomic<unsigned long long> g_jit_counts[14];
static std::atomic<long long> g_report_last_ms{0};
static std::atomic<unsigned long long> g_report_faults{0}; // fault events since the last report

extern "C" void ps4_jit_fault_stats(int event) {
    if (event < 0 || event > 13)
        return;
    g_jit_counts[event].fetch_add(1, std::memory_order_relaxed);
    if (event <= 2)
        g_report_faults.fetch_add(1, std::memory_order_relaxed);
    ps4_fault_report_maybe();
}

static void ps4_fault_report_maybe() {
    auto& counts = g_jit_counts;
    auto& last_ms = g_report_last_ms;
    static unsigned long long last[14] = {};
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    const long long ms = static_cast<long long>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
    long long prev = last_ms.load(std::memory_order_relaxed);
    if (prev != 0 && ms - prev < 5000)
        return;
    if (!last_ms.compare_exchange_strong(prev, ms, std::memory_order_relaxed))
        return; // another thread reports
    if (prev == 0)
        return; // first event: start the 5 s window
    unsigned long long c[14];
    for (int i = 0; i < 14; i++)
        c[i] = counts[i].load(std::memory_order_relaxed);
    const bool any_fault = g_report_faults.exchange(0, std::memory_order_relaxed) != 0;
    char line[512];
    if (any_fault) { // (unchanged 0.1.8 line)
        snprintf(line, sizeof(line),
                 "jit: fastmem fallback: +%llu blocks marked, +%llu recompiles, +%llu stale copies in %lld ms "
                 "(total %llu / %llu / %llu)",
                 c[0] - last[0], c[1] - last[1], c[2] - last[2], ms - prev, c[0], c[1], c[2]);
        ps4_boot_trace(line);
    }
    // 0.1.9 detail, per window.
    static unsigned long long last_kind[5] = {}, last_lock = 0, last_cls = 0, last_hticks = 0, last_handled = 0,
                              last_cticks = 0, last_compiles = 0;
    unsigned long long kind[5];
    for (int i = 0; i < 5; i++)
        kind[i] = g_fault_kind[i].load(std::memory_order_relaxed);
    const unsigned long long lock = g_fault_lock_ticks.load(std::memory_order_relaxed);
    const unsigned long long cls = g_fault_classified.load(std::memory_order_relaxed);
    const unsigned long long hticks = g_fault_handler_ticks.load(std::memory_order_relaxed);
    const unsigned long long handled = g_fault_handled.load(std::memory_order_relaxed);
    const unsigned long long cticks = g_compile_ticks.load(std::memory_order_relaxed);
    const unsigned long long compiles = g_compiles.load(std::memory_order_relaxed);
    static const double tsc_us = double(sceKernelGetTscFrequency()) / 1e6;
    const unsigned long long d_handled = handled - last_handled, d_cls = cls - last_cls;
    const double handler_us = d_handled ? double(hticks - last_hticks) / tsc_us / double(d_handled) : 0.0;
    const double lock_us = d_cls ? double(lock - last_lock) / tsc_us / double(d_cls) : 0.0;
    const double bench_us = g_bench_us.load(std::memory_order_relaxed);
    // CPU time the faults cost in this window: signal round trip (boot bench) + JIT handler.
    const double fault_ms = double(d_handled) * (bench_us + handler_us) / 1000.0;
    const double compile_ms = double(cticks - last_cticks) / tsc_us / 1000.0;
    snprintf(line, sizeof(line),
             "jit: fault detail in %lld ms: %llu JIT faults, est. %.1f ms CPU (%.2f us signal + %.2f us handler, "
             "lock wait %.2f us); kinds %llu gpu-page / %llu 16K-neighbour / %llu unmappable-16K / %llu no-page / "
             "%llu now-writable; stale %llu old-copy / %llu other-core; %llu invalidated; sites %llu patched / "
             "%llu too short; xcore %llu dropped; compiles %llu in %.1f ms",
             ms - prev, d_handled, fault_ms, bench_us, handler_us, lock_us, kind[1] - last_kind[1],
             kind[2] - last_kind[2], kind[4] - last_kind[4], kind[0] - last_kind[0], kind[3] - last_kind[3],
             c[3] - last[3], c[4] - last[4], c[8] - last[8], c[5] - last[5], c[6] - last[6], c[7] - last[7],
             compiles - last_compiles, compile_ms);
    if (any_fault || c[7] != last[7] || compile_ms >= 50.0)
        ps4_boot_trace(line);
    if (any_fault && FaultRegionsOn())
        ps4_fault_regions_report();
    if (any_fault) {
        // 1.1.0 (agent AU): what the new fault handling did in this window (jit-base-mark,
        // jit-stale-fault), then the blocks that faulted most.
        snprintf(line, sizeof(line),
                 "jit: 1.1.0 fault handling in %lld ms: %llu base marks (jit-base-mark), %llu old-copy faults kept the "
                 "current copy, %llu dispatch entries cleared (jit-stale-fault); %llu unmappable faults at SP-based "
                 "accesses (%llu so far; jit-sp-pagetable %s)",
                 ms - prev, c[11] - last[11], c[9] - last[9], c[10] - last[10], c[12] - last[12], c[12],
                 c[13] != 0 ? (c[13] != last[13] ? "switched ON in this window" : "on") : "waiting or off");
        ps4_boot_trace(line);
        ps4_fault_pcs_report();
    }
    for (int i = 0; i < 5; i++)
        last_kind[i] = kind[i];
    last_lock = lock;
    last_cls = cls;
    last_hticks = hticks;
    last_handled = handled;
    last_cticks = cticks;
    last_compiles = compiles;
    for (int i = 0; i < 14; i++)
        last[i] = c[i];
}

// The CPU's clock, measured (once, at start; 0.8.2: ~65 ms at 1.6 GHz, was ~190 ms): a chain of dependent adds runs at one per cycle, so
// adds per second is the clock. A PS4 Pro runs its cores at ~2.1 GHz instead of 1.6 in its
// enhanced mode (the PRO package) or with Boost Mode on - this shows which one a run got.
extern "C" int32_t sceKernelIsNeoMode();
extern "C" unsigned ps4_cpu_mhz() {
    static unsigned mhz = 0;
    if (mhz != 0)
        return mhz;
    const auto run = [](unsigned long long iterations) {
        timespec t0{}, t1{};
        unsigned long long x = 0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (unsigned long long i = 0; i < iterations; i++) {
            asm volatile("add $1, %0\n\tadd $1, %0\n\tadd $1, %0\n\tadd $1, %0\n\t"
                         "add $1, %0\n\tadd $1, %0\n\tadd $1, %0\n\tadd $1, %0"
                         : "+r"(x));
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        return double(t1.tv_sec - t0.tv_sec) + double(t1.tv_nsec - t0.tv_nsec) * 1e-9;
    };
    run(1'000'000); // warm up (the core may be clocked down while idle)
    // 0.8.2 (agent K): 4M (32M adds: ~20 ms at 1.6 GHz, ~15 at 2.1) instead of 12M; the best of 3
    // still rules out a preempted run, and the result is shown to 0.1 GHz.
    constexpr unsigned long long kIterations = 4'000'000;
    double best = 1e9;
    for (int i = 0; i < 3; i++)
        best = std::min(best, run(kIterations));
    mhz = unsigned(double(kIterations) * 8.0 / best / 1e6 + 0.5);
    return mhz;
}

extern "C" bool ps4_is_pro_mode() {
    return sceKernelIsNeoMode() != 0;
}

// 0.8.3 (agent V): the console is a PS4 Pro, whatever mode this app runs in. sceKernelHasNeoMode
// is the hardware (1 on a Pro even for an app without Pro support, which then runs in base mode;
// 0 in every base PS4 / Slim trace: "Pro mode 0 (has 0)"); IsNeoMode is only 1 on a Pro.
extern "C" int32_t sceKernelHasNeoMode();
extern "C" bool ps4_is_pro_console() {
    return sceKernelHasNeoMode() != 0 || sceKernelIsNeoMode() != 0;
}

// Boost Mode (a Pro, app in base mode): no API says so, but the CPU then runs ~2.13 GHz instead
// of 1.6 (the base PS4 measures 1580-1590 MHz), so the measured clock shows it.
extern "C" bool ps4_is_boost_mode() {
    return ps4_is_pro_console() && !ps4_is_pro_mode() && ps4_cpu_mhz() >= 1900;
}

// Free direct memory (the largest free block), refreshed at most twice a second: GPU memory and
// the emulated DRAM come out of the same pool, so the texture cache trims itself by what's left
// rather than by the GPU's nominal size (video_core/texture_cache/texture_cache.h).
extern "C" int32_t sceKernelAvailableDirectMemorySize(off_t start, off_t end, size_t alignment, off_t* out_start,
                                                      size_t* out_size);
extern "C" size_t sceKernelGetDirectMemorySize();
static std::atomic<unsigned long long> s_dmem_free{~0ull};
static std::atomic<long long> s_dmem_when{0};

static long long DmemNowMs() {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void DmemRefresh(long long ms) {
    s_dmem_when.store(ms, std::memory_order_relaxed);
    off_t at = 0;
    size_t size = 0;
    if (sceKernelAvailableDirectMemorySize(0, off_t(sceKernelGetDirectMemorySize()), 16 * 1024, &at, &size) == 0)
        s_dmem_free.store(size, std::memory_order_relaxed);
}

extern "C" unsigned long long ps4_direct_memory_free() {
    const long long ms = DmemNowMs();
    if (ms - s_dmem_when.load(std::memory_order_relaxed) >= 500) {
        DmemRefresh(ms);
    }
    return s_dmem_free.load(std::memory_order_relaxed);
}

// 1.1.0 alloc-guard (video_core/texture_cache/ps4_memory.h): the same figure read now, not up to 500 ms
// old (TotK's outdoor load took ~190 MiB in 0.3 s). One kernel call; it also refreshes the cached value.
extern "C" unsigned long long ps4_direct_memory_free_now() {
    DmemRefresh(DmemNowMs());
    return s_dmem_free.load(std::memory_order_relaxed);
}
