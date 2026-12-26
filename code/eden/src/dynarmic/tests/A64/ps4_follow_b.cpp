// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 1.1.0 (agent BA): host tests for jit-follow-b and jit-getset-wx (common/ps4_codegen_flags.h).
//
// As in AR's ps4_nzcv_ldp.cpp, the reference for every run is a second JIT with
// check_halt_on_memory_access = true: that turns both optimizations off (GetSetElimination is off
// entirely there, and blocks end at every branch), so the two must agree exactly - registers, SP,
// PC, NZCV, memory and SVC events - after every Run(). Run the binary with and without
// EDEN_JIT_FOLLOW_B_OFF / EDEN_JIT_GETSET_WX_OFF; the "fired" checks only apply when on.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include <sys/mman.h>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/translate/a64_translate.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/ir/basic_block.h"

extern "C" unsigned long long dynarmic_ps4_ba_follows();  // a64_translate.cpp (host builds)
extern "C" unsigned long long dynarmic_ps4_ba_wx();       // opt_passes.cpp (host builds)
extern "C" unsigned long long dynarmic_ps4_ar_stat(int which);  // a64_emit_x64.cpp (host builds): 0 = NZCV stores elided

namespace Dynarmic::A64 {
extern void (*dynarmic_ps4_av_block_hook)(unsigned long long location, const void* entry, std::size_t size);  // a64_interface.cpp
}

using namespace Dynarmic;

namespace {
struct DumpedBlock {
    u64 pc;
    const void* entry;
    std::size_t size;
};
std::vector<DumpedBlock> g_dumped;
void DumpHook(unsigned long long location, const void* entry, std::size_t size) {
    g_dumped.push_back({A64::LocationDescriptor{IR::LocationDescriptor{location}}.PC(), entry, size});
}

bool FollowOn() { return std::getenv("EDEN_JIT_FOLLOW_B_OFF") == nullptr; }
bool WxOn() { return std::getenv("EDEN_JIT_GETSET_WX_OFF") == nullptr; }

namespace enc {
u32 AddSubImm(bool sf, bool sub, bool s, u32 rd, u32 rn, u32 imm12) {
    return (u32(sf) << 31) | (u32(sub) << 30) | (u32(s) << 29) | (0b100010u << 23) | (imm12 << 10) | (rn << 5) | rd;
}
u32 AddSubReg(bool sf, bool sub, bool s, u32 rd, u32 rn, u32 rm, u32 shift = 0, u32 amount = 0) {
    return (u32(sf) << 31) | (u32(sub) << 30) | (u32(s) << 29) | (0b01011u << 24) | (shift << 22) | (rm << 16) | (amount << 10) | (rn << 5) | rd;
}
u32 AddExtUxtw(u32 rd, u32 rn, u32 rm, u32 amount) {  // add xd, xn, wm, uxtw #amount
    return (1u << 31) | (0b01011001u << 21) | (rm << 16) | (0b010u << 13) | (amount << 10) | (rn << 5) | rd;
}
u32 LogicReg(bool sf, u32 opc, u32 rd, u32 rn, u32 rm, u32 shift = 0, u32 amount = 0) {
    return (u32(sf) << 31) | (opc << 29) | (0b01010u << 24) | (shift << 22) | (rm << 16) | (amount << 10) | (rn << 5) | rd;
}
u32 Movz(bool sf, u32 rd, u32 imm16, u32 hw = 0) {
    return (u32(sf) << 31) | (2u << 29) | (0b100101u << 23) | (hw << 21) | (imm16 << 5) | rd;
}
u32 ShiftV(bool sf, u32 op2, u32 rd, u32 rn, u32 rm) {  // op2: 0 lslv, 1 lsrv, 2 asrv, 3 rorv
    return (u32(sf) << 31) | (0b11010110u << 21) | (rm << 16) | (0b0010u << 12) | (op2 << 10) | (rn << 5) | rd;
}
u32 AdcS(bool sf, bool s, u32 rd, u32 rn, u32 rm) {
    return (u32(sf) << 31) | (u32(s) << 29) | (0b11010000u << 21) | (rm << 16) | (rn << 5) | rd;
}
u32 Csel(bool sf, bool inc, u32 rd, u32 rn, u32 rm, u32 cond) {
    return (u32(sf) << 31) | (0b11010100u << 21) | (rm << 16) | (cond << 12) | (u32(inc) << 10) | (rn << 5) | rd;
}
u32 Ldst(u32 size, bool load, u32 rt, u32 rn, u32 offset) {  // ldr/str{b,h,w,x} unsigned offset (scaled)
    return (size << 30) | (0b111001u << 24) | (u32(load) << 22) | ((offset >> size) << 10) | (rn << 5) | rt;
}
u32 Bcond(s64 offset, u32 cond) { return 0x54000000u | ((u32(offset >> 2) & 0x7FFFF) << 5) | cond; }
u32 B(s64 offset) { return 0x14000000u | (u32(offset >> 2) & 0x3FFFFFF); }
u32 Bl(s64 offset) { return 0x94000000u | (u32(offset >> 2) & 0x3FFFFFF); }
u32 Ret() { return 0xD65F03C0u; }
u32 Tbnz63(u32 rt, s64 offset) { return (1u << 31) | (0b011011u << 25) | (1u << 24) | (31u << 19) | ((u32(offset >> 2) & 0x3FFF) << 5) | rt; }
u32 Cbz(bool sf, u32 rt, s64 offset) { return (u32(sf) << 31) | (0b011010u << 25) | ((u32(offset >> 2) & 0x7FFFF) << 5) | rt; }
u32 Svc(u32 imm) { return 0xD4000001u | (imm << 5); }
constexpr u32 kNop = 0xD503201Fu;
}  // namespace enc

enum Cond : u32 { EQ, NE, CS, CC, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE };

// Code at 0 (MemoryReadCode fails at and above code_limit), data at 0x10000-0x1FFFF through a page
// table (no fastmem), page 0x17000 halts the JIT on every access (callback only).
constexpr u64 kDataBase = 0x10000;
constexpr u64 kDataSize = 0x10000;
constexpr u64 kHaltPage = 0x17000;
constexpr int kPtBits = 24;

struct Env final : public A64::UserCallbacks {
    std::vector<u32> code;
    u64 code_limit = ~u64(0);
    u8* data = nullptr;
    std::vector<u64> page_table;
    A64::Jit* jit = nullptr;
    std::vector<std::string> events;
    bool finished = false;

    u8* arena = nullptr;  ///< bench only: fastmem view, guest 0 .. kDataBase + kDataSize (data inside it)

