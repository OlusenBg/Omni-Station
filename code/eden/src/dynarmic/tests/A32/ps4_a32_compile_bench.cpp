// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 1.1.0 (agent AZ): compile-cost benchmark for the A32 (32-bit ARM) JIT, the A32 variant of AV's
// tests/A64/ps4_compile_bench.cpp. Uses only the public A32::Jit API: for each block the PC is set,
// a halt is requested and Run() is called, so the block is translated, optimised and emitted (the
// dispatcher sees the halt before entering it) and nothing runs. Frontend-only timing (A32::Translate)
// is measured separately, and the IR of every block can be written out to compare builds/flags.
//
// Guest code: AZ_BENCH_BLOCKS (default 20000) blocks of random valid ARM instructions with a
// Mario-Kart-8-Deluxe-like mix (lots of VFP/ASIMD): integer ALU ~35%, loads/stores ~25%, VFP ~22%,
// ASIMD ~13%, branches ~5%; 90% of conditional encodings use AL, the rest a random condition (which
// splits blocks like real code does). Block lengths 1..32 (mean ~7), each ended by b / bcc+b / bl /
// bx lr / pop {..,pc}.
//
//   AZ_BENCH=1             run (otherwise the test does nothing)
//   AZ_BENCH_ROUNDS=n      compile the whole set n times (ClearCache in between; default 3)
//   AZ_BENCH_SEED=n        generator seed (default 2026)
//   AZ_BENCH_OUT=file      per block: location and FNV hash of the IR dump (A32::Translate +
//                          Optimize). Run with jit-a32-decode-table on and off and cmp the files.
//   AZ_BENCH_PROF=file     SIGPROF sampler (1 kHz CPU time) of the full-compile rounds, one line per
//                          sample: hex addresses relative to the executable (for llvm-symbolizer)
//   EDEN_JIT_A32_DECODE_TABLE_OFF=1   the old linear decoders

#include <chrono>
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
#include "dynarmic/frontend/A32/a32_location_descriptor.h"
#include "dynarmic/frontend/A32/translate/a32_translate.h"
#include "dynarmic/interface/A32/a32.h"
#include "dynarmic/interface/A32/config.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/opt_passes.h"

using namespace Dynarmic;

