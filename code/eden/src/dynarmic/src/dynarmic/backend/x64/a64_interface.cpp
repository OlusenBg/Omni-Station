// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>

#include <boost/icl/interval_set.hpp>
#include "common/assert.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/common/llvm_disassemble.h"
#include <bit>

#include "dynarmic/backend/x64/a64_emit_x64.h"
#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/jitstate_info.h"
#include "dynarmic/common/atomic.h"
#include "dynarmic/frontend/A64/translate/a64_translate.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/opt_passes.h"

#ifdef __OPENORBIS__
#include <x86intrin.h>
extern "C" __attribute__((weak)) void ps4_jit_cache_full(unsigned core, unsigned long long size); // externals/ps4sup/stub.cpp
// 0.1.9: TSC ticks spent compiling one block (externals/ps4sup/stub.cpp, in the fault stats line).
extern "C" __attribute__((weak)) void ps4_jit_compile_stat(unsigned long long ticks);
// 0.3.0 (agent N): the code cache statistics line (externals/ps4sup/crashlog.cpp).
extern "C" __attribute__((weak)) void ps4_boot_trace(const char* line);
// 0.5.0 (agent U): where the profiler may look for guest-PC markers (code caches) and the cores'
// JitStates (for the guest LR); externals/ps4sup/sampler.cpp. add = 1 register, 0 remove.
extern "C" __attribute__((weak)) void ps4_sampler_jit_region(const void* begin, const void* end, int add);
extern "C" __attribute__((weak)) void ps4_sampler_jit_state(const void* state, unsigned lr_offset, int add);
#endif
#include "dynarmic/common/ps4_codegen_flags.h"
#include "dynarmic/common/ps4_jit_heap_scope.h"
#include <array>
#include <atomic>
#include <chrono>
#include <thread>
#include <utility>
#include <vector>
#include "dynarmic/backend/x64/exclusive_monitor_friend.h"

namespace Dynarmic::A64 {

using namespace Backend::X64;

static RunCodeCallbacks GenRunCodeCallbacks(A64::UserCallbacks* cb, CodePtr (*LookupBlock)(void* lookup_block_arg), void* arg, const A64::UserConfig& conf) {
    return RunCodeCallbacks{
        ArgCallback(LookupBlock, reinterpret_cast<u64>(arg)),
        ArgCallback(Devirtualize<&A64::UserCallbacks::AddTicks>(cb)),
        ArgCallback(Devirtualize<&A64::UserCallbacks::GetTicksRemaining>(cb)),
        conf.enable_cycle_counting,
    };
}

static std::function<void(BlockOfCode&)> GenRCP(const A64::UserConfig& conf) {
    return [conf](BlockOfCode& code) {
        if (conf.page_table) {
            code.mov(code.r14, std::bit_cast<u64>(conf.page_table));
        }
        if (conf.fastmem_pointer) {
            code.mov(code.r13, *conf.fastmem_pointer);
        }
    };
}

static Optimization::PolyfillOptions GenPolyfillOptions(const BlockOfCode& code) {
    return Optimization::PolyfillOptions{
        .sha256 = !code.HasHostFeature(HostFeature::SHA),
        .vector_multiply_widen = true,
    };
}

#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
/// 1.1.0 (agent AU) jit-stale-fault: the Jit::Impl (shared cache) running JIT code on this thread,
/// set around RunCode/StepCode, for the fault handler (Impl::PS4FaultForget). Initial-exec TLS:
/// read in the SIGSEGV handler, nothing allocated.
__attribute__((tls_model("initial-exec"))) thread_local void* t_ps4_running_impl = nullptr;
#if defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) && !defined(__OPENORBIS__)
// 1.1.0 (agent AV) host tests only: set by tests/A64/ps4_compile_bench.cpp to see every emitted block.
void (*dynarmic_ps4_av_block_hook)(unsigned long long location, const void* entry, std::size_t size) = nullptr;
#endif
#endif

struct Jit::Impl final {
public:
    /// The code cache: the BlockOfCode and its emitter. One per Jit - or, with the PS4's
    /// jit-shared-cache (0.4.0, UserConfig::ps4_shared_code_cache), one per process, shared by the
    /// cores' Jits (see research/shared-cache-0.4.0.md). Everything in it is then guarded by `mutex`
    /// (the compile lock), except the emitter's invalidation log (see emit_x64.h).
    struct Cache {
        Cache(const UserConfig& conf_, RunCodeCallbacks rcb, JitStateInfo jsi, Jit* jit, bool shared_,
              std::vector<std::pair<u64, u32>> percore)
            : conf(conf_)
            , block_of_code(std::move(rcb), jsi, conf_.code_cache_size, GenRCP(conf_), std::move(percore))
            , emitter(block_of_code, conf_, jit, shared_)
            , polyfill_options(GenPolyfillOptions(block_of_code))
            , shared(shared_) {
#ifdef __OPENORBIS__
            if (CodegenGuestMarkers() && ps4_sampler_jit_region)
                ps4_sampler_jit_region(block_of_code.getCode(), block_of_code.getCode() + block_of_code.GetTotalCodeSize(), 1);
#endif
        }
        ~Cache() {
#ifdef __OPENORBIS__
            if (CodegenGuestMarkers() && ps4_sampler_jit_region)
                ps4_sampler_jit_region(block_of_code.getCode(), block_of_code.getCode() + block_of_code.GetTotalCodeSize(), 0);
#endif
        }

        UserConfig conf; ///< the creating Jit's (shared: all members' agree, see PS4Compatible)
        BlockOfCode block_of_code;
        A64EmitX64 emitter;
        Optimization::PolyfillOptions polyfill_options;
        const bool shared;
        std::mutex mutex;

#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
        // 0.3.0 (agent N): code cache statistics and the ring (moved here from Jit::Impl in 0.4.0
        // so that a shared cache has them once).
        static constexpr size_t ps4_filter_words = (1u << 20) / 64;
        std::vector<u64> ps4_filter_cur, ps4_filter_prev;
        u64 ps4_cycle_blocks = 0, ps4_cycle_bytes = 0, ps4_cycle_seen = 0, ps4_cycle_evicted = 0;
        u64 ps4_cycle_dead_blocks = 0, ps4_cycle_dead_bytes = 0; // emitter totals at the cycle start
        u64 ps4_cycles = 0;
        std::chrono::steady_clock::time_point ps4_cycle_start{};
        size_t ps4_ring_segments = 0, ps4_ring_segment = 0, ps4_ring_evictions = 0;
        CodePtr ps4_ring_begin = nullptr, ps4_ring_end = nullptr;

