// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/frontend/A64/translate/a64_translate.h"

#include <algorithm>
#include <array>
#include <utility>
#include <variant>

#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/decoder/a64.h"
#include "dynarmic/frontend/A64/translate/impl/impl.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/terminal.h"

#if defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) && !defined(__OPENORBIS__)
#include <atomic>
// 1.1.0 (agent BA), host tests only: how many unconditional branches jit-follow-b followed.
static std::atomic<unsigned long long> g_ps4_ba_follows{0};
extern "C" unsigned long long dynarmic_ps4_ba_follows() {
    return g_ps4_ba_follows.load();
}
#endif

namespace Dynarmic::A64 {

void Translate(IR::Block& block, LocationDescriptor descriptor, MemoryReadCodeFuncType memory_read_code, TranslationOptions options) {
    const bool single_step = descriptor.SingleStepping();
    TranslatorVisitor visitor{block, descriptor, options};

    // 1.1.0 jit-follow-b (common/ps4_codegen_flags.h): a plain `b` to a target in the block's first
    // guest page that is not yet part of the block continues the block there. The pieces' guest
    // ranges are kept for the block's invalidation span.
    const bool follow_b = options.follow_unconditional_branches && !single_step;
    constexpr size_t kMaxFollows = 2;  // bounds the code duplicated into a block
    constexpr size_t kMaxInstructionsBeforeFollow = 64;
    std::array<std::pair<u64, u64>, kMaxFollows + 1> pieces{};  // [begin, end) of the translated pieces
    size_t follows = 0;
    size_t instructions = 0;
    u64 piece_begin = descriptor.PC();
    const auto in_block = [&](u64 target, u64 current_end) {
        if (target >= piece_begin && target < current_end)
            return true;
        for (size_t i = 0; i < follows; i++)
            if (target >= pieces[i].first && target < pieces[i].second)
                return true;
        return false;
    };

    bool should_continue = true;
    do {
        const u64 pc = visitor.ir.current_location->PC();
        std::optional<u32> instruction = memory_read_code(pc);
        if (instruction) {
            if (auto decoder = Decode<TranslatorVisitor, bool>(visitor, *instruction)) {
                should_continue = *decoder;
            } else {
                should_continue = visitor.RaiseException(Exception::UnallocatedEncoding);
            }
        } else {
            should_continue = visitor.RaiseException(Exception::NoExecuteFault);
        }
        visitor.ir.current_location = visitor.ir.current_location->AdvancePC(4);
        block.CycleCount()++;
        instructions++;

        if (!should_continue && follow_b && follows < kMaxFollows && instructions <= kMaxInstructionsBeforeFollow
            && instruction && (*instruction & 0xFC000000u) == 0x14000000u) {  // B imm26 (not BL)
            const IR::Term::Terminal term = block.GetTerminal();
            const auto* leaf = std::get_if<IR::Term::LeafTerminal>(&term);
            const auto* link = leaf ? std::get_if<IR::Term::LinkBlockFast>(leaf) : nullptr;
            if (link) {
                const LocationDescriptor next{link->next};
                const u64 target = next.PC();
                if (next == visitor.ir.current_location->SetPC(target)  // same FPCR / flags
                    && (target >> 12) == (descriptor.PC() >> 12)
                    && !in_block(target, pc + 4)
                    && memory_read_code(target).has_value()) {
                    pieces[follows] = {piece_begin, pc + 4};
                    follows++;
                    piece_begin = target;
                    block.ReplaceTerminal(IR::Term::Terminal{});  // no terminal: translation goes on
                    visitor.ir.current_location = next;
                    should_continue = true;
#if defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) && !defined(__OPENORBIS__)
                    g_ps4_ba_follows++;
#endif
                }
            }
        }
    } while (should_continue && !single_step);

    if (single_step && should_continue) {
        visitor.ir.SetTerm(IR::Term::LinkBlock{*visitor.ir.current_location});
    }
    ASSERT(block.HasTerminal() && "Terminal has not been set");
    block.SetEndLocation(*visitor.ir.current_location);
    if (follows != 0) {
        u64 lo = piece_begin, hi = visitor.ir.current_location->PC();
        for (size_t i = 0; i < follows; i++) {
            lo = std::min(lo, pieces[i].first);
            hi = std::max(hi, pieces[i].second);
        }
        block.SetGuestSpan(lo, hi);
    }
}

bool TranslateSingleInstruction(IR::Block& block, LocationDescriptor descriptor, u32 instruction) {
    TranslatorVisitor visitor{block, descriptor, {}};

    bool should_continue = false;
    if (auto const decoder = Decode<TranslatorVisitor, bool>(visitor, instruction))
        should_continue = *decoder;

    visitor.ir.current_location = visitor.ir.current_location->AdvancePC(4);
    block.CycleCount()++;
    block.SetEndLocation(*visitor.ir.current_location);
    return should_continue;
}

}  // namespace Dynarmic::A64

