// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.1.9-dev3 (PS4 build): guest memory-ordering instructions that x86-TSO already provides.
//
// - Ordered (acquire) loads of up to 64 bits (LDAR*, LDAPR*, LDAXR*, LDXR*, A32 LDA*) are plain
//   MOVs instead of LOCK XADD [addr], 0 (backend/x64/emit_x64_memory.h EmitReadMemoryMov). They are
//   sequentially-consistent acquire loads; every ordered store stays a full barrier (XCHG, LOCK
//   CMPXCHG for exclusives, MFENCE after the slow-path callback), and with that a plain aligned MOV
//   is the standard x86 mapping of a seq_cst load. ARM requires these accesses to be aligned, so
//   they stay single-copy atomic. 128-bit ordered loads keep LOCK CMPXCHG16B (atomicity).
// - A64 DMB with the LD or ST access type (ISHLD, ISHST, OSHLD, ...) emits no barrier
//   (frontend/A64/translate/impl/system.cpp): x86 never reorders loads with later loads or stores,
//   nor stores with stores, so only full DMBs (which also order earlier stores before later
//   loads) need MFENCE.
//
// The locked RMW cost ~20-40 cycles plus a store-buffer drain on the PS4's Jaguar per acquire load
// and per LDXR, and was a write (it faulted on write-protected pages where a read would not).
// 0.1.9: OPT-IN (no measurable fps gain on PS4 in A/B ab-ody1, so the old codegen stays the
// default): /data/switch-emu/jit-relaxed-order (PC: EDEN_JIT_RELAXED_ORDER=1).

#pragma once

#include <cstdlib>
#include <sys/stat.h>

namespace Dynarmic {

inline bool X86RelaxedMemoryOrder() {
#if defined(__x86_64__) || defined(_M_X64)
    static const bool relaxed = [] {
#    ifdef __OPENORBIS__
        struct stat st;
        return stat("/data/switch-emu/jit-relaxed-order", &st) == 0;
#    else
        return std::getenv("EDEN_JIT_RELAXED_ORDER") != nullptr;
#    endif
    }();
    return relaxed;
#else
    return false; // weakly-ordered hosts need every barrier
#endif
}

}  // namespace Dynarmic
