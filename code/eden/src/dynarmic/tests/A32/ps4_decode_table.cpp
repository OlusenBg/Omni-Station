// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 1.1.0 (agent AZ): jit-a32-decode-table proofs (frontend/A32/decoder/decode_table.h).
//
// "A32 decode table: same pattern as the linear scan" (always runs, a few seconds):
//   - Thumb16: all 65536 encodings.
//   - ASIMD, VFP, Thumb32: every bucket x 64 random fillers of the other bits, every pattern x 4096
//     random instances (expect | random don't-care bits; also with the condition field forced to
//     1111 and to random for VFP), every pattern's all-zero / all-one don't-care corners, and 4M
//     uniformly random words.
//   The table's first match must be the linear scan's first match (pattern index, or none).
// AZ_EXHAUSTIVE=1: also all 2^32 words for ASIMD, VFP and Thumb32 (multi-threaded; ~1-3 min each).
//
// "A32 decode table: IR hash" (AZ_IRHASH=file): translates AZ_IRHASH_N (default 2M) random ARM words
// and the same number of Thumb16 and Thumb32 words one by one (TranslateSingleInstruction) and
// writes one FNV hash of every IR dump per 4096 instructions. Run once normally and once with
// EDEN_JIT_A32_DECODE_TABLE_OFF=1 (the old decoders) and cmp the files: the real handlers, end to end.

#include <atomic>
#include <csetjmp>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "dynarmic/frontend/A32/a32_location_descriptor.h"
#include "dynarmic/frontend/A32/decoder/asimd.h"
#include "dynarmic/frontend/A32/decoder/thumb16.h"
#include "dynarmic/frontend/A32/decoder/thumb32.h"
#include "dynarmic/frontend/A32/decoder/vfp.h"
#include "dynarmic/frontend/A32/translate/a32_translate.h"
#include "dynarmic/frontend/A32/translate/impl/a32_translate_impl.h"
#include "dynarmic/ir/basic_block.h"

using namespace Dynarmic;
using V = A32::TranslatorVisitor;

namespace {

template<typename T>
struct Checker {
    // T = Decode*Table<V>; kUncond = VFP rule
    static constexpr bool kUncond = std::is_same_v<T, A32::DecodeVFPTable<V>>;
    using OpT = std::remove_cv_t<decltype(T::entries[0].mask)>;
    std::atomic<u64> checked{0}, mismatches{0};
    std::atomic<u64> first_bad{~u64(0)};

    void Check(OpT inst) {
        const int a = T::Find(inst);
        const int b = A32::DecodeTable::FindLinear<kUncond>(T::entries, inst);
        checked.fetch_add(1, std::memory_order_relaxed);
        if (a != b) {
            if (mismatches.fetch_add(1) < 8)
                std::printf("    MISMATCH %08x: table %d, linear %d\n", unsigned(inst), a, b);
            u64 expected = ~u64(0);
            first_bad.compare_exchange_strong(expected, inst);
        }
    }

    // Each bucket filled with random other bits, each pattern's instances and corners, random words.
    template<typename Index>
    void Targeted(std::mt19937_64& rng) {
        constexpr int bits = sizeof(OpT) * 8;
        // which instruction bits Index gathers: find each bit's image
        std::vector<std::pair<int, std::size_t>> map;
        for (int bit = 0; bit < bits; bit++)
            if (const std::size_t img = Index::Get(OpT(OpT(1) << bit)); img != 0)
                map.emplace_back(bit, img);
        for (std::size_t i = 0; i < Index::kBuckets; i++) {
            OpT forced = 0, fmask = 0;
            for (const auto& [bit, img] : map) {
                fmask |= OpT(OpT(1) << bit);
                if (i & img)
                    forced |= OpT(OpT(1) << bit);
            }
            REQUIRE(Index::Get(forced) == i);
            for (int k = 0; k < 64; k++) {
                const OpT x = OpT((OpT(rng()) & ~fmask) | forced);
                Check(x);
                if (kUncond)
                    Check(OpT(x | 0xF0000000u));
            }
        }
        for (const auto& e : T::entries) {
            Check(e.expect);
            Check(OpT(e.expect | ~e.mask));
            for (int k = 0; k < 4096; k++) {
                const OpT x = OpT((OpT(rng()) & ~e.mask) | e.expect);
                Check(x);
                if (kUncond) {
                    Check(OpT(x | 0xF0000000u));
                    Check(OpT((x & 0x0FFFFFFFu) | (u32(rng() % 15) << 28)));
                }
            }
        }
        for (int k = 0; k < 4'000'000; k++)
            Check(OpT(rng()));
    }