// ls -l | awk '{print "#include \"dynarmic/frontend/A64/translate/impl/" $9 "\""}'
#include "dynarmic/frontend/A64/translate/impl/a64_branch.cpp"
#include "dynarmic/frontend/A64/translate/impl/a64_exception_generating.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_addsub.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_bitfield.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_conditional_compare.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_conditional_select.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_crc32.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_logical.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_multiply.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_pcrel.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_register.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_shift.cpp"
#include "dynarmic/frontend/A64/translate/impl/floating_point_compare.cpp"
#include "dynarmic/frontend/A64/translate/impl/floating_point_conditional_compare.cpp"
#include "dynarmic/frontend/A64/translate/impl/floating_point_conditional_select.cpp"
#include "dynarmic/frontend/A64/translate/impl/floating_point_conversion_fixed_point.cpp"
#include "dynarmic/frontend/A64/translate/impl/floating_point_conversion_integer.cpp"
#include "dynarmic/frontend/A64/translate/impl/floating_point_data_processing_one_register.cpp"
#include "dynarmic/frontend/A64/translate/impl/floating_point_data_processing_three_register.cpp"
#include "dynarmic/frontend/A64/translate/impl/floating_point_data_processing_two_register.cpp"
#include "dynarmic/frontend/A64/translate/impl/impl.cpp"
#include "dynarmic/frontend/A64/translate/impl/impl.h"
#include "dynarmic/frontend/A64/translate/impl/load_store_exclusive.cpp"
#include "dynarmic/frontend/A64/translate/impl/load_store_load_literal.cpp"
#include "dynarmic/frontend/A64/translate/impl/load_store_multiple_structures.cpp"
#include "dynarmic/frontend/A64/translate/impl/load_store_no_allocate_pair.cpp"
#include "dynarmic/frontend/A64/translate/impl/load_store_register_immediate.cpp"
#include "dynarmic/frontend/A64/translate/impl/load_store_register_pair.cpp"
#include "dynarmic/frontend/A64/translate/impl/load_store_register_register_offset.cpp"
#include "dynarmic/frontend/A64/translate/impl/load_store_register_unprivileged.cpp"
#include "dynarmic/frontend/A64/translate/impl/load_store_single_structure.cpp"
#include "dynarmic/frontend/A64/translate/impl/move_wide.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_across_lanes.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_aes.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_copy.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_crypto_four_register.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_crypto_three_register.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_extract.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_modified_immediate.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_permute.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_scalar_pairwise.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_scalar_shift_by_immediate.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_scalar_three_same.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_scalar_two_register_misc.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_scalar_x_indexed_element.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_sha512.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_sha.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_shift_by_immediate.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_table_lookup.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_three_different.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_three_same.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_three_same_extra.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_two_register_misc.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_vector_x_indexed_element.cpp"
#include "dynarmic/frontend/A64/translate/impl/sys_dc.cpp"
#include "dynarmic/frontend/A64/translate/impl/sys_ic.cpp"
#include "dynarmic/frontend/A64/translate/impl/system.cpp"
#include "dynarmic/frontend/A64/translate/impl/system_flag_format.cpp"
#include "dynarmic/frontend/A64/translate/impl/system_flag_manipulation.cpp"
