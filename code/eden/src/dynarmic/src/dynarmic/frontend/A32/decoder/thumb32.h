// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <algorithm>
#include <iterator>
#include <array>
#include <optional>
#include <vector>

#include "common/common_types.h"

#include "dynarmic/frontend/decoder/decoder_detail.h"
#include "dynarmic/frontend/decoder/matcher.h"
#include "dynarmic/frontend/A32/decoder/decode_table.h"

namespace Dynarmic::A32 {

template<typename Visitor>
using Thumb32Matcher = Decoder::Matcher<Visitor, u32>;

// 1.1.0 (agent AZ) jit-a32-decode-table: the patterns of thumb32.inc as constants, their handlers and
// the bucket table (decode_table.h). Same order as the .inc, so the first match is the old one.
template<typename V>
struct DecodeThumb32Table {
    static constexpr std::array entries = {
#define INST(fn, name, bitstring) DecodeTable::MakeEntry<u32>(DYNARMIC_DECODER_GET_MATCHER(Thumb32Matcher, fn, name, Decoder::detail::StringToArray<32>(bitstring))),
#include "./thumb32.inc"
#undef INST
    };
    using Handler = bool (*)(V&, u32);
    static constexpr Handler handlers[] = {
#define INST(fn, name, bitstring) [](V& visitor, u32 instruction) -> bool { return DYNARMIC_DECODER_GET_MATCHER_FUNCTION(Thumb32Matcher, fn, name, Decoder::detail::StringToArray<32>(bitstring)); },
#include "./thumb32.inc"
#undef INST
    };
    static_assert(std::size(handlers) == entries.size());
    static const DecodeTable::Table<u32, DecodeTable::Thumb32Index::kBuckets>& Get() {
        static const auto table = DecodeTable::Build<DecodeTable::Thumb32Index>(entries);
        return table;
    }
    static int Find(u32 instruction) {
        return DecodeTable::Find<false, DecodeTable::Thumb32Index>(Get(), entries, instruction);
    }
};

template<typename V, typename ReturnType>
static std::optional<ReturnType> DecodeThumb32(V& visitor, u32 instruction) {
    if (DecodeTable::On()) {
        const int id = DecodeThumb32Table<V>::Find(instruction);
        if (id < 0)
            return std::nullopt;
        return DecodeThumb32Table<V>::handlers[id](visitor, instruction);
    }
#define INST(fn, name, bitstring) \
    do { \
        auto const [mask, expect] = DYNARMIC_DECODER_GET_MATCHER(Thumb32Matcher, fn, name, Decoder::detail::StringToArray<32>(bitstring)); \
        if ((instruction & mask) == expect) return DYNARMIC_DECODER_GET_MATCHER_FUNCTION(Thumb32Matcher, fn, name, Decoder::detail::StringToArray<32>(bitstring)); \
    } while (0);
#include "./thumb32.inc"
#undef INST
    return std::nullopt;
}

template<typename V>
static std::optional<std::string_view> GetNameThumb32(u32 inst) noexcept {
    std::vector<std::pair<std::string_view, Thumb32Matcher<V>>> list = {
#define INST(fn, name, bitstring) { name, DYNARMIC_DECODER_GET_MATCHER(Thumb32Matcher, fn, name, Decoder::detail::StringToArray<32>(bitstring)) },
#include "./thumb32.inc"
#undef INST
    };
    auto const iter = std::find_if(list.cbegin(), list.cend(), [inst](auto const& m) {
        return m.second.Matches(inst);
    });
    return iter != list.cend() ? std::optional{iter->first} : std::nullopt;
}

}  // namespace Dynarmic::A32
