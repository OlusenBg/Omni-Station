// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 1.1.0 (agent AV): compile-cost benchmark and emitted-code identity check for the A64 JIT.
// Needs a DYNARMIC_PS4_FASTMEM_HOST_TEST build (Jit::PS4TestCompile, the block hook). Nothing is
// executed: every block is only translated, optimised and emitted (and linked to the blocks that
// exist), the same work a TotK compile storm does.
//
// Guest code: AV_BENCH_BLOCKS (default 20000) blocks of random valid instructions with a TotK-like
// mix (integer ALU ~45%, loads/stores ~30%, scalar FP ~12%, SIMD ~8%, mid-block branches ~5%), block
// lengths 1..32 (mean ~7), each ended by a branch (b, b.cond, cbz/cbnz, tbz, bl, ret, br) whose
// targets are other blocks. Config = Eden's PS4 A64 config with the Auto accuracy preset (page table
// + fastmem, 39-bit address space, wall clock, no cycle counting).
//
//   AV_BENCH=1                 run (otherwise the test does nothing)
//   AV_BENCH_ROUNDS=n          compile the whole set n times (ClearCache in between; default 3)
//   AV_BENCH_SHARED=1          jit-shared-cache
//   AV_BENCH_OUT=file          per block: round, location, size, FNV hash of the emitted bytes; then
//                              the hash of the final code (after linking/patching). Run with the
//                              flags on and off under `setarch -R` and cmp the two files.
//   AV_BENCH_SEED=n            generator seed (default 2026)
//   AV_BENCH_MARKS=1           before compiling, mark fastmem faults like a running game would have:
//                              ~10% of the blocks get 1-3 site marks, ~5% a base mark, ~2% the whole
//                              block (PS4Fastmem, process-wide; one arena per run)

#ifdef DYNARMIC_PS4_FASTMEM_HOST_TEST

#include <atomic>
#include <chrono>
#include <new>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <random>
#include <string>
#include <tuple>
#include <vector>

#include <link.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <ucontext.h>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "dynarmic/backend/x64/ps4_fastmem_share.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/translate/a64_translate.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/opcodes.h"

// operator new calls (count, and how many were > 1 KiB) while the benchmark compiles.
static std::atomic<bool> g_count_news{false};
static std::atomic<unsigned long long> g_news{0}, g_big_news{0}, g_new_bytes{0};
void* operator new(std::size_t n) {
    if (g_count_news.load(std::memory_order_relaxed)) {
        g_news.fetch_add(1, std::memory_order_relaxed);
        g_new_bytes.fetch_add(n, std::memory_order_relaxed);
        if (n > 1024)
            g_big_news.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* p = std::malloc(n ? n : 1))
        return p;
    throw std::bad_alloc{};
}
void operator delete(void* p) noexcept {
    std::free(p);
}
void operator delete(void* p, std::size_t) noexcept {
    std::free(p);
}

namespace Dynarmic::A64 {
extern void (*dynarmic_ps4_av_block_hook)(unsigned long long location, const void* entry, std::size_t size);
}

using namespace Dynarmic;