namespace {

struct Gen {
    u32 bits = 0, mask = 0;
    bool cond = false;  // starts with cccc
    explicit Gen(const char* format) {
        cond = std::strncmp(format, "cccc", 4) == 0;
        for (int i = 0; i < 32; i++) {
            const u32 bit = 1u << (31 - i);
            if (format[i] == '0')
                mask |= bit;
            else if (format[i] == '1')
                mask |= bit, bits |= bit;
        }
    }
    u32 Generate(std::mt19937& rng) const {
        u32 v = bits | (u32(rng()) & ~mask);
        if (cond) {
            const u32 c = rng() % 10 == 0 ? rng() % 14 : 0xE;
            v = (v & 0x0FFFFFFF) | (c << 28);
        }
        return v;
    }
};

enum Group { Int, Mem, Vfp, Asimd, NumGroups };

bool StartsWith(const std::string& s, const char* p) {
    return s.rfind(p, 0) == 0;
}

struct Generators {
    std::vector<Gen> group[NumGroups];
    Generators() {
#define INST(fn, name, bitstring) {#fn, bitstring},
        const std::vector<std::tuple<std::string, const char*>> arm{
#include "dynarmic/frontend/A32/decoder/arm.inc"
        };
        static const char* const skipped[] = {"arm_CLREX", "arm_SETEND", "arm_DMB", "arm_DSB", "arm_ISB", "arm_SEV", "arm_WFE",
                                              "arm_WFI", "arm_YIELD", "arm_NOP", "arm_RFE", "arm_BLX", "arm_BX", "arm_MRS", "arm_SRS",
                                              "arm_CPS", "arm_MSR", "arm_UDF", "arm_PLD", "arm_BKPT", "arm_MCR", "arm_MRC", "arm_CDP",
                                              "arm_LDC", "arm_STC", "arm_SVC", "arm_LDM_usr", "arm_LDM_eret", "arm_STM_usr"};
        static const char* const mem[] = {"arm_LD", "arm_ST", "arm_SWP"};
        for (const auto& [fn, bitstring] : arm) {
            bool skip = fn == "arm_B" || fn == "arm_BL";
            for (const char* s : skipped)
                skip = skip || StartsWith(fn, s);
            if (skip)
                continue;
            bool is_mem = false;
            for (const char* s : mem)
                is_mem = is_mem || StartsWith(fn, s);
            group[is_mem ? Mem : Int].emplace_back(bitstring);
        }
        const std::vector<std::tuple<std::string, const char*>> vfp{
#include "dynarmic/frontend/A32/decoder/vfp.inc"
        };
        for (const auto& [fn, bitstring] : vfp)
            if (fn != "arm_UDF" && fn != "vfp_VMSR" && fn != "vfp_VMRS")
                group[Vfp].emplace_back(bitstring);
        const std::vector<std::tuple<std::string, const char*>> asimd{
#include "dynarmic/frontend/A32/decoder/asimd.inc"
        };
#undef INST
        for (const auto& [fn, bitstring] : asimd)
            group[Asimd].emplace_back(bitstring);
    }
};

// A valid, translatable instruction that continues the block, without exceptions/SVC/coprocessor.
bool Usable(u32 inst, u32 pc) {
    const A32::LocationDescriptor location{pc, {}, {}};
    IR::Block block{location};
    if (!A32::TranslateSingleInstruction(block, location, inst))
        return false;
    for (const auto& i : block.instructions) {
        const IR::Opcode op = i.GetOpcode();
        if (IR::CausesCPUException(op) || op == IR::Opcode::A32CoprocInternalOperation || op == IR::Opcode::A32CoprocSendOneWord ||
            op == IR::Opcode::A32CoprocSendTwoWords || op == IR::Opcode::A32CoprocGetOneWord || op == IR::Opcode::A32CoprocGetTwoWords ||
            op == IR::Opcode::A32CoprocLoadWords || op == IR::Opcode::A32CoprocStoreWords || op == IR::Opcode::A32BXWritePC ||
            op == IR::Opcode::A32UpdateUpperLocationDescriptor || op == IR::Opcode::A32SetCpsr)
            return false;
    }
    return true;
}

constexpr u32 kCodeBase = 0x00100000;
constexpr u32 kSlot = 0x100;  // 64 instructions per block slot

std::vector<u32> MakeCode(size_t blocks, u32 seed) {
    static const Generators gens;
    std::mt19937 rng(seed);
    std::vector<u32> code(blocks * (kSlot / 4), 0xE320F000);  // nop
    const auto pick = [&](Group g, u32 pc) {
        for (;;) {
            const auto& v = gens.group[g];
            const u32 inst = v[rng() % v.size()].Generate(rng);
            if (Usable(inst, pc))
                return inst;
        }
    };
    const auto b_to = [](u32 cond, bool link, u32 from, u32 to) {
        const s32 off = (s32(to) - s32(from) - 8) >> 2;
        return (cond << 28) | 0x0A000000 | (link ? 0x01000000 : 0) | (u32(off) & 0xFFFFFF);
    };
    for (size_t b = 0; b < blocks; b++) {
        const u32 base = kCodeBase + u32(b) * kSlot;
        u32* w = &code[b * (kSlot / 4)];
        size_t len = 1;
        while (len < 32 && rng() % 100 < 85)
            len++;
        size_t i = 0;
        for (; i < len; i++) {
            const u32 r = rng() % 100;
            if (r >= 95)
                break;  // a branch ends the block early
            const Group g = r < 35 ? Int : r < 60 ? Mem : r < 82 ? Vfp : Asimd;
            w[i] = pick(g, base + u32(i) * 4);
        }
        const u32 pc = base + u32(i) * 4;
        const u32 t1 = kCodeBase + u32(rng() % blocks) * kSlot;
        switch (rng() % 8) {
        case 0:
        case 1:
        case 2:
            w[i] = b_to(0xE, false, pc, t1);
            break;
        case 3:
        case 4:  // bcc t1; b t2
            w[i] = b_to(rng() % 14, false, pc, t1);
            w[i + 1] = b_to(0xE, false, pc + 4, kCodeBase + u32(rng() % blocks) * kSlot);
            break;
        case 5:
            w[i] = b_to(0xE, true, pc, t1);
            break;
        case 6:
            w[i] = 0xE12FFF1E;  // bx lr
            break;
        default:
            w[i] = 0xE8BD8000 | (rng() & 0x0FF0);  // pop {r4-r11 subset, pc}
            break;
        }
    }
    return code;
}

class BenchEnv final : public A32::UserCallbacks {
public:
    std::vector<u32> code;
    std::optional<std::uint32_t> MemoryReadCode(u32 vaddr) override {
        const u32 i = (vaddr - kCodeBase) / 4;
        return vaddr >= kCodeBase && i < code.size() ? code[i] : 0xEAFFFFFE;
    }
    std::uint8_t MemoryRead8(u32) override { return 0; }
    std::uint16_t MemoryRead16(u32) override { return 0; }
    std::uint32_t MemoryRead32(u32) override { return 0; }
    std::uint64_t MemoryRead64(u32) override { return 0; }
    void MemoryWrite8(u32, std::uint8_t) override {}
    void MemoryWrite16(u32, std::uint16_t) override {}
    void MemoryWrite32(u32, std::uint32_t) override {}
    void MemoryWrite64(u32, std::uint64_t) override {}
    bool MemoryWriteExclusive8(u32, std::uint8_t, std::uint8_t) override { return false; }
    bool MemoryWriteExclusive16(u32, std::uint16_t, std::uint16_t) override { return false; }
    bool MemoryWriteExclusive32(u32, std::uint32_t, std::uint32_t) override { return false; }
    bool MemoryWriteExclusive64(u32, std::uint64_t, std::uint64_t) override { return false; }
    void CallSVC(std::uint32_t) override {}
    void ExceptionRaised(u32, A32::Exception) override {}
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 1000000; }
};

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

