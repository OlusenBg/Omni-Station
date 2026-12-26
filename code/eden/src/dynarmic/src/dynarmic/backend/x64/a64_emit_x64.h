// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <map>
#include <optional>
#include <tuple>
#include <vector>
#include "common/container/unordered_map.h"
#include "common/container/unordered_set.h"
#include <boost/container/static_vector.hpp>

#include "dynarmic/backend/block_range_information.h"
#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/emit_x64.h"
#include "dynarmic/backend/x64/ps4_fastmem_share.h"
#include "dynarmic/backend/x64/reg_alloc.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::Backend::X64 {

struct A64EmitContext final : public EmitContext {
    A64EmitContext(const A64::UserConfig& conf, RegAlloc& reg_alloc, IR::Block& block, boost::container::stable_vector<Xbyak::Label>& shared_labels);

    A64::LocationDescriptor Location() const;
    bool IsSingleStep() const;
    FP::FPCR FPCR(bool fpcr_controlled = true) const override;

    bool HasOptimization(OptimizationFlag flag) const override {
        return conf.HasOptimization(flag);
    }

    const A64::UserConfig& conf;
};

class A64EmitX64 final : public EmitX64 {
public:
    /// `ps4_shared_cache` (0.4.0, PS4 jit-shared-cache): the code is shared by the cores of a process
    /// (a64_interface.cpp); per-core values are loaded through the state register.
    A64EmitX64(BlockOfCode& code, A64::UserConfig conf, A64::Jit* jit_interface, bool ps4_shared_cache = false);
    ~A64EmitX64() override;

    /// Emit host machine code for a basic block with intermediate representation `block`.
    /// @note block is modified.
    BlockDescriptor Emit(IR::Block& block) noexcept;

    void ClearCache() override;

    void InvalidateCacheRanges(const boost::icl::interval_set<u64>& ranges);

//protected:
    struct FastDispatchEntry {
        u64 location_descriptor = 0xFFFF'FFFF'FFFF'FFFFull;
        const void* code_ptr = nullptr;
    };
    static_assert(sizeof(FastDispatchEntry) == 0x10);
#ifdef __OPENORBIS__
    // PS4: upstream dynarmic's 64K entries (1 MiB per core) instead of 16 MiB per core. The hot
    // entries take the same cache lines either way, but spread over 16 MiB they touch 16x the
    // pages (TLB misses on Jaguar) and the four tables cost 60 MiB of the console's memory.
    // (0x100 entries was too small: every lookup missed - measured slower.)
    static constexpr u64 fast_dispatch_table_mask = 0xFFFF0;
    static constexpr size_t fast_dispatch_table_size = 0x10000;
#else
    static constexpr u64 fast_dispatch_table_mask = 0xFFFFF0;
    static constexpr size_t fast_dispatch_table_size = 0x100000;
#endif

    void ClearFastDispatchTable();
    void GenMemory128Accessors();
    void GenFastmemFallbacks();
    void GenTerminalHandlers();

    // Microinstruction emitters
    void EmitPushRSB(EmitContext& ctx, IR::Inst* inst);
#define OPCODE(...)
#define A32OPC(...)
#define A64OPC(name, type, ...) void EmitA64##name(A64EmitContext& ctx, IR::Inst* inst);
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC

    // Helpers
    std::string LocationDescriptorToFriendlyName(const IR::LocationDescriptor&) const override;

    // Fastmem information
    using DoNotFastmemMarker = std::tuple<IR::LocationDescriptor, unsigned>;
    struct FastmemPatchInfo {
        u64 resume_rip;
        u64 callback;
        DoNotFastmemMarker marker;
        bool recompile;
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4Fastmem (host builds: tests)
        // 0.1.9 (jit-sitepatch): plain loads/stores only; ps4_len 0 = not patchable.
        // (0.4.0: the two small fields first, into the padding after `recompile` - 56 bytes, not 64.)
        u8 ps4_len = 0;    ///< bytes of the access at the site (up to the code after it)
        bool ps4_patched = false;
        bool ps4_sp = false;  ///< 1.1.0 jit-sp-pagetable: the address is SP + imm (in the padding)
        u32 ps4_base = 0;  ///< 1.1.0 jit-base-mark: IR name of the address's base value (0: none); in the padding
        u64 ps4_next = 0;  ///< next fastmem site of the same block (a ring); 0 = not linked
        u64 ps4_slow = 0;  ///< the site's slow path (its abort label: page-table/callback access, then on)
#endif
    };
    std::optional<DoNotFastmemMarker> ShouldFastmem(A64EmitContext& ctx, IR::Inst* inst) const;
    void FoldFastmemAddresses(A64EmitContext& ctx);
    FakeCall FastmemCallback(u64 rip);

