// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 1.1.0 (agent AR) jit-nzcv-lookahead (common/ps4_codegen_flags.h): is the guest NZCV dead at a
// block's link target? Decodes up to kMaxInstructions guest instructions from the target. The
// answer is "dead" only when an instruction that writes all of N, Z, C, V without reading any of
// them comes first, and everything before it is on a small whitelist of plain instructions that
// neither read nor write NZCV, never end a block (the translator continues after them, so the
// target block's code runs them and the setter with no exit in between), never raise an exception
// and never leave the JIT code. Anything else - branches, conditional ops, system instructions,
// SIMD, unallocated or unpredictable encodings - answers "not dead". Conservative by construction.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

namespace Dynarmic::Backend::X64::NzcvLookahead {

enum class Kind {
    SetsAll,        ///< writes N, Z, C and V, reads none (ADDS/SUBS/CMP/CMN, ANDS/BICS/TST, FCMP/FCMPE)
    Neutral,        ///< no NZCV access, never ends a block or exits (integer ALU)
    NeutralMemory,  ///< like Neutral, but a load/store (calls back on a slow path; no exit unless check_halt_on_memory_access)
    Other,          ///< anything else: stops the lookahead with "not dead"
};

constexpr std::size_t kMaxInstructions = 8;

namespace detail {
constexpr std::uint32_t Bits(std::uint32_t insn, int hi, int lo) {
    return (insn >> lo) & ((std::uint32_t(1) << (hi - lo + 1)) - 1);
}
/// DecodeBitMasks' reserved-value checks for logical (immediate).
constexpr bool ValidBitmask(std::uint32_t n, std::uint32_t imms, bool sf) {
    if (!sf && n)
        return false;
    const std::uint32_t v = (n << 6) | (~imms & 0x3F);
    if (v == 0)
        return false;
    int len = 6;
    while (!((v >> len) & 1))
        len--;
    if (len < 1)
        return false;
    const std::uint32_t levels = (std::uint32_t(1) << len) - 1;
    return (imms & levels) != levels;
}
/// Integer load/store size/opc combinations that are plain LDR/STR/LDRS* (no PRFM, no unallocated).
constexpr bool PlainIntegerSizeOpc(std::uint32_t size, std::uint32_t opc) {
    switch (opc) {
    case 0:  // STR*
    case 1:  // LDR*
        return true;
    case 2:  // LDRS* to X (size 3 = PRFM)
        return size != 3;
    default:  // LDRS* to W
        return size <= 1;
    }
}
}  // namespace detail

constexpr Kind Classify(std::uint32_t insn) {
    using detail::Bits;
    const bool sf = Bits(insn, 31, 31) != 0;
    const bool s = Bits(insn, 29, 29) != 0;

    // ADD/ADDS/SUB/SUBS (immediate): x op S 100010 sh imm12 Rn Rd
    if (Bits(insn, 28, 23) == 0b100010)
        return s ? Kind::SetsAll : Kind::Neutral;
    // ADD/SUB (shifted register): x op S 01011 shift 0 Rm imm6 Rn Rd
    if (Bits(insn, 28, 24) == 0b01011 && Bits(insn, 21, 21) == 0) {
        if (Bits(insn, 23, 22) == 3 || (!sf && Bits(insn, 15, 15)))
            return Kind::Other;
        return s ? Kind::SetsAll : Kind::Neutral;
    }
    // ADD/SUB (extended register): x op S 01011 00 1 Rm option imm3 Rn Rd
    if (Bits(insn, 28, 24) == 0b01011 && Bits(insn, 21, 21) == 1) {
        if (Bits(insn, 23, 22) != 0 || Bits(insn, 12, 10) > 4)
            return Kind::Other;
        return s ? Kind::SetsAll : Kind::Neutral;
    }
    // Logical (immediate): x opc 100100 N immr imms Rn Rd
    if (Bits(insn, 28, 23) == 0b100100) {
        if (!detail::ValidBitmask(Bits(insn, 22, 22), Bits(insn, 15, 10), sf))
            return Kind::Other;
        return Bits(insn, 30, 29) == 3 ? Kind::SetsAll : Kind::Neutral;
    }
    // Logical (shifted register): x opc 01010 shift N Rm imm6 Rn Rd
    if (Bits(insn, 28, 24) == 0b01010) {
        if (!sf && Bits(insn, 15, 15))
            return Kind::Other;
        return Bits(insn, 30, 29) == 3 ? Kind::SetsAll : Kind::Neutral;
    }
    // Move wide (MOVN/MOVZ/MOVK): x opc 100101 hw imm16 Rd
    if (Bits(insn, 28, 23) == 0b100101) {
        if (Bits(insn, 30, 29) == 1 || (!sf && Bits(insn, 22, 21) >= 2))
            return Kind::Other;
        return Kind::Neutral;
    }
    // ADR/ADRP: x immlo 10000 immhi Rd
    if (Bits(insn, 28, 24) == 0b10000)
        return Kind::Neutral;
    // Bitfield (SBFM/BFM/UBFM): x opc 100110 N immr imms Rn Rd
    if (Bits(insn, 28, 23) == 0b100110) {
        if (Bits(insn, 30, 29) == 3 || Bits(insn, 22, 22) != std::uint32_t(sf) || (!sf && (Bits(insn, 21, 21) || Bits(insn, 15, 15))))
            return Kind::Other;
        return Kind::Neutral;
    }
    // EXTR: x 00 100111 N 0 Rm imms Rn Rd
    if ((insn & 0x7FA00000) == 0x13800000) {
        if (Bits(insn, 22, 22) != std::uint32_t(sf) || (!sf && Bits(insn, 15, 15)))
            return Kind::Other;
        return Kind::Neutral;
    }
    // MADD/MSUB: x 00 11011 000 Rm o0 Ra Rn Rd
    if ((insn & 0x7FE00000) == 0x1B000000)
        return Kind::Neutral;
    // Data-processing (2 source): UDIV/SDIV/LSLV/LSRV/ASRV/RORV
    if ((insn & 0x7FE00000) == 0x1AC00000) {
        const std::uint32_t op = Bits(insn, 15, 10);
        if (op == 0b000010 || op == 0b000011 || (op >= 0b001000 && op <= 0b001011))
            return Kind::Neutral;
        return Kind::Other;
    }
    // Data-processing (1 source): RBIT/REV16/REV32/REV/CLZ/CLS
    if ((insn & 0x7FFF0000) == 0x5AC00000) {
        const std::uint32_t op = Bits(insn, 15, 10);
        if (op > 0b000101 || (!sf && op == 0b000011))
            return Kind::Other;
        return Kind::Neutral;
    }
    // FCMP/FCMPE (single, double): 000 11110 ftype 1 Rm 00 1000 Rn opc 000
    if ((insn & 0xFF20FC07) == 0x1E202000) {
        if (Bits(insn, 23, 22) >= 2)
            return Kind::Other;
        return Kind::SetsAll;
    }
    // Load/store register (unsigned immediate), integer: size 111 0 01 opc imm12 Rn Rt
    if ((insn & 0x3F000000) == 0x39000000)
        return detail::PlainIntegerSizeOpc(Bits(insn, 31, 30), Bits(insn, 23, 22)) ? Kind::NeutralMemory : Kind::Other;
    // Load/store register (unscaled immediate) LDUR/STUR, integer: size 111 0 00 opc 0 imm9 00 Rn Rt
    if ((insn & 0x3F200C00) == 0x38000000)
        return detail::PlainIntegerSizeOpc(Bits(insn, 31, 30), Bits(insn, 23, 22)) ? Kind::NeutralMemory : Kind::Other;
    // LDP/STP/LDPSW (signed offset, no writeback), integer: opc 101 0 010 L imm7 Rt2 Rn Rt
    if ((insn & 0x3F800000) == 0x29000000) {
        const std::uint32_t opc = Bits(insn, 31, 30);
        const bool load = Bits(insn, 22, 22) != 0;
        if (opc == 3 || (!load && opc == 1) || (load && Bits(insn, 14, 10) == Bits(insn, 4, 0)))
            return Kind::Other;
        return Kind::NeutralMemory;
    }
    return Kind::Other;
}

struct Result {
    bool dead = false;
    std::size_t instructions = 0;  ///< guest instructions read from the target (for the block's guest range)
};

/// read_code(vaddr) -> std::optional<std::uint32_t>, as UserCallbacks::MemoryReadCode.
template<typename ReadCode>
Result DeadAt(std::uint64_t pc, ReadCode&& read_code, bool allow_memory) {
    Result r;
    for (std::size_t i = 0; i < kMaxInstructions; i++) {
        const std::optional<std::uint32_t> insn = read_code(pc + 4 * i);
        r.instructions = i + 1;
        if (!insn)
            return r;
        switch (Classify(*insn)) {
        case Kind::SetsAll:
            r.dead = true;
            return r;
        case Kind::Neutral:
            break;
        case Kind::NeutralMemory:
            if (!allow_memory)
                return r;
            break;
        case Kind::Other:
            return r;
        }
    }
    return r;
}

/// 1.1.0 (agent BA) jit-follow-b: DeadAt for a successor block that the translator continues across
/// an unconditional `b` (frontend/A64/translate/a64_translate.cpp, same rule for the first follow:
/// B imm26 but not `b .`, target in the successor's first 4 KiB page, not inside the code read so
/// far, readable). With follow_b the scan goes on at the branch target, as the successor block's
/// code does: no block end in between. The guest code read is returned as up to two spans.
struct FollowResult {
    bool dead = false;
    std::array<std::pair<std::uint64_t, std::uint64_t>, 2> spans{};  ///< [begin, end) read
    std::size_t span_count = 0;
};

template<typename ReadCode>
FollowResult DeadAtFollowingB(std::uint64_t pc, ReadCode&& read_code, bool allow_memory, bool follow_b) {
    FollowResult out;
    const Result first = DeadAt(pc, read_code, allow_memory);
    out.dead = first.dead;
    out.spans[0] = {pc, pc + 4 * first.instructions};
    out.span_count = 1;
    if (first.dead || !follow_b || first.instructions == 0)
        return out;
    const std::uint64_t at = pc + 4 * (first.instructions - 1);
    const std::optional<std::uint32_t> insn = read_code(at);
    if (!insn || (*insn & 0xFC000000u) != 0x14000000u)
        return out;
    const std::int64_t offset = std::int64_t(std::uint64_t(*insn & 0x03FFFFFFu) << 38) >> 36;  // imm26 * 4, sign-extended
    const std::uint64_t target = at + std::uint64_t(offset);
    if (target == at || (target >> 12) != (pc >> 12) || (target >= pc && target <= at) || !read_code(target))
        return out;
    const Result second = DeadAt(target, read_code, allow_memory);
    out.dead = second.dead;
    out.spans[1] = {target, target + 4 * second.instructions};
    out.span_count = 2;
    return out;
}

}  // namespace Dynarmic::Backend::X64::NzcvLookahead
