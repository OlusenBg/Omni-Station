#include <string>
#include <mutex>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <sys/stat.h>
// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <bit>
#include <cstdlib>

#include "common/settings.h"
#include "core/device_memory.h"
#include "core/arm/dynarmic/arm_dynarmic.h"
#include "core/arm/dynarmic/arm_dynarmic_64.h"
#include "core/arm/dynarmic/dynarmic_exclusive_monitor.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/physical_core.h"

#ifdef __OPENORBIS__
// externals/ps4sup/dps4/ps4_runtime.cpp: /data/switch-emu/jit-big was present when the heap was
// created and the heap left the system flexible memory for bigger code caches.
extern "C" __attribute__((weak)) int ps4_jit_big();
extern "C" __attribute__((weak)) int ps4_jit_dmem(); // jit-dmem: code caches from direct memory
extern "C" __attribute__((weak)) void ps4_boot_trace(const char* line); // externals/ps4sup/crashlog.cpp
#include <sys/mman.h>
extern "C" int32_t sceKernelAvailableFlexibleMemorySize(size_t* size); // libkernel

namespace {
/// 0.3.0 (agent N): code cache sizes of the game's process. Default 64/64/64/16 MiB (dev3 TotK:
/// with the ring cache, 64 MiB caches took gameplay from 0-6 to ~10-12 fps; core 3 is nearly idle).
/// /data/switch-emu/jit-cache-mb (`flagtext jit-cache-mb 80` or `80,80,80,16`) overrides them: MiB for
/// cores 0-3 (one number = cores 0-2; core 3 keeps its default), 16-128.
/// Executable memory comes from the system flexible pool and, once that is full, from regular
/// flexible memory (externals/ps4sup/dps4/ps4_runtime.cpp __wrap_mmap) - which the GPU page table
/// (128 MiB) and the rest of the process still need after the JITs exist. So anything above the
/// 0.1.8 sizes (48/48/48/16, always available) is probed: mapped, and kept only if at least 288 MiB
/// of flexible memory is still free (TotK used ~233 MiB of it after this point). A size that doesn't
/// fit steps down by 8 MiB until one does (at worst the 0.1.8 size), so there is no cliff.
unsigned PS4RequestedCacheMiB(std::size_t core_index, unsigned default_mib, bool* from_flag) {
    *from_flag = false;
    FILE* f = std::fopen("/data/switch-emu/jit-cache-mb", "r");
    if (!f)
        return default_mib;
    unsigned v[4] = {0, 0, 0, 0};
    const int n = std::fscanf(f, "%u,%u,%u,%u", &v[0], &v[1], &v[2], &v[3]);
    std::fclose(f);
    unsigned mib = default_mib;
    if (n == 1 && core_index != 3)
        mib = v[0];
    else if (n >= 2 && core_index < std::size_t(n))
        mib = v[core_index];
    else
        return default_mib;
    *from_flag = true;
    return mib < 16 ? 16 : (mib > 128 ? 128 : mib);
}

/// Whether a code cache of `mib` MiB can be had now with 288 MiB of flexible memory left over
/// (`avail`: flexible memory free while it was mapped; 0 when it couldn't be mapped at all).
bool PS4CacheFits(unsigned mib, std::size_t* avail) {
    constexpr std::size_t reserve = std::size_t(288) << 20;
    const std::size_t bytes = std::size_t(mib) << 20;
    *avail = 0;
    void* probe = mmap(nullptr, bytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (probe == MAP_FAILED)
        return false;
    const bool ok = sceKernelAvailableFlexibleMemorySize(avail) == 0 && *avail >= reserve;
    munmap(probe, bytes);
    return ok;
}

/// `default_mib`: this core's default size; `safe_mib`: the 0.1.8 size, taken without a probe.
unsigned PS4CacheMiB(std::size_t core_index, unsigned default_mib, unsigned safe_mib) {
    bool from_flag = false;
    const unsigned want = PS4RequestedCacheMiB(core_index, default_mib, &from_flag);
    const char* source = from_flag ? "jit-cache-mb" : "default";
    char line[224];
    if (want <= safe_mib) {
        std::snprintf(line, sizeof(line), "jit: core %zu code cache %u MiB (%s)", core_index, want, source);
        if (ps4_boot_trace)
            ps4_boot_trace(line);
        return want;
    }
    unsigned use = safe_mib;
    std::size_t avail = 0, first_avail = 0;
    bool mapped_any = false;
    for (unsigned mib = want; mib > safe_mib; mib = mib > safe_mib + 8 ? mib - 8 : safe_mib) {
        const bool fits = PS4CacheFits(mib, &avail);
        if (mib == want)
            first_avail = avail;
        mapped_any |= avail != 0;
        if (fits) {
            use = mib;
            break;
        }
    }
    if (use == want)
        std::snprintf(line, sizeof(line), "jit: core %zu code cache %u MiB (%s; %zu MiB flexible memory free with it)",
                      core_index, use, source, avail >> 20);
    else
        std::snprintf(line, sizeof(line),
                      "jit: core %zu code cache %u MiB (%s asked %u: %s - %zu MiB flexible memory free with %u; "
                      "stepped down by 8 MiB to the largest that leaves 288 MiB, %zu MiB free with it)",
                      core_index, use, source, want, mapped_any ? "too little flexible memory" : "no executable memory",
                      first_avail >> 20, want, use == safe_mib ? std::size_t(0) : avail >> 20);
    if (ps4_boot_trace)
        ps4_boot_trace(line);
    return use;
}

/// 0.4.0 (agent P): one JIT code cache shared by all cores of the game's process instead of one per
/// core (dynarmic a64_interface.cpp; see research/shared-cache-0.4.0.md).
/// 1.1.0 (agent AX): ON by default, 256 MiB asked (stepped down by PS4SharedCacheMiB; TotK walking
/// 7.4 -> 10.2 fps, compile storms 36% -> 1% of seconds). /data/switch-emu/jit-shared-cache-off: one
/// cache per core again (64/64/64/16, jit-cache-mb). /data/switch-emu/jit-shared-cache may still hold
/// the size in MiB (`flagtext jit-shared-cache 224`, 64-256; empty file = 256). Read once per boot.
struct PS4SharedCacheChoice {
    bool on;
    unsigned mib;
    const char* source; ///< "default", "jit-shared-cache" (size from the flag file) or "jit-shared-cache-off"
};
const PS4SharedCacheChoice& PS4SharedCacheRequested() {
    static const PS4SharedCacheChoice choice = [] {
        struct stat st;
        if (stat("/data/switch-emu/jit-shared-cache-off", &st) == 0)
            return PS4SharedCacheChoice{false, 0, "jit-shared-cache-off"};
        PS4SharedCacheChoice c{true, 256, "default"};
        if (FILE* f = std::fopen("/data/switch-emu/jit-shared-cache", "r")) {
            c.source = "jit-shared-cache";
            unsigned v = 0;
            if (std::fscanf(f, "%u", &v) == 1 && v != 0)
                c.mib = v < 64 ? 64 : (v > 256 ? 256 : v);
            std::fclose(f);
        }
        return c;
    }();
    return choice;
}

/// Whether dynarmic can share the cache with this CPU accuracy (PS4CanShare in a64_interface.cpp:
/// the global monitor must be ignored). If it can't, every core would make its own cache of the
/// SHARED size (4 x up to 256 MiB), so the shared size is only asked when this holds; MakeJit checks
/// the final config again. Auto (the default) always ignores it, Unsafe with its option.
bool PS4SharedCacheAccuracyOk() {
    const auto acc = Settings::values.cpu_accuracy.GetValue();
    return acc == Settings::CpuAccuracy::Auto ||
           (acc == Settings::CpuAccuracy::Unsafe && Settings::values.cpuopt_unsafe_ignore_global_monitor.GetValue());
}

/// The shared cache's size, probed like PS4CacheMiB (288 MiB of flexible memory must stay free; step
/// down by 8 MiB, at worst to 160 = the 0.1.8 total of 48+48+48+16, taken without a probe). Once per
/// process: the first core's Jit creates the cache, the others join it.
/// Memory floor (1.1.0 default): the same rule as the per-core caches - anything above 160 MiB
/// (what 48+48+48+16 always took) is kept only if 288 MiB of flexible memory stays free for the GPU
/// page table, Mesa and the app heap. On dev12 TotK: 256 left 98 MiB (spills out of the system pool),
/// 216 was kept, and flexible memory free was 354 MiB with it - the same as with 64/64/64/16.
unsigned PS4SharedCacheMiB(const void* process, unsigned want, const char* source) {
    static std::mutex m;
    static const void* decided_for = nullptr;
    static unsigned decided = 0;
    std::scoped_lock lk{m};
    if (decided_for == process && decided != 0)
        return decided;
    constexpr unsigned safe_mib = 160;
    unsigned use = want <= safe_mib ? want : safe_mib;
    std::size_t avail = 0, first_avail = 0;
    if (want > safe_mib) {
        for (unsigned mib = want; mib > safe_mib; mib = mib > safe_mib + 8 ? mib - 8 : safe_mib) {
            const bool fits = PS4CacheFits(mib, &avail);
            if (mib == want)
                first_avail = avail;
            if (fits) {
                use = mib;
                break;
            }
        }
    }
    const char* src = std::strcmp(source, "default") == 0 ? "default; jit-shared-cache-off: one per core" : "size from flag file jit-shared-cache";
    char line[320];
    if (use == want)
        std::snprintf(line, sizeof(line),
                      "jit: shared code cache %u MiB for all cores of the game (%s; %zu MiB flexible memory free with it)",
                      use, src, avail >> 20);
    else
        std::snprintf(line, sizeof(line),
                      "jit: shared code cache %u MiB for all cores of the game (%s, asked %u: %zu MiB flexible memory "
                      "free with it; stepped down by 8 MiB to the largest that leaves 288 MiB%s)",
                      use, src, want, first_avail >> 20, use == safe_mib ? ", or the 160 MiB floor" : "");
    if (ps4_boot_trace)
        ps4_boot_trace(line);
    decided_for = process;
    decided = use;
    return use;
}
} // namespace
#endif

#ifdef __OPENORBIS__
// 0.5.0 (agent U): guest PC -> guest function for the profiler's "gfn" lines (externals/ps4sup/
// sampler.cpp, research/guest-functions-0.5.0.md). Active with the profiler's guest-PC markers
// (/data/switch-emu/profile present, /data/switch-emu/profile-no-guest absent).
// Function starts per module (FindModules: main, rtld, sdk, subsdk*): its dynamic symbols (named;
// the sdk exports memcpy, memset, strlen, nn::...) and every BL target in its .text (stripped game
// code). A PC belongs to the closest start at or below it; functions only reached by BLR or tail
// calls fold into the one before them. Built once, on the sampler thread at its first report
// (~0.5 s for a big game), and again at most every 120 s when a PC is outside every module.
// Each function gets FNV-1a of its first min(64, size) bytes, to recognise it in other builds.
#include "core/arm/debug.h"
#include "core/arm/symbols.h"
#include "core/memory.h"
#include <algorithm>
#include <chrono>
#include <unordered_map>
#include <vector>

namespace {
struct PS4GuestFnInfo { // = GuestFnInfo in externals/ps4sup/sampler.cpp
    std::uint64_t func;
    std::uint32_t size;
    std::uint32_t hash;
};
} // namespace
extern "C" __attribute__((weak)) void ps4_sampler_set_guest_resolver(int (*fn)(std::uint64_t, PS4GuestFnInfo*, char*, int));

namespace PS4GuestProfile {
namespace {
struct Fn {
    std::uint32_t off, hash;
};
struct Module {
    std::uint64_t base = 0, text = 0;
    std::string name;
    std::vector<Fn> fns; // sorted by off; fns[0].off == 0
    std::unordered_map<std::uint32_t, std::string> syms;
};
std::mutex mutex; // everything below. Lock order: the sampler's mutex, then this one.
Kernel::KProcess* process = nullptr;
int refs = 0;
std::vector<Module> modules;
bool built = false;
std::chrono::steady_clock::time_point last_build{};

bool Wanted() {
    static const bool on = [] {
        struct stat st;
        // 0.5.0: opt-in (suspected Pico Park hang); 1.1.0: the profiler is on by the setting or profiler-on
        return (stat("/data/switch-emu/profile", &st) == 0 || stat("/data/switch-emu/profiler-on", &st) == 0) &&
               stat("/data/switch-emu/profile-guest", &st) == 0;
    }();
    return on;
}

std::uint32_t Fnv(const std::uint8_t* p, std::size_t n) {
    std::uint32_t h = 2166136261u;
    for (std::size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

void Build() {
    const auto start = std::chrono::steady_clock::now();
    built = true;
    last_build = start;
    modules.clear();
    if (!process)
        return;
    auto& memory = process->GetMemory();
    auto& page_table = process->GetPageTable();
    std::size_t total_fns = 0, total_syms = 0;
    std::vector<std::uint8_t> buf(1u << 20);
    for (const auto& [base_addr, name] : Core::FindModules(process)) {
        const std::uint64_t base = std::uint64_t(base_addr);
        Kernel::KMemoryInfo mem_info{};
        Kernel::Svc::PageInfo page_info{};
        if (R_FAILED(page_table.QueryInfo(std::addressof(mem_info), std::addressof(page_info), base)))
            continue;
        const auto info = mem_info.GetSvcMemoryInfo();
        if (info.base_address + info.size <= base)
            continue;
        Module m;
        m.base = base;
        m.text = std::min<std::uint64_t>(info.base_address + info.size - base, 0xFFFFFFF0ull);
        m.name = name;
        std::vector<std::uint64_t> bits((m.text / 4 + 63) / 64);
        const auto mark = [&](std::uint64_t off) {
            if (off < m.text)
                bits[off / 256] |= 1ull << ((off / 4) % 64);
        };
        mark(0);
        for (const auto& [sym, value] : Core::Symbols::GetSymbols(base, memory, true)) {
            const std::uint64_t off = value.first;
            if (off == 0 || off >= m.text || (off & 3) != 0)
                continue;
            mark(off);
            m.syms[std::uint32_t(off)] = sym;
        }
        for (std::uint64_t off = 0; off < m.text; off += buf.size()) {
            const std::size_t len = std::size_t(std::min<std::uint64_t>(buf.size(), m.text - off));
            if (!memory.ReadBlockUnsafe(base + off, buf.data(), len))
                continue;
            for (std::size_t i = 0; i + 4 <= len; i += 4) {
                std::uint32_t w;
                std::memcpy(&w, buf.data() + i, 4);
                if ((w & 0xFC000000u) != 0x94000000u) // BL imm26
                    continue;
                const std::int64_t target = std::int64_t(off + i) + std::int64_t(std::int32_t(w << 6) >> 6) * 4;
                if (target >= 0)
                    mark(std::uint64_t(target));
            }
        }
        for (std::size_t word = 0; word < bits.size(); word++)
            for (std::uint64_t b = bits[word]; b != 0; b &= b - 1)
                m.fns.push_back({std::uint32_t((word * 64 + std::uint64_t(std::countr_zero(b))) * 4), 0});
        for (std::size_t i = 0; i < m.fns.size(); i++) {
            const std::uint64_t end = i + 1 < m.fns.size() ? m.fns[i + 1].off : m.text;
            const std::size_t n = std::size_t(std::min<std::uint64_t>(64, end - m.fns[i].off));
            std::uint8_t head[64];
            if (memory.ReadBlockUnsafe(base + m.fns[i].off, head, n))
                m.fns[i].hash = Fnv(head, n);
        }
        total_fns += m.fns.size();
        total_syms += m.syms.size();
        modules.push_back(std::move(m));
    }
    std::sort(modules.begin(), modules.end(), [](const Module& a, const Module& b) { return a.base < b.base; });
    if (ps4_boot_trace) {
        char line[256];
        std::snprintf(line, sizeof(line), "guest-profile: %zu modules, %zu functions (%zu named), built in %lld ms",
                      modules.size(), total_fns, total_syms,
                      static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 std::chrono::steady_clock::now() - start).count()));
        ps4_boot_trace(line);
    }
}

const Module* Find(std::uint64_t pc) {
    auto it = std::upper_bound(modules.begin(), modules.end(), pc, [](std::uint64_t v, const Module& m) { return v < m.base; });
    if (it == modules.begin())
        return nullptr;
    --it;
    return pc - it->base < it->text ? &*it : nullptr;
}

/// Called by the sampler thread (under its mutex). >= 0: found in a module; -1: not.
int Resolve(std::uint64_t pc, PS4GuestFnInfo* out, char* name, int name_len) {
    std::scoped_lock lk{mutex};
    if (!process)
        return -1;
    if (!built)
        Build();
    const Module* m = Find(pc);
    if (!m && std::chrono::steady_clock::now() - last_build > std::chrono::seconds(120)) {
        Build();
        m = Find(pc);
    }
    if (!m || m->fns.empty())
        return -1;
    const std::uint32_t off = std::uint32_t(pc - m->base);
    auto it = std::upper_bound(m->fns.begin(), m->fns.end(), off, [](std::uint32_t v, const Fn& f) { return v < f.off; });
    --it; // fns[0].off == 0
    const std::uint64_t end = it + 1 != m->fns.end() ? (it + 1)->off : m->text;
    out->func = m->base + it->off;
    out->size = std::uint32_t(end - it->off);
    out->hash = it->hash;
    if (name && name_len > 0) {
        const auto sym = m->syms.find(it->off);
        if (sym != m->syms.end())
            std::snprintf(name, std::size_t(name_len), "%s:%s", m->name.c_str(), sym->second.c_str()); // mangled: c++filt offline
        else
            std::snprintf(name, std::size_t(name_len), "%s+0x%x", m->name.c_str(), it->off);
        for (char* c = name; *c; c++) // one token per field in the report line
            if (*c == ' ')
                *c = '_';
    }
    return 1;
}
} // namespace

void Attach(Kernel::KProcess* p) {
    if (!ps4_sampler_set_guest_resolver || !p || !p->IsApplication() || !Wanted())
        return;
    {
        std::scoped_lock lk{mutex};
        if (process != p) { // a new game process: forget the old one's tables
            process = p;
            refs = 0;
            modules.clear();
            built = false;
        }
        refs++;
    }
    ps4_sampler_set_guest_resolver(&Resolve);
}

void Detach(Kernel::KProcess* p) {
    if (!ps4_sampler_set_guest_resolver || !p)
        return;
    std::scoped_lock lk{mutex};
    if (process != p || --refs > 0)
        return;
    // Resolve checks `process` under this mutex, so no report touches the process from here on;
    // the sampler keeps the (harmless) function pointer until the next game attaches.
    process = nullptr;
    modules.clear();
    modules.shrink_to_fit();
    built = false;
}
} // namespace PS4GuestProfile
#endif

namespace Core {

using namespace Common::Literals;

DynarmicCallbacks64::DynarmicCallbacks64(ArmDynarmic64& parent, Kernel::KProcess* process)
    : m_parent{parent}, m_memory(process->GetMemory())
    , m_process(process), m_debugger_enabled{parent.m_system.DebuggerEnabled()}
    , m_check_memory_access{m_debugger_enabled || !Settings::values.cpuopt_ignore_memory_aborts.GetValue()
#ifdef __OPENORBIS__
        // /data/switch-emu/memory-aborts: check every slow-path access again (stop the thread on an
        // access to unmapped memory instead of reading 0 / dropping the write).
        || [] { struct stat st; return stat("/data/switch-emu/memory-aborts", &st) == 0; }()
#endif
      }
{}

u8 DynarmicCallbacks64::MemoryRead8(u64 vaddr) {
    CheckMemoryAccess(vaddr, 1, Kernel::DebugWatchpointType::Read);
    return m_memory.Read8(vaddr);
}
u16 DynarmicCallbacks64::MemoryRead16(u64 vaddr) {
    CheckMemoryAccess(vaddr, 2, Kernel::DebugWatchpointType::Read);
    return m_memory.Read16(vaddr);
}
u32 DynarmicCallbacks64::MemoryRead32(u64 vaddr) {
    CheckMemoryAccess(vaddr, 4, Kernel::DebugWatchpointType::Read);
    return m_memory.Read32(vaddr);
}
u64 DynarmicCallbacks64::MemoryRead64(u64 vaddr) {
    CheckMemoryAccess(vaddr, 8, Kernel::DebugWatchpointType::Read);
    return m_memory.Read64(vaddr);
}
Dynarmic::A64::Vector DynarmicCallbacks64::MemoryRead128(u64 vaddr) {
    CheckMemoryAccess(vaddr, 16, Kernel::DebugWatchpointType::Read);
    return {m_memory.Read64(vaddr), m_memory.Read64(vaddr + 8)};
}

std::optional<u32> DynarmicCallbacks64::MemoryReadCode(u64 vaddr) {
    if (!m_memory.IsValidVirtualAddressRange(vaddr, sizeof(u32)))
        return std::nullopt;
    auto const aligned_vaddr = vaddr & ~Core::Memory::YUZU_PAGEMASK;
    if (last_code_addr != aligned_vaddr) {
        m_memory.ReadBlock(aligned_vaddr, &cached_code_page, sizeof(cached_code_page));
        last_code_addr = aligned_vaddr;
    }
    return cached_code_page.inst[(vaddr & Core::Memory::YUZU_PAGEMASK) / sizeof(u32)];
}

void DynarmicCallbacks64::MemoryWrite8(u64 vaddr, u8 value) {
    if (CheckMemoryAccess(vaddr, 1, Kernel::DebugWatchpointType::Write)) {
        m_memory.Write8(vaddr, value);
    }
}
void DynarmicCallbacks64::MemoryWrite16(u64 vaddr, u16 value) {
    if (CheckMemoryAccess(vaddr, 2, Kernel::DebugWatchpointType::Write)) {
        m_memory.Write16(vaddr, value);
    }
}
void DynarmicCallbacks64::MemoryWrite32(u64 vaddr, u32 value) {
    if (CheckMemoryAccess(vaddr, 4, Kernel::DebugWatchpointType::Write)) {
        m_memory.Write32(vaddr, value);
    }
}
void DynarmicCallbacks64::MemoryWrite64(u64 vaddr, u64 value) {
    if (CheckMemoryAccess(vaddr, 8, Kernel::DebugWatchpointType::Write)) {
        m_memory.Write64(vaddr, value);
    }
}
void DynarmicCallbacks64::MemoryWrite128(u64 vaddr, Dynarmic::A64::Vector value) {
    if (CheckMemoryAccess(vaddr, 16, Kernel::DebugWatchpointType::Write)) {
        m_memory.Write64(vaddr, value[0]);
        m_memory.Write64(vaddr + 8, value[1]);
    }
}

bool DynarmicCallbacks64::MemoryWriteExclusive8(u64 vaddr, std::uint8_t value, std::uint8_t expected) {
    return CheckMemoryAccess(vaddr, 1, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive8(vaddr, value, expected);
}
bool DynarmicCallbacks64::MemoryWriteExclusive16(u64 vaddr, std::uint16_t value, std::uint16_t expected) {
    return CheckMemoryAccess(vaddr, 2, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive16(vaddr, value, expected);
}
bool DynarmicCallbacks64::MemoryWriteExclusive32(u64 vaddr, std::uint32_t value, std::uint32_t expected) {
    return CheckMemoryAccess(vaddr, 4, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive32(vaddr, value, expected);
}
bool DynarmicCallbacks64::MemoryWriteExclusive64(u64 vaddr, std::uint64_t value, std::uint64_t expected) {
    return CheckMemoryAccess(vaddr, 8, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive64(vaddr, value, expected);
}
bool DynarmicCallbacks64::MemoryWriteExclusive128(u64 vaddr, Dynarmic::A64::Vector value, Dynarmic::A64::Vector expected) {
    return CheckMemoryAccess(vaddr, 16, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive128(vaddr, value, expected);
}

void DynarmicCallbacks64::InstructionCacheOperationRaised(Dynarmic::A64::InstructionCacheOperation op, u64 value) {
    last_code_addr = u64(-1); //invalidate cached page
    switch (op) {
    case Dynarmic::A64::InstructionCacheOperation::InvalidateByVAToPoU: {
        static constexpr u64 ICACHE_LINE_SIZE = 64;
        const u64 cache_line_start = value & ~(ICACHE_LINE_SIZE - 1);
        m_parent.InvalidateCacheRange(cache_line_start, ICACHE_LINE_SIZE);
        break;
    }
    case Dynarmic::A64::InstructionCacheOperation::InvalidateAllToPoU:
        m_parent.ClearInstructionCache();
        break;
    case Dynarmic::A64::InstructionCacheOperation::InvalidateAllToPoUInnerSharable:
    default:
        LOG_DEBUG(Core_ARM, "Unprocesseed instruction cache operation: {}", op);
        break;
    }
    m_parent.m_jit->HaltExecution(Dynarmic::HaltReason::CacheInvalidation);
}

void DynarmicCallbacks64::ExceptionRaised(u64 pc, Dynarmic::A64::Exception exception) {
    switch (exception) {
    case Dynarmic::A64::Exception::WaitForInterrupt:
    case Dynarmic::A64::Exception::WaitForEvent:
    case Dynarmic::A64::Exception::SendEvent:
    case Dynarmic::A64::Exception::SendEventLocal:
    case Dynarmic::A64::Exception::Yield:
        LOG_TRACE(Core_ARM, "ExceptionRaised(exception = {}, pc = {:08X}, code = {:08X}, cached = {:08X})", std::size_t(exception), pc, m_memory.Read32(pc), MemoryReadCode(pc).value_or(0));
        return;
    case Dynarmic::A64::Exception::NoExecuteFault:
        LOG_CRITICAL(Core_ARM, "Cannot execute instruction at unmapped address {:#016x}", pc);
        ReturnException(pc, PrefetchAbort);
        return;
    default:
        if (m_debugger_enabled) {
            ReturnException(pc, InstructionBreakpoint);
        } else {
            m_parent.LogBacktrace(m_process);
            LOG_CRITICAL(Core_ARM, "ExceptionRaised(exception = {}, pc = {:08X}, code = {:08X})", static_cast<std::size_t>(exception), pc, m_memory.Read32(pc));
        }
    }
}

void DynarmicCallbacks64::CallSVC(u32 svc) {
    m_parent.m_svc = svc;
    m_parent.m_jit->HaltExecution(SupervisorCall);
}

void DynarmicCallbacks64::AddTicks(u64 ticks) {
    ASSERT(!m_parent.m_uses_wall_clock && "Dynarmic ticking disabled");
    // Divide the number of ticks by the amount of CPU cores. TODO(Subv): This yields only a
    // rough approximation of the amount of executed ticks in the system, it may be thrown off
    // if not all cores are doing a similar amount of work. Instead of doing this, we should
    // device a way so that timing is consistent across all cores without increasing the ticks 4
    // times.
    u64 amortized_ticks = ticks / Core::Hardware::NUM_CPU_CORES;
    // Always execute at least one tick.
    amortized_ticks = std::max<u64>(amortized_ticks, 1);
    m_parent.m_system.CoreTiming().AddTicks(amortized_ticks);
}

u64 DynarmicCallbacks64::GetTicksRemaining() {
    ASSERT(!m_parent.m_uses_wall_clock && "Dynarmic ticking disabled");
    return std::max<s64>(m_parent.m_system.CoreTiming().downcount, 0);
}

// Block trace (debugging): once a guest thread enters main+offset, log the next N blocks it runs,
// with registers - two runs of the same code (the PS4 and a PC) diffed show where they diverge.
// PS4: /data/switch-emu/trace.txt "<offset> <blocks>", written to logs/trace.txt.
// PC: EDEN_TRACE="<offset> <blocks>", written to EDEN_TRACE_OUT (default trace.txt).
std::atomic<u64> g_main_module_base{0}; // set by the loader (deconstructed_rom_directory.cpp)
namespace {
struct BlockTrace {
    bool enabled = false;
    u64 offset = 0, blocks = 0;
    std::string out_path;
    std::mutex mutex;
    std::FILE* out = nullptr;
    bool done = false;
    u64 tls = 0;
    std::atomic<u64> remaining{0};
};
BlockTrace& GetBlockTrace() {
    static BlockTrace t;
    static const bool loaded = [](BlockTrace& c) {
        std::string spec;
#ifdef __OPENORBIS__
        if (std::FILE* f = std::fopen("/data/switch-emu/trace.txt", "r")) {
            char line[128] = {};
            if (std::fgets(line, sizeof(line), f))
                spec = line;
            std::fclose(f);
        }
        c.out_path = "/data/switch-emu/logs/trace.txt";
#else
        if (const char* e = std::getenv("EDEN_TRACE"))
            spec = e;
        const char* o = std::getenv("EDEN_TRACE_OUT");
        c.out_path = o ? o : "trace.txt";
#endif
        unsigned long long offset = 0, blocks = 0;
        if (!spec.empty() && std::sscanf(spec.c_str(), "%llx %llu", &offset, &blocks) == 2 && blocks > 0) {
            c.enabled = true;
            c.offset = offset;
            c.blocks = blocks;
        }
        LOG_WARNING(Core_ARM, "block trace: {} (spec \"{}\", offset {:#x}, {} blocks, to {})",
                    c.enabled ? "armed" : "off", spec, c.offset, c.blocks, c.out_path);
        return true;
    }(t);
    (void)loaded;
    return t;
}
} // namespace

void DynarmicCallbacks64::TraceBlock(u64 pc) {
    BlockTrace& t = GetBlockTrace();
    const u64 base = g_main_module_base.load(std::memory_order_relaxed);
    static std::atomic<u64> calls{0};
    if (const u64 n = calls.fetch_add(1, std::memory_order_relaxed); n < 4 || n == 1000000 || n == 10000000)
        LOG_WARNING(Core_ARM, "block trace: call {} at {:#x} (base {:#x})", n, pc, base);
    if (t.remaining.load(std::memory_order_relaxed) == 0) {
        // Any block in the function (0x84 bytes from its start), not only its first.
        if (t.done || base == 0 || pc < base + t.offset || pc >= base + t.offset + 0x84)
            return;
        std::scoped_lock lk{t.mutex};
        if (t.done || t.out)
            return;
        t.out = std::fopen(t.out_path.c_str(), "w");
        LOG_WARNING(Core_ARM, "block trace: triggered at {:#x} (base {:#x}), output {}", pc, base,
                    t.out ? "open" : "FAILED to open");
        if (!t.out) {
            t.done = true;
            return;
        }
        t.tls = m_tpidrro_el0;
        t.remaining = t.blocks;
    }
    if (m_tpidrro_el0 != t.tls || !t.out)
        return;
    const auto show = [base](u64 v) {
        return v >= base && v < base + 0x4000000 ? fmt::format("m+{:x}", v - base) : fmt::format("{:x}", v);
    };
    auto& jit = *m_parent.m_jit;
    std::string line = fmt::format("{}", show(pc));
    for (const int r : {0, 1, 2, 3, 4, 5, 8, 9, 19, 20, 21, 22, 23, 24, 30})
        line += fmt::format(" x{}={}", r, show(jit.GetRegister(r)));
    line += fmt::format(" v0={:x}_{:x}\n", jit.GetVector(0)[1], jit.GetVector(0)[0]);
    std::fputs(line.c_str(), t.out);
    if (t.remaining.fetch_sub(1) == 1) {
        std::scoped_lock lk{t.mutex};
        std::fclose(t.out);
        t.out = nullptr;
        t.done = true;
    }
}

u64 DynarmicCallbacks64::GetCNTPCT() {
    return m_parent.m_system.CoreTiming().GetClockTicks();
}

bool DynarmicCallbacks64::CheckMemoryAccessSlow(u64 addr, u64 size, Kernel::DebugWatchpointType type) {
    if (!m_check_memory_access) {
        return true;
    }

    if (!m_memory.IsValidVirtualAddressRange(addr, size)) {
        LOG_CRITICAL(Core_ARM, "Stopping execution due to unmapped memory access at {:#x}",
                        addr);
        m_parent.m_jit->HaltExecution(PrefetchAbort);
        return false;
    }

    if (!m_debugger_enabled) {
        return true;
    }

    const auto match{m_parent.MatchingWatchpoint(addr, size, type)};
    if (match) {
        m_parent.m_halted_watchpoint = match;
        m_parent.m_jit->HaltExecution(DataAbort);
        return false;
    }

    return true;
}

void DynarmicCallbacks64::ReturnException(u64 pc, Dynarmic::HaltReason hr) {
    m_parent.GetContext(m_parent.m_breakpoint_context);
    m_parent.m_breakpoint_context.pc = pc;
    m_parent.m_jit->HaltExecution(hr);
}

void ArmDynarmic64::MakeJit(Common::PageTable* page_table, std::size_t address_space_bits) {
    Dynarmic::A64::UserConfig config;

    // Callbacks
    config.callbacks = std::addressof(*m_cb);

    // Memory
    if (page_table) {
        // Dynarmic will not write to the page table, const_cast is safe here
        config.page_table = reinterpret_cast<void**>(
            const_cast<Common::PageTable::PageEntryData*>(page_table->entries.data()));
        config.page_table_address_space_bits = std::uint32_t(address_space_bits);
        config.page_table_pointer_mask = Common::PageTable::ATTRIBUTE_MASK;
        config.page_table_marked_bit = 0;
        config.silently_mirror_page_table = false;
        config.absolute_offset_page_table = true;
        config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
        config.only_detect_misalignment_via_page_table_on_page_boundary = true;

        config.fastmem_pointer = page_table->fastmem_arena ?
            std::optional<uintptr_t>{reinterpret_cast<uintptr_t>(page_table->fastmem_arena)} :
            std::nullopt;
        config.fastmem_address_space_bits = std::uint32_t(address_space_bits);
        config.silently_mirror_fastmem = false;

        config.fastmem_exclusive_access = config.fastmem_pointer != std::nullopt;
        config.recompile_on_exclusive_fastmem_failure = true;

        if (reinterpret_cast<u64>(m_system.DeviceMemory().buffer.BackingBasePointer() +
            Kernel::Board::Nintendo::Nx::KSystemControl::Init::GetIntendedMemorySize()) < (1ULL << 39)
#ifndef __OPENORBIS__
            || std::getenv("EDEN_FORCE_PT_SIGN_EXTENSION") // PC test of the PS4's (low) layout
#endif
            ) {
            // Systems like FreeBSD allocate memory really low by default, and since we pack our page table entries,
            // we have to manually sign extend when our actual pointer is negative.
            // The pointer's sign bit: PageEntryData keeps 44 bits of page number above the 12-bit
            // offset and ATTRIBUTE_MASK clears everything above, so it's bit 55 (ExtractPointer).
            // (SIGN_BIT, 57, is always clear after the mask.)
            config.page_table_sign_extension = 44 + 12 - 1;
        }
    }

    // Multi-process state
    config.processor_id = std::uint8_t(m_core_index);
    config.global_monitor = &m_exclusive_monitor.monitor;

    // System registers
    config.tpidrro_el0 = &m_cb->m_tpidrro_el0;
    config.tpidr_el0 = &m_cb->m_tpidr_el0;
    config.dczid_el0 = 4;
    config.ctr_el0 = 0x8444c004;
    config.cntfrq_el0 = Hardware::CNTFREQ;

    // Unpredictable instructions
    config.define_unpredictable_behaviour = true;

    // Timing
    config.wall_clock_cntpct = m_uses_wall_clock;
    config.enable_cycle_counting = !m_uses_wall_clock;

    config.trace_blocks = GetBlockTrace().enabled;

    // Code cache size
#if defined(__OPENORBIS__)
    // Executable memory comes from the system flexible pool (shared with the app heap).
    // 0.1.8: 48/48/48/16 MiB instead of 64/32/32/32 (same 160 MiB). Horizon gives applications
    // cores 0-2 and keeps core 3 for the system, so the game's threads run on 0-2: in the 0.1.7
    // logs cores 1 and 2 cleared their 32 MiB the most (Rabbids 25 and 17 times, Odyssey 5 and 7,
    // TotK 6 and 6) and core 3 never filled. /data/switch-emu/jit-big (ps4_runtime.cpp: the heap
    // takes 384 MiB of system flexible memory instead of 512) or /data/switch-emu/jit-dmem (code
    // caches from direct memory, when the startup probe found it executable) gives 64/64/64/16.
    config.code_cache_size = std::uint32_t(m_core_index == 3 ? 16_MiB : 48_MiB);
    if (((ps4_jit_big && ps4_jit_big()) || (ps4_jit_dmem && ps4_jit_dmem())) && m_core_index != 3)
        config.code_cache_size = std::uint32_t(64_MiB);
    // 0.4.0 (agent P): jit-shared-cache - one cache for all cores of the game (dynarmic
    // shares it when cycle counting is off and the global monitor is ignored, i.e. multicore + the
    // Auto/Unsafe presets; otherwise each core makes its own cache of this size, which the
    // "jit: core N ... joined/created" lines would then be missing for).
    // 1.1.0 (agent AX): on by default (jit-shared-cache-off), only asked when dynarmic will really share
    // it (multicore + an accuracy that ignores the global monitor), see PS4SharedCacheAccuracyOk.
    if (page_table && m_cb && m_cb->m_process != nullptr && m_cb->m_process->IsApplication() && m_uses_wall_clock &&
        PS4SharedCacheRequested().on && PS4SharedCacheAccuracyOk()) {
        config.ps4_shared_code_cache = true;
        config.code_cache_size =
            std::uint32_t(PS4SharedCacheMiB(m_cb->m_process, PS4SharedCacheRequested().mib, PS4SharedCacheRequested().source)) << 20;
    } else
    // 0.3.0 (agent N): 64/64/64/16 MiB by default for the game (probed; see PS4CacheMiB).
    if (page_table && m_cb && m_cb->m_process != nullptr && m_cb->m_process->IsApplication())
        config.code_cache_size =
            std::uint32_t(PS4CacheMiB(m_core_index, m_core_index == 3 ? 16 : 64, unsigned(config.code_cache_size >> 20))) << 20;
    // A library applet process started next to the game (offline web, error, profile select...)
    // gets its own four JITs: at full size they took 160 MiB, everything the system had left
    // mid-game, and the applet's GPU page table then failed to map. Applets run little code.
    if (m_cb && m_cb->m_process != nullptr && !m_cb->m_process->IsApplication())
        config.code_cache_size = std::uint32_t(m_core_index == 0 ? 16_MiB : 8_MiB);
#elif defined(ARCHITECTURE_arm64) || defined(__sun__) || defined(__NetBSD__) || defined(__DragonFly__) || defined(__OpenBSD__)
    config.code_cache_size = std::uint32_t(128_MiB);
#else
    config.code_cache_size = std::uint32_t(512_MiB);
#endif
#ifndef __OPENORBIS__
    // PC experiment: EDEN_CODE_CACHE_MB=32 gives each core the PS4's code cache size.
    if (const char* mb = std::getenv("EDEN_CODE_CACHE_MB"))
        config.code_cache_size = std::uint32_t(std::atoi(mb)) * 1024 * 1024;
#endif

    // Allow memory fault handling to work
    if (m_system.DebuggerEnabled()) {
        config.check_halt_on_memory_access = true;
    }

    // null_jit
    if (!page_table) {
        // Don't waste too much memory on null_jit
        config.code_cache_size = std::uint32_t(8_MiB);
    }

    switch (Settings::values.cpu_accuracy.GetValue()) {
    // Debug mode
    case Settings::CpuAccuracy::Debugging:
        if (!Settings::values.cpuopt_page_tables) {
            config.page_table = nullptr;
        }
        if (!Settings::values.cpuopt_block_linking) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::BlockLinking;
        }
        if (!Settings::values.cpuopt_return_stack_buffer) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::ReturnStackBuffer;
        }
        if (!Settings::values.cpuopt_fast_dispatcher) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::FastDispatch;
        }
        if (!Settings::values.cpuopt_context_elimination) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::GetSetElimination;
        }
        if (!Settings::values.cpuopt_const_prop) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::ConstProp;
        }
        if (!Settings::values.cpuopt_misc_ir) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::MiscIROpt;
        }
        if (!Settings::values.cpuopt_reduce_misalign_checks) {
            config.only_detect_misalignment_via_page_table_on_page_boundary = false;
        }
        if (!Settings::values.cpuopt_fastmem) {
            config.fastmem_pointer = std::nullopt;
            config.fastmem_exclusive_access = false;
        }
        if (!Settings::values.cpuopt_fastmem_exclusives) {
            config.fastmem_exclusive_access = false;
        }
        if (!Settings::values.cpuopt_recompile_exclusives) {
            config.recompile_on_exclusive_fastmem_failure = false;
        }
        if (!Settings::values.cpuopt_ignore_memory_aborts) {
            config.check_halt_on_memory_access = true;
        }
        break;
    // Unsafe optimizations
    case Settings::CpuAccuracy::Unsafe:
        config.unsafe_optimizations = true;
        if (!Settings::values.cpuopt_unsafe_host_mmu) {
            config.fastmem_pointer = std::nullopt;
            config.fastmem_exclusive_access = false;
        }
        if (Settings::values.cpuopt_unsafe_unfuse_fma) {
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_UnfuseFMA;
        }
        if (Settings::values.cpuopt_unsafe_reduce_fp_error) {
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_ReducedErrorFP;
        }
        if (Settings::values.cpuopt_unsafe_inaccurate_nan) {
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_InaccurateNaN;
        }
        if (Settings::values.cpuopt_unsafe_fastmem_check) {
            config.fastmem_address_space_bits = 64;
        }
        if (Settings::values.cpuopt_unsafe_ignore_global_monitor) {
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
        }
        break;
    // Safe optimisations
    case Settings::CpuAccuracy::Auto:
        config.unsafe_optimizations = true;
        config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_UnfuseFMA;
        config.fastmem_address_space_bits = 64;
        config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
        break;
    // Paranoia mode for debugging optimizations
    case Settings::CpuAccuracy::Paranoid:
        config.unsafe_optimizations = false;
        config.optimizations = Dynarmic::no_optimizations;
        break;
    case Settings::CpuAccuracy::Accurate:
    default:
        break;
    }
#ifdef __OPENORBIS__
    // 1.1.0 (agent AX): safety net for PS4SharedCacheAccuracyOk - if the final config keeps the global
    // monitor, dynarmic would give every core its own cache of the shared size; use the per-core sizes.
    if (config.ps4_shared_code_cache && config.global_monitor &&
        !config.HasOptimization(Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor)) {
        config.ps4_shared_code_cache = false;
        config.code_cache_size =
            std::uint32_t(PS4CacheMiB(m_core_index, m_core_index == 3 ? 16 : 64, m_core_index == 3 ? 16 : 48)) << 20;
        if (ps4_boot_trace)
            ps4_boot_trace("jit: shared code cache NOT used (cpu accuracy keeps the global monitor): one cache per core");
    }
#endif
    if (!Settings::IsFastmemEnabled()) {
        config.fastmem_pointer = std::nullopt;
        config.fastmem_exclusive_access = false;
    }
#ifndef __OPENORBIS__
    // PC experiment: EDEN_FASTMEM_BITS=34 gives the JIT the PS4's arena-sized fastmem window.
    if (const char* bits = std::getenv("EDEN_FASTMEM_BITS"); bits && config.fastmem_pointer) {
        config.fastmem_address_space_bits = u32(std::atoi(bits));
        config.silently_mirror_fastmem = false;
    }
#endif
#ifndef __OPENORBIS__
    if (std::getenv("EDEN_JIT_SAFE")) // the PC's jit-safe (below)
        config.optimizations &= ~Dynarmic::OptimizationFlag::HostRegisterLocality;
#endif
#ifdef __OPENORBIS__
    // /data/switch-emu/jit-safe: the translator without OptimizationFlag::HostRegisterLocality
    // (the PS4-tuned code generation of v00.75 on), to tell whether a game's problem comes from it.
    if (struct stat st; stat("/data/switch-emu/jit-safe", &st) == 0) {
        config.optimizations &= ~Dynarmic::OptimizationFlag::HostRegisterLocality;
        static bool logged = false;
        if (!logged) {
            logged = true;
            LOG_WARNING(Core_ARM, "jit-safe: HostRegisterLocality off");
        }
    }
#endif
#ifdef __OPENORBIS__
    // 0.1.9: /data/switch-emu/jit-fast-fp: the FP options of Eden's "Unsafe" CPU preset on top of
    // Auto: FRECPE/FRSQRTE as host RCPSS/RSQRTSS (more precise than the spec's estimate, no C++
    // fallback call) and no NaN fix-ups after FP instructions (x86 NaN sign/payload instead of
    // ARM's; the per-instruction NaN checks are extra compares/blends on every scalar and vector
    // FP operation). Behaviour can change for code that inspects NaN payloads, so it is opt-in.
    const bool ps4_fast_fp = [] { struct stat st; return stat("/data/switch-emu/jit-fast-fp", &st) == 0; }();
    if (ps4_fast_fp && (Settings::values.cpu_accuracy.GetValue() == Settings::CpuAccuracy::Auto ||
                        Settings::values.cpu_accuracy.GetValue() == Settings::CpuAccuracy::Unsafe)) {
        config.unsafe_optimizations = true;
        config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_ReducedErrorFP;
        config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_InaccurateNaN;
    }
#endif
#ifdef __OPENORBIS__
    // The PS4's fastmem arena may be smaller than the guest address space: always bounds-check
    // against it (the Auto/Unsafe presets above turn the check off with 64 bits).
    if (config.fastmem_pointer) {
        const size_t arena = m_system.DeviceMemory().buffer.FastmemArenaSize();
        const u32 arena_bits = arena ? u32(std::bit_width(arena) - 1) : 0;
        if (arena_bits < 12) {
            config.fastmem_pointer = std::nullopt;
            config.fastmem_exclusive_access = false;
        } else if (m_system.DeviceMemory().buffer.FastmemUnchecked()) {
            // Nothing mapped in the guest span after the arena: addresses above it fault into the
            // slow path by themselves, no bounds check needed (the presets' 64 bits stand).
            config.silently_mirror_fastmem = false;
        } else {
            config.fastmem_address_space_bits = std::min<u32>(config.fastmem_address_space_bits, arena_bits);
            config.silently_mirror_fastmem = false;
        }
    }
    // 0.1.9: the active JIT/CPU settings, once per boot (heap-check and hosttiming-* log themselves).
    if (static std::atomic<bool> logged{false}; ps4_boot_trace && !logged.exchange(true)) {
        struct stat st;
        auto flag = [&st](const char* path) { return stat(path, &st) == 0; };
        const bool legacy = flag("/data/switch-emu/jit-fault-legacy");
        const bool fastmem = config.fastmem_pointer.has_value();
        const bool sitepatch = fastmem && !legacy && !flag("/data/switch-emu/jit-no-sitepatch");
        const bool xcore = fastmem && !legacy && !flag("/data/switch-emu/jit-no-xcore");
        const bool strict_order = !flag("/data/switch-emu/jit-relaxed-order");
        // 0.3.0 (dynarmic ps4_fastmem_share.h, common/ps4_codegen_flags.h)
        const bool per_site = fastmem && !legacy && !flag("/data/switch-emu/jit-block-nofastmem");
        const bool setw = !flag("/data/switch-emu/jit-old-setw");
        const bool fast_fp = (config.optimizations & Dynarmic::OptimizationFlag::Unsafe_InaccurateNaN) !=
                             Dynarmic::no_optimizations;
        char line[384];
        std::snprintf(line, sizeof(line),
                      "settings: jit-sitepatch %s, jit-xcore %s%s, memory-abort checks %s (debugger %d, "
                      "ignore_memory_aborts %d), regalloc dirty-set release ON, dynarmic inline asserts ON, "
                      "acquire loads/DMB LD,ST %s, jit-fast-fp %s, cpu accuracy %d, idle-spin %u us",
                      sitepatch ? "ON" : "off", xcore ? "ON" : "off", legacy ? " (jit-fault-legacy)" : "",
                      m_cb->m_check_memory_access ? "ON" : "off", int(m_system.DebuggerEnabled()),
                      int(Settings::values.cpuopt_ignore_memory_aborts.GetValue()),
                      strict_order ? "LOCK XADD/MFENCE (default)" : "MOV/none (jit-relaxed-order)", fast_fp ? "ON" : "off",
                      int(Settings::values.cpu_accuracy.GetValue()), Kernel::PhysicalCore::IdleSpinMicroseconds());
        ps4_boot_trace(line);
        std::snprintf(line, sizeof(line),
                      "settings: jit 0.3.0: no-fastmem marks %s, W-register stores %s",
                      per_site ? "per access site (default)" : (legacy ? "per core (jit-fault-legacy)" : "whole block (jit-block-nofastmem)"),
                      setw ? "without re-zero-extension (default)" : "zero-extended again (jit-old-setw)");
        ps4_boot_trace(line);
        // 0.3.0 agent N (dynarmic a64_interface.cpp, emit_x64_memory.cpp.inc; core/hle/kernel/k_memory_manager.cpp
        // logs dram-align16k itself): ring and 64 MiB caches by default, the rest opt-in; the
        // "jit: core N cache ..." lines are always on.
        std::snprintf(line, sizeof(line),
                      "settings: jit 0.3.0 N: code cache %s, unmappable-page faults mark %s, cache sizes %s, "
                      "cache statistics per cycle ON",
                      flag("/data/switch-emu/jit-no-cache-ring") ? "cleared whole when full (jit-no-cache-ring)" : "reused a quarter at a time (default)",
                      per_site && flag("/data/switch-emu/jit-unmappable-block") ? "the whole block (jit-unmappable-block)" : "the access site (default)",
                      flag("/data/switch-emu/jit-cache-mb") ? "from jit-cache-mb" : "64/64/64/16 (default)");
        ps4_boot_trace(line);
        // 0.4.0 agent P (dynarmic a64_interface.cpp logs "jit: core N created/joined the shared code cache").
        // 1.1.0 agent AX: shared by default.
        const PS4SharedCacheChoice& sc = PS4SharedCacheRequested();
        std::snprintf(line, sizeof(line), "settings: jit 0.4.0 P / 1.1.0 AX: code cache %s, %u MiB asked (%s)%s",
                      sc.on ? "SHARED by the game's cores" : "one per core (flag file jit-shared-cache-off)", sc.mib,
                      !sc.on ? "off" : (std::strcmp(sc.source, "default") == 0 ? "default; jit-shared-cache-off: one per core"
                                                                                : "size from flag file jit-shared-cache"),
                      sc.on && !PS4SharedCacheAccuracyOk() ? " - NOT used: cpu accuracy keeps the global monitor" : "");
        ps4_boot_trace(line);
    }
#endif
    m_jit.emplace(config);
}

HaltReason ArmDynarmic64::RunThread(Kernel::KThread* thread) {
    m_jit->ClearExclusiveState();
    return TranslateHaltReason(m_jit->Run());
}

HaltReason ArmDynarmic64::StepThread(Kernel::KThread* thread) {
    m_jit->ClearExclusiveState();
    return TranslateHaltReason(m_jit->Step());
}

u32 ArmDynarmic64::GetSvcNumber() const {
    return m_svc;
}

void ArmDynarmic64::GetSvcArguments(std::span<uint64_t, 8> args) const {
    Dynarmic::A64::Jit const& j = *m_jit;
    for (size_t i = 0; i < 8; i++)
        args[i] = j.GetRegister(i);
}

void ArmDynarmic64::SetSvcArguments(std::span<const uint64_t, 8> args) {
    Dynarmic::A64::Jit& j = *m_jit;
    for (size_t i = 0; i < 8; i++)
        j.SetRegister(i, args[i]);
}

const Kernel::DebugWatchpoint* ArmDynarmic64::HaltedWatchpoint() const {
    return m_halted_watchpoint;
}

void ArmDynarmic64::RewindBreakpointInstruction() {
    this->SetContext(m_breakpoint_context);
}

ArmDynarmic64::ArmDynarmic64(System& system, bool uses_wall_clock, Kernel::KProcess* process, DynarmicExclusiveMonitor& exclusive_monitor, std::size_t core_index)
    : ArmInterface{uses_wall_clock}, m_system{system}, m_exclusive_monitor{exclusive_monitor}
    , m_cb(std::make_optional<DynarmicCallbacks64>(*this, process))
    , m_core_index{core_index}
{
    auto& page_table = process->GetPageTable().GetBasePageTable();
    auto& page_table_impl = page_table.GetImpl();
    MakeJit(&page_table_impl, page_table.GetAddressSpaceWidth());
#ifdef __OPENORBIS__
    PS4GuestProfile::Attach(process);
#endif
}

ArmDynarmic64::~ArmDynarmic64() {
#ifdef __OPENORBIS__
    PS4GuestProfile::Detach(m_cb->m_process);
#endif
}

void ArmDynarmic64::SetTpidrroEl0(u64 value) {
    m_cb->m_tpidrro_el0 = value;
}

void ArmDynarmic64::GetContext(Kernel::Svc::ThreadContext& ctx) const {
    Dynarmic::A64::Jit const& j = *m_jit;
    auto gpr = j.GetRegisters();
    auto fpr = j.GetVectors();
    // TODO: this is inconvenient
    for (size_t i = 0; i < 29; i++)
        ctx.r[i] = gpr[i];
    ctx.fp = gpr[29];
    ctx.lr = gpr[30];
    ctx.sp = j.GetSP();
    ctx.pc = j.GetPC();
    ctx.pstate = j.GetPstate();
    ctx.v = fpr;
    ctx.fpcr = j.GetFpcr();
    ctx.fpsr = j.GetFpsr();
    ctx.tpidr = m_cb->m_tpidr_el0;
}

void ArmDynarmic64::SetContext(const Kernel::Svc::ThreadContext& ctx) {
    Dynarmic::A64::Jit& j = *m_jit;
    // TODO: this is inconvenient
    std::array<u64, 31> gpr;
    for (size_t i = 0; i < 29; i++)
        gpr[i] = ctx.r[i];
    gpr[29] = ctx.fp;
    gpr[30] = ctx.lr;
    j.SetRegisters(gpr);
    j.SetSP(ctx.sp);
    j.SetPC(ctx.pc);
    j.SetPstate(ctx.pstate);
    j.SetVectors(ctx.v);
    j.SetFpcr(ctx.fpcr);
    j.SetFpsr(ctx.fpsr);
    m_cb->m_tpidr_el0 = ctx.tpidr;
}

void ArmDynarmic64::SignalInterrupt(Kernel::KThread* thread) {
    m_jit->HaltExecution(BreakLoop);
}

void ArmDynarmic64::ClearInstructionCache() {
    m_cb->last_code_addr = u64(-1);
    m_jit->ClearCache();
}

void ArmDynarmic64::InvalidateCacheRange(u64 addr, std::size_t size) {
    m_jit->InvalidateCacheRange(addr, size);
}

} // namespace Core
