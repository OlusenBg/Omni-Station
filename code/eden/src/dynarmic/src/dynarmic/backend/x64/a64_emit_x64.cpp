// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/common/ps4_codegen_flags.h"
#include "dynarmic/backend/x64/a64_emit_x64.h"

#include <algorithm>
#include <atomic>
#include <bit>

#include <fmt/format.h>
#include <fmt/ostream.h>
#include "common/assert.h"
#include "common/common_types.h"
#include "dynarmic/ir/terminal.h"
#include "dynarmic/mcl/integer_of_size.hpp"
#include <boost/container/static_vector.hpp>

#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/a64_nzcv_lookahead.h"
#include "dynarmic/backend/x64/abi.h"
#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/emit_x64.h"
#include "dynarmic/backend/x64/exclusive_monitor_friend.h"
#include "dynarmic/backend/x64/nzcv_util.h"
#include "dynarmic/backend/x64/perf_map.h"
#include "dynarmic/backend/x64/stack_layout.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/a64_types.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/cond.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"

#ifdef __OPENORBIS__
extern "C" __attribute__((weak)) void ps4_boot_trace(const char* line); // externals/ps4sup/crashlog.cpp
#endif

// TODO: Have ARM flags in host flags and not have them use up GPR registers unless necessary.
// TODO: Actually implement that proper instruction selector you've always wanted to sweetheart.