    void Exhaustive32() {
        const unsigned n = std::max(1u, std::thread::hardware_concurrency());
        std::vector<std::thread> threads;
        std::atomic<u64> next{0};
        for (unsigned t = 0; t < n; t++) {
            threads.emplace_back([&] {
                u64 local_checked = 0;
                for (;;) {
                    const u64 chunk = next.fetch_add(1);
                    if (chunk >= 4096)
                        break;
                    for (u64 lo = 0; lo < (u64(1) << 20); lo++) {
                        const u32 inst = u32((chunk << 20) | lo);
                        const int a = T::Find(inst);
                        const int b = A32::DecodeTable::FindLinear<kUncond>(T::entries, inst);
                        if (a != b) {
                            if (mismatches.fetch_add(1) < 8)
                                std::printf("    MISMATCH %08x: table %d, linear %d\n", inst, a, b);
                        }
                    }
                    local_checked += u64(1) << 20;
                }
                checked.fetch_add(local_checked);
            });
        }
        for (auto& th : threads)
            th.join();
    }
};

template<typename T, typename Index>
void RunTargeted(const char* name, u64 seed) {
    Checker<T> c;
    std::mt19937_64 rng(seed);
    c.template Targeted<Index>(rng);
    const auto& t = T::Get();
    std::printf("  %s: %zu patterns, %zu bucket entries (%.2f per bucket), prefilter %08x/%08x: %llu checked, %llu mismatches\n", name,
                T::entries.size(), t.ids.size(), double(t.ids.size()) / double(Index::kBuckets), unsigned(t.common_mask),
                unsigned(t.common_expect), (unsigned long long)c.checked.load(), (unsigned long long)c.mismatches.load());
    CHECK(c.mismatches.load() == 0);
}

template<typename T>
void RunExhaustive(const char* name) {
    Checker<T> c;
    c.Exhaustive32();
    std::printf("  %s exhaustive: %llu checked, %llu mismatches\n", name, (unsigned long long)c.checked.load(),
                (unsigned long long)c.mismatches.load());
    CHECK(c.checked.load() == (u64(1) << 32));
    CHECK(c.mismatches.load() == 0);
}

// IR::DumpBlock with the instruction addresses ("[%016x]" and "%<unnamed inst %016x>") replaced by
// their order of first appearance, so dumps of different runs/builds compare.
std::string CanonicalDump(const IR::Block& block) {
    const std::string s = IR::DumpBlock(block);
    std::string out;
    out.reserve(s.size());
    std::vector<std::string> seen;
    const auto is_hex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); };
    for (size_t i = 0; i < s.size();) {
        size_t start = std::string::npos;
        if (s[i] == '[' && i + 17 < s.size() && s[i + 17] == ']')
            start = i + 1;
        else if (s.compare(i, 14, "<unnamed inst ") == 0)
            start = i + 14;
        if (start != std::string::npos && start + 16 <= s.size()) {
            bool hex = true;
            for (size_t k = 0; k < 16; k++)
                hex = hex && is_hex(s[start + k]);
            if (hex) {
                const std::string p = s.substr(start, 16);
                size_t id = 0;
                while (id < seen.size() && seen[id] != p)
                    id++;
                if (id == seen.size())
                    seen.push_back(p);
                out.append(s, i, start - i);
                out += "@" + std::to_string(id);
                i = start + 16;
                continue;
            }
        }
        out += s[i++];
    }
    return out;
}

// Random words reach handlers that assert or abort (UNREACHABLE system instructions, PC operands the
// emitter refuses): SIGABRT jumps back and the word counts as "aborted" in the hash (leaking its block).
sigjmp_buf g_abort_jmp;
void OnAbort(int) {
    siglongjmp(g_abort_jmp, 1);
}

u64 Fnv(const std::string& s, u64 h) {
    for (const char ch : s)
        h = (h ^ u8(ch)) * 1099511628211ull;
    return h;
}

}  // namespace