    explicit Env(bool fastmem = false) {
        if (fastmem) {
            arena = static_cast<u8*>(mmap(nullptr, kDataBase + kDataSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
            REQUIRE(arena != MAP_FAILED);
            data = arena + kDataBase;
        } else {
            data = static_cast<u8*>(std::aligned_alloc(4096, kDataSize));
        }
        for (u64 i = 0; i < kDataSize; i++)
            data[i] = u8(i * 13 + 5);
        page_table.assign(size_t(1) << (kPtBits - 12), 0);
        for (u64 page = kDataBase; page < kDataBase + kDataSize; page += 4096) {
            if (page == kHaltPage)
                continue;
            page_table[page >> 12] = u64(reinterpret_cast<uintptr_t>(data + (page - kDataBase))) - page;
        }
    }
    ~Env() override {
        if (arena)
            munmap(arena, kDataBase + kDataSize);
        else
            std::free(data);
    }
    Env(const Env&) = delete;

    bool InData(u64 vaddr, size_t n) const { return vaddr >= kDataBase && vaddr + n <= kDataBase + kDataSize; }
    template<typename T>
    T Read(u64 vaddr) {
        Touch(vaddr);
        T v{};
        if (InData(vaddr, sizeof(T)))
            std::memcpy(&v, data + (vaddr - kDataBase), sizeof(T));
        else
            v = T(0x5A5A5A5A5A5A5A5Aull ^ vaddr);
        return v;
    }
    template<typename T>
    void Write(u64 vaddr, T v) {
        Touch(vaddr);
        if (InData(vaddr, sizeof(T)))
            std::memcpy(data + (vaddr - kDataBase), &v, sizeof(T));
    }
    void Touch(u64 vaddr) {
        if ((vaddr & ~u64(0xFFF)) == kHaltPage && jit)
            jit->HaltExecution(HaltReason::UserDefined2);
    }

    std::optional<std::uint32_t> MemoryReadCode(u64 vaddr) override {
        if (vaddr >= code_limit)
            return std::nullopt;
        if (vaddr / 4 < code.size())
            return code[vaddr / 4];
        return 0x14000000;  // B .
    }
    std::uint8_t MemoryRead8(u64 a) override { return Read<u8>(a); }
    std::uint16_t MemoryRead16(u64 a) override { return Read<u16>(a); }
    std::uint32_t MemoryRead32(u64 a) override { return Read<u32>(a); }
    std::uint64_t MemoryRead64(u64 a) override { return Read<u64>(a); }
    A64::Vector MemoryRead128(u64 a) override { return {Read<u64>(a), Read<u64>(a + 8)}; }
    void MemoryWrite8(u64 a, std::uint8_t v) override { Write(a, v); }
    void MemoryWrite16(u64 a, std::uint16_t v) override { Write(a, v); }
    void MemoryWrite32(u64 a, std::uint32_t v) override { Write(a, v); }
    void MemoryWrite64(u64 a, std::uint64_t v) override { Write(a, v); }
    void MemoryWrite128(u64 a, A64::Vector v) override { Write(a, v[0]); Write(a + 8, v[1]); }
    bool MemoryWriteExclusive8(u64 a, std::uint8_t v, std::uint8_t) override { Write(a, v); return true; }
    bool MemoryWriteExclusive16(u64 a, std::uint16_t v, std::uint16_t) override { Write(a, v); return true; }
    bool MemoryWriteExclusive32(u64 a, std::uint32_t v, std::uint32_t) override { Write(a, v); return true; }
    bool MemoryWriteExclusive64(u64 a, std::uint64_t v, std::uint64_t) override { Write(a, v); return true; }
    bool MemoryWriteExclusive128(u64 a, A64::Vector v, A64::Vector) override { MemoryWrite128(a, v); return true; }
    void CallSVC(std::uint32_t swi) override {
        events.push_back("svc " + std::to_string(swi));
        if (swi == 0)
            finished = true;
        jit->HaltExecution(HaltReason::UserDefined1);
    }
    void ExceptionRaised(u64 pc, A64::Exception e) override {
        events.push_back("exc " + std::to_string(pc) + " " + std::to_string(int(e)));
        finished = true;
        jit->HaltExecution(HaltReason::UserDefined1);
    }
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 1000000; }
    std::uint64_t GetCNTPCT() override { return 0; }
};

A64::UserConfig MakeConfig(Env& env, bool reference, bool shared = false) {
    A64::UserConfig c{};
    c.callbacks = &env;
    c.enable_cycle_counting = false;  // Eden's multicore mode
    c.page_table = reinterpret_cast<void**>(env.page_table.data());
    c.page_table_address_space_bits = kPtBits;
    c.page_table_pointer_mask = ~u64(0xFFF);
    c.silently_mirror_page_table = false;
    c.absolute_offset_page_table = true;
    c.check_halt_on_memory_access = reference;  // reference: both optimizations off
    c.code_cache_size = 32 * 1024 * 1024;
    c.ps4_shared_code_cache = shared;
    if (env.arena) {  // bench: fastmem like Eden on the PS4 (no address check, page table as fallback)
        c.fastmem_pointer = reinterpret_cast<uintptr_t>(env.arena);
        c.fastmem_address_space_bits = 64;
        c.silently_mirror_fastmem = false;
        c.recompile_on_fastmem_failure = true;
    }
    return c;
}

struct Pair {
    Env test_env, ref_env;
    std::optional<A64::Jit> test, ref;
    explicit Pair(const std::vector<u32>& code, bool shared = false, u64 code_limit = ~u64(0)) {
        test_env.code = code;
        ref_env.code = code;
        test_env.code_limit = code_limit;
        ref_env.code_limit = code_limit;
        test.emplace(MakeConfig(test_env, false, shared));
        ref.emplace(MakeConfig(ref_env, true));
        test_env.jit = &*test;
        ref_env.jit = &*ref;
    }
    void SetRegister(size_t i, u64 v) { test->SetRegister(i, v); ref->SetRegister(i, v); }
    void SetPstate(u32 v) { test->SetPstate(v); ref->SetPstate(v); }
    void SetPC(u64 v) { test->SetPC(v); ref->SetPC(v); }
    void SetSP(u64 v) { test->SetSP(v); ref->SetSP(v); }
    void SetCode(size_t index, u32 word) {
        test_env.code[index] = word;
        ref_env.code[index] = word;
    }
    void Invalidate(u64 at, u64 size) {
        test->InvalidateCacheRange(at, size);
        ref->InvalidateCacheRange(at, size);
    }