        // 0.4.0 shared cache only.
        struct Member {
            Impl* impl;
            unsigned core;
        };
        std::vector<Member> members;
        const void* vtable = nullptr;             ///< the members' UserCallbacks vtable (all the same)
        std::array<u64, 5> retire_pos{};          ///< per segment: log position after it was retired
        std::atomic<u64> range_gen{0};            ///< bumped by guest-code invalidations
        std::array<u64, 4> cycle_core_blocks{};   ///< compiles per core this cycle
        u64 cycle_waits = 0, cycle_wait_us = 0;   ///< segment reuses that had to wait for a core
        u64 cycle_forced = 0;                     ///< segment switches forced by the site budget
        CodePtr segment_start = nullptr;          ///< where the current segment's code began
        /// Fastmem sites (64 bytes each in a boost flat map, which doubles): a map of 2^17 groups holds
        /// up to 1.72M (~120 MiB); the ring moves on early instead of growing past it.
        size_t site_budget = 1'500'000;
#endif
    };

    Impl(Jit* jit, UserConfig conf)
        : conf(conf)
        , cache(AcquireCache(jit))
        , block_of_code(cache->block_of_code)
        , emitter(cache->emitter)
        , polyfill_options(cache->polyfill_options)
    {
        ASSERT(conf.page_table_address_space_bits >= 12 && conf.page_table_address_space_bits <= 64);
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
        if (cache->shared) {
            if (conf.HasOptimization(OptimizationFlag::FastDispatch))
                ps4_fdt.assign(A64EmitX64::fast_dispatch_table_size, A64EmitX64::FastDispatchEntry{});
            PS4SetupJitState();
            std::scoped_lock lk{cache->mutex};
            cache->members.push_back({this, unsigned(conf.processor_id)});
            ps4_cursor.store(emitter.ps4_log_end.load(std::memory_order_acquire), std::memory_order_release);
        } else {
            PS4InitCache();
        }
#endif
#ifdef __OPENORBIS__
        if (CodegenGuestMarkers() && ps4_sampler_jit_state)
            ps4_sampler_jit_state(&jit_state, unsigned(offsetof(A64JitState, reg) + 30 * sizeof(u64)), 1);
#endif
    }

    ~Impl() {
#ifdef __OPENORBIS__
        if (CodegenGuestMarkers() && ps4_sampler_jit_state)
            ps4_sampler_jit_state(&jit_state, 0, 0);
#endif
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
        if (cache->shared) {
            std::scoped_lock lk{cache->mutex};
            std::erase_if(cache->members, [this](const Cache::Member& m) { return m.impl == this; });
        }
#endif
    }

    HaltReason Run() {
        ASSERT(!is_executing);
        PerformRequestedCacheInvalidation(static_cast<HaltReason>(Atomic::Load(&jit_state.halt_reason)));
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
        if (cache->shared) {
            PS4Online();
            t_ps4_running_impl = this; // jit-stale-fault
        }
#endif
        is_executing = true;
        // TODO: Check code alignment
        const CodePtr current_code_ptr = [this] {
            // RSB optimization
            const u32 new_rsb_ptr = (jit_state.rsb_ptr - 1) & A64JitState::RSB_PTR_MASK;
            if (jit_state.GetUniqueHash() == jit_state.rsb_location_descriptors[new_rsb_ptr]) {
                jit_state.rsb_ptr = new_rsb_ptr;
                return CodePtr(jit_state.rsb_codeptrs[new_rsb_ptr]);
            }
            return CodePtr((uintptr_t(GetCurrentBlock()) + 15) & ~uintptr_t(15));
        }();
        const HaltReason hr = block_of_code.RunCode(&jit_state, current_code_ptr);
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
        if (cache->shared) {
            t_ps4_running_impl = nullptr;
            PS4Offline();
        }
#endif
        PerformRequestedCacheInvalidation(hr);
        is_executing = false;
        return hr;
    }

    HaltReason Step() {
        ASSERT(!is_executing);
        PerformRequestedCacheInvalidation(static_cast<HaltReason>(Atomic::Load(&jit_state.halt_reason)));
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
        if (cache->shared) {
            PS4Online();
            t_ps4_running_impl = this; // jit-stale-fault
        }
#endif
        is_executing = true;
        const HaltReason hr = block_of_code.StepCode(&jit_state, GetCurrentSingleStep());
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
        if (cache->shared) {
            t_ps4_running_impl = nullptr;
            PS4Offline();
        }
#endif
        PerformRequestedCacheInvalidation(hr);
        is_executing = false;
        return hr;
    }

    void ClearCache() {
        std::unique_lock lock{invalidation_mutex};
        invalidate_entire_cache = true;
        HaltExecution(HaltReason::CacheInvalidation);
    }

    void InvalidateCacheRange(u64 start_address, size_t length) {
        std::unique_lock lock{invalidation_mutex};
        const auto end_address = static_cast<u64>(start_address + length - 1);
        const auto range = boost::icl::discrete_interval<u64>::closed(start_address, end_address);
        invalid_cache_ranges.add(range);
        HaltExecution(HaltReason::CacheInvalidation);
    }

    void Reset() {
        ASSERT(!is_executing);
        jit_state = {};
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
        if (cache->shared)
            PS4SetupJitState();
#endif
    }

    void HaltExecution(HaltReason hr) {
        Atomic::Or(&jit_state.halt_reason, static_cast<u32>(hr));
    }

    void ClearHalt(HaltReason hr) {
        Atomic::And(&jit_state.halt_reason, ~static_cast<u32>(hr));
    }

    u64 GetSP() const {
        return jit_state.sp;
    }

    void SetSP(u64 value) {
        jit_state.sp = value;
    }

    u64 GetPC() const {
        return jit_state.pc;
    }

    void SetPC(u64 value) {
        jit_state.pc = value;
    }

    u64 GetRegister(size_t index) const {
        if (index == 31)
            return GetSP();
        return jit_state.reg.at(index);
    }

    void SetRegister(size_t index, u64 value) {
        if (index == 31)
            return SetSP(value);
        jit_state.reg.at(index) = value;
    }

    std::array<u64, 31> GetRegisters() const {
        return jit_state.reg;
    }

    void SetRegisters(const std::array<u64, 31>& value) {
        jit_state.reg = value;
    }

    Vector GetVector(size_t index) const {
        return {jit_state.vec.at(index * 2), jit_state.vec.at(index * 2 + 1)};
    }

    void SetVector(size_t index, Vector value) {
        jit_state.vec.at(index * 2) = value[0];
        jit_state.vec.at(index * 2 + 1) = value[1];
    }