namespace {

struct Gen {
    u32 bits = 0, mask = 0;
    explicit Gen(const char* format) {
        for (int i = 0; i < 32; i++) {
            const u32 bit = 1u << (31 - i);
            if (format[i] == '0')
                mask |= bit;
            else if (format[i] == '1')
                mask |= bit, bits |= bit;
        }
    }
    u32 Generate(std::mt19937& rng) const { return bits | (u32(rng()) & ~mask); }
};

enum Group { Int, Mem, Fp, Simd, Branch, NumGroups };

bool StartsWith(const std::string& s, const char* p) {
    return s.rfind(p, 0) == 0;
}

Group Classify(const std::string& fn, bool& skip) {
    skip = false;
    static const char* const skipped[] = {"UnallocatedEncoding", "SVC", "BRK", "HINT", "NOP", "YIELD", "WFE", "WFI", "SEV",
                                          "SEVL", "CFINV", "XAFlag", "AXFlag", "IC_", "DC_", "CLREX", "DSB", "DMB", "ISB",
                                          "MSR_", "MRS", "SHA", "SM3", "SM4", "AES", "RAX1", "XAR", "EOR3", "BCAX", "FCADD",
                                          "FCMLA", "LDLAR", "STLLR", "PRFM", "RMIF"};
    for (const char* s : skipped)
        if (StartsWith(fn, s))
            skip = true;
    static const char* const branch[] = {"B_cond", "B_uncond", "BL", "BLR", "BR", "RET", "CBZ", "CBNZ", "TBZ", "TBNZ"};
    for (const char* s : branch)
        if (fn == s)
            return Branch;
    static const char* const mem[] = {"STRx_LDRx_imm", "STURx_LDURx", "STRx_reg", "LDRx_reg", "STP_LDP", "STNP_LDNP", "LDR_lit",
                                      "LDRSW_lit", "STR_imm_fpsimd", "LDR_imm_fpsimd", "STUR_fpsimd", "LDUR_fpsimd",
                                      "STR_reg_fpsimd", "LDR_reg_fpsimd", "LDAR", "STLR", "LDXR", "STXR", "LDAXR", "STLXR",
                                      "LDXP", "STXP", "LDAXP", "STLXP", "LDTR", "STTR", "LD1_sngl", "ST1_sngl", "LDx_mult", "STx_mult"};
    for (const char* s : mem)
        if (StartsWith(fn, s))
            return Mem;
    if (fn.find("_float") != std::string::npos || StartsWith(fn, "FMOV_float"))
        return Fp;
    static const char* const integer[] = {"ADD_", "ADDS_", "SUB_", "SUBS_", "AND_imm", "ORR_imm", "EOR_imm", "ANDS_imm", "AND_shift",
                                          "BIC_shift", "ORR_shift", "ORN_shift", "EOR_shift", "EON", "ANDS_shift", "BICS", "MOVN",
                                          "MOVZ", "MOVK", "SBFM", "BFM", "UBFM", "CSEL", "CSINC", "CSINV", "CSNEG", "CCMN_", "CCMP_",
                                          "MADD", "MSUB", "LSLV", "LSRV", "ASRV", "RORV", "UDIV", "SDIV", "ADR", "ADRP", "EXTR",
                                          "CLZ_int", "CLS_int", "RBIT_int", "REV", "SMULH", "UMULH", "SMADDL", "UMADDL", "SMSUBL",
                                          "UMSUBL", "ADC", "SBC", "SXT", "CRC32"};
    for (const char* s : integer)
        if (StartsWith(fn, s) && fn.find("asimd") == std::string::npos && fn != "REV64_asimd")
            return Int;
    return Simd;
}

struct Generators {
    std::vector<Gen> group[NumGroups];
    std::vector<Gen> branch_by_kind[10];
    Generators() {
        const std::vector<std::tuple<std::string, const char*>> list{
#define INST(fn, name, bitstring) {#fn, bitstring},
#include "dynarmic/frontend/A64/decoder/a64.inc"
#undef INST
        };
        for (const auto& [fn, bitstring] : list) {
            bool skip;
            const Group g = Classify(fn, skip);
            if (!skip)
                group[g].emplace_back(bitstring);
        }
    }
};

// A valid, translatable instruction without exceptions/SVC (same filter as the fuzzers).
bool Usable(u32 inst, u64 pc, bool must_continue) {
    const A64::LocationDescriptor location{pc, {}};
    IR::Block block{location};
    const bool cont = A64::TranslateSingleInstruction(block, location, inst);
    if (must_continue && !cont)
        return false;
    for (const auto& i : block.instructions) {
        switch (i.GetOpcode()) {
        case IR::Opcode::A64ExceptionRaised:
        case IR::Opcode::A64CallSupervisor:
        case IR::Opcode::A64DataCacheOperationRaised:
            return false;
        default:
            break;
        }
    }
    return true;
}

constexpr u64 kCodeBase = 0x10000000;
constexpr u64 kSlot = 0x100;  // 64 instructions per block slot

std::vector<u32> MakeCode(size_t blocks, u32 seed) {
    static const Generators gens;
    std::mt19937 rng(seed);
    std::vector<u32> code(blocks * (kSlot / 4), 0xD503201F);
    const auto pick = [&](Group g, u64 pc, bool cont) {
        for (;;) {
            const auto& v = gens.group[g];
            const u32 inst = v[rng() % v.size()].Generate(rng);
            if (Usable(inst, pc, cont))
                return inst;
        }
    };
    const auto rel = [](u64 from, u64 to) { return s64(to) - s64(from); };
    for (size_t b = 0; b < blocks; b++) {
        const u64 base = kCodeBase + b * kSlot;
        u32* w = &code[b * (kSlot / 4)];
        // length 1..32, geometric-ish, mean ~7
        size_t len = 1;
        while (len < 32 && rng() % 100 < 85)
            len++;
        size_t i = 0;
        for (; i < len; i++) {
            const u32 r = rng() % 100;
            const Group g = r < 45 ? Int : r < 75 ? Mem : r < 87 ? Fp : r < 95 ? Simd : Branch;
            w[i] = pick(g, base + i * 4, g != Branch);
            if (g == Branch)
                break;  // the block ends there (the rest of the slot is never read)
        }
        if (i < len)
            continue;
        // the terminator: targets are other blocks
        const u64 pc = base + i * 4;
        const u64 t1 = kCodeBase + (rng() % blocks) * kSlot;
        const s64 off = rel(pc, t1);
        switch (rng() % 8) {
        case 0:
        case 1:
            w[i] = 0x14000000 | (u32(off >> 2) & 0x3FFFFFF);  // b
            break;
        case 2:
        case 3:  // b.cond t1; then (next word, its own block) b t2
            w[i] = 0x54000000 | ((u32(off >> 2) & 0x7FFFF) << 5) | (rng() % 14);
            w[i + 1] = 0x14000000 | (u32(rel(pc + 4, kCodeBase + (rng() % blocks) * kSlot) >> 2) & 0x3FFFFFF);
            break;
        case 4:  // cbz/cbnz
            w[i] = 0x34000000 | (rng() % 2 ? 0x80000000 : 0) | (rng() % 2 ? 0x01000000 : 0) | ((u32(off >> 2) & 0x7FFFF) << 5) |
                   (rng() % 31);
            w[i + 1] = 0x14000000 | (u32(rel(pc + 4, kCodeBase + (rng() % blocks) * kSlot) >> 2) & 0x3FFFFFF);
            break;
        case 5:  // bl
            w[i] = 0x94000000 | (u32(off >> 2) & 0x3FFFFFF);
            break;
        case 6:  // ret
            w[i] = 0xD65F03C0;
            break;
        default:  // tbz/tbnz (14-bit offset: a near block)
        {
            const u64 near = kCodeBase + ((b + 1 + rng() % 16) % blocks) * kSlot;
            const s64 o = rel(pc, near);
            if (o > -32768 && o < 32768) {
                const u32 bit = rng() % 64;
                w[i] = 0x36000000 | ((bit >> 5) << 31) | (rng() % 2 ? 0x01000000 : 0) | ((bit & 31) << 19) |
                       ((u32(o >> 2) & 0x3FFF) << 5) | (rng() % 31);
                w[i + 1] = 0x14000000 | (u32(rel(pc + 4, kCodeBase + (rng() % blocks) * kSlot) >> 2) & 0x3FFFFFF);
            } else {
                w[i] = 0xD61F0000 | ((rng() % 31) << 5);  // br xN
            }
            break;
        }
        }
    }
    return code;
}

class BenchEnv final : public A64::UserCallbacks {
public:
    std::vector<u32> code;
    std::optional<std::uint32_t> MemoryReadCode(u64 vaddr) override {
        const u64 i = (vaddr - kCodeBase) / 4;
        return vaddr >= kCodeBase && i < code.size() ? code[i] : 0x14000000;
    }
    std::uint8_t MemoryRead8(u64) override { return 0; }
    std::uint16_t MemoryRead16(u64) override { return 0; }
    std::uint32_t MemoryRead32(u64) override { return 0; }
    std::uint64_t MemoryRead64(u64) override { return 0; }
    A64::Vector MemoryRead128(u64) override { return {}; }
    void MemoryWrite8(u64, std::uint8_t) override {}
    void MemoryWrite16(u64, std::uint16_t) override {}
    void MemoryWrite32(u64, std::uint32_t) override {}
    void MemoryWrite64(u64, std::uint64_t) override {}
    void MemoryWrite128(u64, A64::Vector) override {}
    bool MemoryWriteExclusive8(u64, std::uint8_t, std::uint8_t) override { return false; }
    bool MemoryWriteExclusive16(u64, std::uint16_t, std::uint16_t) override { return false; }
    bool MemoryWriteExclusive32(u64, std::uint32_t, std::uint32_t) override { return false; }
    bool MemoryWriteExclusive64(u64, std::uint64_t, std::uint64_t) override { return false; }
    bool MemoryWriteExclusive128(u64, A64::Vector, A64::Vector) override { return false; }
    void CallSVC(std::uint32_t) override {}
    void ExceptionRaised(u64, A64::Exception) override {}
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 1000000; }
    std::uint64_t GetCNTPCT() override { return 0; }
};