TEST_CASE("A32 decode table: same pattern as the linear scan", "[a32][decode][ps4]") {
    {
        Checker<A32::DecodeThumb16Table<V>> c;
        for (u32 i = 0; i < 65536; i++)
            c.Check(u16(i));
        std::printf("  Thumb16 exhaustive: %llu checked, %llu mismatches\n", (unsigned long long)c.checked.load(),
                    (unsigned long long)c.mismatches.load());
        CHECK(c.checked.load() == 65536);
        CHECK(c.mismatches.load() == 0);
    }
    RunTargeted<A32::DecodeASIMDTable<V>, A32::DecodeTable::ASIMDIndex>("ASIMD", 1);
    RunTargeted<A32::DecodeVFPTable<V>, A32::DecodeTable::VFPIndex>("VFP", 2);
    RunTargeted<A32::DecodeThumb32Table<V>, A32::DecodeTable::Thumb32Index>("Thumb32", 3);
    RunTargeted<A32::DecodeThumb16Table<V>, A32::DecodeTable::Thumb16Index>("Thumb16", 4);

    if (const char* e = std::getenv("AZ_EXHAUSTIVE"); e && *e && *e != '0') {
        RunExhaustive<A32::DecodeASIMDTable<V>>("ASIMD");
        RunExhaustive<A32::DecodeVFPTable<V>>("VFP");
        RunExhaustive<A32::DecodeThumb32Table<V>>("Thumb32");
    }
}

TEST_CASE("A32 decode table: IR hash (AZ_IRHASH=file)", "[a32][decode][ps4]") {
    const char* path = std::getenv("AZ_IRHASH");
    if (!path)
        return;
    const u64 n = std::getenv("AZ_IRHASH_N") ? u64(std::atoll(std::getenv("AZ_IRHASH_N"))) : 2'000'000;
    std::FILE* out = std::fopen(path, "w");
    REQUIRE(out != nullptr);
    std::mt19937_64 rng(2026);
    u64 aborted = 0;
    std::FILE* text = std::getenv("AZ_IRHASH_TEXT") ? std::fopen(std::getenv("AZ_IRHASH_TEXT"), "w") : nullptr;  // debugging
    struct sigaction sa {}, old {};
    sa.sa_handler = &OnAbort;
    sa.sa_flags = SA_NODEFER;
    sigaction(SIGABRT, &sa, &old);
    const auto run = [&](const char* name, bool thumb, auto gen) {
        u64 h = 1469598103934665603ull;
        for (u64 i = 0; i < n; i++) {
            const u32 inst = gen();
            const A32::LocationDescriptor loc{0x10000, A32::PSR{thumb ? 0x20u : 0u}, A32::FPSCR{}};
            auto* block = new IR::Block{loc};
            if (sigsetjmp(g_abort_jmp, 1) == 0) {
                const bool cont = A32::TranslateSingleInstruction(*block, loc, inst);
                const std::string d = CanonicalDump(*block);
                if (text)
                    std::fprintf(text, "%s %08x %d\n%s", name, inst, int(cont), d.c_str());
                h = Fnv(d, h ^ u64(cont));
                delete block;
            } else {
                h = Fnv("aborted", h);
                aborted++;
            }
            if ((i & 4095) == 4095) {
                std::fprintf(out, "%s %llu %016llx\n", name, (unsigned long long)i, (unsigned long long)h);
                h = 1469598103934665603ull;
            }
        }
    };
    run("arm", false, [&] { return u32(rng()); });
    // ARM words weighted towards the VFP/ASIMD spaces (cond 1110 + coprocessor 101x, and 1111 001x / 0100)
    run("arm-fp", false, [&] {
        const u32 r = u32(rng());
        switch (rng() % 3) {
        case 0: return (r & 0x00FFF0FFu) | 0xEC000A00u | (u32(rng() % 4) << 24);
        case 1: return (r & 0x01FFFFFFu) | 0xF2000000u;
        default: return (r & 0x00FFFFFFu) | 0xF4000000u;
        }
    });
    run("thumb16", true, [&] { return u32(rng() % 0xE800); });
    run("thumb32", true, [&] {
        // first halfword 111x1/11110/11111 in the low half (TranslateSingleThumbInstruction swaps)
        u32 hi = u32(rng() & 0x1FFF) | 0xE000;
        if ((hi & 0xF800) == 0xE000)
            hi |= 0x0800;
        return hi | (u32(rng() & 0xFFFF) << 16);
    });
    sigaction(SIGABRT, &old, nullptr);
    if (text)
        std::fclose(text);
    std::fclose(out);
    std::printf("  IR hashes -> %s (%llu instructions per set, %llu aborted)\n", path, (unsigned long long)n, (unsigned long long)aborted);
}