u64 Fnv(const void* p, size_t n) {
    u64 h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++)
        h = (h ^ static_cast<const u8*>(p)[i]) * 1099511628211ull;
    return h;
}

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

TEST_CASE("PS4 A32 compile bench (AZ_BENCH=1)", "[ps4][bench][a32]") {
    if (!std::getenv("AZ_BENCH"))
        return;
    const size_t blocks = std::getenv("AZ_BENCH_BLOCKS") ? size_t(std::atoll(std::getenv("AZ_BENCH_BLOCKS"))) : 20000;
    const int rounds = std::getenv("AZ_BENCH_ROUNDS") ? std::atoi(std::getenv("AZ_BENCH_ROUNDS")) : 3;
    const u32 seed = std::getenv("AZ_BENCH_SEED") ? u32(std::atoi(std::getenv("AZ_BENCH_SEED"))) : 2026;

    BenchEnv env;
    env.code = MakeCode(blocks, seed);

    // 32-bit page table (never touched: nothing runs) and a 4 GiB fastmem window (PROT_NONE).
    auto* page_table = new std::array<std::uint8_t*, A32::UserConfig::NUM_PAGE_TABLE_ENTRIES>{};
    void* arena = mmap(nullptr, size_t(1) << 32, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    REQUIRE(arena != MAP_FAILED);
    ExclusiveMonitor monitor{1};

    // Eden's PS4 A32 config, Auto accuracy preset (arm_dynarmic_32.cpp MakeJit).
    A32::UserConfig config{};
    config.callbacks = &env;
    config.define_unpredictable_behaviour = true;
    config.page_table = page_table;
    config.page_table_pointer_mask = ~u64(0xFFF);
    config.page_table_marked_bit = 0;
    config.absolute_offset_page_table = true;
    config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
    config.only_detect_misalignment_via_page_table_on_page_boundary = true;
    config.fastmem_pointer = reinterpret_cast<uintptr_t>(arena);
    config.fastmem_exclusive_access = true;
    config.recompile_on_exclusive_fastmem_failure = true;
    config.processor_id = 0;
    config.global_monitor = &monitor;
    config.wall_clock_cntpct = true;
    config.enable_cycle_counting = false;
    config.code_cache_size = 64 * 1024 * 1024;
    config.unsafe_optimizations = true;
    config.optimizations |= OptimizationFlag::Unsafe_UnfuseFMA;
    config.optimizations |= OptimizationFlag::Unsafe_IgnoreStandardFPCRValue;
    config.optimizations |= OptimizationFlag::Unsafe_InaccurateNaN;
    config.optimizations |= OptimizationFlag::Unsafe_IgnoreGlobalMonitor;

    // 1) frontend only: A32::Translate per block (plus the IR dump hash for AZ_BENCH_OUT)
    {
        std::FILE* out = nullptr;
        if (const char* p = std::getenv("AZ_BENCH_OUT"))
            out = std::fopen(p, "w");
        double best = 1e30;
        size_t insts = 0;
        for (int r = 0; r < rounds; r++) {
            insts = 0;
            const auto t0 = std::chrono::steady_clock::now();
            for (size_t b = 0; b < blocks; b++) {
                const A32::LocationDescriptor loc{kCodeBase + u32(b) * kSlot, {}, {}};
                IR::Block block{loc};
                A32::Translate(block, loc, &env, {config.arch_version, config.define_unpredictable_behaviour, config.hook_hint_instructions});
                insts += size_t(A32::LocationDescriptor{block.EndLocation()}.PC() - loc.PC()) / 4;
                if (out && r == 0) {
                    Optimization::PolyfillOptions polyfill{};
                    Optimization::Optimize(block, config, polyfill);
                    const std::string s = CanonicalDump(block);
                    std::fprintf(out, "%08x %zu %016llx\n", loc.PC(), s.size(), (unsigned long long)Fnv(s.data(), s.size()));
                }
            }
            const auto t1 = std::chrono::steady_clock::now();
            const double us = std::chrono::duration<double, std::micro>(t1 - t0).count();
            if (!(out && r == 0))
                best = std::min(best, us);
        }
        if (out)
            std::fclose(out);
        std::printf("  AZ frontend: best %.2f us/block, %.1f ns/instruction (%zu blocks, %.2f instructions/block)\n",
                    best / double(blocks), best * 1000.0 / double(insts), blocks, double(insts) / double(blocks));
    }

    // 2) full compile through the JIT (translate + optimise + emit), nothing executed
    A32::Jit jit{config};
    const char* prof_path = std::getenv("AZ_BENCH_PROF");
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
    double best = 1e30;
    for (int r = 0; r < rounds; r++) {
        if (r != 0)
            jit.ClearCache();
        const auto t0 = std::chrono::steady_clock::now();
        for (size_t b = 0; b < blocks; b++) {
            jit.Regs()[15] = kCodeBase + u32(b) * kSlot;
            jit.HaltExecution(HaltReason::UserDefined1);
            jit.Run();
            jit.ClearHalt(HaltReason::UserDefined1);
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double us = std::chrono::duration<double, std::micro>(t1 - t0).count();
        best = std::min(best, us);
        std::printf("  round %d: %zu blocks, %.0f ms, %.2f us/block\n", r, blocks, us / 1000.0, us / double(blocks));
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
    std::printf("  AZ bench: best %.2f us/block full compile (blocks %zu, rounds %d)\n", best / double(blocks), blocks, rounds);
    munmap(arena, size_t(1) << 32);
    delete page_table;
}
