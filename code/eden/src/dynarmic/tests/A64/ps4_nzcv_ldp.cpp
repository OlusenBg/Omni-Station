// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 1.1.0 (agent AR): host tests for jit-nzcv-lookahead and jit-ldp-walk (common/ps4_codegen_flags.h).
//
// The reference for every run is a second JIT with check_halt_on_memory_access = true: that turns
// both optimizations off (and only adds memory-abort checks, which never fire here because no
// callback raises HaltReason::MemoryAbort), so the two must agree exactly - registers, SP, PC, NZCV
// and memory - at every return from Run(). Run the binary with and without
// EDEN_JIT_NZCV_LOOKAHEAD_OFF / EDEN_JIT_LDP_WALK_OFF; the "fired" checks only apply when on.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "dynarmic/backend/x64/a64_nzcv_lookahead.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/translate/a64_translate.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"

extern "C" unsigned long long dynarmic_ps4_ar_stat(int which);  // a64_emit_x64.cpp (host builds)

using namespace Dynarmic;
namespace LA = Dynarmic::Backend::X64::NzcvLookahead;

namespace {

bool LookaheadOn() { return std::getenv("EDEN_JIT_NZCV_LOOKAHEAD_OFF") == nullptr; }
bool LdpWalkOn() { return std::getenv("EDEN_JIT_LDP_WALK_OFF") == nullptr; }

// ---------------------------------------------------------------------------------------------
// A64 encoders (only what the tests use)
namespace enc {
u32 AddSubImm(bool sf, bool sub, bool s, u32 rd, u32 rn, u32 imm12) {
    return (u32(sf) << 31) | (u32(sub) << 30) | (u32(s) << 29) | (0b100010u << 23) | (imm12 << 10) | (rn << 5) | rd;
}
u32 AddSubReg(bool sf, bool sub, bool s, u32 rd, u32 rn, u32 rm, u32 shift = 0, u32 amount = 0) {
    return (u32(sf) << 31) | (u32(sub) << 30) | (u32(s) << 29) | (0b01011u << 24) | (shift << 22) | (rm << 16) | (amount << 10) | (rn << 5) | rd;
}
u32 LogicReg(bool sf, u32 opc, u32 rd, u32 rn, u32 rm, u32 shift = 0, u32 amount = 0) {
    return (u32(sf) << 31) | (opc << 29) | (0b01010u << 24) | (shift << 22) | (rm << 16) | (amount << 10) | (rn << 5) | rd;
}
u32 TstImm(bool sf, u32 rn, u32 immr, u32 imms) {  // ANDS xzr, rn, #bitmask (N = sf)
    return (u32(sf) << 31) | (3u << 29) | (0b100100u << 23) | (u32(sf) << 22) | (immr << 16) | (imms << 10) | (rn << 5) | 31;
}
u32 Movz(bool sf, u32 rd, u32 imm16, u32 hw = 0) {
    return (u32(sf) << 31) | (2u << 29) | (0b100101u << 23) | (hw << 21) | (imm16 << 5) | rd;
}
u32 AdcS(bool sf, bool s, u32 rd, u32 rn, u32 rm) {
    return (u32(sf) << 31) | (u32(s) << 29) | (0b11010000u << 21) | (rm << 16) | (rn << 5) | rd;
}
u32 Csel(bool sf, bool inc, u32 rd, u32 rn, u32 rm, u32 cond) {
    return (u32(sf) << 31) | (0b11010100u << 21) | (rm << 16) | (cond << 12) | (u32(inc) << 10) | (rn << 5) | rd;
}
u32 Ccmp(bool sf, u32 rn, u32 rm, u32 nzcv, u32 cond) {
    return (u32(sf) << 31) | (1u << 30) | (1u << 29) | (0b11010010u << 21) | (rm << 16) | (cond << 12) | (rn << 5) | nzcv;
}
u32 LdrStrImm(bool x, bool load, u32 rt, u32 rn, u32 offset) {  // unsigned offset, scaled
    const u32 size = x ? 3 : 2;
    return (size << 30) | (0b111001u << 24) | (u32(load) << 22) | ((offset >> size) << 10) | (rn << 5) | rt;
}
u32 LdpStp(bool x, bool load, u32 rt, u32 rt2, u32 rn, s32 offset) {  // signed offset, no writeback
    const u32 opc = x ? 2 : 0;
    const u32 scale = x ? 3 : 2;
    const u32 imm7 = u32(offset >> scale) & 0x7F;
    return (opc << 30) | (0b101u << 27) | (0b010u << 23) | (u32(load) << 22) | (imm7 << 15) | (rt2 << 10) | (rn << 5) | rt;
}
u32 Bcond(s64 offset, u32 cond) { return 0x54000000u | ((u32(offset >> 2) & 0x7FFFF) << 5) | cond; }
u32 B(s64 offset) { return 0x14000000u | (u32(offset >> 2) & 0x3FFFFFF); }
u32 Tbz63(u32 rt, s64 offset) { return (1u << 31) | (0b011011u << 25) | (31u << 19) | ((u32(offset >> 2) & 0x3FFF) << 5) | rt; }
u32 Svc(u32 imm) { return 0xD4000001u | (imm << 5); }
}  // namespace enc

enum Cond : u32 { EQ, NE, CS, CC, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE };

// ---------------------------------------------------------------------------------------------
// Environment: code at 0, data at 0x10000-0x1FFFF (16 pages) through a page table (no fastmem).
// Page 0x13000 is not in the page table (callback only), page 0x15000 is marked, page 0x17000 halts
// the JIT on every access (callback only) - like a guest access that makes the emulator halt.
constexpr u64 kDataBase = 0x10000;
constexpr u64 kDataSize = 0x10000;
constexpr u64 kUnmappedPage = 0x13000;
constexpr u64 kMarkedPage = 0x15000;
constexpr u64 kHaltPage = 0x17000;
constexpr int kPtBits = 24;

struct PageEnv final : public A64::UserCallbacks {
    std::vector<u32> code;
    u8* data = nullptr;
    std::vector<u64> page_table;
    A64::Jit* jit = nullptr;
    std::vector<std::string> events;
    u64 callback_accesses = 0;
    bool finished = false;

