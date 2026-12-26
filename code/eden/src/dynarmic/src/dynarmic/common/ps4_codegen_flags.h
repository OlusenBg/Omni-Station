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

// 1.1.0 (agent AR) jit-nzcv-lookahead (backend/x64/a64_nzcv_lookahead.h, a64_emit_x64.cpp): a block
// that ends with an add/sub/cmp whose flags it stores, and whose every successor (the link targets)
// sets all of N, Z, C, V within a few plain instructions before reading any of them, keeps NZCV in
// the host flags instead of capturing and storing it (lahf/seto/mov). Every path that leaves the
// JIT code there (halt, not-yet-linked target) stores it from the host flags first.
// Opt-out: /data/switch-emu/jit-nzcv-lookahead-off (PC/host: EDEN_JIT_NZCV_LOOKAHEAD_OFF=1).
inline bool CodegenNzcvLookahead() {
    static const bool on = !detail::PS4CodegenOptOut("/data/switch-emu/jit-nzcv-lookahead-off", "EDEN_JIT_NZCV_LOOKAHEAD_OFF");
    return on;
}

// 1.1.0 (agent AR) jit-ldp-walk (a64_emit_x64_memory.cpp PS4EmitMemoryGroup): in blocks compiled
// without fastmem (page-table walk per access), 2-4 adjacent 32/64-bit loads or stores off one base
// register (ldp/stp, and ldr/str pairs) do one page-table walk; when the span crosses a page or the
// walk fails, each access takes its own slow path in order, as before.
// Opt-out: /data/switch-emu/jit-ldp-walk-off (PC/host: EDEN_JIT_LDP_WALK_OFF=1).
inline bool CodegenLdpWalk() {
    static const bool on = !detail::PS4CodegenOptOut("/data/switch-emu/jit-ldp-walk-off", "EDEN_JIT_LDP_WALK_OFF");
    return on;
}

// 1.1.0 (agent AV) jit-loc-hint (backend/x64/reg_alloc.cpp ValueLocation): the register allocator
// finds where an IR value lives by scanning all ~96 host locations, several times per IR
// instruction (~5% of a block compile). It now remembers the location it last found a value in (or
// put it in) and checks that first. Compile speed only: a value is never in two locations, so the
// answer, and the emitted code, are the same (byte-identical in the host compile bench).
// Opt-out: /data/switch-emu/jit-loc-hint-off (PC/host: EDEN_JIT_LOC_HINT_OFF=1).
inline bool CodegenLocHint() {
    static const bool on = !detail::PS4CodegenOptOut("/data/switch-emu/jit-loc-hint-off", "EDEN_JIT_LOC_HINT_OFF");
    return on;
}

// 1.1.0 (agent AV) jit-mark-cache (backend/x64/emit_x64_memory.cpp.inc ShouldFastmem): every guest
// memory access of a compiled block asked PS4Fastmem::IsMarked whether it faulted before - a global
// std::mutex plus up to three lookups in process-wide hash sets, 2-3 times per access (address
// folding, ldp grouping, emission). Now the block's state is read once per compile (one lock); only a
// block that has per-site/base marks does the per-access lookups. Same answers, same emitted code.
// Opt-out: /data/switch-emu/jit-mark-cache-off (PC/host: EDEN_JIT_MARK_CACHE_OFF=1).
inline bool CodegenMarkCache() {
    static const bool on = !detail::PS4CodegenOptOut("/data/switch-emu/jit-mark-cache-off", "EDEN_JIT_MARK_CACHE_OFF");
    return on;
}

// 1.1.0 (agent AZ) jit-a32-decode-table (frontend/A32/decoder/decode_table.h): the A32 decoders
// (ASIMD, VFP, Thumb16, Thumb32) find an instruction's handler through a bucketed lookup table instead
// of testing every pattern in order (with clang the old chain even re-parsed each pattern's bitstring
// at run time). Compile speed only: the same handler is chosen for every encoding (exhaustive test).
// Opt-out: /data/switch-emu/jit-a32-decode-table-off (PC/host: EDEN_JIT_A32_DECODE_TABLE_OFF=1).
inline bool CodegenA32DecodeTable() {
    static const bool on = !detail::PS4CodegenOptOut("/data/switch-emu/jit-a32-decode-table-off", "EDEN_JIT_A32_DECODE_TABLE_OFF");
    return on;
}

// 1.1.0 (agent BA) jit-getset-wx (ir/opt_passes.cpp A64GetSetElimination): a 64-bit read of a guest
// register that the same block wrote as a W register (`ldrb w8, [x0]` then `add x9, x1, x8` or
// `lsl x2, x3, x8`: compilers use the X form because W writes zero the top half) used the value from
// the JitState (a store, then a reload). It now uses the written value, zero-extended (free after a
// movzx/32-bit op, else one `mov r32, r32`), and the store can go when the register is written again.
// Off with check_halt_on_memory_access (as the whole pass is).
// Opt-out: /data/switch-emu/jit-getset-wx-off (PC/host: EDEN_JIT_GETSET_WX_OFF=1).
inline bool CodegenGetSetWX() {
    static const bool on = !detail::PS4CodegenOptOut("/data/switch-emu/jit-getset-wx-off", "EDEN_JIT_GETSET_WX_OFF");
    return on;
}

// 1.1.0 (agent BA) jit-follow-b (frontend/A64/translate/a64_translate.cpp): an unconditional `b`
// (not bl, not `b .`) whose target is in the block's first 4 KiB guest page and not already part of
// the block no longer ends the A64 block: translation goes on at the target (up to 2 times per block,
// 64 instructions before a follow). The block then also covers the code between its pieces for
// invalidation (one guest span [lowest PC, highest end)). The `b` was a plain jmp (LinkBlockFast, no
// halt check), so halts and exits are unchanged; across the old boundary guest registers and NZCV
// stay in host registers and dead JitState stores go. jit-nzcv-lookahead then also looks through
// such a `b` at a link target (backend/x64/a64_nzcv_lookahead.h DeadAtFollowingB; the code read
// there joins the block's invalidation ranges), e.g. Dread's K1 search loop block that falls into
// `b A`. Off with single-step, cycle counting and check_halt_on_memory_access.
// Opt-out: /data/switch-emu/jit-follow-b-off (PC/host: EDEN_JIT_FOLLOW_B_OFF=1).
inline bool CodegenFollowB() {
    static const bool on = !detail::PS4CodegenOptOut("/data/switch-emu/jit-follow-b-off", "EDEN_JIT_FOLLOW_B_OFF");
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
        // 0.5.0: opt-in (suspected Pico Park hang); 1.1.0: the profiler is on by the setting or profiler-on
        return (stat("/data/switch-emu/profile", &st) == 0 || stat("/data/switch-emu/profiler-on", &st) == 0) &&
               stat("/data/switch-emu/profile-guest", &st) == 0;
    }();
#else
    static const bool on = std::getenv("EDEN_JIT_GUEST_MARKERS") != nullptr;
#endif
    return on;
}

}  // namespace Dynarmic