namespace Dynarmic::Backend::X64 {

using namespace Xbyak::util;

#ifndef __OPENORBIS__
static std::atomic<unsigned long long> g_ps4_ar_stats[3];
extern "C" unsigned long long dynarmic_ps4_ar_stat(int which) {
    return g_ps4_ar_stats[which].load(std::memory_order_relaxed);
}
#endif
void A64EmitX64::PS4ArStatBump([[maybe_unused]] int which) {
#ifndef __OPENORBIS__
    g_ps4_ar_stats[which].fetch_add(1, std::memory_order_relaxed);
#endif
}

A64EmitContext::A64EmitContext(const A64::UserConfig& conf, RegAlloc& reg_alloc, IR::Block& block, boost::container::stable_vector<Xbyak::Label>& shared_labels)
    : EmitContext(reg_alloc, block, shared_labels)
    , conf(conf)
{}

A64::LocationDescriptor A64EmitContext::Location() const {
    return A64::LocationDescriptor{block.Location()};
}

bool A64EmitContext::IsSingleStep() const {
    return Location().SingleStepping();
}

FP::FPCR A64EmitContext::FPCR(bool fpcr_controlled) const {
    return fpcr_controlled ? Location().FPCR() : Location().FPCR().ASIMDStandardValue();
}

A64EmitX64::A64EmitX64(BlockOfCode& code, A64::UserConfig conf, A64::Jit* jit_interface, [[maybe_unused]] bool ps4_shared_cache)
        : EmitX64(code), conf(conf), jit_interface{jit_interface} {
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
    if (ps4_shared_cache) {
        ps4_shared = true;
        ps4_log = std::make_unique<std::atomic<u64>[]>(ps4_log_capacity);
    }
    // 0.6.0 (agent M, default ON; /data/switch-emu/jit-sharded-tables-off: one flat map each, as
    // before): the fastmem site table and the link table in 64 shards, so neither ever needs one
    // big contiguous allocation (Zelda TotK: operator new(31981568) for the site table -> abort).
    // See ps4_sharded_map.h.
    {
        static const bool sharded = !PS4Fastmem::Flag("jit-sharded-tables-off");
        static std::atomic<bool> logged{false};
        if (sharded) {
            fastmem_patch_info.SetShardCount(64);
            patch_information.SetShardCount(64);
        }
#ifdef __OPENORBIS__
        if (!logged.exchange(true) && ps4_boot_trace)
            ps4_boot_trace(sharded ? "jit: 0.6.0 jit-sharded-tables ON (default; off: jit-sharded-tables-off): fastmem site and link tables in 64 shards"
                                            : "jit: 0.6.0 jit-sharded-tables off (jit-sharded-tables-off): one flat map per table");
#else
        (void)logged;
#endif
    }
#endif
    {
        // 1.1.0 (agent AR): read both flags now (once per process) and log them once.
        const bool lookahead = CodegenNzcvLookahead();
        const bool ldp_walk = CodegenLdpWalk();
        static std::atomic<bool> ar_logged{false};
        if (!ar_logged.exchange(true)) {
#ifdef __OPENORBIS__
            if (ps4_boot_trace) {
                ps4_boot_trace(lookahead ? "jit: 1.1.0 jit-nzcv-lookahead ON (default; off: jit-nzcv-lookahead-off): NZCV kept in the host flags at block ends whose successors set it first"
                                         : "jit: 1.1.0 jit-nzcv-lookahead off (jit-nzcv-lookahead-off): NZCV stored at every block end");
                ps4_boot_trace(ldp_walk ? "jit: 1.1.0 jit-ldp-walk ON (default; off: jit-ldp-walk-off): one page-table walk per ldp/stp pair in no-fastmem blocks"
                                        : "jit: 1.1.0 jit-ldp-walk off (jit-ldp-walk-off): one page-table walk per access in no-fastmem blocks");
            }
#else
            (void)lookahead;
            (void)ldp_walk;
#endif
        }
    }
    {
        // 1.1.0 (agent BA): read both flags now (once per process) and log them once.
        const bool getset_wx = CodegenGetSetWX();
        const bool follow_b = CodegenFollowB();
        static std::atomic<bool> ba_logged{false};
        if (!ba_logged.exchange(true)) {
#ifdef __OPENORBIS__
            if (ps4_boot_trace) {
                ps4_boot_trace(getset_wx ? "jit: 1.1.0 jit-getset-wx ON (default; off: jit-getset-wx-off): X reads of a W register written in the same block use the written value"
                                         : "jit: 1.1.0 jit-getset-wx off (jit-getset-wx-off): X reads after a W write reload the register");
                ps4_boot_trace(follow_b ? "jit: 1.1.0 jit-follow-b ON (default; off: jit-follow-b-off): A64 blocks continue across unconditional b in the same page"
                                        : "jit: 1.1.0 jit-follow-b off (jit-follow-b-off): every unconditional b ends the A64 block");
            }
#else
            (void)getset_wx;
            (void)follow_b;
#endif
        }
    }
    GenMemory128Accessors();
    GenFastmemFallbacks();
    GenTerminalHandlers();
    code.PreludeComplete();
    ClearFastDispatchTable();

#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4Fastmem (host builds: tests)
    ps4_fault_legacy = PS4Fastmem::LegacyRequested();
    if (!ps4_fault_legacy && conf.fastmem_pointer.has_value()) {
        // 0.1.9: default ON (stable on Rabbids + Odyssey, -77% recompiles); jit-no-sitepatch turns it off.
        ps4_site_patch = !PS4Fastmem::Flag("jit-no-sitepatch");
        // 0.1.9: default ON; jit-no-xcore turns it off.
        ps4_xcore = !PS4Fastmem::Flag("jit-no-xcore");
        // 0.3.0: default ON; jit-block-nofastmem turns it off (0.1.8-0.2.0 whole-block marks).
        ps4_per_site = !PS4Fastmem::Flag("jit-block-nofastmem");
        // 0.3.0 (agent N): opt-in.
        ps4_unmappable_block = ps4_per_site && PS4Fastmem::Flag("jit-unmappable-block");
        if (ps4_shared) {
            // 0.4.0 shared cache: no other copies to drop (xcore), and patching a running access
            // into a jmp is a multi-byte change another core may be executing (sitepatch).
            ps4_site_patch = false;
            ps4_xcore = false;
        }
        // 1.1.0 (agent AU, ps4_fastmem_share.h): jit-base-mark (per-site mode) and jit-stale-fault
        // (shared cache); both read once per process.
        ps4_base_mark = ps4_per_site && PS4Fastmem::BaseMarkOn();
        ps4_stale_fix = ps4_shared && PS4Fastmem::StaleFaultFixOn();
        ps4_sp_pagetable = PS4Fastmem::SpPageTableOn();
        ps4_mark_cache = CodegenMarkCache();  // 1.1.0 (agent AV) jit-mark-cache
#ifdef __OPENORBIS__
        {
            static std::atomic<bool> au_logged{false};
            if (!au_logged.exchange(true) && ps4_boot_trace) {
                ps4_boot_trace(PS4Fastmem::BaseMarkOn()
                                   ? "jit: 1.1.0 jit-base-mark ON (default; off: jit-base-mark-off): a fault on an unmappable 16K page marks the block's accesses off the same base at once"
                                   : "jit: 1.1.0 jit-base-mark off (jit-base-mark-off): one mark per faulting access");
                ps4_boot_trace(PS4Fastmem::StaleFaultFixOn()
                                   ? "jit: 1.1.0 jit-stale-fault ON (default; off: jit-stale-fault-off): shared cache - faults in old block copies keep the current copy and send the core through the lookup"
                                   : "jit: 1.1.0 jit-stale-fault off (jit-stale-fault-off): shared cache - every fault drops the current copy");
                ps4_boot_trace(PS4Fastmem::SpPageTableOn()
                                   ? "jit: 1.1.0 jit-sp-pagetable ON (default; off: jit-sp-pagetable-off): after 32768 unmappable-page faults at SP-based accesses, new code reaches the stack through the page table"
                                   : "jit: 1.1.0 jit-sp-pagetable off (jit-sp-pagetable-off): stack accesses use fastmem until they fault");
                ps4_boot_trace(CodegenMarkCache()
                                   ? "jit: 1.1.0 jit-mark-cache ON (default; off: jit-mark-cache-off): fastmem marks read once per compiled block"
                                   : "jit: 1.1.0 jit-mark-cache off (jit-mark-cache-off): fastmem marks looked up per access");
                ps4_boot_trace(CodegenLocHint()
                                   ? "jit: 1.1.0 jit-loc-hint ON (default; off: jit-loc-hint-off): register allocator remembers value locations"
                                   : "jit: 1.1.0 jit-loc-hint off (jit-loc-hint-off): register allocator scans for every value");
            }
        }
#endif
        if (ps4_xcore) {
            std::scoped_lock lk{PS4Fastmem::mutex};
            PS4Fastmem::EnableLogLocked(); // 0.6.0: a fixed ring unless jit-mark-ring-off
            ps4_mark_cursor = PS4Fastmem::log_size.load(std::memory_order_relaxed); // marks from before this JIT existed: nothing to drop
#ifdef __OPENORBIS__
            static bool ring_logged = false; // (under PS4Fastmem::mutex)
            if (!ring_logged && ps4_boot_trace) {
                ring_logged = true;
                ps4_boot_trace(PS4Fastmem::log_ring != 0
                                   ? "jit: 0.6.0 jit-mark-ring ON (default; off: jit-mark-ring-off): shared fastmem mark log is a fixed ring of 131072 entries (4 MiB)"
                                   : "jit: 0.6.0 jit-mark-ring off (jit-mark-ring-off): shared fastmem mark log grows without bound");
            }
#endif
        }
    }
#endif
    if (conf.fastmem_pointer.has_value()) {
        exception_handler.SetFastmemCallback([this](u64 rip_) {
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
            // 0.4.0 shared cache: the fault handler changes the shared tables - under the compile
            // lock (never held by a thread running JIT code, so this can't wait on itself).
            if (ps4_shared_mutex) {
                std::scoped_lock lk{*ps4_shared_mutex};
                return FastmemCallback(rip_);
            }
#endif
            return FastmemCallback(rip_);
        });
    }
}

A64EmitX64::~A64EmitX64() = default;

// Whether the host flags still hold the guest NZCV at the end of the block: the last code-emitting
// instruction is an add/sub whose NZCV the block stores, followed only by plain register stores
// (mov - no flag changes). EmitAdd/EmitSub capture NZCV with lahf/seto, which keep the flags, and
// the terminal's conditional branch can then test them directly instead of reloading the store.
static bool NzcvInHostFlagsAtBlockEnd(const IR::Block& block) {
    const IR::Inst* nzcv = nullptr;
    for (auto it = block.instructions.rbegin(); it != block.instructions.rend(); ++it) {
        switch (it->GetOpcode()) {
        case IR::Opcode::A64SetNZCV:
            if (nzcv || it->GetArg(0).IsImmediate())
                return false;
            nzcv = it->GetArg(0).GetInstRecursive();
            continue;
        case IR::Opcode::A64SetX:
        case IR::Opcode::A64SetW:
        case IR::Opcode::GetNZCVFromOp:
        case IR::Opcode::GetCarryFromOp:
        case IR::Opcode::GetOverflowFromOp:
            continue;
        case IR::Opcode::Add32:
        case IR::Opcode::Add64:
        case IR::Opcode::Sub32:
        case IR::Opcode::Sub64:
            return nzcv && nzcv->GetOpcode() == IR::Opcode::GetNZCVFromOp && !nzcv->GetArg(0).IsImmediate()
                && nzcv->GetArg(0).GetInst() == &*it;
        default:
            return false;
        }
    }
    return false;
}

A64EmitX64::BlockDescriptor A64EmitX64::Emit(IR::Block& block) noexcept {
    if (conf.very_verbose_debugging_output) [[unlikely]] {
        std::puts(IR::DumpBlock(block).c_str());
    }

    code.EnableWriting();
    ps4_mark_cache_valid = false;  // 1.1.0 jit-mark-cache: marks are read again for every block
    new (&this->reg_alloc) RegAlloc{[this] {
        std::bitset<32> gprs = any_gpr;
        if (conf.fastmem_pointer)
            gprs.reset(size_t(HostLoc::R13));
        if (conf.page_table)
            gprs.reset(size_t(HostLoc::R14));
        return gprs;
    }(), any_xmm};
    reg_alloc.scratch_into_free_registers = conf.HasOptimization(OptimizationFlag::HostRegisterLocality);
    reg_alloc.spill_into_free_registers = conf.HasOptimization(OptimizationFlag::HostRegisterLocality) && CodegenRegisterSpills();
    reg_alloc.loc_hint = CodegenLocHint();  // 1.1.0 jit-loc-hint (compile time only)

    A64EmitContext ctx{conf, reg_alloc, block, shared_labels};

    // Start emitting.
    code.align();
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
    if (CodegenGuestMarkers()) { // 0.5.0 profiler: 16 never-executed bytes before the entry point
        code.dq(kGuestMarkerMagic);
        code.dq(A64::LocationDescriptor{block.Location()}.PC());
    }
#endif
    const auto* const entrypoint = code.getCurr();
    // Frame info for unwinders through JIT code: three instructions per block executed. Not needed
    // where nothing walks frame pointers through it (the PS4's crash log and profiler record
    // instruction addresses); rbp is never allocated, so it then keeps the dispatcher's value.
#ifdef _WIN32
    const bool frame_info = true;
#else
    const bool frame_info = !conf.HasOptimization(OptimizationFlag::HostRegisterLocality);
#endif
    if (frame_info) {
        code.mov(code.qword[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, abi_base_pointer)], rbp);
        code.lea(rbp, code.ptr[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, abi_base_pointer) - 8]);
    }

    DEBUG_ASSERT(block.GetCondition() == IR::Cond::AL);
    typedef void (EmitX64::*EmitHandlerFn)(EmitContext& context, IR::Inst* inst);
    constexpr EmitHandlerFn opcode_handlers[] = {
#define OPCODE(name, type, ...) &EmitX64::Emit##name,
#define A32OPC(name, type, ...)
#define A64OPC(name, type, ...)
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
    };
    typedef void (A64EmitX64::*A64EmitHandlerFn)(A64EmitContext& context, IR::Inst* inst);
    constexpr A64EmitHandlerFn a64_handlers[] = {
#define OPCODE(...)
#define A32OPC(...)
#define A64OPC(name, type, ...) &A64EmitX64::EmitA64##name,
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
    };

    if (conf.trace_blocks) { // as a host call from block code (nothing is live yet)
        ctx.reg_alloc.HostCall(code, nullptr);
        Devirtualize<&A64::UserCallbacks::TraceBlock>(conf.callbacks).EmitCall(code, [&](RegList param) {
            code.mov(param[0], A64::LocationDescriptor{block.Location()}.PC());
        });
        ctx.reg_alloc.EndOfAllocScope();
    }

    FoldFastmemAddresses(ctx);

    // 1.1.0 (agent AR) jit-nzcv-lookahead / jit-ldp-walk: see a64_nzcv_lookahead.h, PS4EmitMemoryGroup.
    const PS4NzcvPlan nzcv_plan = PS4PlanNzcvElision(block, ctx.IsSingleStep());
    ctx.elided_nzcv_get = nzcv_plan.get;
    PS4PlanMemoryGroups(ctx);

    for (auto& inst : block.instructions) {
        auto const opcode = inst.GetOpcode();
        if (nzcv_plan.set) [[unlikely]] {
            if (&inst == nzcv_plan.set) {  // the NZCV store: on the exit paths only (terminal)
                ctx.reg_alloc.EndOfAllocScope();
                continue;
            }
            if (&inst == nzcv_plan.get) {  // the capture: skipped (EmitAdd/EmitSub)
                ctx.reg_alloc.ConsumeArgumentsOf(&inst);
                ctx.reg_alloc.EndOfAllocScope();
                continue;
            }
        }
        if (!ps4_mem_groups.empty()) [[unlikely]] {
            bool grouped = false;
            for (const auto& group : ps4_mem_groups) {
                for (size_t i = 0; i < group.count; i++) {
                    if (group.members[i] != &inst)
                        continue;
                    grouped = true;
                    if (i + 1 == group.count)  // the last access: all of them here
                        PS4EmitMemoryGroup(ctx, group);
                    // earlier ones: nothing yet (their arguments stay live until the last one)
                }
            }
            if (grouped) {
                ctx.reg_alloc.EndOfAllocScope();
                continue;
            }
        }
        // Call the relevant Emit* member function.
        switch (opcode) {
#define OPCODE(name, type, ...) case IR::Opcode::name: goto opcode_branch;
#define A32OPC(name, type, ...)
#define A64OPC(name, type, ...) case IR::Opcode::A64##name: goto a64_branch;
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
        default:
            UNREACHABLE();
        }
opcode_branch:
        (this->*opcode_handlers[size_t(opcode)])(ctx, &inst);
        goto finish_this_inst;
a64_branch:
        (this->*a64_handlers[size_t(opcode) - std::size(opcode_handlers)])(ctx, &inst);
finish_this_inst:
        ctx.reg_alloc.EndOfAllocScope();
#ifndef NDEBUG
        if (conf.very_verbose_debugging_output)
            EmitVerboseDebuggingOutput(reg_alloc);
#endif
    }

    reg_alloc.AssertNoMoreUses();
    if (conf.enable_cycle_counting)
        EmitAddCycles(block.CycleCount());
    if (frame_info)
        code.mov(rbp, code.qword[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, abi_base_pointer)]);
    nzcv_in_host_flags = conf.HasOptimization(OptimizationFlag::HostRegisterLocality) && !conf.enable_cycle_counting
        && NzcvInHostFlagsAtBlockEnd(block);
    check_bit_in_flags = conf.HasOptimization(OptimizationFlag::HostRegisterLocality) && !conf.enable_cycle_counting
        && !block.instructions.empty() && block.instructions.back().GetOpcode() == IR::Opcode::A64SetCheckBit;
    block_writes_fpcr = std::any_of(block.instructions.begin(), block.instructions.end(),
                                    [](const IR::Inst& i) { return i.GetOpcode() == IR::Opcode::A64SetFPCR; });
    nzcv_elided = nzcv_plan.set != nullptr;
    nzcv_elided_cmc = false;
    ASSERT(!nzcv_elided || nzcv_in_host_flags);
    if (nzcv_elided) {
        ps4_nzcv_elided_blocks++;
        PS4ArStatBump(0);
    }
    EmitTerminal(block.terminal, ctx.Location().SetSingleStepping(false), ctx.IsSingleStep());
    nzcv_in_host_flags = false;
    check_bit_in_flags = false;
    nzcv_elided = false;
    nzcv_elided_cmc = false;
    ps4_mem_groups.clear();
    code.int3();
    for (auto& deferred_emit : ctx.deferred_emits)
        deferred_emit();
    code.int3();
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4Fastmem (host builds: tests)
    PS4LinkBlockSites();