    // Memory access helpers
    void EmitCheckMemoryAbort(A64EmitContext& ctx, IR::Inst* inst, Xbyak::Label* end = nullptr);
    template<std::size_t bitsize, auto callback>
    void EmitMemoryRead(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitMemoryWrite(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveReadMemory(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveWriteMemory(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveReadMemoryInline(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveWriteMemoryInline(A64EmitContext& ctx, IR::Inst* inst);

    // 1.1.0 (agent AR) jit-nzcv-lookahead (a64_nzcv_lookahead.h). Planned per block in Emit; while
    // the terminal is emitted, nzcv_elided says the block did not store NZCV and the host flags hold
    // it (CF as the ARM carry, complemented again when nzcv_elided_cmc: EmitCond's HI/LS cmc).
    struct PS4NzcvPlan {
        const IR::Inst* set = nullptr;  ///< the block's final A64SetNZCV (not emitted)
        const IR::Inst* get = nullptr;  ///< its GetNZCVFromOp (not emitted; the add/sub skips the capture)
        std::array<std::pair<u64, u64>, 4> peek{};  ///< guest ranges read at the targets [begin, end) (2 per target: jit-follow-b)
        size_t peek_count = 0;
    };
    PS4NzcvPlan PS4PlanNzcvElision(const IR::Block& block, bool is_single_step);
    bool nzcv_elided = false;
    bool nzcv_elided_cmc = false;
    /// Stores NZCV from the host flags (cold exit paths of an elided block). Uses rax.
    void PS4EmitNzcvMaterialize();
    /// The block exits of an elided block (see EmitTerminalImpl for LinkBlock / LinkBlockFast).
    void PS4EmitElidedLink(const IR::LocationDescriptor& next, bool halt_check);
    u64 ps4_nzcv_elided_blocks = 0;  ///< statistics
    u64 ps4_nzcv_lookahead_tries = 0;
    /// Host builds only: process-wide counters for the tests (0 elided blocks, 1 lookahead tries,
    /// 2 memory groups), read through dynarmic_ps4_ar_stat() (a64_emit_x64.cpp).
    static void PS4ArStatBump(int which);

    // 1.1.0 (agent AR) jit-ldp-walk: 2-4 adjacent no-fastmem 32/64-bit loads (or stores) off one base
    // value, emitted together at the last one's place with one page-table walk.
    struct PS4MemGroup {
        std::array<IR::Inst*, 4> members{};
        size_t count = 0;
        size_t bitsize = 0;
        bool write = false;
    };
    std::vector<PS4MemGroup> ps4_mem_groups;  ///< of the block being emitted
    void PS4PlanMemoryGroups(A64EmitContext& ctx);
    void PS4EmitMemoryGroup(A64EmitContext& ctx, const PS4MemGroup& group);
    u64 ps4_mem_groups_emitted = 0;  ///< statistics (host tests)

    // Terminal instruction emitters
    bool EmitLeafTerminal(IR::Term::LeafTerminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept override;
    bool EmitTerminal(IR::Term::Terminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept override;

    // Patching
    void Unpatch(const IR::LocationDescriptor& target_desc) override;
    void EmitPatchJg(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchJmp(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchMovRcx(CodePtr target_code_ptr = nullptr) override;

//data
    A64::UserConfig conf; ///< (not const: the shared cache points conf.callbacks at the compiling core's)
    RegAlloc reg_alloc; //reusable reg alloc
    BlockRangeInformation<u64> block_ranges;
    std::array<FastDispatchEntry, fast_dispatch_table_size> fast_dispatch_table;
    /// 0.6.0 (agent M): sharded on the PS4 (jit-sharded-tables, see ps4_sharded_map.h; one shard = as before).
    PS4ShardedMap<u64, FastmemPatchInfo> fastmem_patch_info;
    ::Common::unordered_map<std::tuple<bool, size_t, int, int>, void (*)()> read_fallbacks;
    ::Common::unordered_map<std::tuple<bool, size_t, int, int>, void (*)()> write_fallbacks;
    ::Common::unordered_map<std::tuple<bool, size_t, int, int>, void (*)()> exclusive_write_fallbacks;
    ::Common::unordered_set<DoNotFastmemMarker> do_not_fastmem;
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4Fastmem (host builds: tests)
    /// /data/switch-emu/jit-fault-legacy was present when this JIT was created: upstream's
    /// per-instruction, per-core fastmem fallback instead of PS4Fastmem's shared per-block one.
    bool ps4_fault_legacy = false;
    /// 0.1.9, read when the JIT is created (see emit_x64_memory.cpp.inc):
    /// /data/switch-emu/jit-sitepatch - after a fault marks a block, patch its other fastmem sites
    /// to jump straight to their slow path, so the copy that is still running (and any old copy
    /// entered later) doesn't fault again; and a fault in an old copy no longer throws away the
    /// block's fresh (no-fastmem) version.
    /// /data/switch-emu/jit-xcore - drop this core's copy of a block another core marked, at this
    /// core's next block lookup, instead of letting it fault once more.
    bool ps4_site_patch = false;
    bool ps4_xcore = false;
    /// 0.3.0: a fault marks only the faulting access (shared, escalating to the whole block after
    /// PS4Fastmem::site_escalation sites); /data/switch-emu/jit-block-nofastmem: the whole block at once.
    bool ps4_per_site = false;
    /// 0.3.0 (agent N), /data/switch-emu/jit-unmappable-block (opt-in): a fault on a guest page the
    /// fastmem view can't map at all (fault kind 4: misaligned or partly mapped 16 KiB block) marks the
    /// whole block at once, as every access there faults; others stay per site.
    bool ps4_unmappable_block = false;
    std::size_t ps4_mark_cursor = 0;
    std::vector<u64> ps4_block_sites;  ///< fastmem sites of the block being emitted
    bool PS4DrainSharedMarks();
    void PS4LinkBlockSites();
    void PS4PatchBlockSites(u64 rip);
    static constexpr bool ps4_is_a64 = true;
    /// 0.3.0 (agent N; default, /data/switch-emu/jit-no-cache-ring turns it off; set by Jit::Impl): the code cache is reused a
    /// segment at a time (PS4EvictCodeRange) instead of being cleared whole when it is full. Block
    /// guest ranges are then kept in ps4_block_span (guest PC, end PC) instead of block_ranges, whose
    /// entries could otherwise only be dropped by clearing it.
    bool ps4_ring = false;
    ::Common::unordered_map<IR::LocationDescriptor, std::pair<u64, u64>> ps4_block_span;
    /// 1.1.0 jit-nzcv-lookahead (ring mode): the guest ranges an elided block read at its link
    /// targets - guest code changes there must drop the block too.
    ::Common::unordered_map<IR::LocationDescriptor, std::array<std::pair<u64, u64>, 4>> ps4_block_peek;
    /// Drops every block emitted in [begin, end) of the code cache, live or dead (invalidated earlier),
    /// and everything that points into that range, so it can be written again: links from other
    /// blocks are unpatched, fastmem site records and patch locations in it are forgotten. Only between
    /// blocks (from the block lookup, like a cache clear); the caller resets the RSB. Returns the
    /// number of live blocks dropped.
    size_t PS4EvictCodeRange(CodePtr begin, CodePtr end);
    /// The two halves of PS4EvictCodeRange, for the shared cache (0.4.0), where other cores may still
    /// run code in a range for a while after its blocks are dropped: Retire drops the live blocks
    /// (unlinked, logged); Prune, once no core can be in the range any more, forgets everything
    /// that points into it (patch locations, link stubs, fastmem sites, guest spans).
    size_t PS4RetireCodeRange(CodePtr begin, CodePtr end);
    void PS4PruneCodeRange(CodePtr begin, CodePtr end);
#endif
    /// 0.4.0 (PS4 shared code cache): emit `mov reg, <value>` for a value that differs per core - an
    /// immediate with a private cache, a load through the state register with a shared one. Used by
    /// the exclusive accesses (emit_x64_memory.cpp.inc). Same bytes as before with a private cache.
    void PS4MovUserConfigPtr(Xbyak::Reg64 reg);
    void PS4MovExclusiveAddressPtr(Xbyak::Reg64 reg);
    void PS4MovExclusiveValuePtr(Xbyak::Reg64 reg);
    void PS4MovPerCorePtr(Xbyak::Reg64 reg, u64 private_value, size_t jitstate_offset);
    boost::container::stable_vector<Xbyak::Label> shared_labels;
    const void* terminal_handler_pop_rsb_hint = nullptr;
    const void* terminal_handler_fast_dispatch_hint = nullptr;
    /// The fast dispatch handler past its descriptor calculation (descriptor in rbx), where an
    /// inline RSB check goes on a miss; nullptr without FastDispatch.
    const void* terminal_handler_rsb_miss = nullptr;
    /// The fast dispatch handler's table-miss path (descriptor in rbx, table entry in r12).
    const void* terminal_handler_fast_dispatch_miss = nullptr;
    /// Set around EmitTerminal when the block's last instruction stored the check bit and left
    /// the host flags testing it (ZF = bit is 0): the CheckBit terminal branches on them.
    bool check_bit_in_flags = false;
    /// Whether the block being emitted writes FPCR (its exit descriptor's FPCR is then unknown).
    bool block_writes_fpcr = false;
    FastDispatchEntry& (*fast_dispatch_table_lookup)(u64) = nullptr;
    A64::Jit* jit_interface = nullptr;
    void (*memory_read_128)() = nullptr;
    void (*memory_write_128)() = nullptr;
    void (*memory_exclusive_write_128)() = nullptr;
};

}  // namespace Dynarmic::Backend::X64
