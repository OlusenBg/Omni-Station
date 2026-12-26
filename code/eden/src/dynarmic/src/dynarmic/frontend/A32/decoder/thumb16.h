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
#include <functional>
#include <optional>
#include <vector>

#include "common/common_types.h"

#include "dynarmic/frontend/decoder/decoder_detail.h"
#include "dynarmic/frontend/decoder/matcher.h"
#include "dynarmic/frontend/A32/decoder/decode_table.h"

namespace Dynarmic::A32 {

template<typename Visitor>
using Thumb16Matcher = Decoder::Matcher<Visitor, u16>;

// 1.1.0 (agent AZ) jit-a32-decode-table: the patterns of thumb16.inc as constants, their handlers and
// the bucket table (decode_table.h). Same order as the .inc, so the first match is the old one.
template<typename V>
struct DecodeThumb16Table {
    static constexpr std::array entries = {
#define INST(fn, name, bitstring) DecodeTable::MakeEntry<u16>(DYNARMIC_DECODER_GET_MATCHER(Thumb16Matcher, fn, name, Decoder::detail::StringToArray<16>(bitstring))),
#include "./thumb16.inc"
#undef INST
    };
    using Handler = bool (*)(V&, u16);
    static constexpr Handler handlers[] = {
#define INST(fn, name, bitstring) [](V& visitor, u16 instruction) -> bool { return DYNARMIC_DECODER_GET_MATCHER_FUNCTION(Thumb16Matcher, fn, name, Decoder::detail::StringToArray<16>(bitstring)); },
#include "./thumb16.inc"
#undef INST
    };
    static_assert(std::size(handlers) == entries.size());
    static const DecodeTable::Table<u16, DecodeTable::Thumb16Index::kBuckets>& Get() {
        static const auto table = DecodeTable::Build<DecodeTable::Thumb16Index>(entries);
        return table;
    }
    static int Find(u16 instruction) {
        return DecodeTable::Find<false, DecodeTable::Thumb16Index>(Get(), entries, instruction);
    }
};

template<typename V, typename ReturnType>
static std::optional<ReturnType> DecodeThumb16(V& visitor, u16 instruction) {
    if (DecodeTable::On()) {
        const int id = DecodeThumb16Table<V>::Find(instruction);
        if (id < 0)
            return std::nullopt;
        return DecodeThumb16Table<V>::handlers[id](visitor, instruction);
    }
#define INST(fn, name, bitstring) \
    do { \
        auto const [mask, expect] = DYNARMIC_DECODER_GET_MATCHER(Thumb16Matcher, fn, name, Decoder::detail::StringToArray<16>(bitstring)); \
        if ((instruction & mask) == expect) return DYNARMIC_DECODER_GET_MATCHER_FUNCTION(Thumb16Matcher, fn, name, Decoder::detail::StringToArray<16>(bitstring)); \
    } while (0);
#include "./thumb16.inc"
#undef INST
    return std::nullopt;
}

template<typename V>
static std::optional<std::string_view> GetNameThumb16(u32 inst) noexcept {
    std::vector<std::pair<std::string_view, Thumb16Matcher<V>>> list = {
#define INST(fn, name, bitstring) { name, DYNARMIC_DECODER_GET_MATCHER(Thumb16Matcher, fn, name, Decoder::detail::StringToArray<16>(bitstring)) },
#include "./thumb16.inc"
#undef INST
    };
    auto const iter = std::find_if(list.cbegin(), list.cend(), [inst](auto const& m) {
        return m.second.Matches(inst);
    });
    return iter != list.cend() ? std::optional{iter->first} : std::nullopt;
}

}  // namespace Dynarmic::A32
