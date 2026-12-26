// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 1.1.0 (agent AU): host tests for jit-base-mark and jit-stale-fault (backend/x64/ps4_fastmem_share.h,
// emit_x64_memory.cpp.inc, a64_interface.cpp). Needs a DYNARMIC_PS4_FASTMEM_HOST_TEST build.
//
// Guest memory: 4 pages of 4 KiB in a memfd, mapped twice - the fastmem arena the JIT uses (guest page
// 2 is PROT_NONE there: "unmappable", every fastmem access to it faults) and a plain read/write view
// the callbacks use. Pages 1 and 2 are marked in the page table, so an access that takes the
// page-table path shows up as a callback. The fault counts come from PS4Fastmem's stats hook
// (ps4_jit_fault_stats, defined here). Run with and without EDEN_JIT_BASE_MARK_OFF /
// EDEN_JIT_STALE_FAULT_OFF: results must be identical; the fault-count checks only apply when on.

#ifdef DYNARMIC_PS4_FASTMEM_HOST_TEST

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"

using namespace Dynarmic;

namespace {
std::atomic<unsigned long long> g_events[14];
}

// PS4Fastmem::Stat (weak in dynarmic): count every fault-handling event.
extern "C" void ps4_jit_fault_stats(int event) {
    if (event >= 0 && event < 14)
        g_events[event].fetch_add(1, std::memory_order_relaxed);
}

namespace {

enum : int { BlockMarked = 0, Recompile = 1, StaleCopy = 2, Invalidated = 8, StaleKept = 9, FaultRedispatch = 10, BaseMarked = 11, SpFault = 12, SpPageTableOn = 13 };

void ResetEvents() {
    for (auto& e : g_events)
        e.store(0);
}
unsigned long long Ev(int i) {
    return g_events[i].load();
}
/// EDEN_AU_PRINT=1: the event counts of each run on stderr (for comparing flag on/off).
void Print(const char* what) {
    if (std::getenv("EDEN_AU_PRINT"))
        std::fprintf(stderr, "%s: faults %llu, new marks %llu, invalidated %llu, old-copy kept %llu, redispatch %llu, base marks %llu\n", what,
                     Ev(Recompile), Ev(BlockMarked), Ev(Invalidated), Ev(StaleKept), Ev(FaultRedispatch), Ev(BaseMarked));
}
bool BaseMarkOn() {
    return std::getenv("EDEN_JIT_BASE_MARK_OFF") == nullptr;
}
bool StaleFixOn() {
    return std::getenv("EDEN_JIT_STALE_FAULT_OFF") == nullptr;
}

struct DualMemory {
    static constexpr u64 page_size = 4096;
    static constexpr u64 attribute_mask = ((1ULL << 44) - 1) << 12;
    u8* arena = nullptr;  ///< the JIT's fastmem view (page 2: no access)
    u8* plain = nullptr;  ///< same memory, read/write, for the callbacks
    std::vector<u64> page_table = std::vector<u64>(4);
    std::vector<u32> code_mem;

