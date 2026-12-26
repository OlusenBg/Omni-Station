// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2032 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <algorithm>
#include <iterator>
#include <array>
#include <functional>
#include <optional>
#include <vector>

#include "common/common_types.h"

#include "dynarmic/frontend/decoder/decoder_detail.h"
#include "dynarmic/frontend/decoder/matcher.h"
#include "dynarmic/frontend/A32/decoder/decode_table.h"

namespace Dynarmic::A32 {

template<typename Visitor>
using VFPMatcher = Decoder::Matcher<Visitor, u32>;

// 1.1.0 (agent AZ) jit-a32-decode-table: the patterns of vfp.inc as constants, their handlers and
// the bucket table (decode_table.h). Same order as the .inc, so the first match is the old one.
template<typename V>
struct DecodeVFPTable {
    static constexpr std::array entries = {
#define INST(fn, name, bitstring) DecodeTable::MakeEntry<u32>(DYNARMIC_DECODER_GET_MATCHER(VFPMatcher, fn, name, Decoder::detail::StringToArray<32>(bitstring))),
#include "./vfp.inc"
#undef INST
    };
    using Handler = bool (*)(V&, u32);
    static constexpr Handler handlers[] = {
#define INST(fn, name, bitstring) [](V& visitor, u32 instruction) -> bool { return DYNARMIC_DECODER_GET_MATCHER_FUNCTION(VFPMatcher, fn, name, Decoder::detail::StringToArray<32>(bitstring)); },
#include "./vfp.inc"
#undef INST
    };
    static_assert(std::size(handlers) == entries.size());
    static const DecodeTable::Table<u32, DecodeTable::VFPIndex::kBuckets>& Get() {
        static const auto table = DecodeTable::Build<DecodeTable::VFPIndex>(entries);
        return table;
    }
    static int Find(u32 instruction) {
        return DecodeTable::Find<true, DecodeTable::VFPIndex>(Get(), entries, instruction);
    }
};

template<typename V, typename ReturnType>
static std::optional<ReturnType> DecodeVFP(V& visitor, u32 instruction) {
    if (DecodeTable::On()) {
        const int id = DecodeVFPTable<V>::Find(instruction);
        if (id < 0)
            return std::nullopt;
        return DecodeVFPTable<V>::handlers[id](visitor, instruction);
    }
    bool const i_uncond = (instruction & 0xF0000000) == 0xF0000000;
#define INST(fn, name, bitstring) \
    do { \
        auto const [mask, expect] = DYNARMIC_DECODER_GET_MATCHER(VFPMatcher, fn, name, Decoder::detail::StringToArray<32>(bitstring)); \
        bool const m_uncond = (mask & 0xF0000000) == 0xF0000000; \
        if ((instruction & mask) == expect && m_uncond == i_uncond) return DYNARMIC_DECODER_GET_MATCHER_FUNCTION(VFPMatcher, fn, name, Decoder::detail::StringToArray<32>(bitstring)); \
    } while (0);
#include "./vfp.inc"
#undef INST
    return std::nullopt;
}

template<typename V>
static std::optional<std::string_view> GetNameVFP(u32 inst) noexcept {
    std::vector<std::pair<std::string_view, VFPMatcher<V>>> list = {
#define INST(fn, name, bitstring) { name, DYNARMIC_DECODER_GET_MATCHER(VFPMatcher, fn, name, Decoder::detail::StringToArray<32>(bitstring)) },
#include "./vfp.inc"
#undef INST
    };
    auto const iter = std::find_if(list.cbegin(), list.cend(), [inst](auto const& m) {
        return m.second.Matches(inst);
    });
    return iter != list.cend() ? std::optional{iter->first} : std::nullopt;
}

}  // namespace Dynarmic::A32