#endif

    const size_t size = size_t(code.getCurr() - entrypoint);

    const A64::LocationDescriptor descriptor{block.Location()};
    const A64::LocationDescriptor end_location{block.EndLocation()};
    // 1.1.0 jit-follow-b: a block translated in pieces covers [span_begin, span_end) of guest code.
    const u64 span_begin = block.GuestSpanEnd() != 0 ? block.GuestSpanBegin() : descriptor.PC();
    const u64 span_end = block.GuestSpanEnd() != 0 ? block.GuestSpanEnd() : end_location.PC();

#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
    if (ps4_ring) {
        ps4_block_span[IR::LocationDescriptor{descriptor}] = {span_begin, span_end};
        // jit-nzcv-lookahead: the guest code read at the link targets (code changes there drop it too)
        if (nzcv_plan.set) {
            auto& peek = ps4_block_peek[IR::LocationDescriptor{descriptor}];
            peek = nzcv_plan.peek;
            for (size_t i = nzcv_plan.peek_count; i < peek.size(); i++)
                peek[i] = {0, 0};
        } else if (!ps4_block_peek.empty()) {
            ps4_block_peek.erase(IR::LocationDescriptor{descriptor});
        }
    } else
#endif
    {
        const auto range = boost::icl::discrete_interval<u64>::closed(span_begin, span_end - 1);
        block_ranges.AddRange(range, descriptor);
        for (size_t i = 0; i < nzcv_plan.peek_count; i++) // jit-nzcv-lookahead (see above)
            block_ranges.AddRange(boost::icl::discrete_interval<u64>::closed(nzcv_plan.peek[i].first, nzcv_plan.peek[i].second - 1), descriptor);
    }

    auto bdesc = RegisterBlock(descriptor, entrypoint, size);
    code.DisableWriting();
    shared_labels.clear();
    return bdesc;
}

void A64EmitX64::ClearCache() {
    EmitX64::ClearCache();
    block_ranges.ClearCache();
    ClearFastDispatchTable();
    fastmem_patch_info.clear();
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
    ps4_block_span.clear();
    ps4_block_peek.clear();
#endif
}

void A64EmitX64::InvalidateCacheRanges(const boost::icl::interval_set<u64>& ranges) {
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
    if (ps4_ring) {
        // Rare (guest cache maintenance, code (un)mapping): a scan of the live blocks.
        ::Common::unordered_set<IR::LocationDescriptor> locations;
        for (const auto& [location, span] : ps4_block_span) {
            if (span.second > span.first && block_descriptors.count(location) != 0 &&
                boost::icl::intersects(ranges, boost::icl::discrete_interval<u64>::closed(span.first, span.second - 1)))
                locations.insert(location);
        }
        for (const auto& [location, peek] : ps4_block_peek) { // jit-nzcv-lookahead: code read at link targets
            for (const auto& span : peek) {
                if (span.second > span.first && block_descriptors.count(location) != 0 &&
                    boost::icl::intersects(ranges, boost::icl::discrete_interval<u64>::closed(span.first, span.second - 1)))
                    locations.insert(location);
            }
        }
        InvalidateBasicBlocks(locations);
        return;
    }
#endif
    InvalidateBasicBlocks(block_ranges.InvalidateRanges(ranges));
}

#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
size_t A64EmitX64::PS4EvictCodeRange(CodePtr begin, CodePtr end) {
    const size_t evicted = PS4RetireCodeRange(begin, end);
    PS4PruneCodeRange(begin, end);
    return evicted;
}

