// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>

#include "common/common_types.h"

#include "dynarmic/backend/x64/nzcv_util.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"

namespace Dynarmic::Backend::X64 {

class BlockOfCode;

#ifdef _MSC_VER
#    pragma warning(push)
#    pragma warning(disable : 4324)  // Structure was padded due to alignment specifier
#endif

struct A64JitState {
    using ProgramCounterType = u64;

    A64JitState() { ResetRSB(); }

    // Exclusive state stuff
    static constexpr u64 RESERVATION_GRANULE_MASK = 0xFFFF'FFFF'FFFF'FFF0ull;
    // Return stack buffer
    static constexpr size_t RSB_SIZE = 8;  // MUST be a power of 2.
    static constexpr size_t RSB_PTR_MASK = RSB_SIZE - 1;

    std::array<u64, 31> reg{};
    u64 sp = 0;
    u64 pc = 0;
    u32 cpsr_nzcv = 0;
    u32 fpsr_exc = 0;
    u32 fpsr_qc = 0;
    u32 fpcr = 0;

    alignas(16) std::array<u64, 64> vec{};  // Extension registers.

    // For internal use (See: BlockOfCode::RunCode)
    u32 guest_MXCSR = 0x00001f80;
    u32 asimd_MXCSR = 0x00009fc0;
    volatile u32 halt_reason = 0;

    // Exclusive state
    u8 exclusive_state = 0;
    u32 rsb_ptr = 0;
    std::array<u64, RSB_SIZE> rsb_location_descriptors;
    std::array<u64, RSB_SIZE> rsb_codeptrs;

    // 0.4.0 (PS4 shared code cache, a64_interface.cpp): per-core values that code shared by the cores
    // of a process loads through the state register instead of embedding them. Set by Jit::Impl (also
    // after Reset); unused (0) with a private cache.
    u64 ps4_callbacks = 0;   ///< A64::UserCallbacks* (`this` of every callback)
    u64 ps4_lookup_arg = 0;  ///< Jit::Impl* (the dispatcher's block lookup)
    u64 ps4_fdt = 0;         ///< this core's fast dispatch table
    u64 ps4_conf = 0;        ///< const A64::UserConfig* (non-inline exclusive accesses)
    u64 ps4_tpidr = 0;       ///< u64* TPIDR_EL0
    u64 ps4_tpidrro = 0;     ///< const u64* TPIDRRO_EL0
    u64 ps4_excl_addr = 0;   ///< this core's exclusive monitor address slot
    u64 ps4_excl_value = 0;  ///< this core's exclusive monitor value slot

    u32 GetPstate() const {
        return NZCV::FromX64(cpsr_nzcv);
    }

    void SetPstate(u32 new_pstate) {
        cpsr_nzcv = NZCV::ToX64(new_pstate);
    }

    void ResetRSB() {
        rsb_location_descriptors.fill(0xFFFFFFFFFFFFFFFFull);
        rsb_codeptrs.fill(0);
    }

    u32 GetFpcr() const;
    u32 GetFpsr() const;
    void SetFpcr(u32 value);
    void SetFpsr(u32 value);

    u64 GetUniqueHash() const noexcept {
        const u64 fpcr_u64 = u64(fpcr & A64::LocationDescriptor::fpcr_mask) << A64::LocationDescriptor::fpcr_shift;
        const u64 pc_u64 = pc & A64::LocationDescriptor::pc_mask;
        return pc_u64 | fpcr_u64;
    }
};

#ifdef _MSC_VER
#    pragma warning(pop)
#endif

using CodePtr = const void*;

}  // namespace Dynarmic::Backend::X64