struct Rec {
    unsigned long long loc;
    const void* entry;
    std::size_t size;
};
std::vector<Rec>* g_recs = nullptr;

void Hook(unsigned long long loc, const void* entry, std::size_t size) {
    if (g_recs)
        g_recs->push_back({loc, entry, size});
}

bool EnvOn(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != '\0' && std::strcmp(v, "0") != 0;
}

u64 Fnv(const void* p, size_t n) {
    u64 h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++)
        h = (h ^ static_cast<const u8*>(p)[i]) * 1099511628211ull;
    return h;
}

// AV_BENCH_PROF=file: a SIGPROF sampler (1 kHz of CPU time) with frame-pointer stacks, written as
// one line per sample of hex addresses relative to the executable (innermost first) for llvm-symbolizer.
constexpr size_t kProfDepth = 24, kProfMax = 400000;
u64* g_prof = nullptr;
volatile size_t g_prof_n = 0;
uintptr_t g_exe_base = 0;

void ProfHandler(int, siginfo_t*, void* uc_) {
    const auto* uc = static_cast<const ucontext_t*>(uc_);
    if (!g_prof || g_prof_n >= kProfMax)
        return;
    u64* row = g_prof + g_prof_n * kProfDepth;
    std::memset(row, 0, kProfDepth * sizeof(u64));
    row[0] = u64(uc->uc_mcontext.gregs[REG_RIP]);
    uintptr_t fp = uintptr_t(uc->uc_mcontext.gregs[REG_RBP]);
    const uintptr_t sp = uintptr_t(uc->uc_mcontext.gregs[REG_RSP]);
    for (size_t d = 1; d < kProfDepth; d++) {
        if (fp < sp || fp > sp + (8 << 20) || (fp & 7))
            break;
        const uintptr_t* f = reinterpret_cast<const uintptr_t*>(fp);
        row[d] = f[1];
        if (f[0] <= fp)
            break;
        fp = f[0];
    }
    g_prof_n = g_prof_n + 1;
}