    bool CompareState(std::string& why) const {
        for (size_t i = 0; i < 31; i++) {
            if (test->GetRegister(i) != ref->GetRegister(i)) {
                why = "x" + std::to_string(i) + " " + std::to_string(test->GetRegister(i)) + " vs " + std::to_string(ref->GetRegister(i));
                return false;
            }
        }
        if (test->GetSP() != ref->GetSP()) {
            why = "sp";
            return false;
        }
        if (test->GetPC() != ref->GetPC()) {
            why = "pc " + std::to_string(test->GetPC()) + " vs " + std::to_string(ref->GetPC());
            return false;
        }
        if ((test->GetPstate() & 0xF0000000) != (ref->GetPstate() & 0xF0000000)) {
            why = "nzcv " + std::to_string(test->GetPstate() >> 28) + " vs " + std::to_string(ref->GetPstate() >> 28);
            return false;
        }
        if (std::memcmp(test_env.data, ref_env.data, kDataSize) != 0) {
            why = "memory";
            return false;
        }
        if (test_env.events != ref_env.events) {
            why = "events";
            return false;
        }
        return true;
    }

    template<typename F>
    void RunCompare(int max_runs, F&& between) {
        for (int r = 0; r < max_runs && !test_env.finished; r++) {
            test->Run();
            ref->Run();
            std::string why;
            if (!CompareState(why)) {
                if (std::getenv("BA_FUZZ_ONLY")) {
                    std::printf("  test pc %llx nzcv %x | ref pc %llx nzcv %x\n", (unsigned long long)test->GetPC(), test->GetPstate() >> 28,
                                (unsigned long long)ref->GetPC(), ref->GetPstate() >> 28);
                    for (size_t i = 0; i < 31; i++)
                        std::printf("  x%zu %016llx %016llx\n", i, (unsigned long long)test->GetRegister(i), (unsigned long long)ref->GetRegister(i));
                }
                INFO("mismatch after run " << r << ": " << why);
                REQUIRE(false);
            }
            between(r);
        }
        REQUIRE(test_env.finished);
        REQUIRE(ref_env.finished);
    }
    void RunCompare(int max_runs) { RunCompare(max_runs, [](int) {}); }
};

/// Translates one block the way the JIT does (follow on/off) and returns it.
struct Translated {
    IR::Block block{A64::LocationDescriptor{0, {}}};
};
void TranslateAt(IR::Block& block, const std::vector<u32>& code, u64 pc, bool follow, u64 code_limit = ~u64(0)) {
    const A64::LocationDescriptor location{pc, {}};
    block.Reset(location);
    A64::TranslationOptions options{};
    options.follow_unconditional_branches = follow;
    A64::Translate(block, location, [&](u64 vaddr) -> std::optional<u32> {
        if (vaddr >= code_limit)
            return std::nullopt;
        if (vaddr / 4 < code.size())
            return code[vaddr / 4];
        return 0x14000000u;
    }, options);
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// The translator's follow rules on fixed shapes (no execution).
TEST_CASE("PS4 follow-b: translator rules", "[ps4][followb]") {
    using namespace enc;
    auto block = std::make_unique<Translated>();
    IR::Block& b = block->block;
    const auto span = [&] { return std::make_pair(b.GuestSpanBegin(), b.GuestSpanEnd()); };
    const auto end_pc = [&] { return A64::LocationDescriptor{b.EndLocation()}.PC(); };

    // forward chain: 0: add; b 0x10 | 0x10: b 0x20 | 0x20: add; b.eq 0x40 -> one block, span [0, 0x28)
    {
        std::vector<u32> code(0x60 / 4, kNop);
        code[0] = AddSubImm(true, false, false, 1, 1, 1);
        code[1] = B(0x10 - 0x04);
        code[4] = B(0x20 - 0x10);
        code[8] = AddSubImm(true, false, false, 2, 2, 1);
        code[9] = Bcond(0x40 - 0x24, EQ);
        TranslateAt(b, code, 0, true);
        CHECK(std::holds_alternative<IR::Term::If>(b.GetTerminal()));
        CHECK(end_pc() == 0x28);
        CHECK(span() == std::make_pair(u64(0), u64(0x28)));
        CHECK(b.CycleCount() == 5);  // add, b, b, add, b.eq
        TranslateAt(b, code, 0, false);
        CHECK(std::holds_alternative<IR::Term::LeafTerminal>(b.GetTerminal()));
        CHECK(end_pc() == 0x08);
        CHECK(span() == std::make_pair(u64(0), u64(0)));
    }
    // backward to code outside the block (K1's trampoline `b A`): span covers both pieces
    {
        std::vector<u32> code(0x40 / 4, kNop);
        code[0] = AddSubImm(true, false, false, 11, 11, 0x40);  // A
        code[1] = AddSubReg(true, true, true, 31, 13, 11);
        code[2] = Bcond(0x10 - 0x08, NE);
        code[3] = Svc(0);
        code[4] = Ldst(3, true, 14, 12, 0);  // B
        code[5] = AddSubReg(true, true, true, 31, 14, 9);
        code[6] = Bcond(0x30 - 0x18, EQ);
        code[7] = B(0x00 - 0x1c);  // the trampoline
        TranslateAt(b, code, 0x1c, true);
        CHECK(span() == std::make_pair(u64(0), u64(0x20)));
        CHECK(end_pc() == 0x0c);
        CHECK(std::holds_alternative<IR::Term::If>(b.GetTerminal()));
        // from A itself nothing to follow (A ends in b.ne)
        TranslateAt(b, code, 0, true);
        CHECK(span() == std::make_pair(u64(0), u64(0)));
    }
    // a branch into the block itself (loop) is not followed; nor `b .`
    {
        std::vector<u32> code = {AddSubImm(true, false, false, 1, 1, 1), AddSubImm(true, false, false, 2, 2, 1), B(-8), kNop};
        TranslateAt(b, code, 0, true);
        CHECK(end_pc() == 0x0c);
        CHECK(span() == std::make_pair(u64(0), u64(0)));
        std::vector<u32> self = {B(0)};
        TranslateAt(b, self, 0, true);
        CHECK(end_pc() == 0x04);
        // 0: b 8 | 8: b 0 -> follows once, then 0 is in the block: stop with LinkBlockFast to 0
        std::vector<u32> pingpong = {B(8), kNop, B(-8)};
        TranslateAt(b, pingpong, 0, true);
        CHECK(span() == std::make_pair(u64(0), u64(0x0c)));
        const IR::Term::Terminal term = b.GetTerminal();
        const auto* leaf = std::get_if<IR::Term::LeafTerminal>(&term);
        REQUIRE(leaf != nullptr);
        const auto* link = std::get_if<IR::Term::LinkBlockFast>(leaf);
        REQUIRE(link != nullptr);
        CHECK(A64::LocationDescriptor{link->next}.PC() == 0);
    }
    // other page, unreadable target, bl: not followed
    {
        std::vector<u32> code(0x2000 / 4, kNop);
        code[0x3F0 / 4] = B(0x1010 - 0x3F0);
        TranslateAt(b, code, 0x3F0, true);
        CHECK(end_pc() == 0x3F4);
        code[0x3F0 / 4] = B(0x800 - 0x3F0);
        TranslateAt(b, code, 0x3F0, true, 0x800);  // target not readable
        CHECK(end_pc() == 0x3F4);
        TranslateAt(b, code, 0x3F0, true);  // readable: followed (nops, then the end of the code)
        CHECK(b.GuestSpanEnd() > 0x800);
        code[0x3F0 / 4] = Bl(0x800 - 0x3F0);
        TranslateAt(b, code, 0x3F0, true);
        CHECK(end_pc() == 0x3F4);
    }
    // at most 2 follows
    {
        std::vector<u32> code(0x100 / 4, kNop);
        for (u32 i = 0; i < 8; i++)
            code[i * 4] = B(16);
        code[8 * 4] = Svc(0);
        TranslateAt(b, code, 0, true);
        CHECK(end_pc() == 0x24);  // the 3rd b ends the block: 0x20 + 4
        CHECK(span() == std::make_pair(u64(0), u64(0x24)));
    }
}

// K1 (Dread's search loop) with the trampoline block AR found: B ends in b.eq, falls into `b A`.
TEST_CASE("PS4 follow-b: K1 search loop with a trampoline", "[ps4][followb]") {
    using namespace enc;
    const std::vector<u32> code = {
        /*0x00 A*/ AddSubImm(true, false, false, 11, 11, 0x40),
        /*0x04*/ AddSubImm(true, false, false, 12, 12, 8),
        /*0x08*/ AddSubReg(true, true, true, 31, 13, 11),
        /*0x0c*/ Bcond(0x18 - 0x0c, NE),
        /*0x10*/ AddSubImm(true, false, true, 15, 15, 0),
        /*0x14*/ Svc(0),
        /*0x18 B*/ Ldst(3, true, 14, 12, 0),
        /*0x1c*/ AddSubReg(true, true, true, 31, 14, 9),
        /*0x20*/ Bcond(0x2c - 0x20, EQ),
        /*0x24*/ B(0x00 - 0x24),
        /*0x28*/ Svc(4),
        /*0x2c found*/ Svc(0),
    };
    for (bool shared : {false, true}) {
        const u64 before = dynarmic_ps4_ba_follows();
        Pair p{code, shared};
        const u64 needle = 0xDEADBEEFCAFEF00Dull;
        std::memcpy(p.test_env.data + (0x11000 - kDataBase) + 300 * 8, &needle, 8);
        std::memcpy(p.ref_env.data + (0x11000 - kDataBase) + 300 * 8, &needle, 8);
        p.SetRegister(9, needle);
        p.SetRegister(11, 0);
        p.SetRegister(12, 0x11000 - 8);
        p.SetRegister(13, 0x40 * 2000);
        p.SetPstate(0x30000000);
        p.SetPC(0);
        p.RunCompare(10);
        CHECK(p.test->GetPC() == 0x30);
        if (FollowOn())
            CHECK(dynarmic_ps4_ba_follows() > before);
    }
}

// jit-getset-wx: W writes (loads, ALU, movz, immediates) read back as X in the same block, through
// shifts, extended adds, stores and compares; also after the W value's register was reused.
TEST_CASE("PS4 getset-wx: W write then X read", "[ps4][getsetwx]") {
    using namespace enc;
    const u64 before = dynarmic_ps4_ba_wx();
    const std::vector<std::vector<u32>> programs = {
        {   // the inflate refill from Dread's hottest dump: ldrb w20; lsl x?, x14, x20; add
            Ldst(0, true, 20, 13, 0), ShiftV(true, 0, 2, 14, 20), AddSubReg(true, false, false, 2, 2, 12),
            Ldst(0, true, 20, 13, 1), AddSubImm(false, false, false, 25, 20, 8), ShiftV(true, 0, 3, 2, 25),
            AddSubImm(true, false, false, 13, 13, 2), Ldst(3, false, 3, 21, 8), Svc(0)},
        {   // W ALU results (add/sub with carry-out into bit 32, orr, movz) used as X
            AddSubImm(false, false, false, 1, 1, 0xFFF), AddSubReg(true, false, false, 2, 3, 1),
            AddSubReg(false, true, false, 4, 5, 6), AddSubReg(true, false, true, 7, 4, 4), LogicReg(false, 1, 8, 31, 9),
            ShiftV(true, 1, 10, 9, 8), Movz(false, 11, 0xFFFF, 1), AddSubReg(true, false, false, 0, 11, 11, 0, 1),
            Ldst(3, false, 7, 21, 0), Ldst(3, false, 2, 21, 8), Svc(0)},
        {   // halfword / word loads as offsets, uxtw adds, X compare + csel, W write then W read
            Ldst(1, true, 3, 20, 6), Ldst(2, true, 4, 20, 12), AddExtUxtw(5, 21, 3, 2), AddSubReg(true, false, false, 6, 21, 4),
            AddSubReg(true, true, true, 31, 4, 3), Csel(true, false, 7, 3, 4, HI), AddSubImm(false, false, false, 8, 4, 1),
            AddSubReg(false, false, false, 9, 8, 8), Ldst(3, false, 7, 21, 16), Svc(0)},
        {   // movz w (immediate) read as X, then overwritten as X, then W again
            Movz(false, 1, 0x8001, 1), AddSubReg(true, false, false, 2, 1, 1), AddSubImm(true, false, false, 1, 1, 1),
            AddSubImm(false, true, false, 1, 1, 3), AddSubReg(true, false, false, 3, 1, 2), Svc(0)},
    };
    for (size_t i = 0; i < programs.size(); i++) {
        for (const u64 seed : {u64(0), u64(0x8000000080000000ull), ~u64(0), u64(0x123456789ABCDEF0ull)}) {
            Pair p{programs[i]};
            for (size_t r = 0; r < 13; r++)
                p.SetRegister(r, seed ^ (r * 0x0101010101010101ull));
            p.SetRegister(13, 0x11003);
            p.SetRegister(14, 0x123456789ull);
            p.SetRegister(20, 0x11100 + (seed & 0xF0));
            p.SetRegister(21, 0x12000 + (seed & 0x30));
            p.SetPC(0);
            INFO("program " << i << " seed " << seed);
            p.RunCompare(4);
        }
    }
    if (WxOn())
        CHECK(dynarmic_ps4_ba_wx() > before);
}

// The code of a followed piece changes (guest SMC / cache maintenance on the target only): the
// merged block covers it, so it is dropped and recompiled. Also code between the pieces.
TEST_CASE("PS4 follow-b: invalidation of a followed piece", "[ps4][followb]") {
    using namespace enc;
    for (bool shared : {false, true}) {
        for (int where = 0; where < 3; where++) {
            std::vector<u32> code = {
                /*0x00 L*/ AddSubImm(true, false, false, 7, 7, 1),  // x7++
                /*0x04*/ B(0x20 - 0x04),
                /*0x08*/ Svc(9),
                /*0x0c gap*/ AddSubImm(true, false, false, 9, 9, 100),
                /*0x10*/ Svc(9),
                /*0x14*/ kNop,
                /*0x18*/ kNop,
                /*0x1c*/ kNop,
                /*0x20 T*/ AddSubImm(true, false, false, 8, 8, 3),  // <- changed later
                /*0x24*/ AddSubReg(true, true, true, 31, 7, 6),
                /*0x28*/ Bcond(0x30 - 0x28, CC),
                /*0x2c*/ Svc(0),
                /*0x30*/ Svc(5),
                /*0x34*/ B(0x00 - 0x34),
            };
            Pair p{code, shared};
            p.SetRegister(6, 12);
            p.SetPC(0);
            INFO("shared " << shared << " where " << where);
            p.RunCompare(40, [&](int r) {
                if (r == 2) {
                    if (where == 0) {  // target: x8 += 3 becomes x8 += 1000
                        p.SetCode(0x20 / 4, AddSubImm(true, false, false, 8, 8, 1000));
                        p.Invalidate(0x20, 4);
                    } else if (where == 1) {  // the first piece's branch now goes to the gap
                        p.SetCode(0x04 / 4, B(0x0c - 0x04));
                        p.SetCode(0x10 / 4, B(0x20 - 0x10));
                        p.Invalidate(0x04, 4);
                        p.Invalidate(0x10, 4);
                    } else {  // only the code between the pieces (harmless, must still be exact)
                        p.Invalidate(0x14, 4);
                    }
                }
            });
        }
    }
}

// Halts (SVC in a followed piece, an exception from code read through the follow) and calls/returns
// (bl / ret around followed blocks): exact state at every return from Run().
TEST_CASE("PS4 follow-b: svc, exceptions, bl/ret", "[ps4][followb]") {
    using namespace enc;
    const std::vector<u32> code = {
        /*0x00*/ Movz(true, 3, 4),
        /*0x04 L*/ Bl(0x40 - 0x04),                          // call F
        /*0x08*/ AddSubImm(true, true, true, 3, 3, 1),
        /*0x0c*/ Bcond(0x04 - 0x0c, NE),
        /*0x10*/ B(0x20 - 0x10),
        /*0x14*/ Svc(8),
        /*0x18*/ Svc(8),
        /*0x1c*/ Svc(8),
        /*0x20*/ Ldst(0, true, 4, 20, 0),                    // ldrb w4
        /*0x24*/ B(0x30 - 0x24),
        /*0x28*/ Svc(8),
        /*0x2c*/ Svc(8),
        /*0x30*/ AddSubReg(true, false, false, 5, 5, 4),     // X read of w4
        /*0x34*/ Svc(3),                                     // svc in a followed piece
        /*0x38*/ B(0x80 - 0x38),                             // to unreadable code: exception there
        /*0x3c*/ Svc(8),
        /*0x40 F*/ AddSubImm(false, false, false, 6, 6, 5),  // w6 += 5
        /*0x44*/ B(0x50 - 0x44),
        /*0x48*/ Svc(8),
        /*0x4c*/ Svc(8),
        /*0x50*/ AddSubReg(true, false, false, 7, 7, 6),     // x7 += x6
        /*0x54*/ Ret(),
    };
    for (bool shared : {false, true}) {
        Pair p{code, shared, 0x80};
        p.SetRegister(20, 0x11234);
        p.SetRegister(6, 0xFFFFFFFF00000001ull);
        p.SetPC(0);
        p.RunCompare(20);
        CHECK(p.test_env.events.size() == 2);  // svc 3, then the exception at 0x80
    }
}

// jit-nzcv-lookahead through a followed `b`: block L/M (cmp; b.lo) has the successors T = `b X` (X
// starts with a flag setter) and E (a setter), so M keeps NZCV in the host flags. Then X's first
// instruction becomes a flag reader (adcs) and only X's code is invalidated: M read that code, so it
// must be dropped with it and store NZCV again. Per-core and shared cache, with svc halts between.
TEST_CASE("PS4 follow-b: NZCV lookahead through a followed b, X changes", "[ps4][followb][nzcv]") {
    using namespace enc;
    for (bool shared : {false, true}) {
        for (u32 reader : {0u, 1u}) {
            // the way back to L is a b.al (not followed), so no block's own span reaches X
            std::vector<u32> code(0x94 / 4, kNop);
            code[0x00 / 4] = AddSubImm(true, false, false, 7, 7, 1);  // L: x7++
            code[0x04 / 4] = AddSubReg(true, true, true, 31, 7, 8);   // M: cmp x7, x8
            code[0x08 / 4] = Bcond(0x40 - 0x08, CC);                  // b.lo T
            code[0x0c / 4] = AddSubImm(true, true, true, 9, 7, 2);    // E: subs x9, x7, #2 (sets all)
            code[0x10 / 4] = Svc(0);
            code[0x40 / 4] = B(0x80 - 0x40);                          // T: b X
            for (u32 at = 0x44; at < 0x80; at += 4)
                code[at / 4] = Svc(9);
            code[0x80 / 4] = AddSubImm(true, true, true, 10, 7, 3);   // X: subs x10, x7, #3  <- changed later
            code[0x84 / 4] = Csel(true, false, 11, 7, 11, EQ);
            code[0x88 / 4] = AddSubImm(true, true, true, 12, 7, 0);   // subs x12, x7, #0: C=1, so the NZCV
            code[0x8c / 4] = Svc(5);                                  // stored at the halt differs from cmp's
            code[0x90 / 4] = Bcond(0x00 - 0x90, 14);                  // b.al L
            const u64 elided0 = dynarmic_ps4_ar_stat(0);
            Pair p{code, shared};
            p.SetRegister(7, 0);
            p.SetRegister(8, 9);
            p.SetPstate(0x20000000);
            p.SetPC(0);
            INFO("shared " << shared << " reader " << reader);
            p.RunCompare(40, [&](int r) {
                if (r == 2) {
                    p.SetCode(0x80 / 4, reader ? AdcS(true, true, 10, 7, 31) : Csel(true, true, 10, 7, 8, HI));
                    p.Invalidate(0x80, 4);
                }
            });
            if (FollowOn() && std::getenv("EDEN_JIT_NZCV_LOOKAHEAD_OFF") == nullptr)
                CHECK(dynarmic_ps4_ar_stat(0) > elided0);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Random programs: W writes / X reads, flag setters and readers, loads/stores (bytes to doublewords),
// chains of unconditional b (forward, to trampolines that branch back, across a page end), b.cond,
// cbz, counted backward loops, bl/ret, svcs; code changes + invalidations, cache clears; per-core
// and shared cache.
namespace {
struct Program {
    std::vector<u32> code;
    std::vector<size_t> alu_slots;  // words that may be replaced by another ALU instruction
};

u32 RandomAlu(std::mt19937& rng) {
    using namespace enc;
    auto rnd = [&](u32 n) { return u32(rng() % n); };
    auto reg = [&] { return rnd(12); };
    const bool sf = rnd(2);
    switch (rnd(14)) {
    case 0: return AddSubImm(false, rnd(2), rnd(2), reg(), reg(), rnd(4096));  // W write
    case 1: return AddSubReg(true, rnd(2), rnd(2), rnd(6) ? reg() : 31, reg(), reg(), rnd(3), rnd(64));  // X read
    case 2: return AddExtUxtw(reg(), reg(), reg(), rnd(5));
    case 3: return ShiftV(sf, rnd(4), reg(), reg(), reg());
    case 4: return LogicReg(false, 1, reg(), 31, reg());  // mov w
    case 5: return LogicReg(sf, rnd(4), reg(), reg(), reg(), rnd(4), rnd(sf ? 64 : 32));
    case 6: return Movz(sf, reg(), rnd(65536), rnd(sf ? 4 : 2));
    case 7: return Csel(sf, rnd(2), reg(), reg(), reg(), rnd(14));
    case 8: return AddSubReg(sf, true, true, 31, reg(), reg());  // cmp
    case 9: return AddSubImm(true, rnd(2), rnd(2), reg(), reg(), rnd(4096));
    case 10: return AddSubReg(false, rnd(2), rnd(2), reg(), reg(), reg(), rnd(3), rnd(32));
    default: {  // load (any size) / store off x20-x23
        const u32 size = rnd(4);
        return Ldst(size, rnd(3) != 0, reg(), 20 + rnd(4), rnd(8) << size);
    }
    }
}

Program RandomProgram(std::mt19937& rng) {
    using namespace enc;
    auto rnd = [&](u32 n) { return u32(rng() % n); };
    const size_t blocks = 4 + rnd(14);
    Program prog;
    std::vector<std::vector<u32>> body(blocks);
    for (size_t b = 0; b < blocks; b++) {
        const size_t n = rnd(4) == 0 ? 0 : rnd(8);  // a quarter are empty: pure `b` trampolines
        for (size_t i = 0; i < n; i++)
            body[b].push_back(rnd(16) == 0 ? Svc(1 + rnd(3)) : RandomAlu(rng));
    }
    // layout; sometimes a gap so that later blocks sit in the next 4 KiB page (or right at its end)
    std::vector<size_t> start(blocks + 2);
    size_t pos = 0;
    const size_t gap_before = rnd(2) ? 1 + rnd(u32(blocks)) : blocks + 1;
    for (size_t b = 0; b < blocks; b++) {
        if (b == gap_before)
            pos = std::max(pos, size_t(0x1000 / 4 - 4 + rnd(8)));
        start[b] = pos;
        pos += body[b].size() + 3;  // + up to three terminator words
    }
    start[blocks] = pos;      // the final svc #0
    start[blocks + 1] = pos + 1;  // a leaf function: w/x work, ret
    prog.code.assign(pos + 6, kNop);
    for (size_t b = 0; b < blocks; b++) {
        size_t at = start[b];
        for (u32 w : body[b]) {
            if ((w & 0xFFE0001Fu) != 0xD4000001u)
                prog.alu_slots.push_back(at);
            prog.code[at++] = w;
        }
        const auto off = [&](size_t target) { return s64(target) * 4 - s64(at) * 4; };
        const size_t fwd = b + 1 + rnd(u32(blocks - b));  // a later block or the end
        switch (rnd(8)) {
        case 0:
        case 1: // b.cond fwd, else `b next`
            prog.code[at++] = Bcond(off(start[fwd]), rnd(14));
            prog.code[at] = B(off(start[b + 1]));
            break;
        case 2:
        case 3:
            prog.code[at] = B(off(start[fwd]));
            break;
        case 4: { // counted backward loop through a trampoline: sub x28; tbnz x28, #63, next; b back
            const size_t back = rnd(u32(b + 1));
            prog.code[at++] = AddSubImm(true, true, false, 28, 28, 1);
            prog.code[at] = Tbnz63(28, off(start[b + 1]));
            at++;
            prog.code[at] = B(off(start[back]));
            break;
        }
        case 5: // cbz fwd, else `b next`
            prog.code[at++] = Cbz(rnd(2), rnd(12), off(start[fwd]));
            prog.code[at] = B(off(start[b + 1]));
            break;
        case 6: // call the leaf, then on
            prog.code[at++] = Bl(off(start[blocks + 1]));
            prog.code[at] = B(off(start[fwd]));
            break;
        default: // fall through into the next block (no terminator)
            prog.code[at] = B(off(start[b + 1]));
            break;
        }
    }
    prog.code[start[blocks]] = Svc(0);
    size_t at = start[blocks + 1];
    prog.code[at++] = AddSubImm(false, false, false, 10, 10, 3);  // w10 += 3
    prog.code[at++] = AddSubReg(true, false, false, 11, 11, 10);  // x11 += x10
    prog.code[at] = Ret();
    return prog;
}
}  // namespace

TEST_CASE("PS4 follow-b + getset-wx: random programs against the reference", "[ps4][followb][getsetwx]") {
    const u64 f0 = dynarmic_ps4_ba_follows(), w0 = dynarmic_ps4_ba_wx();
    const int programs = std::getenv("BA_FUZZ_PROGRAMS") ? std::atoi(std::getenv("BA_FUZZ_PROGRAMS")) : 2500;
    static const u64 bases[] = {0x11000, 0x11ff8, 0x12ff0, 0x13ffc, 0x14f00, 0x16f80, 0x18004, 0x1fff0};  // + up to 56: never the halt page
    for (int prog = 0; prog < programs; prog++) {
        if (const char* only = std::getenv("BA_FUZZ_ONLY"); only && std::atoi(only) != prog)
            continue;
        std::mt19937 rng(2512u + 7919u * u32(prog));  // per program: BA_FUZZ_ONLY reproduces it
        Program pr = RandomProgram(rng);
        const bool shared = prog % 3 == 2;
        Pair p{pr.code, shared};
        for (size_t i = 0; i < 12; i++)
            p.SetRegister(i, (u64(rng()) << 32) | rng());
        for (size_t i = 20; i < 24; i++)
            p.SetRegister(i, bases[rng() % std::size(bases)]);
        p.SetRegister(28, 2 + rng() % 4);
        p.SetSP(0x1F000);
        p.SetPstate(u32(rng() % 16) << 28);
        p.SetPC(0);
        const u32 inval_mode = rng() % 5;
        if (std::getenv("BA_FUZZ_ONLY")) {
            for (size_t i = 0; i < 31; i++)
                std::printf("  init x%zu %016llx\n", i, (unsigned long long)p.test->GetRegister(i));
            for (size_t i = 0; i < pr.code.size(); i++)
                if (pr.code[i] != enc::kNop)
                    std::printf("  %04zx: %08x\n", i * 4, pr.code[i]);
        }
        INFO("program " << prog << " shared " << shared << " inval " << inval_mode);
        p.RunCompare(600, [&](int r) {
            if (p.test_env.finished)
                return;
            if (inval_mode == 1 && r % 3 == 1) {
                const u64 at = (rng() % pr.code.size()) * 4;
                p.Invalidate(at, 8);
            } else if (inval_mode == 2 && r % 5 == 2) {
                p.test->ClearCache();
                p.ref->ClearCache();
            } else if (inval_mode >= 3 && !pr.alu_slots.empty()) {  // guest code changes
                const size_t slot = pr.alu_slots[rng() % pr.alu_slots.size()];
                p.SetCode(slot, RandomAlu(rng));
                p.Invalidate(slot * 4, 4);
            }
        });
    }
    std::printf("  random programs: %d, branches followed %llu, X reads forwarded %llu\n", programs,
                dynarmic_ps4_ba_follows() - f0, dynarmic_ps4_ba_wx() - w0);
    if (FollowOn())
        CHECK(dynarmic_ps4_ba_follows() - f0 > 500);
    if (WxOn())
        CHECK(dynarmic_ps4_ba_wx() - w0 > 500);
}

// Cross-process trace (halt page included): BA_FUZZ_TRACE=<file> writes the state after every
// Run(); run with the flags on and with both *_OFF set. A halt raised by a memory access is seen at
// the next block end, which can be later with jit-follow-b (a longer block) - so the files are
// compared on the final lines ("end") only: tools: grep ' end ' a b | diff. Skipped without the
// variable.
TEST_CASE("PS4 follow-b + getset-wx: random program trace", "[ps4][followb][getsetwx]") {
    const char* path = std::getenv("BA_FUZZ_TRACE");
    if (!path)
        return;
    std::FILE* out = std::fopen(path, "w");
    REQUIRE(out != nullptr);
    std::mt19937 rng(9091);
    const int programs = std::getenv("BA_FUZZ_PROGRAMS") ? std::atoi(std::getenv("BA_FUZZ_PROGRAMS")) : 2500;
    static const u64 bases[] = {0x11000, 0x12ff0, 0x16ff8, kHaltPage + 0x20, kHaltPage - 8, 0x1fff0};
    for (int prog = 0; prog < programs; prog++) {
        Program pr = RandomProgram(rng);
        Env env;
        env.code = pr.code;
        A64::Jit jit{MakeConfig(env, false, prog % 3 == 2)};
        env.jit = &jit;
        for (size_t i = 0; i < 12; i++)
            jit.SetRegister(i, (u64(rng()) << 32) | rng());
        for (size_t i = 20; i < 24; i++)
            jit.SetRegister(i, bases[rng() % std::size(bases)]);
        jit.SetRegister(28, 2 + rng() % 4);
        jit.SetSP(0x1F000);
        jit.SetPstate(u32(rng() % 16) << 28);
        jit.SetPC(0);
        int r = 0;
        for (; r < 2000 && !env.finished; r++) {
            const HaltReason hr = jit.Run();
            std::fprintf(out, "%d %d pc=%llx hr=%x ev=%zu\n", prog, r, (unsigned long long)jit.GetPC(), unsigned(hr), env.events.size());
        }
        u64 h = 1469598103934665603ull;
        const auto mix = [&](u64 v) { h = (h ^ v) * 1099511628211ull; };
        for (size_t i = 0; i < 31; i++)
            mix(jit.GetRegister(i));
        mix(jit.GetSP());
        mix(jit.GetPstate() >> 28);
        for (u64 i = 0; i < kDataSize; i += 8) {
            u64 v;
            std::memcpy(&v, env.data + i, 8);
            mix(v);
        }
        std::string ev;
        for (const auto& e : env.events)
            ev += e + ";";
        std::fprintf(out, "%d end finished=%d pc=%llx h=%016llx events=%s\n", prog, int(env.finished), (unsigned long long)jit.GetPC(),
                     (unsigned long long)h, ev.c_str());
    }
    std::fclose(out);
}

// ---------------------------------------------------------------------------------------------
// Host timing through the real JIT (BA_BENCH=1; compare runs with and without the *_OFF variables).
TEST_CASE("PS4 follow-b + getset-wx: host timing", "[ps4][bench]") {
    if (!std::getenv("BA_BENCH"))
        return;
    using namespace enc;
    const auto time_run = [](const char* name, const std::vector<u32>& code, auto&& setup, int reps) {
        g_dumped.clear();
        Env env{std::getenv("BA_PAGETABLE") == nullptr};
        env.code = code;
        A64::Jit jit{MakeConfig(env, false)};
        env.jit = &jit;
        double best = 1e30;
        for (int rep = 0; rep < reps; rep++) {
            env.finished = false;
            setup(jit);
            const auto t0 = std::chrono::steady_clock::now();
            while (!env.finished)
                jit.Run();
            best = std::min(best, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
        }
        std::printf("  %-16s best of %d: %8.3f ms\n", name, reps, best * 1e3);
        // BA_DUMP=<dir>: the emitted code of each block (as linked now), <dir>/<name>_<pc>.bin
        if (const char* dir = std::getenv("BA_DUMP")) {
            for (const auto& b : g_dumped) {
                const std::string path = std::string(dir) + "/" + name + "_" + std::to_string(b.pc) + ".bin";
                if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
                    std::fwrite(b.entry, 1, b.size, f);
                    std::fclose(f);
                }
            }
        }
        g_dumped.clear();
    };
    A64::dynarmic_ps4_av_block_hook = &DumpHook;
    // K1 with Dread's trampoline (B: ... b.eq found; `b A`)
    const std::vector<u32> k1 = {
        /*0x00 A*/ AddSubImm(true, false, false, 11, 11, 1),
        /*0x04*/ AddSubImm(true, false, false, 12, 12, 8),
        /*0x08*/ AddSubReg(true, true, true, 31, 13, 11),
        /*0x0c*/ Bcond(0x18 - 0x0c, NE),
        /*0x10*/ AddSubReg(true, true, true, 31, 0, 0),
        /*0x14*/ Svc(0),
        /*0x18 B*/ LogicReg(true, 0, 12, 12, 15),           // and x12, x12, x15 (wrap in a page)
        /*0x1c*/ Ldst(3, true, 14, 20, 0),                  // ldr x14, [x20]
        /*0x20*/ AddSubReg(true, true, true, 31, 14, 9),
        /*0x24*/ Bcond(0x30 - 0x24, EQ),
        /*0x28*/ B(0x00 - 0x28),
        /*0x2c*/ Svc(0),
        /*0x30 found*/ AddSubReg(true, true, true, 31, 0, 0),  // starts with a flag setter (as AR's K1 bench)
        /*0x34*/ Svc(0),
    };
    time_run("K1+trampoline", k1, [](A64::Jit& jit) {
        jit.SetRegister(9, 1);
        jit.SetRegister(11, 0);
        jit.SetRegister(12, 0);
        jit.SetRegister(13, 5000000);
        jit.SetRegister(15, 0xFF8);
        jit.SetRegister(20, 0x11000);
        jit.SetPC(0);
    }, 5);
    // Inflate-style bit-buffer refill (Dread's hottest dump in profile-110b): ldrb w + lsl x by w
    const std::vector<u32> inflate = {
        /*0x00 L*/ Ldst(0, true, 20, 13, 0),                // ldrb w20, [x13]
        /*0x04*/ ShiftV(true, 0, 2, 20, 14),                // lsl x2, x20, x14
        /*0x08*/ AddSubReg(true, false, false, 12, 12, 2),  // add x12, x12, x2
        /*0x0c*/ Ldst(0, true, 20, 13, 1),                  // ldrb w20, [x13, #1]
        /*0x10*/ AddSubImm(false, false, false, 25, 14, 8), // add w25, w14, #8
        /*0x14*/ ShiftV(true, 0, 3, 20, 25),                // lsl x3, x20, x25
        /*0x18*/ AddSubReg(true, false, false, 12, 12, 3),
        /*0x1c*/ LogicReg(true, 0, 4, 12, 15),              // and x4, x12, x15 (table index)
        /*0x20*/ AddExtUxtw(5, 21, 4, 2),                   // add x5, x21, w4, uxtw #2
        /*0x24*/ Ldst(0, true, 26, 5, 0),                   // ldrb w26, [x5]
        /*0x28*/ ShiftV(true, 1, 12, 12, 26),               // lsr x12, x12, x26
        /*0x2c*/ AddSubImm(true, false, false, 13, 13, 2),
        /*0x30*/ LogicReg(true, 0, 13, 13, 16),             // and x13, x13, x16 (stay in the page)
        /*0x34*/ AddSubImm(true, true, true, 28, 28, 1),    // subs x28, x28, #1
        /*0x38*/ Bcond(0x40 - 0x38, EQ),
        /*0x3c*/ B(0x00 - 0x3c),
        /*0x40*/ Svc(0),
    };
    time_run("inflate-refill", inflate, [](A64::Jit& jit) {
        jit.SetRegister(13, 0x11000);
        jit.SetRegister(14, 3);
        jit.SetRegister(15, 0x3FF);
        jit.SetRegister(16, 0x11FFE);
        jit.SetRegister(21, 0x12000);
        jit.SetRegister(28, 3000000);
        jit.SetPC(0);
    }, 5);
    // Flat code with if/else joins: cmp; b.ne else; then...; b join | else: ...; join: uses
    const std::vector<u32> flat = {
        /*0x00 L*/ Ldst(2, true, 1, 20, 0),                 // ldr w1, [x20]
        /*0x04*/ AddSubImm(false, true, true, 31, 1, 7),    // cmp w1, #7
        /*0x08*/ Bcond(0x18 - 0x08, NE),
        /*0x0c*/ AddSubImm(false, false, false, 2, 1, 3),   // then: w2 = w1 + 3
        /*0x10*/ AddSubReg(true, false, false, 3, 3, 2),    // x3 += x2
        /*0x14*/ B(0x24 - 0x14),
        /*0x18 else*/ AddSubImm(false, true, false, 2, 1, 3),
        /*0x1c*/ AddSubReg(true, true, false, 3, 3, 2),
        /*0x20*/ B(0x24 - 0x20),
        /*0x24 join*/ AddSubReg(true, false, false, 4, 4, 3),
        /*0x28*/ Ldst(3, false, 4, 21, 0),
        /*0x2c*/ AddSubImm(true, false, false, 20, 20, 4),
        /*0x30*/ LogicReg(true, 0, 20, 20, 16),
        /*0x34*/ AddSubImm(true, true, true, 28, 28, 1),
        /*0x38*/ Bcond(0x40 - 0x38, EQ),
        /*0x3c*/ B(0x00 - 0x3c),
        /*0x40*/ Svc(0),
    };
    time_run("flat-if-join", flat, [](A64::Jit& jit) {
        jit.SetRegister(20, 0x11000);
        jit.SetRegister(16, 0x11FFC);
        jit.SetRegister(21, 0x13000);
        jit.SetRegister(28, 3000000);
        jit.SetPC(0);
    }, 5);
    A64::dynarmic_ps4_av_block_hook = nullptr;
}
