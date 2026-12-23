// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 1.0.0 groundwork (PS4 build): x86 code generation changes that remove overhead without changing
// what the generated code computes. Both are ON by default; each has an opt-out, read once per
// process (when the first JIT compiles a block):
//
// - Register-to-register spills (backend/x64/reg_alloc.cpp SpillRegister). When an emitter needs a
//   specific host register (RAX for LAHF/SETO flag capture, RCX for shifts, RDX/RAX for MUL/DIV,
//   the ABI registers of a call) and a live value sits in it, the value used to be stored to the
//   stack spill area and loaded back at its next use, even with free registers available. Now it
//   moves to a free register of the same kind first (callee-saved ones preferred, so a host call
//   doesn't move it again); the stack is the last resort as before. Only with
//   OptimizationFlag::HostRegisterLocality (the PS4 default).
//   Opt-out: /data/switch-emu/jit-stack-spill (PC: EDEN_JIT_STACK_SPILL=1).
//
// - Shorter inline page-table lookup (backend/x64/emit_x64_memory.h EmitVAddrLookup), the path
//   every guest access takes in blocks compiled without fastmem. The page index is scaled in the
//   addressing mode (one SHL less), and with page_table_sign_extension the attribute mask is
//   applied after the sign extension as a 32-bit immediate (no 10-byte MOVABS of the mask, no
//   temporary). The resulting pointer and the null check are bit-for-bit the same.
//   Opt-out: /data/switch-emu/jit-old-ptlookup (PC: EDEN_JIT_OLD_PTLOOKUP=1).
//
// - 0.3.0: W-register writes without re-zero-extension (backend/x64/a64_emit_x64.cpp EmitA64SetW).
//   Storing a W register stored the value's 64-bit host register after a copy (when the value was
//   still live) and a `mov r32, r32` to clear bits 32-63. When the value comes from an emitter whose
//   last write to its register is a 32-bit operation (x86 then zeroes bits 32-63: 32-bit add/sub/
//   and/or/xor/lea, movzx, a 32-bit load - see IsZeroExtendedGpr32 in a64_emit_x64.cpp) and every
//   register-allocator move of a 32-bit value is a 32-bit or full-width move, the register is
//   already zero above bit 31: it is stored as it is. Two fewer ops per such W write.
//   Opt-out: /data/switch-emu/jit-old-setw (PC: EDEN_JIT_OLD_SETW=1).

#pragma once

#include <cstdint>
#include <cstdlib>
#include <sys/stat.h>

namespace Dynarmic {

namespace detail {
inline bool PS4CodegenOptOut([[maybe_unused]] const char* flag_file, [[maybe_unused]] const char* env) {
#ifdef __OPENORBIS__
    struct stat st;
    return stat(flag_file, &st) == 0;
#else
    return std::getenv(env) != nullptr;
#endif
}
}  // namespace detail

inline bool CodegenRegisterSpills() {
    static const bool on = !detail::PS4CodegenOptOut("/data/switch-emu/jit-stack-spill", "EDEN_JIT_STACK_SPILL");
    return on;
}

inline bool CodegenShortPageTableLookup() {
    static const bool on = !detail::PS4CodegenOptOut("/data/switch-emu/jit-old-ptlookup", "EDEN_JIT_OLD_PTLOOKUP");
    return on;
}

inline bool CodegenSetWWithoutZeroExtend() {
    static const bool on = !detail::PS4CodegenOptOut("/data/switch-emu/jit-old-setw", "EDEN_JIT_OLD_SETW");
    return on;
}

// 0.5.0 (agent U): guest-PC markers for the sampling profiler (research/guest-functions-0.5.0.md).
// Every A64 block is preceded by 16 bytes that are never executed: `jmp $+16` (EB 0E), the tag
// "PS4GPC" and the block's guest PC. The profiler (externals/ps4sup/sampler.cpp) walks back from a
// sampled JIT address to the nearest marker (16-byte aligned, right before the entry point) and so
// knows the guest block, and from it the guest function, of every JIT sample - also after the ring
// cache reused the code. Costs 16 bytes of code cache per block, nothing at run time.
// On with the profiler: /data/switch-emu/profile present and /data/switch-emu/profile-no-guest absent
// (read once per process). PC/host tests: EDEN_JIT_GUEST_MARKERS=1.
inline constexpr std::uint64_t kGuestMarkerMagic = 0x4350473453500EEBull; // EB 0E 'P' 'S' '4' 'G' 'P' 'C'

inline bool CodegenGuestMarkers() {
#ifdef __OPENORBIS__
    static const bool on = [] {
        struct stat st;
        return stat("/data/switch-emu/profile", &st) == 0 && stat("/data/switch-emu/profile-guest", &st) == 0; // 0.5.0: opt-in (suspected Pico Park hang)
    }();
#else
    static const bool on = std::getenv("EDEN_JIT_GUEST_MARKERS") != nullptr;
#endif
    return on;
}

}  // namespace Dynarmic