    std::array<Vector, 32> GetVectors() const {
        std::array<Vector, 32> ret;
        static_assert(sizeof(ret) == sizeof(jit_state.vec));
        std::memcpy(ret.data(), jit_state.vec.data(), sizeof(jit_state.vec));
        return ret;
    }

    void SetVectors(const std::array<Vector, 32>& value) {
        static_assert(sizeof(value) == sizeof(jit_state.vec));
        std::memcpy(jit_state.vec.data(), value.data(), sizeof(jit_state.vec));
    }

    u32 GetFpcr() const {
        return jit_state.GetFpcr();
    }

    void SetFpcr(u32 value) {
        jit_state.SetFpcr(value);
    }

    u32 GetFpsr() const {
        return jit_state.GetFpsr();
    }

    void SetFpsr(u32 value) {
        jit_state.SetFpsr(value);
    }

    u32 GetPstate() const {
        return jit_state.GetPstate();
    }

    void SetPstate(u32 value) {
        jit_state.SetPstate(value);
    }

    void ClearExclusiveState() {
        jit_state.exclusive_state = 0;
    }

    bool IsExecuting() const {
        return is_executing;
    }

    std::string Disassemble() const {
        const size_t size = reinterpret_cast<const char*>(block_of_code.getCurr()) - reinterpret_cast<const char*>(block_of_code.GetCodeBegin());
        auto const* p = reinterpret_cast<const char*>(block_of_code.GetCodeBegin());
        return Common::DisassembleX64(p, p + size);
    }

#if defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) && !defined(__OPENORBIS__)
    // 1.1.0 (agent AV) host tests only: look up / compile the block at the current PC, run nothing.
    const void* PS4TestCompile() {
        PerformRequestedCacheInvalidation(static_cast<HaltReason>(Atomic::Load(&jit_state.halt_reason)));
        if (cache->shared)
            PS4Online();
        return GetBlock(GetCurrentLocation());
    }
#endif

private:
    A64::TranslationOptions PS4TranslationOptions() const {
        A64::TranslationOptions options{conf.define_unpredictable_behaviour, conf.wall_clock_cntpct};
        // 1.1.0 jit-follow-b (common/ps4_codegen_flags.h): not with cycle counting (block lengths
        // set the tick granularity) nor with check_halt_on_memory_access (debugger; test reference).
        options.follow_unconditional_branches = CodegenFollowB() && !conf.enable_cycle_counting && !conf.check_halt_on_memory_access;
        return options;
    }

    static CodePtr GetCurrentBlockThunk(void* thisptr) {
        Jit::Impl* this_ = static_cast<Jit::Impl*>(thisptr);
        return this_->GetCurrentBlock();
    }

    IR::LocationDescriptor GetCurrentLocation() const {
        return IR::LocationDescriptor{jit_state.GetUniqueHash()};
    }

    CodePtr GetCurrentBlock() {
        return GetBlock(GetCurrentLocation());
    }

    CodePtr GetCurrentSingleStep() {
        return GetBlock(A64::LocationDescriptor{GetCurrentLocation()}.SetSingleStepping(true));
    }

    /// This Jit's code cache: its own, or (jit-shared-cache) the one of its process.
    std::shared_ptr<Cache> AcquireCache(Jit* jit) {
        RunCodeCallbacks rcb = GenRunCodeCallbacks(conf.callbacks, &GetCurrentBlockThunk, this, conf);
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
        if (PS4CanShare()) {
            static std::mutex registry_mutex;
            static std::vector<std::weak_ptr<Cache>> registry;
            std::scoped_lock lk{registry_mutex};
            std::erase_if(registry, [](const std::weak_ptr<Cache>& w) { return w.expired(); });
            for (const auto& w : registry) {
                auto c = w.lock();
                if (!c || !PS4Compatible(c->conf, conf))
                    continue;
                if (*reinterpret_cast<const void* const*>(conf.callbacks) != c->vtable)
                    continue;
                std::scoped_lock clk{c->mutex};
                c->block_of_code.PS4AddPerCoreArg(u64(conf.callbacks), u32(offsetof(A64JitState, ps4_callbacks)));
                c->block_of_code.PS4AddPerCoreArg(u64(this), u32(offsetof(A64JitState, ps4_lookup_arg)));
                PS4Trace("joined the shared code cache", conf.processor_id, *c);
                return c;
            }
            std::vector<std::pair<u64, u32>> percore{
                {u64(conf.callbacks), u32(offsetof(A64JitState, ps4_callbacks))},
                {u64(this), u32(offsetof(A64JitState, ps4_lookup_arg))},
            };
            auto c = std::make_shared<Cache>(conf, std::move(rcb), JitStateInfo{jit_state}, jit, true, std::move(percore));
            c->vtable = *reinterpret_cast<const void* const*>(conf.callbacks);
            c->emitter.ps4_shared_mutex = &c->mutex;
            c->emitter.ps4_fault_forget = &Impl::PS4FaultForget; // 1.1.0 jit-stale-fault (used if the flag is on)
            c->emitter.ps4_ring = true;
            PS4InitShared(*c);
            registry.push_back(c);
            return c;
        }
#endif
        return std::make_shared<Cache>(conf, std::move(rcb), JitStateInfo{jit_state}, jit, false, std::vector<std::pair<u64, u32>>{});
    }