    PageEnv() {
        data = static_cast<u8*>(std::aligned_alloc(4096, kDataSize));
        for (u64 i = 0; i < kDataSize; i++)
            data[i] = u8(i * 7 + 3);
        page_table.assign(size_t(1) << (kPtBits - 12), 0);
        for (u64 page = kDataBase; page < kDataBase + kDataSize; page += 4096) {
            if (page == kUnmappedPage || page == kHaltPage)
                continue;
            u64 entry = u64(reinterpret_cast<uintptr_t>(data + (page - kDataBase))) - page;  // absolute offset
            if (page == kMarkedPage)
                entry |= 1;  // marked bit 0
            page_table[page >> 12] = entry;
        }
    }
    ~PageEnv() override { std::free(data); }
    PageEnv(const PageEnv&) = delete;

    bool InData(u64 vaddr, size_t n) const { return vaddr >= kDataBase && vaddr + n <= kDataBase + kDataSize; }
    template<typename T>
    T Read(u64 vaddr) {
        callback_accesses++;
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
        callback_accesses++;
        Touch(vaddr);
        if (InData(vaddr, sizeof(T)))
            std::memcpy(data + (vaddr - kDataBase), &v, sizeof(T));
    }
    void Touch(u64 vaddr) {
        if ((vaddr & ~u64(0xFFF)) == kHaltPage && jit)
            jit->HaltExecution(HaltReason::UserDefined2);
    }