    DualMemory() {
        const int fd = memfd_create("ps4-fault-marks", 0);
        REQUIRE(fd >= 0);
        REQUIRE(ftruncate(fd, off_t(4 * page_size)) == 0);
        arena = static_cast<u8*>(mmap(nullptr, 4 * page_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
        plain = static_cast<u8*>(mmap(nullptr, 4 * page_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
        close(fd);
        REQUIRE(arena != MAP_FAILED);
        REQUIRE(plain != MAP_FAILED);
        for (u64 page : {1, 2}) {
            const u64 entry = (reinterpret_cast<uintptr_t>(arena + page * page_size) - page * page_size) & attribute_mask;
            page_table[page] = entry | 1;  // marked: the page-table path calls back
        }
        REQUIRE(mprotect(arena + 2 * page_size, page_size, PROT_NONE) == 0);
    }
    ~DualMemory() {
        munmap(arena, 4 * page_size);
        munmap(plain, 4 * page_size);
    }
    u64 Get64(u64 vaddr) const {
        u64 v;
        std::memcpy(&v, plain + vaddr, 8);
        return v;
    }
    void Put64(u64 vaddr, u64 v) {
        std::memcpy(plain + vaddr, &v, 8);
    }
};

/// Never freed: the marks are process-wide and keyed by the arena address, so every test (and
/// round) needs an arena at an address no earlier one had.
DualMemory& NewMemory() {
    return *new DualMemory;
}

class Env final : public A64::UserCallbacks {
    using Vector = A64::Vector;
public:
    explicit Env(DualMemory& m) : mem(m) {}
    DualMemory& mem;
    A64::Jit* jit = nullptr;
    std::atomic<size_t> page1_callbacks{0}, page2_callbacks{0};
    size_t svcs = 0;

    template<typename T>
    T Read(u64 vaddr) {
        REQUIRE(vaddr + sizeof(T) <= 3 * DualMemory::page_size);
        ++(vaddr >= 2 * DualMemory::page_size ? page2_callbacks : page1_callbacks);
        T value;
        std::memcpy(&value, mem.plain + vaddr, sizeof(T));
        return value;
    }
    template<typename T>
    void Write(u64 vaddr, T value) {
        REQUIRE(vaddr + sizeof(T) <= 3 * DualMemory::page_size);
        ++(vaddr >= 2 * DualMemory::page_size ? page2_callbacks : page1_callbacks);
        std::memcpy(mem.plain + vaddr, &value, sizeof(T));
    }
    std::optional<std::uint32_t> MemoryReadCode(u64 vaddr) override {
        return vaddr / 4 < mem.code_mem.size() ? mem.code_mem[vaddr / 4] : 0x14000000;
    }
    std::uint8_t MemoryRead8(u64 vaddr) override { return Read<u8>(vaddr); }
    std::uint16_t MemoryRead16(u64 vaddr) override { return Read<u16>(vaddr); }
    std::uint32_t MemoryRead32(u64 vaddr) override { return Read<u32>(vaddr); }
    std::uint64_t MemoryRead64(u64 vaddr) override { return Read<u64>(vaddr); }
    Vector MemoryRead128(u64 vaddr) override { return {Read<u64>(vaddr), Read<u64>(vaddr + 8)}; }
    void MemoryWrite8(u64 vaddr, std::uint8_t value) override { Write(vaddr, value); }
    void MemoryWrite16(u64 vaddr, std::uint16_t value) override { Write(vaddr, value); }
    void MemoryWrite32(u64 vaddr, std::uint32_t value) override { Write(vaddr, value); }
    void MemoryWrite64(u64 vaddr, std::uint64_t value) override { Write(vaddr, value); }
    void MemoryWrite128(u64 vaddr, Vector value) override { Write(vaddr, value[0]); Write(vaddr + 8, value[1]); }
    bool MemoryWriteExclusive8(u64, std::uint8_t, std::uint8_t) override { return false; }
    bool MemoryWriteExclusive16(u64, std::uint16_t, std::uint16_t) override { return false; }
    bool MemoryWriteExclusive32(u64, std::uint32_t, std::uint32_t) override { return false; }
    bool MemoryWriteExclusive64(u64, std::uint64_t, std::uint64_t) override { return false; }
    bool MemoryWriteExclusive128(u64, Vector, Vector) override { return false; }
    void CallSVC(std::uint32_t) override {
        ++svcs;
        jit->HaltExecution(HaltReason::UserDefined1);
    }
    void ExceptionRaised(u64, A64::Exception) override { FAIL("exception"); }
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 1000000; }
    std::uint64_t GetCNTPCT() override { return 0; }
};

A64::UserConfig Config(DualMemory& mem, Env& env, bool shared, u8 core = 0) {
    A64::UserConfig config{};
    config.callbacks = &env;
    config.page_table = reinterpret_cast<void**>(mem.page_table.data());
    config.page_table_address_space_bits = 14;
    config.page_table_pointer_mask = DualMemory::attribute_mask;
    config.page_table_marked_bit = 0;
    config.page_table_sign_extension = 44 + 12 - 1;
    config.silently_mirror_page_table = false;
    config.absolute_offset_page_table = true;
    config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
    config.only_detect_misalignment_via_page_table_on_page_boundary = true;
    config.fastmem_pointer = reinterpret_cast<uintptr_t>(mem.arena);
    config.fastmem_address_space_bits = 14;
    config.silently_mirror_fastmem = false;
    config.recompile_on_fastmem_failure = true;
    config.processor_id = core;
    config.enable_cycle_counting = false;
    if (shared) {
        config.code_cache_size = 32 * 1024 * 1024;
        config.ps4_shared_code_cache = true;
    }
    return config;
}

void RunUntilSvc(A64::Jit& jit) {
    for (int guard = 0; guard < 1000000; guard++) {
        if (Has(jit.Run(), HaltReason::UserDefined1))
            return;
    }
    FAIL("no SVC");
}

struct ScopedFaultKind {
    explicit ScopedFaultKind(const char* kind) { setenv("EDEN_JIT_TEST_FAULT_KIND", kind, 1); }
    ~ScopedFaultKind() { unsetenv("EDEN_JIT_TEST_FAULT_KIND"); }
};

// A function prologue/epilogue on a stack in an unmappable page (TotK's thread stacks): 8 stack
// accesses off SP, one load from ordinary memory.
const std::vector<u32> kPrologueLoop = {
    0xa9be7bfd,  // loop: STP X29, X30, [SP, #-32]!
    0xa90153f3,  // STP X19, X20, [SP, #16]
    0xf9400004,  // LDR X4, [X0]          (page 1: fastmem works)
    0xa94153f3,  // LDP X19, X20, [SP, #16]
    0xa8c27bfd,  // LDP X29, X30, [SP], #32
    0x8b0400e7,  // ADD X7, X7, X4
    0x7100056b,  // SUBS W11, W11, #1
    0x54ffff21,  // B.NE loop
    0xd4000001,  // SVC #0
    0x14000000,  // B .
};

void SetupPrologue(A64::Jit& jit, u64 iterations) {
    jit.SetRegister(0, 0x1000);
    jit.SetRegister(7, 0);
    jit.SetRegister(11, iterations);
    jit.SetRegister(19, 0x1919191919191919);
    jit.SetRegister(20, 0x2020202020202020);
    jit.SetRegister(29, 0x2929292929292929);
    jit.SetRegister(30, 0x3030303030303030);
    jit.SetSP(0x2800);
    jit.SetPC(0);
    jit.SetPstate(0);
}

void CheckPrologue(A64::Jit& jit, DualMemory& mem, u64 iterations) {
    CHECK(jit.GetPC() == 9 * 4);
    CHECK(jit.GetSP() == 0x2800);
    CHECK(jit.GetRegister(7) == iterations * 0x0102030405060708ull);
    CHECK(jit.GetRegister(19) == 0x1919191919191919);
    CHECK(jit.GetRegister(20) == 0x2020202020202020);
    CHECK(jit.GetRegister(29) == 0x2929292929292929);
    CHECK(jit.GetRegister(30) == 0x3030303030303030);
    CHECK(mem.Get64(0x2800 - 32) == 0x2929292929292929);
    CHECK(mem.Get64(0x2800 - 24) == 0x3030303030303030);
    CHECK(mem.Get64(0x2800 - 16) == 0x1919191919191919);
    CHECK(mem.Get64(0x2800 - 8) == 0x2020202020202020);
}

}  // namespace

// jit-base-mark: the first unmappable-page fault marks all 8 SP-based accesses at once (one fault,
// one recompile); the load from page 1 keeps fastmem. Without it: one fault per site until the
// whole block is marked (4 faults), and the page-1 load then takes the page-table path every time.
TEST_CASE("PS4 jit-base-mark: unmappable stack faults mark the accesses off the same base", "[a64][ps4]") {
    const ScopedFaultKind kind{"4"};
    for (const bool shared : {false, true}) {
        INFO("shared " << shared);
        ResetEvents();
        DualMemory& mem = NewMemory();
        mem.code_mem = kPrologueLoop;
        mem.Put64(0x1000, 0x0102030405060708ull);
        Env env{mem};
        A64::Jit jit{Config(mem, env, shared)};
        env.jit = &jit;
        constexpr u64 iterations = 50;
        SetupPrologue(jit, iterations);
        RunUntilSvc(jit);
        CheckPrologue(jit, mem, iterations);
        Print(shared ? "prologue shared" : "prologue private");
        INFO("faults " << Ev(Recompile) << " base marks " << Ev(BaseMarked) << " page-1 callbacks " << env.page1_callbacks.load());
        CHECK(env.page2_callbacks >= 8 * iterations - 8);  // every stack access (the fault ones too)
        if (BaseMarkOn()) {
            // One fault marks the base. A private cache patches the rest of the faulting copy to its
            // slow paths; a shared one can't (another core may run it), so the other 7 accesses of
            // that iteration fault once each in the old copy - without new marks or escalation.
            CHECK(Ev(Recompile) == (shared ? 8u : 1u));
            if (!shared || StaleFixOn())
                CHECK(Ev(Invalidated) == 1);  // (shared, jit-stale-fault off: each old-copy fault invalidates)
            CHECK(Ev(BaseMarked) == 1);
            CHECK(env.page1_callbacks <= 1);  // only in the copy that faulted, if at all
        } else {
            CHECK(Ev(BaseMarked) == 0);
            CHECK(Ev(Recompile) >= 4);
        }
    }
}

// A fault of another kind (a write-protected page, kind 1) is not "unmappable": per-site marks only.
TEST_CASE("PS4 jit-base-mark: only unmappable-page faults mark a base", "[a64][ps4]") {
    const ScopedFaultKind kind{"1"};
    ResetEvents();
    DualMemory& mem = NewMemory();
    mem.code_mem = kPrologueLoop;
    mem.Put64(0x1000, 0x0102030405060708ull);
    Env env{mem};
    A64::Jit jit{Config(mem, env, false)};
    env.jit = &jit;
    constexpr u64 iterations = 20;
    SetupPrologue(jit, iterations);
    RunUntilSvc(jit);
    CheckPrologue(jit, mem, iterations);
    CHECK(Ev(BaseMarked) == 0);
    CHECK(Ev(Recompile) >= 4);
}

// jit-stale-fault: one core of a shared cache, a loop whose store faults. The fault drops the block,
// but the core's fast dispatch table still pointed at the old copy: every iteration went back into
// it and faulted again until the core next drained the invalidation log. Now the core's entry is
// cleared by the fault: one fault in all.
TEST_CASE("PS4 jit-stale-fault: a shared-cache core does not re-enter the copy that faulted", "[a64][ps4]") {
    ResetEvents();
    DualMemory& mem = NewMemory();
    mem.code_mem = {
        0xf9400004,  // loop: LDR X4, [X0]
        0xf9000024,  // STR X4, [X1]       (page 2: fault)
        0x8b0400e7,  // ADD X7, X7, X4
        0x7100056b,  // SUBS W11, W11, #1
        0x54ffff81,  // B.NE loop
        0xd4000001,  // SVC #0
        0x14000000,  // B .
    };
    mem.Put64(0x1000, 0x1111);
    Env env{mem};
    A64::Jit jit{Config(mem, env, true)};
    env.jit = &jit;
    constexpr u64 iterations = 200;
    jit.SetRegister(0, 0x1000);
    jit.SetRegister(1, 0x2000);
    jit.SetRegister(7, 0);
    jit.SetRegister(11, iterations);
    jit.SetPC(0);
    jit.SetPstate(0);
    RunUntilSvc(jit);
    CHECK(jit.GetPC() == 6 * 4);  // (after the SVC)
    CHECK(jit.GetRegister(7) == iterations * 0x1111);
    CHECK(mem.Get64(0x2000) == 0x1111);
    CHECK(env.page2_callbacks == iterations);
    Print("one shared core");
    INFO("faults " << Ev(Recompile) << " invalidated " << Ev(Invalidated) << " kept " << Ev(StaleKept) << " redispatch "
                   << Ev(FaultRedispatch));
    if (StaleFixOn()) {
        CHECK(Ev(Recompile) == 1);
        CHECK(Ev(Invalidated) == 1);
        CHECK(Ev(FaultRedispatch) == 1);
    } else {
        CHECK(Ev(FaultRedispatch) == 0);
    }
}

// Two cores of a shared cache run the same faulting loop at once, several rounds: same results as
// before, and (fix on) a bounded number of faults - at most a few per core, not one per iteration.
TEST_CASE("PS4 jit-stale-fault: two shared-cache cores, faulting loop", "[a64][ps4]") {
    for (int round = 0; round < 8; round++) {
        INFO("round " << round);
        ResetEvents();
        DualMemory& mem = NewMemory();
        mem.code_mem = {
            0xf9400004,  // loop: LDR X4, [X0]
            0xf9000024,  // STR X4, [X1]       (page 2: fault)
            0x8b0400e7,  // ADD X7, X7, X4
            0x7100056b,  // SUBS W11, W11, #1
            0x54ffff81,  // B.NE loop
            0xd4000001,  // SVC #0
            0x14000000,  // B .
        };
        mem.Put64(0x1000, 0x1111);
        mem.Put64(0x1800, 0x2222);
        Env env0{mem}, env1{mem};
        A64::Jit jit0{Config(mem, env0, true, 0)};
        A64::Jit jit1{Config(mem, env1, true, 1)};
        env0.jit = &jit0;
        env1.jit = &jit1;
        constexpr u64 iterations = 20000;
        const auto run = [&](A64::Jit& jit, u64 src, u64 dst) {
            jit.SetRegister(0, src);
            jit.SetRegister(1, dst);
            jit.SetRegister(7, 0);
            jit.SetRegister(11, iterations);
            jit.SetPC(0);
            jit.SetPstate(0);
            RunUntilSvc(jit);
        };
        std::thread t0{[&] { run(jit0, 0x1000, 0x2000); }};
        std::thread t1{[&] { run(jit1, 0x1800, 0x2800); }};
        t0.join();
        t1.join();
        CHECK(jit0.GetRegister(7) == iterations * 0x1111);
        CHECK(jit1.GetRegister(7) == iterations * 0x2222);
        CHECK(mem.Get64(0x2000) == 0x1111);
        CHECK(mem.Get64(0x2800) == 0x2222);
        CHECK(env0.page2_callbacks == iterations);
        CHECK(env1.page2_callbacks == iterations);
        Print("two shared cores");
        INFO("faults " << Ev(Recompile) << " invalidated " << Ev(Invalidated) << " kept " << Ev(StaleKept));
        if (StaleFixOn()) {
            CHECK(Ev(Recompile) <= 4);
            CHECK(Ev(Invalidated) <= 2);
        }
    }
}

// jit-sp-pagetable (threshold lowered to 1 for the test): the first unmappable fault at an SP-based
// access switches it on; a block compiled afterwards reaches the stack through the page table from
// the start (no faults), while its load from page 1 keeps fastmem.
TEST_CASE("PS4 jit-sp-pagetable: after the threshold, new code reaches the stack without faults", "[a64][ps4]") {
    setenv("EDEN_JIT_SP_FAULT_THRESHOLD", "1", 1);
    const ScopedFaultKind kind{"4"};
    for (const bool shared : {false, true}) {
        INFO("shared " << shared);
        ResetEvents();
        DualMemory& mem = NewMemory();
        // the prologue loop at 0, a copy of it at 0x100 (a different block)
        mem.code_mem = kPrologueLoop;
        mem.code_mem.resize(0x100 / 4, 0x14000000);
        mem.code_mem.insert(mem.code_mem.end(), kPrologueLoop.begin(), kPrologueLoop.end());
        mem.Put64(0x1000, 0x0102030405060708ull);
        Env env{mem};
        A64::Jit jit{Config(mem, env, shared)};
        env.jit = &jit;
        constexpr u64 iterations = 20;
        SetupPrologue(jit, iterations);
        RunUntilSvc(jit);
        CheckPrologue(jit, mem, iterations);
        const auto faults_first = Ev(Recompile);
        const auto page1_first = env.page1_callbacks.load();
        SetupPrologue(jit, iterations);
        jit.SetPC(0x100);
        RunUntilSvc(jit);
        CHECK(jit.GetPC() == 0x100 + 9 * 4);
        CHECK(jit.GetRegister(7) == iterations * 0x0102030405060708ull);
        CHECK(jit.GetSP() == 0x2800);
        CHECK(mem.Get64(0x2800 - 32) == 0x2929292929292929);
        Print(shared ? "sp-pagetable shared" : "sp-pagetable private");
        if (std::getenv("EDEN_JIT_SP_PAGETABLE_OFF") == nullptr) {
            // Round 1 (private): one fault switches it on (once per process). Round 2 (shared): already
            // on, so neither block ever faults.
            CHECK(faults_first == (shared ? 0u : 1u));
            CHECK(Ev(SpPageTableOn) == (shared ? 0u : 1u));
            CHECK(Ev(Recompile) == faults_first);       // the second block never faulted
            CHECK(env.page1_callbacks == page1_first);  // and its page-1 load stayed on fastmem
        } else {
            CHECK(Ev(SpFault) >= 2);
            CHECK(Ev(SpPageTableOn) == 0);
            CHECK(Ev(Recompile) > faults_first);
        }
    }
    unsetenv("EDEN_JIT_SP_FAULT_THRESHOLD");
}

#endif  // DYNARMIC_PS4_FASTMEM_HOST_TEST