    CodePtr GetBlock(IR::LocationDescriptor descriptor) {
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
        if (cache->shared)
            return PS4SharedGetBlock(descriptor);
        // jit-xcore: drop copies of blocks other cores marked no-fastmem (between blocks: safe).
        if (emitter.PS4DrainSharedMarks())
            jit_state.ResetRSB();
#endif
        if (auto block = emitter.GetBasicBlock(descriptor))
            return block->entrypoint;
#ifdef __OPENORBIS__
        const unsigned long long compile_start = __rdtsc();
#endif

        constexpr size_t MINIMUM_REMAINING_CODESIZE = 1 * 1024 * 1024;
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
        // Ring cache (default; jit-no-cache-ring turns it off): the current segment is full - reuse the next one (its blocks are dropped).
        if (cache->ps4_ring_segments != 0 &&
            std::bit_cast<std::uintptr_t>(PS4SegmentEnd(cache->ps4_ring_segment)) - std::bit_cast<std::uintptr_t>(block_of_code.getCurr()) <
                MINIMUM_REMAINING_CODESIZE) {
            PS4NextSegment();
        }
#endif
        if (block_of_code.SpaceRemaining() < MINIMUM_REMAINING_CODESIZE) {
#ifdef __OPENORBIS__
            // A full code cache: everything gets recompiled (a hitch) - worth knowing how often.
            if (ps4_jit_cache_full)
                ps4_jit_cache_full(conf.processor_id, conf.code_cache_size);
#else
            if (std::getenv("EDEN_CODE_CACHE_MB"))
                std::fprintf(stderr, "JIT CACHE FULL core %u\n", unsigned(conf.processor_id));
#endif
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
            PS4CycleStats("cleared");
#endif
            // Immediately evacuate cache
            invalidate_entire_cache = true;
            PerformRequestedCacheInvalidation(HaltReason::CacheInvalidation);
        }
        block_of_code.EnsureMemoryCommitted(MINIMUM_REMAINING_CODESIZE);

        // JIT Compile
        const auto get_code = [this](u64 vaddr) { return conf.callbacks->MemoryReadCode(vaddr); };
        // LocationDescriptor ctor() does important ops (like tflags) do not skip
        auto const arch_descriptor = A64::LocationDescriptor{descriptor};
        const PS4JitHeapScope ps4_heap_scope; // 1.1.0 jit-arena: until the block is emitted
        ir_block.Reset(arch_descriptor);
        A64::Translate(ir_block, arch_descriptor, get_code, PS4TranslationOptions());
        Optimization::Optimize(ir_block, conf, polyfill_options);
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
        const auto bdesc = emitter.Emit(ir_block);
        PS4NoteCompile(descriptor, bdesc.size);
        PS4TestBlockHook(descriptor, bdesc);
#ifdef __OPENORBIS__
        if (ps4_jit_compile_stat)
            ps4_jit_compile_stat(__rdtsc() - compile_start);
#endif
        return bdesc.entrypoint;
#else
        return emitter.Emit(ir_block).entrypoint;
#endif
    }

#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
    // 0.3.0 (agent N): code cache statistics and the ring cache.
    //
    // Statistics (always on, one boot-trace line per cache cycle - a full cache, or with the ring a
    // full turn): how many blocks were compiled, how much of the cache ended up as dead code (copies
    // thrown away by InvalidateBasicBlocks: fault recompiles, jit-xcore, guest cache maintenance),
    // and how many of the blocks had been compiled in the previous cycle too (a 1 Mi-bit filter per
    // cycle, ~8% false positives at 80k blocks). A high share means the cache is too small for the
    // game's code: the same blocks are compiled again every cycle.
    //
    // Ring (default since 0.3.0-dev4 for A64 caches of 32 MiB and more; /data/switch-emu/jit-no-cache-ring
    // turns it off - dev3 TotK: with 64 MiB caches ~10-12 instead of 0-6 fps): the code area after
    // the prelude is split into 4 segments, filled in turn. When the current one is full, the
    // next one is emptied (A64EmitX64::PS4EvictCodeRange) and reused, instead of clearing the whole
    // cache: the most recently compiled 3/4 of the code always stays, and there is no burst of
    // recompiles of everything after a clear.

    static void PS4BootTrace(const char* line) {
#ifdef __OPENORBIS__
        if (ps4_boot_trace)
            ps4_boot_trace(line);
#else
        if (std::getenv("EDEN_JIT_CACHE_LOG"))
            std::fprintf(stderr, "%s\n", line);
#endif
    }

    void PS4InitStats(Cache& c) {
        c.ps4_filter_cur.assign(Cache::ps4_filter_words, 0);
        c.ps4_filter_prev.assign(Cache::ps4_filter_words, 0);
        c.ps4_cycle_start = std::chrono::steady_clock::now();
    }

    void PS4InitCache() {
        Cache& c = *cache;
        PS4InitStats(c);
        constexpr size_t min_ring_cache = 32 * 1024 * 1024;
        if (conf.code_cache_size >= min_ring_cache && !Backend::X64::PS4Fastmem::Flag("jit-no-cache-ring")) {
            c.ps4_ring_begin = block_of_code.GetCodeBegin();
            c.ps4_ring_end = std::bit_cast<CodePtr>(std::bit_cast<std::uintptr_t>(block_of_code.getCode()) + block_of_code.GetTotalCodeSize());
            c.ps4_ring_segments = 4;
            c.ps4_ring_segment = 0;
            emitter.ps4_ring = true;
#ifdef __OPENORBIS__
            if (ps4_boot_trace) {
                char line[160];
                std::snprintf(line, sizeof(line), "jit: core %u code cache %u MiB as a ring of %zu segments (default; jit-no-cache-ring: cleared whole)",
                              unsigned(conf.processor_id), unsigned(conf.code_cache_size >> 20), c.ps4_ring_segments);
                ps4_boot_trace(line);
            }
#endif
        }
    }

    CodePtr PS4SegmentBegin(size_t i) const {
        const Cache& c = *cache;
        const std::uintptr_t b = std::bit_cast<std::uintptr_t>(c.ps4_ring_begin);
        const std::uintptr_t span = (std::bit_cast<std::uintptr_t>(c.ps4_ring_end) - b) / c.ps4_ring_segments & ~std::uintptr_t(4095);
        return std::bit_cast<CodePtr>(b + i * span);
    }
    CodePtr PS4SegmentEnd(size_t i) const {
        return i + 1 == cache->ps4_ring_segments ? cache->ps4_ring_end : PS4SegmentBegin(i + 1);
    }

    void PS4NextSegment() {
        Cache& c = *cache;
        c.ps4_ring_segment = (c.ps4_ring_segment + 1) % c.ps4_ring_segments;
        if (c.ps4_ring_segment == 0)
            PS4CycleStats("ring turned");
        c.ps4_cycle_evicted += emitter.PS4EvictCodeRange(PS4SegmentBegin(c.ps4_ring_segment), PS4SegmentEnd(c.ps4_ring_segment));
        c.ps4_ring_evictions++;
        jit_state.ResetRSB();
        block_of_code.SetCodePtr(PS4SegmentBegin(c.ps4_ring_segment));
    }

    void PS4NoteCompile(IR::LocationDescriptor descriptor, size_t size) {
        Cache& c = *cache;
        c.ps4_cycle_blocks++;
        c.ps4_cycle_bytes += size;
        const u64 h = (descriptor.Value() * 0x9E3779B97F4A7C15ull) >> 44; // 20 bits
        const u64 bit = u64(1) << (h & 63);
        if (c.ps4_filter_prev[h >> 6] & bit)
            c.ps4_cycle_seen++;
        c.ps4_filter_cur[h >> 6] |= bit;
        if (c.shared)
            c.cycle_core_blocks[conf.processor_id & 3]++;
    }

#if defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) && !defined(__OPENORBIS__)
    // 1.1.0 (agent AV) host tests only: every emitted block (tests/A64/ps4_compile_bench.cpp).
    static void PS4TestBlockHook(IR::LocationDescriptor descriptor, const EmitX64::BlockDescriptor& bdesc) {
        if (dynarmic_ps4_av_block_hook)
            dynarmic_ps4_av_block_hook(descriptor.Value(), reinterpret_cast<const void*>(bdesc.entrypoint), bdesc.size);
    }
#else
    static void PS4TestBlockHook(IR::LocationDescriptor, const EmitX64::BlockDescriptor&) {}
#endif