    std::optional<std::uint32_t> MemoryReadCode(u64 vaddr) override {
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

A64::UserConfig MakeConfig(PageEnv& env, bool reference, bool shared = false) {
    A64::UserConfig c{};
    c.callbacks = &env;
    c.enable_cycle_counting = false;  // Eden's multicore mode
    c.page_table = reinterpret_cast<void**>(env.page_table.data());
    c.page_table_address_space_bits = kPtBits;
    c.page_table_pointer_mask = ~u64(0xFFF);
    c.page_table_marked_bit = 0;
    c.silently_mirror_page_table = false;
    c.absolute_offset_page_table = true;
    c.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
    c.only_detect_misalignment_via_page_table_on_page_boundary = true;
    c.check_halt_on_memory_access = reference;  // reference: both optimizations off
    c.code_cache_size = 32 * 1024 * 1024;
    c.ps4_shared_code_cache = shared;
    return c;
}

struct Pair {
    PageEnv test_env, ref_env;
    std::optional<A64::Jit> test, ref;
    explicit Pair(const std::vector<u32>& code, bool shared = false) {
        test_env.code = code;
        ref_env.code = code;
        test.emplace(MakeConfig(test_env, false, shared));
        ref.emplace(MakeConfig(ref_env, true));
        test_env.jit = &*test;
        ref_env.jit = &*ref;
    }
    void SetRegister(size_t i, u64 v) { test->SetRegister(i, v); ref->SetRegister(i, v); }
    void SetPstate(u32 v) { test->SetPstate(v); ref->SetPstate(v); }
    void SetPC(u64 v) { test->SetPC(v); ref->SetPC(v); }
    void SetSP(u64 v) { test->SetSP(v); ref->SetSP(v); }

    // Both must stop at the same places with the same state.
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

    /// Runs both until svc #0 (or max_runs); compares after every Run(). `between` runs between
    /// runs on both (e.g. invalidations).
    template<typename F>
    void RunCompare(int max_runs, F&& between) {
        for (int r = 0; r < max_runs && !test_env.finished; r++) {
            test->Run();
            ref->Run();
            std::string why;
            INFO("run " << r << ": " << why);
            if (!CompareState(why)) {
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

u64 Stat(int i) { return dynarmic_ps4_ar_stat(i); }

}  // namespace

// ---------------------------------------------------------------------------------------------
TEST_CASE("PS4 nzcv-lookahead: classifier on known encodings", "[ps4][nzcv]") {
    struct E { u32 insn; LA::Kind kind; };
    using K = LA::Kind;
    const E table[] = {
        {0xB1001020, K::SetsAll},  // adds x0, x1, #4
        {0x71400462, K::SetsAll},  // subs w2, w3, #1, lsl #12
        {0xEB0B01BF, K::SetsAll},  // cmp x13, x11
        {0x2B020C3F, K::SetsAll},  // cmn w1, w2, lsl #3
        {0xEB224820, K::SetsAll},  // subs x0, x1, w2, uxtw #2
        {0xEA020020, K::SetsAll},  // ands x0, x1, x2
        {0x6AE20C20, K::SetsAll},  // bics w0, w1, w2, ror #3
        {0x7200001F, K::SetsAll},  // tst w0, #1
        {0xF2781D3F, K::SetsAll},  // tst x9, #0xff00
        {0x1E212000, K::SetsAll},  // fcmp s0, s1
        {0x1E602058, K::SetsAll},  // fcmpe d2, #0.0
        {0x9101016B, K::Neutral},  // add x11, x11, #64
        {0xD10043FF, K::Neutral},  // sub sp, sp, #16
        {0x8B020C20, K::Neutral},  // add x0, x1, x2, lsl #3
        {0x8B21C3E0, K::Neutral},  // add x0, sp, w1, sxtw
        {0x92403C20, K::Neutral},  // and x0, x1, #0xffff
        {0x2A020020, K::Neutral},  // orr w0, w1, w2
        {0xCA821420, K::Neutral},  // eor x0, x1, x2, asr #5
        {0xD2824680, K::Neutral},  // mov x0, #0x1234
        {0xF2C00020, K::Neutral},  // movk x0, #1, lsl #32
        {0x128000A0, K::Neutral},  // movn w0, #5
        {0x10000080, K::Neutral},  // adr x0, #16
        {0xB0000001, K::Neutral},  // adrp x1, #4096
        {0xD3431C20, K::Neutral},  // ubfx x0, x1, #3, #5
        {0x131E0C20, K::Neutral},  // sbfiz w0, w1, #2, #4
        {0xD347FC20, K::Neutral},  // lsr x0, x1, #7
        {0x93C23420, K::Neutral},  // extr x0, x1, x2, #13
        {0x9B020C20, K::Neutral},  // madd x0, x1, x2, x3
        {0x1B027C20, K::Neutral},  // mul w0, w1, w2
        {0x9AC20820, K::Neutral},  // udiv x0, x1, x2
        {0x1AC22020, K::Neutral},  // lsl w0, w1, w2
        {0xDAC00020, K::Neutral},  // rbit x0, x1
        {0x5AC00820, K::Neutral},  // rev w0, w1
        {0xDAC01020, K::Neutral},  // clz x0, x1
        {0xF940018E, K::NeutralMemory},  // ldr x14, [x12]
        {0xB9400820, K::NeutralMemory},  // ldr w0, [x1, #8]
        {0x39000C20, K::NeutralMemory},  // strb w0, [x1, #3]
        {0xB9800420, K::NeutralMemory},  // ldrsw x0, [x1, #4]
        {0x79C00020, K::NeutralMemory},  // ldrsh w0, [x1]
        {0xF85F8020, K::NeutralMemory},  // ldur x0, [x1, #-8]
        {0xB8001020, K::NeutralMemory},  // stur w0, [x1, #1]
        {0xA9402829, K::NeutralMemory},  // ldp x9, x10, [x1]
        {0xA901310B, K::NeutralMemory},  // stp x11, x12, [x8, #16]
        {0x69410440, K::NeutralMemory},  // ldpsw x0, x1, [x2, #8]
        {0x54000040, K::Other},  // b.eq
        {0x9A821020, K::Other},  // csel
        {0x1A9F97E0, K::Other},  // cset w0, hi
        {0xBA020020, K::Other},  // adcs
        {0x9A020020, K::Other},  // adc (reads C)
        {0xFA410000, K::Other},  // ccmp
        {0x14000002, K::Other},  // b
        {0x94000002, K::Other},  // bl
        {0xD65F03C0, K::Other},  // ret
        {0xD4000001, K::Other},  // svc
        {0xD503201F, K::Other},  // nop (hint: not whitelisted)
        {0xD53B4200, K::Other},  // mrs x0, nzcv
        {0xF8408C20, K::Other},  // ldr x0, [x1, #8]!
        {0xF8408420, K::Other},  // ldr x0, [x1], #8
        {0xA8C10440, K::Other},  // ldp x0, x1, [x2], #16
        {0xC85F7C20, K::Other},  // ldxr
        {0xC8DFFC20, K::Other},  // ldar
        {0xF9800020, K::Other},  // prfm
        {0x3DC00020, K::Other},  // ldr q0
        {0x4EA28420, K::Other},  // add v0.4s
        {0x1E222820, K::Other},  // fadd s0, s1, s2
        {0xF8626820, K::Other},  // ldr x0, [x1, x2]
        {0x1EE12000, K::Other},  // fcmp h0, h1
        {0xB4000040, K::Other},  // cbz
        {0xA9400020, K::Other},  // ldp x0, x0, [x1] (unpredictable)
        {0x72000000 | (0x3F << 10), K::Other},  // ands w0, w0, #<reserved imms=111111>
    };
    for (const auto& e : table) {
        INFO("insn " << std::hex << e.insn);
        CHECK(LA::Classify(e.insn) == e.kind);
    }
}

// Every encoding the classifier lets through must, in dynarmic's own A64 frontend: decode, not end
// the block, raise no exception, read no flags, and (SetsAll) write NZCV / (Neutral*) not touch it.
TEST_CASE("PS4 nzcv-lookahead: classifier agrees with the A64 translator", "[ps4][nzcv]") {
    std::mt19937 rng(12345);
    size_t checked[4] = {};
    for (size_t iter = 0; iter < 3000000; iter++) {
        u32 insn = rng();
        // bias towards the whitelisted groups: copy the fixed bits of a random known instruction
        static const u32 seeds[] = {0x11000000, 0x0B000000, 0x0B200000, 0x12000000, 0x0A000000, 0x12800000, 0x10000000,
                                    0x13000000, 0x13800000, 0x1B000000, 0x1AC00000, 0x5AC00000, 0x1E202000, 0x39000000,
                                    0x38000000, 0x29000000};
        static const u32 masks[] = {0x1F800000, 0x1F200000, 0x1F200000, 0x1F800000, 0x1F000000, 0x1F800000, 0x1F000000,
                                    0x1F800000, 0x7FA00000, 0x7FE00000, 0x7FE00000, 0x7FFF0000, 0xFF20FC07, 0x3F000000,
                                    0x3F200C00, 0x3F800000};
        if (iter % 4 != 0) {
            const size_t k = rng() % std::size(seeds);
            insn = (insn & ~masks[k]) | seeds[k];
        }
        const LA::Kind kind = LA::Classify(insn);
        if (kind == LA::Kind::Other)
            continue;
        checked[int(kind)]++;
        const A64::LocationDescriptor location{0x1000, {}};
        IR::Block block{location};
        const bool cont = A64::TranslateSingleInstruction(block, location, insn);
        INFO("insn " << std::hex << insn << " kind " << int(kind));
        REQUIRE(cont);
        bool sets = false;
        for (const auto& inst : block.instructions) {
            const auto op = inst.GetOpcode();
            REQUIRE(op != IR::Opcode::A64ExceptionRaised);
            REQUIRE(op != IR::Opcode::A64CallSupervisor);
            REQUIRE(op != IR::Opcode::A64GetCFlag);
            REQUIRE(op != IR::Opcode::A64GetNZCVRaw);
            REQUIRE(op != IR::Opcode::ConditionalSelect32);
            REQUIRE(op != IR::Opcode::ConditionalSelect64);
            REQUIRE(op != IR::Opcode::ConditionalSelectNZCV);
            REQUIRE(op != IR::Opcode::A64SetCheckBit);
            if (op == IR::Opcode::A64SetNZCV || op == IR::Opcode::A64SetNZCVRaw)
                sets = true;
            const bool memory = op == IR::Opcode::A64ReadMemory8 || op == IR::Opcode::A64ReadMemory16 || op == IR::Opcode::A64ReadMemory32
                || op == IR::Opcode::A64ReadMemory64 || op == IR::Opcode::A64WriteMemory8 || op == IR::Opcode::A64WriteMemory16
                || op == IR::Opcode::A64WriteMemory32 || op == IR::Opcode::A64WriteMemory64;
            if (memory)
                REQUIRE(kind == LA::Kind::NeutralMemory);
        }
        REQUIRE(sets == (kind == LA::Kind::SetsAll));
        REQUIRE(!block.HasTerminal());
    }
    INFO("checked setters " << checked[0] << " neutral " << checked[1] << " memory " << checked[2]);
    REQUIRE(checked[0] > 10000);
    REQUIRE(checked[1] > 10000);
    REQUIRE(checked[2] > 10000);
}

// Metroid Dread's hottest loop (AQ's K1): A: add x11; add x12; cmp x13, x11; b.ne B; (fall-through)
//                                          B: ldr x14, [x12]; cmp x14, x9; b.eq found; b A
// Here the fall-through starts with a flag setter, so block A (successors B: ldr; cmp, and that)
// is elided. Block B is not: its successor `b A` is a block of its own that exits before A's cmp.
TEST_CASE("PS4 nzcv-lookahead: K1 search loop, flag setter successors", "[ps4][nzcv]") {
    using namespace enc;
    std::vector<u32> code = {
        /*0x00 A*/ AddSubImm(true, false, false, 11, 11, 0x40),
        /*0x04*/ AddSubImm(true, false, false, 12, 12, 8),
        /*0x08*/ AddSubReg(true, true, true, 31, 13, 11),  // cmp x13, x11
        /*0x0c*/ Bcond(0x18 - 0x0c, NE),                 // b.ne B
        /*0x10*/ AddSubImm(true, false, true, 15, 15, 0), // ran off the end: adds x15, x15, #0 (sets all)
        /*0x14*/ Svc(0),
        /*0x18 B*/ LdrStrImm(true, true, 14, 12, 0),
        /*0x1c*/ AddSubReg(true, true, true, 31, 14, 9),  // cmp x14, x9
        /*0x20*/ Bcond(0x2c - 0x20, EQ),                  // b.eq found
        /*0x24*/ B(0x00 - 0x24),
        /*0x28*/ Svc(4),
        /*0x2c found*/ Svc(0),
    };
    const u64 before = Stat(0);
    Pair p{code};
    // search 0x11000.. for a value planted at element 300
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
    CHECK(p.test->GetRegister(12) == 0x11000 + 300 * 8);
    CHECK((p.test->GetPstate() >> 28) == 0b0110);  // Z, C from cmp equal
    if (LookaheadOn())
        CHECK(Stat(0) > before);
}

// The successor reads the flags first (b.cond / csel / adcs / ccmp): no elision, exact results.
TEST_CASE("PS4 nzcv-lookahead: successors that read the flags", "[ps4][nzcv]") {
    using namespace enc;
    for (int variant = 0; variant < 5; variant++) {
        std::vector<u32> code = {
            /*0x00*/ AddSubReg(true, true, true, 31, 0, 1),  // cmp x0, x1
            /*0x04*/ Bcond(0x0c - 0x04, HI),
            /*0x08*/ B(0x10 - 0x08),
            /*0x0c T*/ AddSubImm(true, false, false, 5, 5, 1),
            /*0x10 U*/ 0,  // the flag reader (variant)
            /*0x14*/ Svc(7),
            /*0x18*/ Svc(0),
        };
        switch (variant) {
        case 0: code[4] = Csel(true, false, 2, 3, 4, CS); break;
        case 1: code[4] = AdcS(true, true, 2, 3, 4); break;
        case 2: code[4] = Ccmp(true, 3, 4, 0b1010, LS); break;
        case 3: code[4] = Csel(false, true, 2, 3, 4, VS); break;
        case 4: code[4] = Bcond(0x18 - 0x10, GE); break;
        }
        for (const auto& [x0, x1] : std::vector<std::pair<u64, u64>>{{5, 3}, {3, 5}, {7, 7}, {0x8000000000000000, 1}, {1, 0x8000000000000000}}) {
            Pair p{code};
            p.SetRegister(0, x0);
            p.SetRegister(1, x1);
            p.SetRegister(3, 0x1111);
            p.SetRegister(4, 0x2222);
            p.SetPstate(0xF0000000);
            p.SetPC(0);
            INFO("variant " << variant << " x0 " << x0 << " x1 " << x1);
            p.RunCompare(10);
        }
    }
}

// An SVC / exception right after an elided block's target, and a halt raised while an elided block
// runs (a memory access the emulator halts on): the state seen at the halt must be exact - the
// block's own NZCV, materialized on the halt path. Covers every condition (HI/LS: the cmc path).
TEST_CASE("PS4 nzcv-lookahead: halts and SVCs around elided blocks", "[ps4][nzcv]") {
    using namespace enc;
    const u64 before = Stat(0);
    for (u32 cond = 0; cond < 14; cond++) {
        std::vector<u32> code = {
            /*0x00*/ LdrStrImm(true, true, 2, 3, 0),          // ldr x2, [x3]  (x3 in the halt page: halts)
            /*0x04*/ AddSubReg(true, true, true, 31, 0, 1),   // cmp x0, x1  -> NZCV kept in host flags
            /*0x08*/ Bcond(0x14 - 0x08, cond),
            /*0x0c E*/ AddSubImm(true, true, true, 6, 0, 1),  // subs x6, x0, #1 (sets all)
            /*0x10*/ Svc(1),
            /*0x14 T*/ AddSubReg(true, false, true, 6, 0, 1), // adds x6, x0, x1 (sets all)
            /*0x18*/ Svc(2),
            /*0x1c*/ Svc(0),
        };
        for (const auto& [x0, x1] : std::vector<std::pair<u64, u64>>{{5, 3}, {3, 5}, {7, 7}, {0x8000000000000000, 1}, {0x7FFFFFFFFFFFFFFF, ~u64(0)}}) {
            for (bool halt : {false, true}) {
                Pair p{code};
                p.SetRegister(0, x0);
                p.SetRegister(1, x1);
                p.SetRegister(3, halt ? kHaltPage + 8 : 0x11000);
                p.SetPstate(0x00000000);
                p.SetPC(0);
                INFO("cond " << cond << " x0 " << x0 << " x1 " << x1 << " halt " << halt);
                // first Run: halts at the link (halt page) or at the svc; then continue to the end
                p.test->Run();
                p.ref->Run();
                std::string why;
                const bool same = p.CompareState(why);
                INFO("after first run: " << why);
                REQUIRE(same);
                if (halt) { // stopped at the link with PC = the target, flags of cmp x0, x1
                    const u64 diff = x0 - x1;
                    const u32 n = u32(diff >> 63), z = diff == 0, c = x0 >= x1;
                    const u32 v = u32(((x0 ^ x1) & (x0 ^ diff)) >> 63);
                    CHECK((p.test->GetPstate() >> 28) == ((n << 3) | (z << 2) | (c << 1) | v));
                }
                // on through the target block's svc to the end
                for (int r = 0; r < 6 && !p.test_env.finished; r++) {
                    p.test->Run();
                    p.ref->Run();
                    REQUIRE(p.CompareState(why));
                }
                REQUIRE(p.test_env.finished);
            }
        }
    }
    if (LookaheadOn())
        CHECK(Stat(0) > before);
}

// The target block is invalidated (unlinked: the jmp goes back to the block's own stub, which stores
// NZCV), then its guest code is changed into a flag reader: the elided block read that code, so it
// must be dropped with it, recompiled, and now store NZCV.
TEST_CASE("PS4 nzcv-lookahead: invalidation and changed successor code", "[ps4][nzcv]") {
    using namespace enc;
    for (bool shared : {false, true}) {
        std::vector<u32> code = {
            /*0x00 L*/ AddSubImm(true, false, false, 7, 7, 1),   // x7++
            /*0x04*/ AddSubReg(true, true, true, 31, 7, 8),      // cmp x7, x8
            /*0x08*/ Bcond(0x10 - 0x08, CC),                     // b.lo M
            /*0x0c*/ Svc(0),
            /*0x10 M*/ AddSubImm(true, true, true, 9, 7, 3),     // subs x9, x7, #3 (sets all)  <- changed later
            /*0x14*/ Csel(true, false, 10, 7, 10, EQ),
            /*0x18*/ Svc(5),
            /*0x1c*/ B(0x00 - 0x1c),
        };
        Pair p{code, shared};
        p.SetRegister(7, 0);
        p.SetRegister(8, 6);
        p.SetPstate(0);
        p.SetPC(0);
        INFO("shared " << shared);
        int runs = 0;
        p.RunCompare(40, [&](int r) {
            runs++;
            if (r == 1) { // unlink the target (stub path on the next pass)
                p.test->InvalidateCacheRange(0x10, 4);
                p.ref->InvalidateCacheRange(0x10, 4);
            }
            if (r == 2) { // the target now reads C first: adcs x9, x7, xzr
                p.test_env.code[0x10 / 4] = AdcS(true, true, 9, 7, 31);
                p.ref_env.code[0x10 / 4] = AdcS(true, true, 9, 7, 31);
                p.test->InvalidateCacheRange(0x10, 4);
                p.ref->InvalidateCacheRange(0x10, 4);
            }
        });
        CHECK(runs >= 5);
    }
}

// ---------------------------------------------------------------------------------------------
// jit-ldp-walk

// ldp/stp at every offset around a page end, in normal, unmapped, marked and halt pages: values and
// memory must match the reference (one walk per access) exactly.
TEST_CASE("PS4 ldp-walk: pairs at page boundaries", "[ps4][ldp]") {
    using namespace enc;
    const u64 before = Stat(2);
    for (bool x : {true, false}) {
        const u32 sz = x ? 8 : 4;
        std::vector<u32> code = {
            LdpStp(x, true, 0, 1, 2, 0),                   // ldp r0, r1, [x2]
            LdpStp(x, true, 4, 5, 2, s32(2 * sz)),         // ldp r4, r5, [x2, #2*sz]
            LdpStp(x, false, 0, 1, 3, 0),                  // stp r0, r1, [x3]
            LdpStp(x, false, 4, 5, 3, s32(2 * sz)),        // stp r4, r5, [x3, #2*sz]
            LdrStrImm(x, true, 6, 2, 4 * sz),              // ldr r6, [x2, #4*sz]
            LdrStrImm(x, true, 7, 2, 5 * sz),              // ldr r7, [x2, #5*sz] (an ldr pair)
            Svc(0),
        };
        for (u64 page : {u64(0x11000), kUnmappedPage, kMarkedPage, kHaltPage, u64(0x1F000)}) {
            for (s64 off = -48; off <= 8; off += 4) {
                const u64 src = page + 0x1000 + off - 16;
                const u64 dst = 0x12000 + 0x1000 + off - 24;
                Pair p{code};
                p.SetRegister(2, src);
                p.SetRegister(3, dst);
                p.SetPC(0);
                INFO("x " << x << " page " << std::hex << page << " off " << std::dec << off);
                p.RunCompare(10);
            }
        }
    }
    if (LdpWalkOn())
        CHECK(Stat(2) > before);
}

// AQ's K3: the guest SDK's 32-byte memcpy loop, with source/destination misaligned and crossing pages.
TEST_CASE("PS4 ldp-walk: memcpy loop across pages", "[ps4][ldp]") {
    using namespace enc;
    std::vector<u32> code = {
        /*0x00 L*/ LdpStp(true, true, 9, 10, 1, 0),
        /*0x04*/ LdpStp(true, true, 11, 12, 1, 16),
        /*0x08*/ AddSubImm(true, false, false, 1, 1, 32),
        /*0x0c*/ AddSubImm(true, true, true, 2, 2, 32),       // subs x2, x2, #32
        /*0x10*/ LdpStp(true, false, 9, 10, 8, 0),
        /*0x14*/ LdpStp(true, false, 11, 12, 8, 16),
        /*0x18*/ AddSubImm(true, false, false, 8, 8, 32),
        /*0x1c*/ Bcond(0x00 - 0x1c, HI),
        /*0x20*/ Svc(0),
    };
    for (u64 src : {u64(0x10000), u64(0x10f00), u64(0x10f08), u64(0x12f04), u64(0x14f10), u64(0x16f80)}) {
        for (u64 dst : {u64(0x18000), u64(0x18f08), u64(0x19f10), u64(0x1afe0), u64(0x1cff4)}) {
            Pair p{code};
            p.SetRegister(1, src);
            p.SetRegister(2, 0x400);
            p.SetRegister(8, dst);
            p.SetPC(0);
            INFO("src " << std::hex << src << " dst " << dst);
            p.RunCompare(100);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Random programs: flag setters and readers, ALU, loads/stores (pairs, page ends, unmapped/marked/
// halt pages), forward branches, b.cond, bounded backward loops, svcs; with invalidations between
// runs. Both optimizations against the reference, per-core and shared code cache.
namespace {
std::vector<u32> RandomProgram(std::mt19937& rng) {
    using namespace enc;
    const size_t blocks = 4 + rng() % 12;
    std::vector<std::vector<u32>> body(blocks);
    auto reg = [&] { return u32(rng() % 12); };
    auto rnd = [&](u32 n) { return u32(rng() % n); };
    for (size_t b = 0; b < blocks; b++) {
        // half the blocks start with a flag setter (sometimes after a neutral or a load), so that
        // their predecessors can drop the NZCV store
        if (rnd(2)) {
            if (rnd(3) == 0)
                body[b].push_back(rnd(2) ? AddSubImm(true, false, false, reg(), reg(), rnd(4096))
                                         : LdrStrImm(true, true, reg(), 20 + rnd(4), rnd(8) * 8));
            body[b].push_back(rnd(2) ? AddSubReg(rnd(2), true, true, 31, reg(), reg())
                                     : AddSubImm(rnd(2), rnd(2), true, reg(), reg(), rnd(4096)));
        }
        const size_t n = rnd(7);
        for (size_t i = 0; i < n; i++) {
            const bool sf = rnd(2);
            switch (rnd(16)) {
            case 0: body[b].push_back(AddSubImm(sf, rnd(2), true, rnd(4) ? reg() : 31, reg(), rnd(4096))); break;
            case 1: body[b].push_back(AddSubReg(sf, rnd(2), true, rnd(4) ? reg() : 31, reg(), reg(), rnd(3), rnd(sf ? 64 : 32))); break;
            case 2: body[b].push_back(AddSubImm(sf, rnd(2), false, reg(), reg(), rnd(4096))); break;
            case 3: body[b].push_back(LogicReg(sf, rnd(2) ? 3 : 1, rnd(4) ? reg() : 31, reg(), reg(), rnd(4), rnd(sf ? 64 : 32))); break;
            case 4: body[b].push_back(TstImm(sf, reg(), rnd(sf ? 64 : 32), rnd(sf ? 63 : 31))); break;
            case 5: body[b].push_back(Movz(sf, reg(), rnd(65536), rnd(sf ? 4 : 2))); break;
            case 6: body[b].push_back(AdcS(sf, rnd(2), reg(), reg(), reg())); break;
            case 7: body[b].push_back(Csel(sf, rnd(2), reg(), reg(), reg(), rnd(14))); break;
            case 8: body[b].push_back(Ccmp(sf, reg(), reg(), rnd(16), rnd(14))); break;
            case 9:
            case 10: { // ldr/str off a base x20-x23 (never written by ALU ops)
                const bool x = rnd(2);
                body[b].push_back(LdrStrImm(x, rnd(2), reg(), 20 + rnd(4), rnd(8) * (x ? 8 : 4)));
                break;
            }
            case 11:
            case 12:
            case 13: { // ldp/stp
                const bool x = rnd(2);
                const u32 rt = reg();
                u32 rt2 = reg();
                if (rt2 == rt)
                    rt2 = (rt + 1) % 12;
                body[b].push_back(LdpStp(x, rnd(2), rt, rt2, 20 + rnd(4), s32(rnd(8)) * (x ? 8 : 4) - (x ? 16 : 8)));
                break;
            }
            case 14: body[b].push_back(Svc(1 + rnd(3))); break;  // halts mid-block (svc ends the block)
            default: body[b].push_back(AddSubReg(sf, true, true, 31, reg(), reg())); break;  // cmp
            }
        }
    }
    // layout, then terminators (targets need the addresses)
    std::vector<size_t> start(blocks + 1);
    size_t pos = 0;
    for (size_t b = 0; b < blocks; b++) {
        start[b] = pos;
        pos += body[b].size() + 2;  // + up to two terminator words
    }
    start[blocks] = pos;  // the final svc #0
    std::vector<u32> code(pos + 1, 0xD503201F);
    for (size_t b = 0; b < blocks; b++) {
        size_t at = start[b];
        for (u32 w : body[b])
            code[at++] = w;
        const auto off = [&](size_t target) { return s64(target) * 4 - s64(at) * 4; };
        const size_t fwd = b + 1 + rnd(u32(blocks - b));  // a later block or the end
        switch (rnd(6)) {
        case 0:
        case 1:
        case 2: // b.cond fwd, else next (fall through to the next word: b next)
            code[at] = Bcond(off(start[fwd]), rnd(14));
            at++;
            code[at] = B(off(start[b + 1]));
            break;
        case 3:
            code[at] = B(off(start[fwd]));
            break;
        case 4: { // bounded backward loop: sub x28, x28, #1; tbz x28, #63, back
            const size_t back = rnd(u32(b + 1));
            code[at] = AddSubImm(true, true, false, 28, 28, 1);
            at++;
            code[at] = Tbz63(28, off(start[back]));
            break;
        }
        default: // b.cond backward-or-forward guarded by the loop counter elsewhere: forward only
            code[at] = Bcond(off(start[fwd]), rnd(14));
            at++;
            code[at] = Svc(9);
            break;
        }
    }
    code[start[blocks]] = Svc(0);
    return code;
}
}  // namespace

// The in-process reference (check_halt_on_memory_access) stops right after an access that halts the
// JIT, the normal JIT at the next block end, so this fuzz keeps away from the halt page; the trace
// test below covers it by comparing two processes (flags on / off) instead.
static const u64 kFuzzBases[] = {0x11000, 0x11ff8, 0x11ffc, 0x12ff0, kUnmappedPage + 0xff8, kMarkedPage + 0x10,
                                 0x13ff8, 0x14ffc, 0x15ff8, 0x16f00, 0x18004, 0x1fff0,
                                 // these reach into the halt page (accesses are base+16-16 .. base+16+63)
                                 kHaltPage + 0x20, kHaltPage - 8, kHaltPage - 0x20};
static constexpr size_t kFuzzBasesNoHalt = std::size(kFuzzBases) - 3;

TEST_CASE("PS4 nzcv-lookahead + ldp-walk: random programs against the reference", "[ps4][nzcv][ldp]") {
    const u64 e0 = Stat(0), g0 = Stat(2), t0 = Stat(1);
    std::mt19937 rng(2026);
    const int programs = std::getenv("AR_FUZZ_PROGRAMS") ? std::atoi(std::getenv("AR_FUZZ_PROGRAMS")) : 3000;
    for (int prog = 0; prog < programs; prog++) {
        const std::vector<u32> code = RandomProgram(rng);
        const bool shared = prog % 3 == 2;
        Pair p{code, shared};
        for (size_t i = 0; i < 12; i++)
            p.SetRegister(i, (u64(rng()) << 32) | rng());
        for (size_t i = 20; i < 24; i++)
            p.SetRegister(i, kFuzzBases[rng() % kFuzzBasesNoHalt] + 16);
        p.SetRegister(28, 2 + rng() % 4);
        p.SetPstate(u32(rng() % 16) << 28);
        p.SetPC(0);
        const u32 inval_mode = rng() % 4;
        if (const char* only = std::getenv("AR_FUZZ_ONLY"); only && std::atoi(only) != prog)
            continue;
        if (std::getenv("AR_FUZZ_ONLY")) {
            for (size_t i = 0; i < code.size(); i++)
                std::printf("  %04zx: %08x\n", i * 4, code[i]);
            for (size_t i = 0; i < 31; i++)
                std::printf("  x%zu = %llx\n", i, (unsigned long long)p.test->GetRegister(i));
            std::printf("  nzcv %x\n", p.test->GetPstate() >> 28);
        }
        INFO("program " << prog << " shared " << shared << " inval " << inval_mode);
        p.RunCompare(400, [&](int r) {
            if (p.test_env.finished)
                return;
            if (inval_mode == 1 && r % 3 == 1) {
                const u64 at = (rng() % code.size()) * 4;
                p.test->InvalidateCacheRange(at, 8);
                p.ref->InvalidateCacheRange(at, 8);
            } else if (inval_mode == 2 && r % 5 == 2) {
                p.test->ClearCache();
                p.ref->ClearCache();
            }
        });
    }
    INFO("elided " << Stat(0) - e0 << " of " << Stat(1) - t0 << " lookahead tries, groups " << Stat(2) - g0);
    if (LookaheadOn())
        CHECK(Stat(0) - e0 > 100);
    if (LdpWalkOn())
        CHECK(Stat(2) - g0 > 100);
    std::printf("  random programs: %d, blocks elided %llu of %llu tries, memory groups %llu\n", programs,
                Stat(0) - e0, Stat(1) - t0, Stat(2) - g0);
}

// Cross-process trace: AR_FUZZ_TRACE=<file> writes the full state after every Run() of every random
// program (halt page included) - run once with the flags on and once with both *_OFF set, then the
// two files must be identical (cmp). Skipped without AR_FUZZ_TRACE.
TEST_CASE("PS4 nzcv-lookahead + ldp-walk: random program trace", "[ps4][nzcv][ldp]") {
    const char* path = std::getenv("AR_FUZZ_TRACE");
    if (!path)
        return;
    std::FILE* out = std::fopen(path, "w");
    REQUIRE(out != nullptr);
    std::mt19937 rng(777);
    const int programs = std::getenv("AR_FUZZ_PROGRAMS") ? std::atoi(std::getenv("AR_FUZZ_PROGRAMS")) : 3000;
    for (int prog = 0; prog < programs; prog++) {
        const std::vector<u32> code = RandomProgram(rng);
        PageEnv env;
        env.code = code;
        A64::Jit jit{MakeConfig(env, false, prog % 3 == 2)};
        env.jit = &jit;
        for (size_t i = 0; i < 12; i++)
            jit.SetRegister(i, (u64(rng()) << 32) | rng());
        for (size_t i = 20; i < 24; i++)
            jit.SetRegister(i, kFuzzBases[rng() % std::size(kFuzzBases)] + 16);
        jit.SetRegister(28, 2 + rng() % 4);
        jit.SetPstate(u32(rng() % 16) << 28);
        jit.SetPC(0);
        const u32 inval_mode = rng() % 4;
        for (int r = 0; r < 400 && !env.finished; r++) {
            const HaltReason hr = jit.Run();
            u64 h = 1469598103934665603ull;
            const auto mix = [&](u64 v) { h = (h ^ v) * 1099511628211ull; };
            for (size_t i = 0; i < 31; i++)
                mix(jit.GetRegister(i));
            mix(jit.GetSP());
            for (u64 i = 0; i < kDataSize; i += 8) {
                u64 v;
                std::memcpy(&v, env.data + i, 8);
                mix(v);
            }
            std::fprintf(out, "%d %d pc=%llx nzcv=%x hr=%x ev=%zu h=%016llx\n", prog, r, (unsigned long long)jit.GetPC(),
                         jit.GetPstate() >> 28, unsigned(hr), env.events.size(), (unsigned long long)h);
            if (inval_mode == 1 && r % 3 == 1)
                jit.InvalidateCacheRange((rng() % code.size()) * 4, 8);
            else if (inval_mode == 2 && r % 5 == 2)
                jit.ClearCache();
        }
        std::fprintf(out, "%d end finished=%d events=%zu\n", prog, int(env.finished), env.events.size());
    }
    std::fclose(out);
}

// Host timing through the real JIT (AR_BENCH=1; compare runs with and without the *_OFF variables).
// K1-like: a search loop, both successors of each compare block start with a compare (so both
// blocks drop their NZCV store); K3: AQ's no-fastmem 32-byte memcpy loop (4 ldp/stp per pass).
TEST_CASE("PS4 nzcv-lookahead + ldp-walk: host timing", "[ps4][bench]") {
    if (!std::getenv("AR_BENCH"))
        return;
    using namespace enc;
    const auto time_run = [](const char* name, const std::vector<u32>& code, auto&& setup, int reps) {
        PageEnv env;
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
        std::printf("  %-12s best of %d: %8.3f ms (elided blocks so far %llu, memory groups %llu)\n", name, reps, best * 1e3,
                    Stat(0), Stat(2));
    };
    // A: add x11,#1; add x12,#8; cmp x13,x11; b.ne B; [cmp; svc 0]   B: and x12 wrap; cmp x14,x9; b.ne A; [cmp; svc 0]
    const std::vector<u32> k1 = {
        /*0x00 A*/ AddSubImm(true, false, false, 11, 11, 1),
        /*0x04*/ AddSubImm(true, false, false, 12, 12, 8),
        /*0x08*/ AddSubReg(true, true, true, 31, 13, 11),  // cmp x13, x11
        /*0x0c*/ Bcond(0x18 - 0x0c, NE),
        /*0x10*/ AddSubReg(true, true, true, 31, 0, 0),
        /*0x14*/ Svc(0),
        /*0x18 B*/ LdrStrImm(true, true, 14, 20, 0),       // ldr x14, [x20]
        /*0x1c*/ AddSubReg(true, true, true, 31, 14, 9),   // cmp x14, x9
        /*0x20*/ Bcond(0x00 - 0x20, NE),
        /*0x24*/ AddSubReg(true, true, true, 31, 0, 0),
        /*0x28*/ Svc(0),
    };
    time_run("K1-like", k1, [](A64::Jit& jit) {
        jit.SetRegister(9, 1);  // never found
        jit.SetRegister(11, 0);
        jit.SetRegister(12, 0);
        jit.SetRegister(13, 5000000);
        jit.SetRegister(20, 0x11000);
        jit.SetPC(0);
    }, 5);
    const std::vector<u32> k3 = {
        /*0x00 L*/ LdpStp(true, true, 9, 10, 1, 0),
        /*0x04*/ LdpStp(true, true, 11, 12, 1, 16),
        /*0x08*/ AddSubImm(true, false, false, 1, 1, 32),
        /*0x0c*/ AddSubImm(true, true, true, 2, 2, 32),
        /*0x10*/ LdpStp(true, false, 9, 10, 8, 0),
        /*0x14*/ LdpStp(true, false, 11, 12, 8, 16),
        /*0x18*/ AddSubImm(true, false, false, 8, 8, 32),
        /*0x1c*/ Bcond(0x00 - 0x1c, HI),
        /*0x20*/ AddSubImm(true, true, true, 3, 3, 1),       // subs x3, x3, #1 (outer)
        /*0x24*/ Bcond(0x2c - 0x24, EQ),
        /*0x28*/ B(0x34 - 0x28),
        /*0x2c*/ AddSubReg(true, true, true, 31, 0, 0),
        /*0x30*/ Svc(0),
        /*0x34*/ Movz(true, 1, 0x1000, 0),                  // x1 = 0x11000 (src)
        /*0x38*/ Movz(true, 2, 0x1000, 0),                  // x2 = 0x1000 bytes (inner count)
        /*0x3c*/ Movz(true, 8, 0x8000, 0),                  // x8 = 0x18000 (dst)
        /*0x40*/ AddSubImm(true, false, false, 1, 1, 0x10) | (1u << 22),  // add x1, x1, #0x10, lsl 12
        /*0x44*/ AddSubImm(true, false, false, 8, 8, 0x10) | (1u << 22),  // add x8, x8, #0x10, lsl 12
        /*0x48*/ B(0x00 - 0x48),
    };
    time_run("K3 memcpy", k3, [](A64::Jit& jit) {
        jit.SetRegister(3, 20000);  // 20000 x 4 KiB
        jit.SetPC(0x34);
    }, 5);
}