int FirstObject(struct dl_phdr_info* info, size_t, void*) {
    g_exe_base = info->dlpi_addr;
    return 1;
}

}  // namespace

TEST_CASE("PS4 compile bench (AV_BENCH=1)", "[ps4][bench]") {
    if (!std::getenv("AV_BENCH"))
        return;
    const size_t blocks = std::getenv("AV_BENCH_BLOCKS") ? size_t(std::atoll(std::getenv("AV_BENCH_BLOCKS"))) : 20000;
    const int rounds = std::getenv("AV_BENCH_ROUNDS") ? std::atoi(std::getenv("AV_BENCH_ROUNDS")) : 3;
    const bool shared = EnvOn("AV_BENCH_SHARED");
    const u32 seed = std::getenv("AV_BENCH_SEED") ? u32(std::atoi(std::getenv("AV_BENCH_SEED"))) : 2026;

    BenchEnv env;
    env.code = MakeCode(blocks, seed);

    // 39-bit page table and fastmem window: reserved, never touched (nothing runs).
    const size_t pt_bytes = (size_t(1) << (39 - 12)) * sizeof(u64);
    void* page_table = mmap(nullptr, pt_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    REQUIRE(page_table != MAP_FAILED);
    void* arena = mmap(nullptr, size_t(1) << 32, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    REQUIRE(arena != MAP_FAILED);
    static u64 tpidrro = 0, tpidr = 0;
    ExclusiveMonitor monitor{1};

    A64::UserConfig config{};
    config.callbacks = &env;
    config.page_table = static_cast<void**>(page_table);
    config.page_table_address_space_bits = 39;
    config.page_table_pointer_mask = ((1ULL << 44) - 1) << 12;
    config.page_table_marked_bit = 0;
    config.silently_mirror_page_table = false;
    config.absolute_offset_page_table = true;
    config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
    config.only_detect_misalignment_via_page_table_on_page_boundary = true;
    config.fastmem_pointer = reinterpret_cast<uintptr_t>(arena);
    config.fastmem_address_space_bits = 64;  // Auto preset
    config.silently_mirror_fastmem = false;
    config.fastmem_exclusive_access = true;
    config.recompile_on_exclusive_fastmem_failure = true;
    config.recompile_on_fastmem_failure = true;
    config.page_table_sign_extension = 44 + 12 - 1;
    config.processor_id = 0;
    config.global_monitor = &monitor;
    config.tpidrro_el0 = &tpidrro;
    config.tpidr_el0 = &tpidr;
    config.dczid_el0 = 4;
    config.ctr_el0 = 0x8444c004;
    config.cntfrq_el0 = 19200000;
    config.define_unpredictable_behaviour = true;
    config.wall_clock_cntpct = true;
    config.enable_cycle_counting = false;
    config.unsafe_optimizations = true;
    config.optimizations |= OptimizationFlag::Unsafe_UnfuseFMA;
    config.optimizations |= OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
    config.code_cache_size = 64 * 1024 * 1024;
    config.ps4_shared_code_cache = shared;

    std::vector<Rec> recs;
    recs.reserve(blocks * 3 * size_t(rounds));
    g_recs = &recs;
    A64::dynarmic_ps4_av_block_hook = &Hook;

    if (EnvOn("AV_BENCH_MARKS")) {
        std::mt19937 mrng(seed ^ 0x5A5A);
        const uintptr_t a = reinterpret_cast<uintptr_t>(arena);
        size_t n_sites = 0, n_bases = 0, n_blocks = 0;
        for (size_t b = 0; b < blocks; b++) {
            const u64 loc = IR::LocationDescriptor{A64::LocationDescriptor{kCodeBase + b * kSlot, FP::FPCR{0}, false}}.Value();
            const u32 r = mrng() % 100;
            if (r < 10) {
                for (u32 k = 0, n = 1 + mrng() % 3; k < n; k++)
                    n_sites += Backend::X64::PS4Fastmem::MarkSite(a, loc, true, 1 + mrng() % 40);
            } else if (r < 15) {
                n_bases += Backend::X64::PS4Fastmem::MarkBase(a, loc, true, 1 + mrng() % 20);
            } else if (r < 17) {
                n_blocks += Backend::X64::PS4Fastmem::Mark(a, loc, true);
            }
        }
        std::printf("  marks: %zu sites, %zu bases, %zu blocks\n", n_sites, n_bases, n_blocks);
    }

    A64::Jit jit{config};
    std::FILE* out = nullptr;
    if (const char* p = std::getenv("AV_BENCH_OUT"))
        out = std::fopen(p, "w");
    if (out && EnvOn("AV_BENCH_DUMP")) {
        dl_iterate_phdr(&FirstObject, nullptr);
        std::fprintf(out, "exe-base %llx\n", (unsigned long long)g_exe_base);
    }
    std::vector<double> times;
    const char* prof_path = std::getenv("AV_BENCH_PROF");
    if (prof_path) {
        g_prof = new u64[kProfMax * kProfDepth];
        dl_iterate_phdr(&FirstObject, nullptr);
        struct sigaction sa {};
        sa.sa_sigaction = &ProfHandler;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigaction(SIGPROF, &sa, nullptr);
        itimerval it{{0, 1000}, {0, 1000}};
        setitimer(ITIMER_PROF, &it, nullptr);
    }
    for (int r = 0; r < rounds; r++) {
        if (r != 0)
            jit.ClearCache();
        recs.clear();
        const unsigned long long n0 = g_news, b0 = g_big_news, by0 = g_new_bytes;
        g_count_news = true;
        const auto t0 = std::chrono::steady_clock::now();
        for (size_t b = 0; b < blocks; b++) {
            jit.SetPC(kCodeBase + b * kSlot);
            jit.PS4TestCompile();
        }
        const auto t1 = std::chrono::steady_clock::now();
        g_count_news = false;
        const double per = double(recs.size() ? recs.size() : 1);
        const double us = std::chrono::duration<double, std::micro>(t1 - t0).count();
        times.push_back(us / double(recs.size()));
        if (out) {
            // the emitted bytes of the round's blocks, as they are after the whole round (linked)
            const bool dump = EnvOn("AV_BENCH_DUMP");  // also the bytes (cross-binary compare)
            for (const Rec& rec : recs) {
                std::fprintf(out, "%d %llx %zu %016llx", r, rec.loc, rec.size, (unsigned long long)Fnv(rec.entry, rec.size));
                if (dump) {
                    std::fprintf(out, " %llx ", (unsigned long long)reinterpret_cast<uintptr_t>(rec.entry));
                    for (size_t i = 0; i < rec.size; i++)
                        std::fprintf(out, "%02x", static_cast<const u8*>(rec.entry)[i]);
                }
                std::fprintf(out, "\n");
            }
        }
        std::printf("  round %d: %zu blocks, %.0f ms, %.2f us/block, operator new %.1f/block (%.2f > 1 KiB, %.0f bytes)\n", r, recs.size(),
                    us / 1000.0, us / per, double(g_news - n0) / per, double(g_big_news - b0) / per, double(g_new_bytes - by0) / per);
    }
    if (out) {
        // everything from the first to the end of the last block (stubs, patched links included)
        const u8* lo = static_cast<const u8*>(recs.front().entry);
        const u8* hi = lo;
        for (const Rec& rec : recs) {
            lo = std::min(lo, static_cast<const u8*>(rec.entry));
            hi = std::max(hi, static_cast<const u8*>(rec.entry) + rec.size);
        }
        std::fprintf(out, "final %zu %016llx\n", size_t(hi - lo), (unsigned long long)Fnv(lo, size_t(hi - lo)));
        std::fclose(out);
    }
    if (prof_path) {
        itimerval it{};
        setitimer(ITIMER_PROF, &it, nullptr);
        std::FILE* pf = std::fopen(prof_path, "w");
        for (size_t i = 0; i < g_prof_n; i++) {
            for (size_t d = 0; d < kProfDepth && g_prof[i * kProfDepth + d]; d++)
                std::fprintf(pf, "%llx ", (unsigned long long)(g_prof[i * kProfDepth + d] - (d ? 1 : 0) - g_exe_base));
            std::fprintf(pf, "\n");
        }
        std::fclose(pf);
        std::printf("  profile: %zu samples -> %s\n", size_t(g_prof_n), prof_path);
    }
    double best = times.empty() ? 0 : times[0];
    for (double t : times)
        best = std::min(best, t);
    std::printf("  AV bench: best %.2f us/block (blocks %zu, rounds %d, shared %d)\n", best, blocks, rounds, int(shared));
    A64::dynarmic_ps4_av_block_hook = nullptr;
    g_recs = nullptr;
}

#endif  // DYNARMIC_PS4_FASTMEM_HOST_TEST
