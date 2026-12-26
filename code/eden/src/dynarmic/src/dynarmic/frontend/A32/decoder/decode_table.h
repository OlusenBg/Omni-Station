// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 1.1.0 (agent AZ) jit-a32-decode-table: bucketed lookup tables for the A32 decoders (ASIMD, VFP,
// Thumb16, Thumb32; DecodeArm already had one), like the A64 decoder's.
//
// The old decoders test every pattern of the .inc file in order (TranslateArm tries all of VFP, then
// all of ASIMD, before DecodeArm, for every instruction). Built by clang (the PS4 compiler) the
// patterns' mask/expect were not even constants: GetMaskAndExpect is only constexpr under clang, so
// each test re-parsed its 32-character bitstring at run time (~150 + ~60 loops of 32 per ARM
// instruction). In Mario Kart 8 Deluxe that was ~60% of the emulator code on the CPU cores.
//
// A table here: the patterns as constants (in .inc order), a prefilter (the bits every pattern
// fixes to the same value, e.g. 1111 on top for ASIMD: an instruction that fails it matches nothing)
// and Index::kBuckets buckets selected by a fixed subset of the instruction's bits. A bucket lists,
// in the original order, every pattern that can match an instruction with those bits (pattern p is
// in bucket i iff (i & Index(p.mask)) == Index(p.expect); Index only gathers bits, so a matching
// instruction always lands in a bucket that holds p). The first match in the bucket is therefore the
// first match of the whole list: the same handler as the linear scan. Proven exhaustively over all
// 2^32 (2^16) encodings by tests/A32/ps4_decode_table.cpp.
//
// Opt-out: /data/switch-emu/jit-a32-decode-table-off (PC/host: EDEN_JIT_A32_DECODE_TABLE_OFF=1), read
// once; off = the old decoders, unchanged.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <tuple>
#include <vector>

#include "dynarmic/common/ps4_codegen_flags.h"

#ifdef __OPENORBIS__
extern "C" __attribute__((weak)) void ps4_boot_trace(const char* line); // externals/ps4sup/crashlog.cpp
#endif

namespace Dynarmic::A32::DecodeTable {

inline bool On() {
    static const bool on = [] {
        const bool v = CodegenA32DecodeTable();
#ifdef __OPENORBIS__
        if (ps4_boot_trace)
            ps4_boot_trace(v ? "jit: 1.1.0 jit-a32-decode-table on (A32/Thumb decoder lookup tables; flag file jit-a32-decode-table-off)"
                             : "jit: 1.1.0 jit-a32-decode-table OFF (flag file jit-a32-decode-table-off: old linear A32 decoders)");
#endif
        return v;
    }();
    return on;
}

template<typename OpT>
struct Entry {
    OpT mask;
    OpT expect;
    bool uncond;  // mask fixes bits 28-31 (VFP: must equal "the instruction's cond is 1111")
};

template<typename OpT>
constexpr Entry<OpT> MakeEntry(std::tuple<OpT, OpT> me) {
    const OpT mask = std::get<0>(me);
    return Entry<OpT>{mask, std::get<1>(me), (std::uint32_t(mask) & 0xF0000000u) == 0xF0000000u};
}

template<typename OpT, std::size_t NumBuckets>
struct Table {
    OpT common_mask = 0;
    OpT common_expect = 0;
    std::array<std::uint32_t, NumBuckets + 1> start{};
    std::vector<std::uint16_t> ids;
};

/// Builds the buckets for `entries` (in their order) with the bit gather Index::Get.
template<typename Index, typename OpT, std::size_t N>
Table<OpT, Index::kBuckets> Build(const std::array<Entry<OpT>, N>& entries) {
    static_assert(N > 0 && N < 65536);
    Table<OpT, Index::kBuckets> t;
    // bits fixed by every pattern, and among those the ones fixed to the same value
    OpT fixed = OpT(~OpT(0));
    for (const auto& e : entries)
        fixed = OpT(fixed & e.mask);
    for (const auto& e : entries)
        fixed = OpT(fixed & OpT(~(e.expect ^ entries[0].expect)));
    t.common_mask = fixed;
    t.common_expect = OpT(entries[0].expect & fixed);
    for (std::size_t i = 0; i < Index::kBuckets; i++) {
        t.start[i] = std::uint32_t(t.ids.size());
        for (std::size_t k = 0; k < N; k++)
            if ((i & Index::Get(entries[k].mask)) == Index::Get(entries[k].expect))
                t.ids.push_back(std::uint16_t(k));
    }
    t.start[Index::kBuckets] = std::uint32_t(t.ids.size());
    t.ids.shrink_to_fit();
    return t;
}

/// Index of the first entry that matches `inst` (-1: none). kUncond: VFP's extra rule (a pattern
/// that fixes the condition field to 1111 only matches unconditional encodings and vice versa).
template<bool kUncond, typename Index, typename OpT, std::size_t N>
inline int Find(const Table<OpT, Index::kBuckets>& t, const std::array<Entry<OpT>, N>& entries, OpT inst) {
    if ((inst & t.common_mask) != t.common_expect)
        return -1;
    const std::size_t b = Index::Get(inst);
    const bool i_uncond = kUncond && (std::uint32_t(inst) & 0xF0000000u) == 0xF0000000u;
    for (std::uint32_t p = t.start[b], end = t.start[b + 1]; p < end; p++) {
        const Entry<OpT>& e = entries[t.ids[p]];
        if ((inst & e.mask) == e.expect && (!kUncond || e.uncond == i_uncond))
            return int(t.ids[p]);
    }
    return -1;
}

/// The reference: the old decoders' rule, a scan of the whole list (tests only).
template<bool kUncond, typename OpT, std::size_t N>
inline int FindLinear(const std::array<Entry<OpT>, N>& entries, OpT inst) {
    const bool i_uncond = kUncond && (std::uint32_t(inst) & 0xF0000000u) == 0xF0000000u;
    for (std::size_t k = 0; k < N; k++)
        if ((inst & entries[k].mask) == entries[k].expect && (!kUncond || entries[k].uncond == i_uncond))
            return int(k);
    return -1;
}

// The bit subsets (chosen offline: average 1.2-2.3 patterns tested per decoded instruction).
struct ASIMDIndex {  // bits 24-20, 11-8, 7, 6, 4
    static constexpr std::size_t kBuckets = 4096;
    static constexpr std::size_t Get(std::uint32_t a) { return ((a >> 13) & 0xF80) | ((a >> 5) & 0x7E) | ((a >> 4) & 1); }
};
struct VFPIndex {  // bits 25-16, 6, 4
    static constexpr std::size_t kBuckets = 4096;
    static constexpr std::size_t Get(std::uint32_t a) { return ((a >> 14) & 0xFFC) | ((a >> 5) & 2) | ((a >> 4) & 1); }
};
struct Thumb16Index {  // bits 15-6
    static constexpr std::size_t kBuckets = 1024;
    static constexpr std::size_t Get(std::uint16_t a) { return std::size_t(a) >> 6; }
};
struct Thumb32Index {  // bits 28-20, 15, 14, 12
    static constexpr std::size_t kBuckets = 4096;
    static constexpr std::size_t Get(std::uint32_t a) { return ((a >> 17) & 0xFF8) | ((a >> 13) & 6) | ((a >> 12) & 1); }
};

}  // namespace Dynarmic::A32::DecodeTable
