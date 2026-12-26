// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4Fastmem (host builds: tests)

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_set>
#include <vector>

#include <cstdlib>
#include <unordered_map>

#include <sys/stat.h>

// PS4 (0.1.8): coarser fastmem fallback, shared by all JITs of the process.
//
// Upstream dynarmic handles a fastmem fault by marking only the faulting instruction as
// "do not fastmem" (per JIT, i.e. per emulated core) and recompiling its block. On the PS4 a
// block with N accesses to a protected page then faults and recompiles N times, on each of the
// cores that runs it (16 KiB host pages also make a protected 4 KiB guest page fault for its three
// neighbours), every fault a kernel signal plus a block compile, and the dead copies fill the code
// cache until it is cleared. Here the first fault marks the whole block: every memory access in it
// takes the inline page-table path (always correct, a few instructions more), and the mark is
// shared, so the other cores compile that block without fastmem from then on.
//
// /data/switch-emu/jit-fault-legacy (read when each JIT is created): upstream's per-instruction,
// per-core behaviour.
//
// 0.3.0: by default a fault marks only the faulting access site, still shared by all cores
// (MarkSite below; the whole block after site_escalation sites); /data/switch-emu/jit-block-nofastmem
// restores the whole-block marks. Host test builds compile this with DYNARMIC_PS4_FASTMEM_HOST_TEST
// and read the flags from EDEN_JIT_* environment variables (Flag).
namespace Dynarmic::Backend::X64::PS4Fastmem {

// Stats (externals/ps4sup/stub.cpp, weak: dynarmic may link without it).
extern "C" __attribute__((weak)) void ps4_jit_fault_stats(int event);
enum StatEvent : int {
    BlockMarked = 0,  // a block was newly marked no-fastmem (shared set)
    Recompile = 1,    // a block was invalidated after a fault (it compiles again on its next run)
    StaleCopy = 2,    // fault in a block that was already marked (any reason; 3 + 4 split it)
    // 0.1.9:
    StaleOldCopy = 3,   // ... in a copy this core no longer uses (the rest of the faulting run, a stale RSB entry)
    StaleOtherCore = 4, // ... in this core's current copy, marked by another core first
    SitePatched = 5,    // a fastmem site of a marked block patched to jump to its slow path (jit-sitepatch)
    SiteTooShort = 6,   // ... left alone: its instruction is shorter than a jmp rel32
    XcoreDropped = 7,   // a block dropped from this core because another core marked it (jit-xcore)
    Invalidated = 8,    // a fault that really invalidated a block (the rest only took the slow path)
    // 1.1.0 (agent AU):
    StaleKept = 9,        // jit-stale-fault (shared cache): a fault in an old copy left the current copy alone
    FaultRedispatch = 10, // jit-stale-fault (shared cache): the faulting core's dispatch entry + RSB cleared
    BaseMarked = 11,      // jit-base-mark: an unmappable-page fault marked every access off the same base
    SpFault = 12,         // an unmappable-page fault at an access whose address is SP + imm (jit-sp-pagetable)
    SpPageTableActivated = 13, // jit-sp-pagetable switched on (once per process)
};

inline void Stat(StatEvent event) {
    if (ps4_jit_fault_stats)
        ps4_jit_fault_stats(event);
}

inline bool Flag(const char* name) {
#ifdef __OPENORBIS__
    char path[96] = "/data/switch-emu/";
    std::size_t i = 17;
    for (; *name && i + 1 < sizeof(path); name++)
        path[i++] = *name;
    path[i] = 0;
    struct stat st;
    return stat(path, &st) == 0;
#else
    // Host test builds (DYNARMIC_PS4_FASTMEM_HOST_TEST): "jit-no-sitepatch" -> EDEN_JIT_NO_SITEPATCH.
    char env[96] = "EDEN_";
    std::size_t i = 5;
    for (; *name && i + 1 < sizeof(env); name++)
        env[i++] = *name == '-' ? '_' : static_cast<char>(*name >= 'a' && *name <= 'z' ? *name - 'a' + 'A' : *name);
    env[i] = 0;
    return std::getenv(env) != nullptr;
#endif
}

inline bool LegacyRequested() {
    return Flag("jit-fault-legacy");
}

struct Key {
    std::uintptr_t arena;  // fastmem base: one per guest process (applets have their own)
    std::uint64_t location;  // IR::LocationDescriptor value of the block
    bool a64;
    bool operator==(const Key& o) const {
        return arena == o.arena && location == o.location && a64 == o.a64;
    }
};
struct KeyHash {
    std::size_t operator()(const Key& k) const {
        std::uint64_t h = k.location * 0x9E3779B97F4A7C15ull;
        h ^= (static_cast<std::uint64_t>(k.arena) >> 12) + (k.a64 ? 0x51ED27ull : 0) + (h << 6) + (h >> 2);
        return static_cast<std::size_t>(h);
    }
};

// One set for the whole program (C++17 inline variables: one instance across translation units).
// Taken from block compilation (ShouldFastmem) and from the fault handler (FastmemCallback). The
// fault is synchronous and comes from JIT code, never from inside these functions, so a thread
// never waits on a lock it holds itself.
inline std::mutex mutex;
inline std::unordered_set<Key, KeyHash> blocks;

// 0.1.9 (jit-xcore): every new mark, in order, for the other cores to drop their copies of the
// block (EmitX64::PS4DrainSharedMarks, from their block lookup - between blocks, on their own
// thread). Append-only under `mutex`; `log_size` lets the lookups skip the lock when nothing is new.
struct LogEntry {
    Key key;
    const void* owner;  // the emitter that marked it (it has already dropped its own copy)
};
inline std::vector<LogEntry> log;
inline std::atomic<std::size_t> log_size{0};  // marks logged so far (positions are absolute)
inline bool log_enabled = false;  // set by the first emitter created with jit-xcore
// 0.6.0 (agent M, jit-mark-ring, default ON; /data/switch-emu/jit-mark-ring-off: the append-only
// vector of 0.1.9-0.5.0): the log is a ring of log_ring entries (4 MiB), allocated once when the
// first JIT is created. The vector grew by one entry per mark for the whole session and doubled
// (Zelda TotK: ~185k marks in the first two minutes, 8 MiB, next 16 MiB in one piece while the
// old 8 stay alive; a long session reaches 32 -> 64 MiB). A core that lags more than log_ring
// marks behind only misses some drops: those copies of marked blocks fault once more, which is
// what every copy does with jit-no-xcore.
inline constexpr std::size_t log_ring_capacity = std::size_t(1) << 17;
inline std::size_t log_ring = 0;  // 0: append-only vector; else the ring's size (a power of two)

/// Under `mutex`: turns the log on (once). Returns true if this call turned it on.
inline bool EnableLogLocked();

inline bool IsMarked(std::uintptr_t arena, std::uint64_t location, bool a64) {
    std::scoped_lock lk{mutex};
    return blocks.count(Key{arena, location, a64}) != 0;
}

// 0.3.0: per-access-site marks (default; /data/switch-emu/jit-block-nofastmem = the 0.1.8 whole-block
// marks). A fault marks only the access that faulted - the IR instruction's name, which is its
// position in the block and the same every time the block is translated - and the block's other
// accesses keep their one-instruction fastmem form. Eden write-protects the pages it tracks for the
// GPU (reads stay allowed), so it is mostly a store that faults, and the loads around it (pointer
// chasing, vtable calls, the fields of the same object) no longer pay the page-table walk. Shared
// by all cores like the block marks. After site_escalation distinct sites of one block have faulted
// the whole block is marked, so one block costs at most that many faults (and recompiles).
inline constexpr unsigned site_escalation = 4;
struct SiteKey {
    Key block;
    unsigned site;
    bool operator==(const SiteKey& o) const {
        return block == o.block && site == o.site;
    }
};
struct SiteKeyHash {
    std::size_t operator()(const SiteKey& k) const {
        return KeyHash{}(k.block) ^ (static_cast<std::size_t>(k.site) * 0x632BE59BD9B4E019ull);
    }
};
inline std::unordered_set<SiteKey, SiteKeyHash> sites;
inline std::unordered_map<Key, unsigned, KeyHash> site_counts;

// 1.1.0 (agent AU) jit-base-mark (default ON; /data/switch-emu/jit-base-mark-off): a fault on a guest
// page the fastmem view can never map (kind 4: its 16 KiB host page is misaligned or partly mapped -
// in TotK mostly thread stacks, svcMapMemory aliases) also marks the block's other accesses whose
// address is the same IR value plus an immediate (the same "base": SP for a whole function prologue,
// or one object's fields). They hit the same page, so per-site marking faulted (and recompiled the
// block) once per access, up to site_escalation times. SiteKey.site holds the base value's IR name
// (stable across translations, like the site's). A base mark counts as one site for escalation.
// Marking more accesses only moves them to the page-table path: always correct.
inline std::unordered_set<SiteKey, SiteKeyHash> bases;

/// 1.1.0 (agent AV) jit-mark-cache: a block's mark state with one lock. `sites`: any site or base
/// mark exists for the block. Every insert into `sites` / `bases` (MarkSite, MarkBase, nothing else)
/// also increments site_counts[key] under the same lock, and nothing is ever erased, so without a
/// site_counts entry IsMarked(key, any site, per_site, any base) == `block`.
struct BlockMarkState {
    bool block;
    bool sites;
};
inline BlockMarkState GetBlockMarks(std::uintptr_t arena, std::uint64_t location, bool a64) {
    std::scoped_lock lk{mutex};
    const Key key{arena, location, a64};
    return BlockMarkState{blocks.count(key) != 0, site_counts.count(key) != 0};
}

/// Whether this access must not use fastmem: its block, or (per-site mode) the access itself, is marked.
inline bool IsMarked(std::uintptr_t arena, std::uint64_t location, bool a64, unsigned site, bool per_site, unsigned base = 0) {
    std::scoped_lock lk{mutex};
    const Key key{arena, location, a64};
    if (blocks.count(key) != 0)
        return true;
    if (!per_site)
        return false;
    if (sites.count(SiteKey{key, site}) != 0)
        return true;
    return base != 0 && !bases.empty() && bases.count(SiteKey{key, base}) != 0;
}

inline void LogMarkLocked(const Key& key, const void* owner) {
    if (log_enabled) {
        if (log_ring != 0) {
            const std::size_t pos = log_size.load(std::memory_order_relaxed);
            log[pos & (log_ring - 1)] = LogEntry{key, owner};
            log_size.store(pos + 1, std::memory_order_release);
        } else {
            log.push_back(LogEntry{key, owner});
            log_size.store(log.size(), std::memory_order_release);
        }
    }
}

inline bool EnableLogLocked() {
    if (log_enabled)
        return false;
    if (!Flag("jit-mark-ring-off")) {
        log.assign(log_ring_capacity, LogEntry{});
        log_ring = log_ring_capacity;
    } else {
        log.reserve(1 << 16);
    }
    log_enabled = true;
    return true;
}

/// True if this call marked it (false: already marked, e.g. by another core).
inline bool Mark(std::uintptr_t arena, std::uint64_t location, bool a64, const void* owner = nullptr) {
    std::scoped_lock lk{mutex};
    const Key key{arena, location, a64};
    if (!blocks.insert(key).second)
        return false;
    LogMarkLocked(key, owner);
    return true;
}

/// Per-site mode: marks one access site (escalating to the whole block at site_escalation sites).
/// True if this call added a mark (false: the site or its block was already marked - a stale copy).
/// 1.1.0: `base` (jit-base-mark, 0 = none): a site whose base is marked counts as marked already (a
/// fault in the copy compiled before the base mark - not a new site, no escalation step).
inline bool MarkSite(std::uintptr_t arena, std::uint64_t location, bool a64, unsigned site, const void* owner = nullptr,
                     unsigned base = 0) {
    std::scoped_lock lk{mutex};
    const Key key{arena, location, a64};
    if (blocks.count(key) != 0)
        return false;
    if (base != 0 && !bases.empty() && bases.count(SiteKey{key, base}) != 0)
        return false;
    if (!sites.insert(SiteKey{key, site}).second)
        return false;
    if (++site_counts[key] >= site_escalation)
        blocks.insert(key);
    LogMarkLocked(key, owner); // other cores drop their copies of the block (jit-xcore)
    return true;
}

/// 1.1.0 jit-base-mark: marks every access of the block whose address is base value `base` + imm.
/// True if this call added a mark (false: already marked, or the whole block is).
inline bool MarkBase(std::uintptr_t arena, std::uint64_t location, bool a64, unsigned base, const void* owner = nullptr) {
    std::scoped_lock lk{mutex};
    const Key key{arena, location, a64};
    if (base == 0 || blocks.count(key) != 0)
        return false;
    if (!bases.insert(SiteKey{key, base}).second)
        return false;
    if (++site_counts[key] >= site_escalation)
        blocks.insert(key);
    LogMarkLocked(key, owner);
    return true;
}

/// 1.1.0 (agent AU) jit-sp-pagetable (default ON; /data/switch-emu/jit-sp-pagetable-off): TotK's
/// faults are ~80% guest stack accesses (svcMapMemory stack aliases, 4 KiB-placed, so their 16 KiB host
/// blocks can't be mapped). Each new block faults on them ~3 times (the marking fault, then the rest
/// of that run and other cores' runs of the old copy) - ~630k faults in a 400 s outdoor load. After
/// sp_fault_threshold such faults in the process (a game whose stacks really are unmappable; Dread
/// has ~22k faults of all kinds in a whole session), every A64 access at SP + imm compiled from then
/// on takes the page-table path from the start (always correct; jit-ldp-walk pairs stp/ldp walks).
inline constexpr unsigned sp_fault_threshold = 32768;
inline std::atomic<unsigned> sp_faults{0};
inline std::atomic<bool> sp_pagetable_active{false};
inline unsigned SpFaultThreshold() {
#ifdef __OPENORBIS__
    return sp_fault_threshold;
#else
    static const unsigned t = std::getenv("EDEN_JIT_SP_FAULT_THRESHOLD")
                                  ? static_cast<unsigned>(std::strtoul(std::getenv("EDEN_JIT_SP_FAULT_THRESHOLD"), nullptr, 10))
                                  : sp_fault_threshold;  // host tests
    return t;
#endif
}
/// True if this fault switched it on.
inline bool NoteSpFault() {
    if (sp_faults.fetch_add(1, std::memory_order_relaxed) + 1 != SpFaultThreshold())
        return false;
    sp_pagetable_active.store(true, std::memory_order_relaxed);
    return true;
}

/// 1.1.0 (agent AU) flags, read once per process.
inline bool SpPageTableOn() {
    static const bool on = !Flag("jit-sp-pagetable-off");
    return on;
}
/// jit-base-mark (see `bases`).
inline bool BaseMarkOn() {
    static const bool on = !Flag("jit-base-mark-off");
    return on;
}
/// jit-stale-fault (shared cache only): a fault in an old copy of a block whose site was already
/// marked no longer throws away the current copy (which was compiled after the mark), and every
/// fault clears the faulting core's fast dispatch entry for the block and its RSB, so the core's
/// next dispatch goes through the lookup (which drains the invalidation log) instead of jumping
/// straight back into the old copy and faulting again. /data/switch-emu/jit-stale-fault-off: as before.
inline bool StaleFaultFixOn() {
    static const bool on = !Flag("jit-stale-fault-off");
    return on;
}

}  // namespace Dynarmic::Backend::X64::PS4Fastmem

#endif