    /// One cache cycle is over (`what`: the cache was cleared, or the ring went round once).
    void PS4CycleStats(const char* what) {
        Cache& c = *cache;
        c.ps4_cycles++;
        const auto now = std::chrono::steady_clock::now();
        const double secs = std::chrono::duration<double>(now - c.ps4_cycle_start).count();
        const u64 dead_blocks = emitter.ps4_dead_blocks - c.ps4_cycle_dead_blocks;
        const u64 dead_bytes = emitter.ps4_dead_bytes - c.ps4_cycle_dead_bytes;
        char who[48];
        if (c.shared)
            std::snprintf(who, sizeof(who), "shared");
        else
            std::snprintf(who, sizeof(who), "core %u", unsigned(conf.processor_id));
        char line[768];
        int n = std::snprintf(line, sizeof(line),
                      "jit: %s cache %s (%llu): %llu blocks compiled in %.1f s, %llu MiB (avg %llu B); "
                      "%llu blocks / %llu MiB of it dead (thrown away to recompile, %.0f%%); %.0f%% of the blocks "
                      "were compiled in the previous cycle too",
                      who, what, (unsigned long long)c.ps4_cycles, (unsigned long long)c.ps4_cycle_blocks, secs,
                      (unsigned long long)(c.ps4_cycle_bytes >> 20), (unsigned long long)(c.ps4_cycle_blocks ? c.ps4_cycle_bytes / c.ps4_cycle_blocks : 0),
                      (unsigned long long)dead_blocks, (unsigned long long)(dead_bytes >> 20),
                      c.ps4_cycle_bytes ? 100.0 * double(dead_bytes) / double(c.ps4_cycle_bytes) : 0.0,
                      c.ps4_cycle_blocks ? 100.0 * double(c.ps4_cycle_seen) / double(c.ps4_cycle_blocks) : 0.0);
        if (c.ps4_ring_segments != 0 && n > 0 && size_t(n) < sizeof(line))
            n += std::snprintf(line + n, sizeof(line) - size_t(n), "; ring: %llu live blocks evicted in %zu segment reuses",
                               (unsigned long long)c.ps4_cycle_evicted, c.ps4_ring_evictions);
        if (c.shared && n > 0 && size_t(n) < sizeof(line))
            n += std::snprintf(line + n, sizeof(line) - size_t(n), "; compiled by cores 0-3: %llu/%llu/%llu/%llu; %llu reuses waited for a core (%llu ms); %llu switches forced by the site budget",
                          (unsigned long long)c.cycle_core_blocks[0], (unsigned long long)c.cycle_core_blocks[1],
                          (unsigned long long)c.cycle_core_blocks[2], (unsigned long long)c.cycle_core_blocks[3],
                          (unsigned long long)c.cycle_waits, (unsigned long long)(c.cycle_wait_us / 1000), (unsigned long long)c.cycle_forced);
        // 0.4.0: the emitter's per-code tables live on the app heap, ~1 KB per block - watch they stay bounded.
        if (n > 0 && size_t(n) < sizeof(line)) {
            const auto mib = [](size_t slots, size_t entry) { return (unsigned long long)((slots * (entry + 1)) >> 20); };
            std::snprintf(line + n, sizeof(line) - size_t(n),
                          "; tables: fastmem sites %zu (%llu MiB), link targets %zu (%llu MiB), blocks %zu (%llu MiB)",
                          emitter.fastmem_patch_info.size(), mib(emitter.fastmem_patch_info.bucket_count(), sizeof(std::pair<u64, A64EmitX64::FastmemPatchInfo>)),
                          emitter.patch_information.size(), mib(emitter.patch_information.bucket_count(), sizeof(std::pair<IR::LocationDescriptor, EmitX64::PatchInformation>)),
                          emitter.block_descriptors.size(), mib(emitter.block_descriptors.bucket_count(), 2 * sizeof(std::pair<IR::LocationDescriptor, EmitX64::BlockDescriptor>)));
        }
        PS4BootTrace(line);
        c.ps4_filter_prev.swap(c.ps4_filter_cur);
        std::fill(c.ps4_filter_cur.begin(), c.ps4_filter_cur.end(), 0);
        c.ps4_cycle_blocks = c.ps4_cycle_bytes = c.ps4_cycle_seen = c.ps4_cycle_evicted = 0;
        c.ps4_ring_evictions = 0;
        c.cycle_core_blocks.fill(0);
        c.cycle_waits = c.cycle_wait_us = c.cycle_forced = 0;
        c.ps4_cycle_dead_blocks = emitter.ps4_dead_blocks;
        c.ps4_cycle_dead_bytes = emitter.ps4_dead_bytes;
        c.ps4_cycle_start = now;
    }

    // ---- 0.4.0 (agent P): the code cache shared by the cores of a process (jit-shared-cache) ----
    //
    // Per core: the state register's ps4_* fields (what shared code loads instead of embedding), a
    // lookup map in front of the shared block table, its own fast dispatch table and RSB - all kept
    // in step with the shared table by draining the emitter's invalidation log at quiescent points
    // (the block lookup, and entering Run/Step). See research/shared-cache-0.4.0.md.

    static constexpr size_t ps4_shared_segments = 5;
    ::Common::unordered_map<u64, CodePtr> ps4_local;
    std::vector<A64EmitX64::FastDispatchEntry> ps4_fdt;
    std::atomic<u64> ps4_cursor{0};     ///< invalidation log position drained up to
    std::atomic<bool> ps4_online{false}; ///< inside Run/Step (may be in JIT code)

    /// Whether this Jit may use a shared cache: asked for, and nothing per core it can't redirect.
    bool PS4CanShare() const {
        if (!conf.ps4_shared_code_cache || conf.enable_cycle_counting || conf.callbacks == nullptr)
            return false;
        if (conf.global_monitor && !conf.HasOptimization(OptimizationFlag::Unsafe_IgnoreGlobalMonitor))
            return false; // EmitExclusiveTestAndClear skips "this" core by its id
        if (conf.code_cache_size < 32 * 1024 * 1024)
            return false;
        // Every callback's `this` must be the callbacks pointer itself (Itanium adjustment 0), which
        // is what the per-core argument redirection recognises.
        return Devirtualize<&A64::UserCallbacks::MemoryRead8>(conf.callbacks).Arg() == u64(conf.callbacks) &&
               Devirtualize<&A64::UserCallbacks::CallSVC>(conf.callbacks).Arg() == u64(conf.callbacks);
    }