size_t A64EmitX64::PS4RetireCodeRange(CodePtr begin, CodePtr end) {
    const auto in_range = [begin, end](const void* p) {
        return std::bit_cast<std::uintptr_t>(p) >= std::bit_cast<std::uintptr_t>(begin) &&
               std::bit_cast<std::uintptr_t>(p) < std::bit_cast<std::uintptr_t>(end);
    };
    // The live blocks in the range: dropped like invalidated ones (the blocks that jump to them are
    // unpatched back to the dispatcher, their fast dispatch entries cleared). Not dead code.
    ::Common::unordered_set<IR::LocationDescriptor> evict;
    for (const auto& [location, desc] : block_descriptors) {
        if (in_range(desc.entrypoint))
            evict.insert(location);
    }
    const u64 dead_blocks = ps4_dead_blocks, dead_bytes = ps4_dead_bytes;
    InvalidateBasicBlocks(evict);
    ps4_dead_blocks = dead_blocks;
    ps4_dead_bytes = dead_bytes;
    return evict.size();
}

void A64EmitX64::PS4PruneCodeRange(CodePtr begin, CodePtr end) {
    const auto in_range = [begin, end](const void* p) {
        return std::bit_cast<std::uintptr_t>(p) >= std::bit_cast<std::uintptr_t>(begin) &&
               std::bit_cast<std::uintptr_t>(p) < std::bit_cast<std::uintptr_t>(end);
    };
    // Patch locations in the range (links out of the evicted and the dead blocks there): the code is
    // gone, and a later (un)patch of their targets must not write into the new code.
    for (auto& entry : patch_information) {
        auto& v = entry.second.sites;
        v.erase(std::remove_if(v.begin(), v.end(), [&](u64 site) { return in_range(PatchSiteLocation(site)); }), v.end());
    }
    patch_information.erase_if([](const auto& entry) {
        return entry.second.sites.empty();
    });
    // Fastmem sites in the range: a new block's site may get the same address.
    fastmem_patch_info.erase_if([&in_range](const auto& entry) {
        return in_range(std::bit_cast<const void*>(entry.first));
    });
    // Guest ranges of blocks that are gone (evicted now, or invalidated since the last eviction).
    boost::unordered::erase_if(ps4_block_span, [this](const auto& entry) {
        return block_descriptors.count(entry.first) == 0;
    });
    boost::unordered::erase_if(ps4_block_peek, [this](const auto& entry) {
        return block_descriptors.count(entry.first) == 0;
    });
}
#endif

void A64EmitX64::ClearFastDispatchTable() {
    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        fast_dispatch_table.fill({});
    }
}

void A64EmitX64::GenTerminalHandlers() {
    // PC ends up in rcx, location_descriptor ends up in rbx
    //static_assert(ABI_ALL_CALLEE_SAVE.test(size_t(HostLoc::R12)));
    const auto calculate_location_descriptor = [this] {
        // This calculation has to match up with A64::LocationDescriptor::UniqueHash
        // TODO: Optimization is available here based on known state of fpcr.
        code.mov(rdi, qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)]);
        code.mov(rcx, A64::LocationDescriptor::pc_mask);
        code.and_(rcx, rdi);
        code.mov(ebx, dword[code.ABI_JIT_PTR + offsetof(A64JitState, fpcr)]);
        code.and_(ebx, A64::LocationDescriptor::fpcr_mask);
        code.shl(rbx, A64::LocationDescriptor::fpcr_shift);
        code.or_(rbx, rcx);
    };

    Xbyak::Label fast_dispatch_cache_miss;
    Xbyak::Label rsb_cache_miss;

    code.align();
    terminal_handler_pop_rsb_hint = code.getCurr<const void*>();
    calculate_location_descriptor();
    code.mov(eax, dword[code.ABI_JIT_PTR + offsetof(A64JitState, rsb_ptr)]);
    code.sub(eax, 1);
    code.and_(eax, u32(A64JitState::RSB_PTR_MASK));
    code.mov(dword[code.ABI_JIT_PTR + offsetof(A64JitState, rsb_ptr)], eax);
    code.cmp(rbx, qword[code.ABI_JIT_PTR + offsetof(A64JitState, rsb_location_descriptors) + rax * sizeof(u64)]);
    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        code.jne(rsb_cache_miss, code.T_NEAR);
    } else {
        code.jne(code.GetReturnFromRunCodeAddress());
    }
    code.mov(rax, qword[code.ABI_JIT_PTR + offsetof(A64JitState, rsb_codeptrs) + rax * sizeof(u64)]);
    code.jmp(rax);
    PerfMapRegister(terminal_handler_pop_rsb_hint, code.getCurr(), "a64_terminal_handler_pop_rsb_hint");

    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        code.align();
        terminal_handler_fast_dispatch_hint = code.getCurr<const void*>();
        calculate_location_descriptor();
        code.L(rsb_cache_miss);
        terminal_handler_rsb_miss = code.getCurr<const void*>();
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
        if (ps4_shared)
            code.mov(r8, qword[code.ABI_JIT_PTR + offsetof(A64JitState, ps4_fdt)]);  // this core's table
        else
#endif
        code.mov(r8, u64(fast_dispatch_table.data()));
        //code.mov(r12, qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)]);
        code.mov(r12, rbx);
        if (code.HasHostFeature(HostFeature::SSE42)) {
            code.crc32(r12, r8);
        }
        code.and_(r12d, fast_dispatch_table_mask);
        code.lea(r12, ptr[r8 + r12]);
        code.cmp(rbx, qword[r12 + offsetof(FastDispatchEntry, location_descriptor)]);
        code.jne(fast_dispatch_cache_miss, code.T_NEAR);
        code.jmp(ptr[r12 + offsetof(FastDispatchEntry, code_ptr)]);
        code.L(fast_dispatch_cache_miss);
        terminal_handler_fast_dispatch_miss = code.getCurr<const void*>();
        code.mov(qword[r12 + offsetof(FastDispatchEntry, location_descriptor)], rbx);
        code.LookupBlock();
        code.mov(ptr[r12 + offsetof(FastDispatchEntry, code_ptr)], rax);
        code.jmp(rax);
        PerfMapRegister(terminal_handler_fast_dispatch_hint, code.getCurr(), "a64_terminal_handler_fast_dispatch_hint");

        code.align();
        fast_dispatch_table_lookup = code.getCurr<FastDispatchEntry& (*)(u64)>();
        code.mov(code.ABI_PARAM2, u64(fast_dispatch_table.data()));
        if (code.HasHostFeature(HostFeature::SSE42)) {
            code.crc32(code.ABI_PARAM1, code.ABI_PARAM2);
        }
        code.and_(code.ABI_PARAM1.cvt32(), fast_dispatch_table_mask);
        code.lea(code.ABI_RETURN, code.ptr[code.ABI_PARAM2 + code.ABI_PARAM1]);
        code.ret();
        PerfMapRegister(fast_dispatch_table_lookup, code.getCurr(), "a64_fast_dispatch_table_lookup");
    }
}

void A64EmitX64::EmitPushRSB(EmitContext& ctx, IR::Inst* inst) {
    if (!conf.HasOptimization(OptimizationFlag::ReturnStackBuffer)) {
        return;
    }

    EmitX64::EmitPushRSB(ctx, inst);
}

void A64EmitX64::EmitA64SetCheckBit(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg8 to_store = ctx.reg_alloc.UseGpr(code, args[0]).cvt8();
    code.mov(code.byte[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, check_bit)], to_store);
    if (inst == &ctx.block.instructions.back() && ctx.HasOptimization(OptimizationFlag::HostRegisterLocality) && !conf.enable_cycle_counting) {
        // The block's last instruction: leave the flags testing the bit for the CheckBit terminal
        // (nothing after this changes them), so its branch doesn't wait on the store above.
        code.test(to_store, to_store);
    }
}

void A64EmitX64::EmitA64GetCFlag(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, dword[code.ABI_JIT_PTR + offsetof(A64JitState, cpsr_nzcv)]);
    code.shr(result, NZCV::x64_c_flag_bit);
    code.and_(result, 1);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetNZCVRaw(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 nzcv_raw = ctx.reg_alloc.ScratchGpr(code).cvt32();

    code.mov(nzcv_raw, dword[code.ABI_JIT_PTR + offsetof(A64JitState, cpsr_nzcv)]);

    if (code.HasHostFeature(HostFeature::FastBMI2)) {
        const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr(code).cvt32();
        code.mov(tmp, NZCV::x64_mask);
        code.pext(nzcv_raw, nzcv_raw, tmp);
        code.shl(nzcv_raw, 28);
    } else {
        code.and_(nzcv_raw, NZCV::x64_mask);
        code.imul(nzcv_raw, nzcv_raw, NZCV::from_x64_multiplier);
        code.and_(nzcv_raw, NZCV::arm_mask);
    }

    ctx.reg_alloc.DefineValue(code, inst, nzcv_raw);
}

void A64EmitX64::EmitA64SetNZCVRaw(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg32 nzcv_raw = ctx.reg_alloc.UseScratchGpr(code, args[0]).cvt32();

    code.shr(nzcv_raw, 28);
    if (code.HasHostFeature(HostFeature::FastBMI2)) {
        const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr(code).cvt32();
        code.mov(tmp, NZCV::x64_mask);
        code.pdep(nzcv_raw, nzcv_raw, tmp);
    } else {
        code.imul(nzcv_raw, nzcv_raw, NZCV::to_x64_multiplier);
        code.and_(nzcv_raw, NZCV::x64_mask);
    }
    code.mov(dword[code.ABI_JIT_PTR + offsetof(A64JitState, cpsr_nzcv)], nzcv_raw);
}

void A64EmitX64::EmitA64SetNZCV(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg32 to_store = ctx.reg_alloc.UseScratchGpr(code, args[0]).cvt32();
    code.mov(dword[code.ABI_JIT_PTR + offsetof(A64JitState, cpsr_nzcv)], to_store);
}

void A64EmitX64::EmitA64GetW(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();

    code.mov(result, dword[code.ABI_JIT_PTR + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)]);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetX(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(code);

    code.mov(result, qword[code.ABI_JIT_PTR + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)]);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetS(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = qword[code.ABI_JIT_PTR + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm(code);
    code.movd(result, addr);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetD(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = qword[code.ABI_JIT_PTR + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm(code);
    code.movq(result, addr);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetQ(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[code.ABI_JIT_PTR + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm(code);
    code.movaps(result, addr);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetSP(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(code);
    code.mov(result, qword[code.ABI_JIT_PTR + offsetof(A64JitState, sp)]);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetFPCR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, dword[code.ABI_JIT_PTR + offsetof(A64JitState, fpcr)]);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

static u32 GetFPSRImpl(A64JitState* jit_state) {
    return jit_state->GetFpsr();
}

void A64EmitX64::EmitA64GetFPSR(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(code, inst);
    code.mov(code.ABI_PARAM1, code.ABI_JIT_PTR);
    code.stmxcsr(code.dword[code.ABI_JIT_PTR + offsetof(A64JitState, guest_MXCSR)]);
    code.CallFunction(GetFPSRImpl);
}

// A U32 whose host register is known to be zero in bits 32-63: its emitter's last write to the
// register is a 32-bit operation (which zeroes the upper half on x86), and the register allocator
// moves 32-bit values with 32-bit or full-width moves only (RegAlloc::EmitMove), which keep that.
// Checked emitters: Add32/Sub32 (32-bit lea/add/adc/sub/sbb on the result), And32/Or32/Eor32
// (32-bit and/or/xor), A64GetW (32-bit load), and ZeroExtendedFromBits' reads and extends (movzx /
// 32-bit mov, the slow paths' ZeroExtendFrom).
static bool IsZeroExtendedGpr32(const IR::Value& value) {
    if (value.IsImmediate())
        return false;
    if (ZeroExtendedFromBits(value) != 0)
        return true;
    switch (value.GetInstRecursive()->GetOpcode()) {
    case IR::Opcode::Add32:
    case IR::Opcode::Sub32:
    case IR::Opcode::And32:
    case IR::Opcode::Or32:
    case IR::Opcode::Eor32:
    case IR::Opcode::A64GetW:
        return true;
    default:
        return false;
    }
}

void A64EmitX64::EmitA64SetW(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const auto addr = qword[code.ABI_JIT_PTR + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)];
    if (args[1].FitsInImmediateS32()) {
        code.mov(addr, args[1].GetImmediateS32());
    } else if (ctx.HasOptimization(OptimizationFlag::HostRegisterLocality) && CodegenSetWWithoutZeroExtend()
               && IsZeroExtendedGpr32(inst->GetArg(1))) {
        // 0.3.0 (common/ps4_codegen_flags.h): already zero above bit 31 - store it as it is.
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(code, args[1]);
        code.mov(addr, to_store);
    } else {
        // TODO: zext tracking, xmm variant
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseScratchGpr(code, args[1]);
        code.mov(to_store.cvt32(), to_store.cvt32());
        code.mov(addr, to_store);
    }
}

void A64EmitX64::EmitA64SetX(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const auto addr = qword[code.ABI_JIT_PTR + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)];
    if (args[1].FitsInImmediateS32()) {
        code.mov(addr, args[1].GetImmediateS32());
    } else if (args[1].IsInXmm(ctx.reg_alloc)) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[1]);
        code.movq(addr, to_store);
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(code, args[1]);
        code.mov(addr, to_store);
    }
}

void A64EmitX64::EmitA64SetS(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[code.ABI_JIT_PTR + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    if (ctx.HasOptimization(OptimizationFlag::HostRegisterLocality) && IsZeroExtendedWord(inst->GetArg(1))) {
        // Already zero above the low 32 bits (a scalar result): store it as it is.
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[1]);
        code.movaps(addr, to_store);
        return;
    }
    const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[1]);
    const Xbyak::Xmm tmp = ctx.reg_alloc.ScratchXmm(code);
    // TODO: Optimize
    code.pxor(tmp, tmp);
    code.movss(tmp, to_store);
    code.movaps(addr, tmp);
}

void A64EmitX64::EmitA64SetD(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[code.ABI_JIT_PTR + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    if (ctx.HasOptimization(OptimizationFlag::HostRegisterLocality) && IsZeroExtendedLong(inst->GetArg(1))) {
        // Already zero above the low 64 bits: store it as it is.
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[1]);
        code.movaps(addr, to_store);
        return;
    }
    const Xbyak::Xmm to_store = ctx.reg_alloc.UseScratchXmm(code, args[1]);
    code.movq(to_store, to_store);  // TODO: Remove when able
    code.movaps(addr, to_store);
}

void A64EmitX64::EmitA64SetQ(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[code.ABI_JIT_PTR + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[1]);
    code.movaps(addr, to_store);
}

void A64EmitX64::EmitA64SetSP(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto addr = qword[code.ABI_JIT_PTR + offsetof(A64JitState, sp)];
    if (args[0].FitsInImmediateS32()) {
        code.mov(addr, args[0].GetImmediateS32());
    } else if (args[0].IsInXmm(ctx.reg_alloc)) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[0]);
        code.movq(addr, to_store);
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(code, args[0]);
        code.mov(addr, to_store);
    }
}

static void SetFPCRImpl(A64JitState* jit_state, u32 value) {
    jit_state->SetFpcr(value);
}

void A64EmitX64::EmitA64SetFPCR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(code, nullptr, {}, args[0]);
    code.mov(code.ABI_PARAM1, code.ABI_JIT_PTR);
    code.CallFunction(SetFPCRImpl);
    code.ldmxcsr(code.dword[code.ABI_JIT_PTR + offsetof(A64JitState, guest_MXCSR)]);
}

static void SetFPSRImpl(A64JitState* jit_state, u32 value) {
    jit_state->SetFpsr(value);
}

void A64EmitX64::EmitA64SetFPSR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(code, nullptr, {}, args[0]);
    code.mov(code.ABI_PARAM1, code.ABI_JIT_PTR);
    code.CallFunction(SetFPSRImpl);
    code.ldmxcsr(code.dword[code.ABI_JIT_PTR + offsetof(A64JitState, guest_MXCSR)]);
}