    /// Everything the emitted code depends on, except the per-core values, is the same.
    static bool PS4Compatible(const UserConfig& a, const UserConfig& b) {
        return a.page_table == b.page_table && a.fastmem_pointer == b.fastmem_pointer && a.global_monitor == b.global_monitor
            && a.optimizations == b.optimizations && a.unsafe_optimizations == b.unsafe_optimizations
            && a.page_table_address_space_bits == b.page_table_address_space_bits
            && a.page_table_pointer_mask == b.page_table_pointer_mask && a.page_table_log2_stride == b.page_table_log2_stride
            && a.page_table_marked_bit == b.page_table_marked_bit && a.page_table_sign_extension == b.page_table_sign_extension
            && a.silently_mirror_page_table == b.silently_mirror_page_table && a.absolute_offset_page_table == b.absolute_offset_page_table
            && a.detect_misaligned_access_via_page_table == b.detect_misaligned_access_via_page_table
            && a.only_detect_misalignment_via_page_table_on_page_boundary == b.only_detect_misalignment_via_page_table_on_page_boundary
            && a.fastmem_address_space_bits == b.fastmem_address_space_bits && a.silently_mirror_fastmem == b.silently_mirror_fastmem
            && a.fastmem_exclusive_access == b.fastmem_exclusive_access
            && a.recompile_on_fastmem_failure == b.recompile_on_fastmem_failure
            && a.recompile_on_exclusive_fastmem_failure == b.recompile_on_exclusive_fastmem_failure
            && a.define_unpredictable_behaviour == b.define_unpredictable_behaviour && a.wall_clock_cntpct == b.wall_clock_cntpct
            && a.check_halt_on_memory_access == b.check_halt_on_memory_access && a.enable_cycle_counting == b.enable_cycle_counting
            && a.trace_blocks == b.trace_blocks && a.hook_data_cache_operations == b.hook_data_cache_operations
            && a.hook_isb == b.hook_isb && a.hook_hint_instructions == b.hook_hint_instructions
            && a.dczid_el0 == b.dczid_el0 && a.ctr_el0 == b.ctr_el0 && a.cntfrq_el0 == b.cntfrq_el0
            && (a.tpidr_el0 == nullptr) == (b.tpidr_el0 == nullptr) && (a.tpidrro_el0 == nullptr) == (b.tpidrro_el0 == nullptr)
            && a.very_verbose_debugging_output == b.very_verbose_debugging_output;
    }

    static void PS4Trace(const char* what, unsigned core, const Cache& c) {
        char line[192];
        std::snprintf(line, sizeof(line), "jit: core %u %s (%u MiB, ring of %zu segments; jit-shared-cache)",
                      core, what, unsigned(c.conf.code_cache_size >> 20), c.ps4_ring_segments);
        PS4BootTrace(line);
    }

    void PS4InitShared(Cache& c) {
        PS4InitStats(c);
        c.ps4_ring_begin = c.block_of_code.GetCodeBegin();
        c.ps4_ring_end = std::bit_cast<CodePtr>(std::bit_cast<std::uintptr_t>(c.block_of_code.getCode()) + c.block_of_code.GetTotalCodeSize());
        c.ps4_ring_segments = ps4_shared_segments;
        c.ps4_ring_segment = 0;
        c.segment_start = c.ps4_ring_begin;
#ifndef __OPENORBIS__
        if (const char* b = std::getenv("EDEN_JIT_SITE_BUDGET"))
            c.site_budget = size_t(std::strtoull(b, nullptr, 10));
#endif
        PS4Trace("created the shared code cache", conf.processor_id, c);
    }

    void PS4SetupJitState() {
        jit_state.ps4_callbacks = u64(conf.callbacks);
        jit_state.ps4_lookup_arg = u64(this);
        jit_state.ps4_fdt = u64(ps4_fdt.data());
        jit_state.ps4_conf = u64(&conf);
        jit_state.ps4_tpidr = u64(conf.tpidr_el0);
        jit_state.ps4_tpidrro = u64(conf.tpidrro_el0);
        if (conf.global_monitor) {
            jit_state.ps4_excl_addr = std::bit_cast<u64>(GetExclusiveMonitorAddressPointer(conf.global_monitor, conf.processor_id));
            jit_state.ps4_excl_value = std::bit_cast<u64>(GetExclusiveMonitorValuePointer(conf.global_monitor, conf.processor_id));
        }
    }

    __attribute__((target("sse4.2"))) static u64 PS4Crc32(u64 crc, u64 value) {
        return __builtin_ia32_crc32di(crc, value);
    }

    /// The fast dispatch entry the dispatcher uses for `descriptor` (A64EmitX64::GenTerminalHandlers).
    A64EmitX64::FastDispatchEntry& PS4FdtEntry(u64 descriptor) {
        const u64 base = u64(ps4_fdt.data());
        const u64 hash = block_of_code.HasHostFeature(HostFeature::SSE42) ? PS4Crc32(descriptor, base) : descriptor;
        return *std::bit_cast<A64EmitX64::FastDispatchEntry*>(base + (u32(hash) & A64EmitX64::fast_dispatch_table_mask));
    }

    /// Applies what was dropped from the shared table since the last call to this core's lookup
    /// map, fast dispatch table and RSB. Only on this core's thread, outside JIT code.
    void PS4Drain() {
        const u64 end = emitter.ps4_log_end.load(std::memory_order_acquire);
        const u64 cur = ps4_cursor.load(std::memory_order_relaxed);
        if (end == cur)
            return;
        constexpr u64 cap = A64EmitX64::ps4_log_capacity;
        constexpr u64 fdt_flush_above = 4096; // entries: then the whole table at once
        bool full = end - cur > cap;
        if (!full) {
            const bool fdt_each = !ps4_fdt.empty() && end - cur <= fdt_flush_above;
            for (u64 p = cur; p != end; p++) {
                const u64 d = emitter.ps4_log[p & (cap - 1)].load(std::memory_order_relaxed);
                ps4_local.erase(d);
                if (fdt_each)
                    PS4FdtEntry(d) = {};
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            if (emitter.ps4_log_reserve.load(std::memory_order_relaxed) - cur > cap)
                full = true; // overtaken while reading
            else if (!fdt_each)
                std::fill(ps4_fdt.begin(), ps4_fdt.end(), A64EmitX64::FastDispatchEntry{});
        }
        if (full) {
            ps4_local.clear();
            std::fill(ps4_fdt.begin(), ps4_fdt.end(), A64EmitX64::FastDispatchEntry{});
        }
        jit_state.ResetRSB();
        ps4_cursor.store(end, std::memory_order_release);
    }

    void PS4Online() {
        ps4_online.store(true, std::memory_order_seq_cst);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        PS4Drain();
    }

    void PS4Offline() {
        ps4_online.store(false, std::memory_order_release);
    }

    /// 1.1.0 (agent AU) jit-stale-fault: from the fault handler (EmitX64::ps4_fault_forget), on the
    /// thread of the core that faulted in block `descriptor`: clear this core's fast dispatch slot
    /// for it and its RSB, so its next dispatch of the block goes through the lookup (PS4Drain, then
    /// the current copy or a compile) instead of straight back into the copy that faulted. Only this
    /// core's own tables, which only this thread uses; the log cursor is NOT advanced (the core may
    /// still be inside the old copy - segment reuse must keep waiting for it).
    static bool PS4FaultForget(const void* emitter, u64 descriptor) {
        Impl* const impl = static_cast<Impl*>(t_ps4_running_impl);
        if (impl == nullptr || static_cast<const void*>(&impl->emitter) != emitter)
            return false;
        if (!impl->ps4_fdt.empty())
            impl->PS4FdtEntry(descriptor) = {};
        impl->jit_state.ResetRSB();
        return true;
    }

    /// Under the lock: no other core can still hold anything dropped before log position `pos`.
    bool PS4OthersDrained(u64 pos) {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for (const Cache::Member& m : cache->members) {
            if (m.impl == this || !m.impl->ps4_online.load(std::memory_order_seq_cst))
                continue;
            if (m.impl->ps4_cursor.load(std::memory_order_acquire) < pos)
                return false;
        }
        return true;
    }

    /// Without the lock: waits until every other online core drained past `pos`, sending the ones that
    /// lag out of JIT code (Run returns with CacheInvalidation; Eden runs them again).
    void PS4WaitDrained(u64 pos) {
        const auto start = std::chrono::steady_clock::now();
        auto next_halt = start;
        bool logged = false;
        for (;;) {
            PS4Drain();
            {
                std::scoped_lock lk{cache->mutex};
                if (PS4OthersDrained(pos)) {
                    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
                    cache->cycle_waits++;
                    cache->cycle_wait_us += u64(us);
                    return;
                }
                if (std::chrono::steady_clock::now() >= next_halt) {
                    // (again every 50 ms, in case a halt was consumed before the core got to it)
                    for (const Cache::Member& m : cache->members) {
                        if (m.impl != this && m.impl->ps4_online.load() && m.impl->ps4_cursor.load() < pos)
                            m.impl->HaltExecution(HaltReason::CacheInvalidation);
                    }
                    next_halt = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
                }
            }
            const auto waited = std::chrono::steady_clock::now() - start;
            if (waited < std::chrono::milliseconds(1))
                std::this_thread::yield();
            else
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            if (!logged && waited > std::chrono::seconds(2)) {
                logged = true;
                char line[128];
                std::snprintf(line, sizeof(line), "jit: core %u waits > 2 s for another core to leave a code segment (shared cache)",
                              unsigned(conf.processor_id));
                PS4BootTrace(line);
            }
        }
    }

    /// Under the lock: room for one more block. False (with `*wait_pos`) when the next segment can't be
    /// reused yet because another core may still be in it.
    bool PS4SharedMakeRoom(u64* wait_pos) {
        Cache& c = *cache;
        constexpr size_t MINIMUM_REMAINING_CODESIZE = 1 * 1024 * 1024;
        // The fastmem site table is the biggest app-heap user (64 bytes a site, a few sites a block)
        // and boost's flat map doubles: past the budget the ring moves on early (each move
        // prunes a segment's sites) instead of letting it grow to a 2^18-group table (~256 MiB in
        // one allocation). At most one forced move per 256 KiB of new code.
        const std::uintptr_t used = std::bit_cast<std::uintptr_t>(block_of_code.getCurr()) - std::bit_cast<std::uintptr_t>(c.segment_start);
        const bool over_budget = emitter.fastmem_patch_info.size() >= c.site_budget && used >= 256 * 1024;
        if (!over_budget &&
            std::bit_cast<std::uintptr_t>(PS4SegmentEnd(c.ps4_ring_segment)) - std::bit_cast<std::uintptr_t>(block_of_code.getCurr()) >=
                MINIMUM_REMAINING_CODESIZE)
            return true;
        const size_t n = (c.ps4_ring_segment + 1) % c.ps4_ring_segments;
        if (!PS4OthersDrained(c.retire_pos[n])) {
            *wait_pos = c.retire_pos[n];
            return false;
        }
        // Segment n was retired a whole segment ago and no core can be in it: reuse it.
        emitter.PS4PruneCodeRange(PS4SegmentBegin(n), PS4SegmentEnd(n));
        c.ps4_ring_segment = n;
        if (over_budget)
            c.cycle_forced++;
        if (n == 0)
            PS4CycleStats("ring turned");
        block_of_code.SetCodePtr(PS4SegmentBegin(n));
        c.segment_start = PS4SegmentBegin(n);
        // Retire the one after it: its blocks leave the table now, its code stays until it is reused.
        const size_t m = (n + 1) % c.ps4_ring_segments;
        c.ps4_cycle_evicted += emitter.PS4RetireCodeRange(PS4SegmentBegin(m), PS4SegmentEnd(m));
        c.retire_pos[m] = emitter.ps4_log_end.load(std::memory_order_relaxed);
        c.ps4_ring_evictions++;
        return true;
    }

    CodePtr PS4SharedCompile(IR::LocationDescriptor descriptor) {
        Cache& c = *cache;
        const PS4JitHeapScope ps4_heap_scope; // 1.1.0 jit-arena
        for (;;) {
#ifdef __OPENORBIS__
            const unsigned long long compile_start = __rdtsc();
#endif
            const u64 gen = c.range_gen.load(std::memory_order_acquire);
            // Translate and optimize without the lock (in parallel with the other cores).
            const auto get_code = [this](u64 vaddr) { return conf.callbacks->MemoryReadCode(vaddr); };
            auto const arch_descriptor = A64::LocationDescriptor{descriptor};
            ir_block.Reset(arch_descriptor);
            A64::Translate(ir_block, arch_descriptor, get_code, PS4TranslationOptions());
            Optimization::Optimize(ir_block, conf, polyfill_options);

            std::unique_lock lk{c.mutex};
            bool retranslate = false;
            for (;;) {
                if (auto block = emitter.GetBasicBlock(descriptor))
                    return block->entrypoint; // another core compiled it meanwhile
                if (c.range_gen.load(std::memory_order_relaxed) != gen) {
                    retranslate = true; // guest code invalidated since it was read
                    break;
                }
                u64 wait_pos = 0;
                if (PS4SharedMakeRoom(&wait_pos))
                    break;
                lk.unlock();
                PS4WaitDrained(wait_pos);
                lk.lock();
            }
            if (retranslate)
                continue;
            block_of_code.EnsureMemoryCommitted(1 * 1024 * 1024);
            emitter.conf.callbacks = conf.callbacks; // Devirtualize reads the vtable through it
            const auto bdesc = emitter.Emit(ir_block);
            PS4NoteCompile(descriptor, bdesc.size);
            PS4TestBlockHook(descriptor, bdesc);
#ifdef __OPENORBIS__
            if (ps4_jit_compile_stat)
                ps4_jit_compile_stat(__rdtsc() - compile_start);
#endif
            return bdesc.entrypoint;
        }
    }

    CodePtr PS4SharedGetBlock(IR::LocationDescriptor descriptor) {
        PS4Drain();
        if (const auto it = ps4_local.find(descriptor.Value()); it != ps4_local.end())
            return it->second;
        CodePtr result = nullptr;
        {
            std::scoped_lock lk{cache->mutex};
            if (auto block = emitter.GetBasicBlock(descriptor))
                result = block->entrypoint;
        }
        if (!result)
            result = PS4SharedCompile(descriptor);
        // Into the local map before draining: anything that dropped this block since it was looked
        // up is in the log past our cursor, and the drain takes it out again.
        ps4_local[descriptor.Value()] = result;
        PS4Drain();
        return result;
    }

    /// Shared cache: guest code changed (or IC IALLU) - drop the blocks from the shared table.
    void PS4SharedInvalidate() {
        {
            std::scoped_lock lk{cache->mutex};
            if (invalidate_entire_cache) {
                ::Common::unordered_set<IR::LocationDescriptor> all;
                for (const auto& [location, desc] : emitter.block_descriptors)
                    all.insert(location);
                emitter.InvalidateBasicBlocks(all);
            } else {
                emitter.InvalidateCacheRanges(invalid_cache_ranges);
            }
            cache->range_gen.fetch_add(1, std::memory_order_release);
        }
        PS4Drain();
    }
#endif

    void PerformRequestedCacheInvalidation(HaltReason hr) {
        if (Has(hr, HaltReason::CacheInvalidation)) {
            std::unique_lock lock{invalidation_mutex};

            ClearHalt(HaltReason::CacheInvalidation);

            if (!invalidate_entire_cache && invalid_cache_ranges.empty()) {
                return;
            }

            jit_state.ResetRSB();
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
            if (cache->shared) {
                PS4SharedInvalidate();
            } else
#endif
            if (invalidate_entire_cache) {
                block_of_code.ClearCache();
                emitter.ClearCache();
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
                cache->ps4_ring_segment = 0; // the ring starts again at the first segment
#endif
            } else {
                emitter.InvalidateCacheRanges(invalid_cache_ranges);
            }
            invalid_cache_ranges.clear();
            invalidate_entire_cache = false;
        }
    }

    IR::Block ir_block = {LocationDescriptor(0, FP::FPCR(0), false)};
    const UserConfig conf;
    A64JitState jit_state;
    std::shared_ptr<Cache> cache;
    BlockOfCode& block_of_code;
    A64EmitX64& emitter;
    Optimization::PolyfillOptions& polyfill_options;
    bool is_executing = false;
    bool invalidate_entire_cache = false;
    boost::icl::interval_set<u64> invalid_cache_ranges;
    std::mutex invalidation_mutex;
};

Jit::Jit(UserConfig conf)
        : impl(std::make_unique<Jit::Impl>(this, conf)) {}

Jit::~Jit() = default;

HaltReason Jit::Run() {
    return impl->Run();
}

HaltReason Jit::Step() {
    return impl->Step();
}

void Jit::ClearCache() {
    impl->ClearCache();
}

void Jit::InvalidateCacheRange(u64 start_address, size_t length) {
    impl->InvalidateCacheRange(start_address, length);
}

void Jit::Reset() {
    impl->Reset();
}

void Jit::HaltExecution(HaltReason hr) {
    impl->HaltExecution(hr);
}

void Jit::ClearHalt(HaltReason hr) {
    impl->ClearHalt(hr);
}

u64 Jit::GetSP() const {
    return impl->GetSP();
}

void Jit::SetSP(u64 value) {
    impl->SetSP(value);
}

u64 Jit::GetPC() const {
    return impl->GetPC();
}

void Jit::SetPC(u64 value) {
    impl->SetPC(value);
}

u64 Jit::GetRegister(size_t index) const {
    return impl->GetRegister(index);
}

void Jit::SetRegister(size_t index, u64 value) {
    impl->SetRegister(index, value);
}

std::array<u64, 31> Jit::GetRegisters() const {
    return impl->GetRegisters();
}

void Jit::SetRegisters(const std::array<u64, 31>& value) {
    impl->SetRegisters(value);
}

Vector Jit::GetVector(size_t index) const {
    return impl->GetVector(index);
}

void Jit::SetVector(size_t index, Vector value) {
    impl->SetVector(index, value);
}

std::array<Vector, 32> Jit::GetVectors() const {
    return impl->GetVectors();
}

void Jit::SetVectors(const std::array<Vector, 32>& value) {
    impl->SetVectors(value);
}

u32 Jit::GetFpcr() const {
    return impl->GetFpcr();
}

void Jit::SetFpcr(u32 value) {
    impl->SetFpcr(value);
}

u32 Jit::GetFpsr() const {
    return impl->GetFpsr();
}

void Jit::SetFpsr(u32 value) {
    impl->SetFpsr(value);
}

u32 Jit::GetPstate() const {
    return impl->GetPstate();
}

void Jit::SetPstate(u32 value) {
    impl->SetPstate(value);
}

void Jit::ClearExclusiveState() {
    impl->ClearExclusiveState();
}

bool Jit::IsExecuting() const {
    return impl->IsExecuting();
}

std::string Jit::Disassemble() const {
    return impl->Disassemble();
}

#if defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) && !defined(__OPENORBIS__)
const void* Jit::PS4TestCompile() {
    return impl->PS4TestCompile();
}
#endif

}  // namespace Dynarmic::A64