void A64EmitX64::EmitA64SetPC(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto addr = qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)];
    if (args[0].FitsInImmediateS32()) {
        code.mov(addr, args[0].GetImmediateS32());
    } else if (args[0].IsInXmm(ctx.reg_alloc)) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[0]);
        code.movq(addr, to_store);
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(code, args[0]);
        code.mov(addr, to_store);
    }
}

void A64EmitX64::EmitA64CallSupervisor(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(code, nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ASSERT(args[0].IsImmediate());
    const u32 imm = args[0].GetImmediateU32();
    Devirtualize<&A64::UserCallbacks::CallSVC>(conf.callbacks).EmitCall(code, [&](RegList param) {
        code.mov(param[0], imm);
    });
    // The kernel would have to execute ERET to get here, which would clear exclusive state.
    code.mov(code.byte[code.ABI_JIT_PTR + offsetof(A64JitState, exclusive_state)], u8(0));
}

void A64EmitX64::EmitA64ExceptionRaised(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(code, nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ASSERT(args[0].IsImmediate() && args[1].IsImmediate());
    const u64 pc = args[0].GetImmediateU64();
    const u64 exception = args[1].GetImmediateU64();
    Devirtualize<&A64::UserCallbacks::ExceptionRaised>(conf.callbacks).EmitCall(code, [&](RegList param) {
        code.mov(param[0], pc);
        code.mov(param[1], exception);
    });
}

void A64EmitX64::EmitA64DataCacheOperationRaised(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(code, nullptr, {}, args[1], args[2]);
    Devirtualize<&A64::UserCallbacks::DataCacheOperationRaised>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64InstructionCacheOperationRaised(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(code, nullptr, {}, args[0], args[1]);
    Devirtualize<&A64::UserCallbacks::InstructionCacheOperationRaised>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64DataSynchronizationBarrier(A64EmitContext&, IR::Inst*) {
    code.mfence();
    code.lfence();
}

void A64EmitX64::EmitA64DataMemoryBarrier(A64EmitContext&, IR::Inst*) {
    code.mfence();
}

void A64EmitX64::EmitA64InstructionSynchronizationBarrier(A64EmitContext& ctx, IR::Inst*) {
    if (!conf.hook_isb) {
        return;
    }

    ctx.reg_alloc.HostCall(code, nullptr);
    Devirtualize<&A64::UserCallbacks::InstructionSynchronizationBarrierRaised>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64GetCNTFRQ(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, conf.cntfrq_el0);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetCNTPCT(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(code, inst);
    if (!conf.wall_clock_cntpct) {
        code.UpdateTicks();
    }
    Devirtualize<&A64::UserCallbacks::GetCNTPCT>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64GetCTR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, conf.ctr_el0);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetDCZID(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, conf.dczid_el0);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetTPIDR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(code);
    if (conf.tpidr_el0) {
        PS4MovPerCorePtr(result, u64(conf.tpidr_el0), offsetof(A64JitState, ps4_tpidr));
        code.mov(result, qword[result]);
    } else {
        code.xor_(result.cvt32(), result.cvt32());
    }
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetTPIDRRO(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(code);
    if (conf.tpidrro_el0) {
        PS4MovPerCorePtr(result, u64(conf.tpidrro_el0), offsetof(A64JitState, ps4_tpidrro));
        code.mov(result, qword[result]);
    } else {
        code.xor_(result.cvt32(), result.cvt32());
    }
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64SetTPIDR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg64 value = ctx.reg_alloc.UseGpr(code, args[0]);
    const Xbyak::Reg64 addr = ctx.reg_alloc.ScratchGpr(code);
    if (conf.tpidr_el0) {
        PS4MovPerCorePtr(addr, u64(conf.tpidr_el0), offsetof(A64JitState, ps4_tpidr));
        code.mov(qword[addr], value);
    }
}

void A64EmitX64::PS4MovPerCorePtr(Xbyak::Reg64 reg, u64 private_value, size_t jitstate_offset) {
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
    if (ps4_shared) {
        code.mov(reg, qword[code.ABI_JIT_PTR + jitstate_offset]);
        return;
    }
#endif
    (void)jitstate_offset;
    code.mov(reg, private_value);
}

void A64EmitX64::PS4MovUserConfigPtr(Xbyak::Reg64 reg) {
    PS4MovPerCorePtr(reg, u64(&conf), offsetof(A64JitState, ps4_conf));
}

void A64EmitX64::PS4MovExclusiveAddressPtr(Xbyak::Reg64 reg) {
    PS4MovPerCorePtr(reg, std::bit_cast<u64>(GetExclusiveMonitorAddressPointer(conf.global_monitor, conf.processor_id)),
                     offsetof(A64JitState, ps4_excl_addr));
}

void A64EmitX64::PS4MovExclusiveValuePtr(Xbyak::Reg64 reg) {
    PS4MovPerCorePtr(reg, std::bit_cast<u64>(GetExclusiveMonitorValuePointer(conf.global_monitor, conf.processor_id)),
                     offsetof(A64JitState, ps4_excl_value));
}

std::string A64EmitX64::LocationDescriptorToFriendlyName(const IR::LocationDescriptor& ir_descriptor) const {
    const A64::LocationDescriptor descriptor{ir_descriptor};
    return fmt::format("a64_{:016X}_fpcr{:08X}",
                       descriptor.PC(),
                       descriptor.FPCR().Value());
}

// 1.1.0 (agent AR) jit-nzcv-lookahead. Planned only when every way out of the block is accounted
// for: the block ends with the add/sub whose NZCV it stores and nothing after it changes the host
// flags (NzcvInHostFlagsAtBlockEnd), the terminal is LinkBlock/LinkBlockFast or an If of two of them,
// with block linking, no cycle counting, no single step, no memory-abort halts (debugger), and every
// link target sets all of NZCV before reading any (NzcvLookahead::DeadAt). Every path that then
// leaves the JIT code - a halt at the link, a target that isn't linked (yet / any more) - stores NZCV
// from the host flags first (PS4EmitElidedLink), so the dispatcher, the kernel's thread context, a
// guest-code invalidation and anything else outside see exact flags. Only a linked jump straight
// into the target block skips the store, and that block overwrites NZCV before anything can read it.
A64EmitX64::PS4NzcvPlan A64EmitX64::PS4PlanNzcvElision(const IR::Block& block, bool is_single_step) {
    PS4NzcvPlan plan;
    if (!CodegenNzcvLookahead() || is_single_step || conf.enable_cycle_counting || conf.check_halt_on_memory_access ||
        !conf.HasOptimization(OptimizationFlag::HostRegisterLocality) || !conf.HasOptimization(OptimizationFlag::BlockLinking))
        return plan;
    if (!NzcvInHostFlagsAtBlockEnd(block))
        return plan;
    const IR::Inst* set = nullptr;
    for (auto it = block.instructions.rbegin(); it != block.instructions.rend(); ++it) {
        if (it->GetOpcode() == IR::Opcode::A64SetNZCV) {
            set = &*it;
            break;
        }
    }
    if (!set || set->GetArg(0).IsImmediate())
        return plan;
    const IR::Inst* const get = set->GetArg(0).GetInst();
    if (get->GetOpcode() != IR::Opcode::GetNZCVFromOp || get->UseCount() != 1)
        return plan;

    std::array<IR::LocationDescriptor, 2> targets{IR::LocationDescriptor{0}, IR::LocationDescriptor{0}};
    size_t n = 0;
    const auto leaf = [&](const IR::Term::LeafTerminal& t) {
        if (const auto x = std::get_if<IR::Term::LinkBlock>(&t)) {
            targets[n++] = x->next;
            return true;
        }
        if (const auto x = std::get_if<IR::Term::LinkBlockFast>(&t)) {
            targets[n++] = x->next;
            return true;
        }
        return false;
    };
    if (const auto x = std::get_if<IR::Term::LeafTerminal>(&block.terminal)) {
        if (!leaf(*x))
            return plan;
    } else if (const auto x = std::get_if<IR::Term::If>(&block.terminal)) {
        if (x->if_ == IR::Cond::AL || x->if_ == IR::Cond::NV) {
            if (!leaf(x->then_))
                return plan;
        } else if (!leaf(x->then_) || !leaf(x->else_)) {
            return plan;
        }
    } else {
        return plan;
    }

    ps4_nzcv_lookahead_tries++;
    PS4ArStatBump(1);
    decltype(plan.peek) peek{};
    size_t peek_count = 0;
    for (size_t i = 0; i < n; i++) {
        const A64::LocationDescriptor target{targets[i]};
        if (target.SingleStepping())
            return plan;
        const u64 pc = target.PC();
        // 1.1.0 jit-follow-b: the target block goes on across a plain `b` (same rule as the translator)
        const auto r = NzcvLookahead::DeadAtFollowingB(pc, [this](u64 vaddr) { return conf.callbacks->MemoryReadCode(vaddr); }, true, CodegenFollowB());
        if (!r.dead)
            return plan;
        for (size_t k = 0; k < r.span_count; k++)
            peek[peek_count++] = r.spans[k];
    }
    plan.peek = peek;
    plan.peek_count = peek_count;
    plan.set = set;
    plan.get = get;
    return plan;
}

void A64EmitX64::PS4EmitNzcvMaterialize() {
    // The capture EmitAdd/EmitSub would have done (xor eax,eax; lahf; seto al), from the live flags
    // (mov/movzx keep them; the zeroing comes after the capture here).
    if (nzcv_elided_cmc)
        code.cmc();
    code.lahf();
    code.seto(code.al);
    code.movzx(eax, ax);
    code.mov(dword[code.ABI_JIT_PTR + offsetof(A64JitState, cpsr_nzcv)], eax);
}

void A64EmitX64::PS4EmitElidedLink(const IR::LocationDescriptor& next, bool halt_check) {
    const u64 next_pc = A64::LocationDescriptor{next}.PC();
    const auto exit_to_dispatcher = [&](bool force) {
        PS4EmitNzcvMaterialize();
        code.mov(rax, next_pc);
        code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        if (force)
            code.ForceReturnFromRunCode();
        else
            code.ReturnFromRunCode();
    };
    if (halt_check) {
        // The halt check without touching the flags: jrcxz is the one flag-free conditional jump.
        Xbyak::Label go;
        code.mov(ecx, dword[code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)]);
        code.jrcxz(go);
        exit_to_dispatcher(true);
        code.L(go);
    }
    const auto target = GetBasicBlock(next);
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
    if (ps4_shared) {
        // jmp rel32 (aligned) to the block, or to the stub after it (as LinkBlockFast's shared form)
        PS4AlignPatchField(1, 4);
        const CodePtr location = code.getCurr();
        code.db(0xE9);
        code.dd(0);
        const CodePtr stub = code.getCurr();
        exit_to_dispatcher(false);
        AddPatchSite(next, PatchKind::Jmp, location, stub);
        PS4WriteLinkRel32(location, 5, target ? target->entrypoint : stub);
        return;
    }
#endif
    // A 22-byte jmp site whose unlinked target is the stub right after it (EmitX64::Patch).
    const CodePtr location = code.getCurr();
    const CodePtr stub = static_cast<const u8*>(location) + 22;
    AddPatchSite(next, PatchKind::Jmp, location, stub);
    EmitPatchJmp(next, target ? target->entrypoint : stub);
    ASSERT(code.getCurr() == stub);
    exit_to_dispatcher(false);
}

namespace {
bool EmitTerminalImpl(A64EmitX64& e, IR::Term::ReturnToDispatch, IR::LocationDescriptor, bool) {
    e.code.ReturnFromRunCode();
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::LinkBlock terminal, IR::LocationDescriptor, bool is_single_step) {
    if (e.nzcv_elided) { // 1.1.0 jit-nzcv-lookahead (only planned with block linking, no cycle counting)
        e.PS4EmitElidedLink(terminal.next, true);
        return true;
    }
    // Used for patches and linking
    if (e.conf.HasOptimization(OptimizationFlag::BlockLinking) && !is_single_step) {
        if (e.conf.enable_cycle_counting) {
            e.code.cmp(qword[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, cycles_remaining)], 0);
            e.AddPatchSite(terminal.next, EmitX64::PatchKind::Jg, e.code.getCurr());
            if (const auto next_bb = e.GetBasicBlock(terminal.next)) {
                e.EmitPatchJg(terminal.next, next_bb->entrypoint);
            } else {
                e.EmitPatchJg(terminal.next);
            }
        } else {
            e.code.cmp(dword[e.code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)], 0);
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
            if (e.ps4_shared) {
                // Shared code: jz rel32 (rel32 aligned) to the block, or to the stub below while
                // unlinked; (un)linking rewrites only the rel32 (emit_x64.h, ps4_shared).
                e.PS4AlignPatchField(2, 4);
                const CodePtr location = e.code.getCurr();
                e.code.db(0x0F);
                e.code.db(0x84);
                e.code.dd(0);
                e.code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
                e.code.mov(qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
                e.code.ForceReturnFromRunCode();
                const CodePtr stub = e.code.getCurr();
                e.code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
                e.code.mov(qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
                e.code.ReturnFromRunCode();
                e.AddPatchSite(terminal.next, EmitX64::PatchKind::Jz, location, stub);
                e.PS4WriteLinkRel32(location, 6, e.GetBasicBlock(terminal.next) ? e.GetBasicBlock(terminal.next)->entrypoint : stub);
                return true;
            }
#endif
            e.AddPatchSite(terminal.next, EmitX64::PatchKind::Jz, e.code.getCurr());
            if (const auto next_bb = e.GetBasicBlock(terminal.next)) {
                e.EmitPatchJz(terminal.next, next_bb->entrypoint);
            } else {
                e.EmitPatchJz(terminal.next);
            }
        }
        e.code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
        e.code.mov(qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        e.code.ForceReturnFromRunCode();
    } else {
        e.code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
        e.code.mov(qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        e.code.ReturnFromRunCode();
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::LinkBlockFast terminal, IR::LocationDescriptor, bool is_single_step) {
    if (e.nzcv_elided) { // 1.1.0 jit-nzcv-lookahead
        e.PS4EmitElidedLink(terminal.next, false);
        return true;
    }
    if (e.conf.HasOptimization(OptimizationFlag::BlockLinking) && !is_single_step) {
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
        if (e.ps4_shared) {
            // Shared code: jmp rel32 (rel32 aligned) to the block, or to the stub after it.
            e.PS4AlignPatchField(1, 4);
            const CodePtr location = e.code.getCurr();
            e.code.db(0xE9);
            e.code.dd(0);
            const CodePtr stub = e.code.getCurr();
            e.code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
            e.code.mov(qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
            e.code.ReturnFromRunCode();
            e.AddPatchSite(terminal.next, EmitX64::PatchKind::Jmp, location, stub);
            e.PS4WriteLinkRel32(location, 5, e.GetBasicBlock(terminal.next) ? e.GetBasicBlock(terminal.next)->entrypoint : stub);
            return true;
        }
#endif
        e.AddPatchSite(terminal.next, EmitX64::PatchKind::Jmp, e.code.getCurr());
        if (auto next_bb = e.GetBasicBlock(terminal.next)) {
            e.EmitPatchJmp(terminal.next, next_bb->entrypoint);
        } else {
            e.EmitPatchJmp(terminal.next);
        }
    } else {
        e.code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
        e.code.mov(qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        e.code.ReturnFromRunCode();
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::PopRSBHint, IR::LocationDescriptor initial_location, bool is_single_step) {
    if (e.conf.HasOptimization(OptimizationFlag::ReturnStackBuffer) && !is_single_step
        && e.conf.HasOptimization(OptimizationFlag::HostRegisterLocality) && !e.block_writes_fpcr) {
        // The RSB check inline (terminal_handler_pop_rsb_hint's code), with the FPCR part of the
        // descriptor known (the block's own, it does not change it) and an indirect jump of this
        // return's own, which the host predicts far better than one jump shared by every return.
        using Descriptor = A64::LocationDescriptor;
        const u64 fpcr_bits = u64(Descriptor{initial_location}.FPCR().Value() & Descriptor::fpcr_mask) << Descriptor::fpcr_shift;
        e.code.mov(rbx, qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, pc)]);
        e.code.shl(rbx, int(64 - Descriptor::pc_bit_count));
        e.code.shr(rbx, int(64 - Descriptor::pc_bit_count));
        if (fpcr_bits != 0) {
            e.code.mov(rax, fpcr_bits);
            e.code.or_(rbx, rax);
        }
        e.code.mov(eax, dword[e.code.ABI_JIT_PTR + offsetof(A64JitState, rsb_ptr)]);
        e.code.sub(eax, 1);
        e.code.and_(eax, u32(A64JitState::RSB_PTR_MASK));
        e.code.mov(dword[e.code.ABI_JIT_PTR + offsetof(A64JitState, rsb_ptr)], eax);
        e.code.cmp(rbx, qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, rsb_location_descriptors) + rax * sizeof(u64)]);
        if (e.terminal_handler_rsb_miss) {
            e.code.jne(e.terminal_handler_rsb_miss);
        } else {
            e.code.jne(e.code.GetReturnFromRunCodeAddress());
        }
        e.code.jmp(e.code.ptr[e.code.ABI_JIT_PTR + offsetof(A64JitState, rsb_codeptrs) + rax * sizeof(u64)]);
        return true;
    }
    if (e.conf.HasOptimization(OptimizationFlag::ReturnStackBuffer) && !is_single_step) {
        e.code.jmp(e.terminal_handler_pop_rsb_hint);
    } else {
        e.code.ReturnFromRunCode();
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::FastDispatchHint, IR::LocationDescriptor initial_location, bool is_single_step) {
    if (e.conf.HasOptimization(OptimizationFlag::FastDispatch) && !is_single_step
        && e.conf.HasOptimization(OptimizationFlag::HostRegisterLocality) && !e.block_writes_fpcr) {
        // terminal_handler_fast_dispatch_hint's lookup inline, with the FPCR part of the descriptor
        // known, and an indirect jump of this site's own (see PopRSBHint).
        using Descriptor = A64::LocationDescriptor;
        const u64 fpcr_bits = u64(Descriptor{initial_location}.FPCR().Value() & Descriptor::fpcr_mask) << Descriptor::fpcr_shift;
        e.code.mov(rbx, qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, pc)]);
        e.code.shl(rbx, int(64 - Descriptor::pc_bit_count));
        e.code.shr(rbx, int(64 - Descriptor::pc_bit_count));
        if (fpcr_bits != 0) {
            e.code.mov(rax, fpcr_bits);
            e.code.or_(rbx, rax);
        }
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
        if (e.ps4_shared)
            e.code.mov(r8, qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, ps4_fdt)]);
        else
#endif
        e.code.mov(r8, u64(e.fast_dispatch_table.data()));
        e.code.mov(r12, rbx);
        if (e.code.HasHostFeature(HostFeature::SSE42)) {
            e.code.crc32(r12, r8);
        }
        e.code.and_(r12d, A64EmitX64::fast_dispatch_table_mask);
        e.code.lea(r12, e.code.ptr[r8 + r12]);
        e.code.cmp(rbx, qword[r12 + offsetof(A64EmitX64::FastDispatchEntry, location_descriptor)]);
        e.code.jne(e.terminal_handler_fast_dispatch_miss);
        e.code.jmp(e.code.ptr[r12 + offsetof(A64EmitX64::FastDispatchEntry, code_ptr)]);
        return true;
    }
    if (!e.conf.HasOptimization(OptimizationFlag::FastDispatch) || is_single_step) {
        e.code.ReturnFromRunCode();
    } else {
        e.code.jmp(e.terminal_handler_fast_dispatch_hint);
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::If terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    switch (terminal.if_) {
    case IR::Cond::AL:
    case IR::Cond::NV:
        e.EmitLeafTerminal(terminal.then_, initial_location, is_single_step);
        break;
    default:
        Xbyak::Label pass = e.EmitCond(terminal.if_);
        // jit-nzcv-lookahead: EmitCond complemented CF for HI/LS (host flags in use); the exit paths
        // complement it back before they store NZCV.
        e.nzcv_elided_cmc = e.nzcv_elided && (terminal.if_ == IR::Cond::HI || terminal.if_ == IR::Cond::LS);
        e.EmitLeafTerminal(terminal.else_, initial_location, is_single_step);
        e.code.L(pass);
        e.EmitLeafTerminal(terminal.then_, initial_location, is_single_step);
        break;
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::CheckBit terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    Xbyak::Label fail;
    if (!std::exchange(e.check_bit_in_flags, false))
        e.code.cmp(e.code.byte[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, check_bit)], u8(0));
    e.code.jz(fail);
    e.EmitLeafTerminal(terminal.then_, initial_location, is_single_step);
    e.code.L(fail);
    e.EmitLeafTerminal(terminal.else_, initial_location, is_single_step);
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::CheckHalt terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    e.code.cmp(dword[e.code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)], 0);
    e.code.jne(e.code.GetForceReturnFromRunCodeAddress());
    e.EmitLeafTerminal(terminal.else_, initial_location, is_single_step);
    return true;
}

}

bool A64EmitX64::EmitLeafTerminal(IR::Term::LeafTerminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept {
    if (auto const x = std::get_if<IR::Term::ReturnToDispatch>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::LinkBlock>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::LinkBlockFast>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::PopRSBHint>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::FastDispatchHint>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    UNREACHABLE();
}

bool A64EmitX64::EmitTerminal(IR::Term::Terminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept {
    if (auto const x = std::get_if<IR::Term::LeafTerminal>(&terminal))
        return EmitLeafTerminal(*x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::If>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::CheckBit>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::CheckHalt>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    UNREACHABLE();
}

void A64EmitX64::EmitPatchJg(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr) {
    const CodePtr patch_location = code.getCurr();
    if (target_code_ptr) {
        code.jg(target_code_ptr);
    } else {
        code.mov(rax, A64::LocationDescriptor{target_desc}.PC());
        code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        code.jg(code.GetReturnFromRunCodeAddress());
    }
    code.EnsurePatchLocationSize(patch_location, 23);
}

void A64EmitX64::EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr) {
    const CodePtr patch_location = code.getCurr();
    if (target_code_ptr) {
        code.jz(target_code_ptr);
    } else {
        code.mov(rax, A64::LocationDescriptor{target_desc}.PC());
        code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        code.jz(code.GetReturnFromRunCodeAddress());
    }
    code.EnsurePatchLocationSize(patch_location, 23);
}

void A64EmitX64::EmitPatchJmp(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr) {
    const CodePtr patch_location = code.getCurr();
    if (target_code_ptr) {
        code.jmp(target_code_ptr);
    } else {
        code.mov(rax, A64::LocationDescriptor{target_desc}.PC());
        code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        code.jmp(code.GetReturnFromRunCodeAddress());
    }
    code.EnsurePatchLocationSize(patch_location, 22);
}

void A64EmitX64::EmitPatchMovRcx(CodePtr target_code_ptr) {
    if (!target_code_ptr) {
        target_code_ptr = code.GetReturnFromRunCodeAddress();
    }
    const CodePtr patch_location = code.getCurr();
    code.mov(code.rcx, u64(target_code_ptr));
    code.EnsurePatchLocationSize(patch_location, 10);
}

void A64EmitX64::Unpatch(const IR::LocationDescriptor& location) {
    EmitX64::Unpatch(location);
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
    if (ps4_shared)
        return; // each core clears its own fast dispatch entry when it drains the invalidation log
#endif
    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        code.DisableWriting();
        (*fast_dispatch_table_lookup)(location.Value()) = {};
        code.EnableWriting();
    }
}

}  // namespace Dynarmic::Backend::X64
