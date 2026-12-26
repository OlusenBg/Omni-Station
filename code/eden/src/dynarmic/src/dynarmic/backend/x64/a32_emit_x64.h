// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <optional>
#include <set>
#include <tuple>
#include <vector>

#include "common/container/unordered_map.h"
#include "common/container/unordered_set.h"

#include "dynarmic/backend/block_range_information.h"
#include "dynarmic/backend/x64/a32_jitstate.h"
#include "dynarmic/backend/x64/emit_x64.h"
#include "dynarmic/backend/x64/ps4_fastmem_share.h"
#include "dynarmic/backend/x64/reg_alloc.h"
#include "dynarmic/frontend/A32/a32_location_descriptor.h"
#include "dynarmic/interface/A32/a32.h"
#include "dynarmic/interface/A32/config.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::Backend::X64 {

class RegAlloc;

struct A32EmitContext final : public EmitContext {
    A32EmitContext(const A32::UserConfig& conf, RegAlloc& reg_alloc, IR::Block& block, boost::container::stable_vector<Xbyak::Label>& shared_labels);

    A32::LocationDescriptor Location() const;
    A32::LocationDescriptor EndLocation() const;
    bool IsSingleStep() const;
    FP::FPCR FPCR(bool fpcr_controlled = true) const override;

    bool HasOptimization(OptimizationFlag flag) const override {
        return conf.HasOptimization(flag);
    }

    const A32::UserConfig& conf;
};

class A32EmitX64 final : public EmitX64 {
public:
    A32EmitX64(BlockOfCode& code, A32::UserConfig conf, A32::Jit* jit_interface);
    ~A32EmitX64() override;

    /**
     * Emit host machine code for a basic block with intermediate representation `block`.
     * @note block is modified.
     */
    BlockDescriptor Emit(IR::Block& block);

    void ClearCache() override;

    void InvalidateCacheRanges(const boost::icl::interval_set<u32>& ranges);

//protected:
    void EmitCondPrelude(const A32EmitContext& ctx);

    struct FastDispatchEntry {
        u64 location_descriptor = 0xFFFF'FFFF'FFFF'FFFFull;
        const void* code_ptr = nullptr;
    };
    static_assert(sizeof(FastDispatchEntry) == 0x10);
    // Full size on the PS4 too (was cut to 0x100 entries: every lookup missed - measured slower).
    static constexpr u64 fast_dispatch_table_mask = 0xFFFF0;
    static constexpr size_t fast_dispatch_table_size = 0x10000;

    void ClearFastDispatchTable();
    void GenFastmemFallbacks();
    void GenTerminalHandlers();

    // Microinstruction emitters
#define OPCODE(...)
#define A32OPC(name, type, ...) void EmitA32##name(A32EmitContext& ctx, IR::Inst* inst);
#define A64OPC(...)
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
    std::optional<DoNotFastmemMarker> ShouldFastmem(A32EmitContext& ctx, IR::Inst* inst) const;
    FakeCall FastmemCallback(u64 rip);

    // Memory access helpers
    void EmitCheckMemoryAbort(A32EmitContext& ctx, IR::Inst* inst, Xbyak::Label* end = nullptr);
    template<std::size_t bitsize, auto callback>
    void EmitMemoryRead(A32EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitMemoryWrite(A32EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveReadMemory(A32EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveWriteMemory(A32EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveReadMemoryInline(A32EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveWriteMemoryInline(A32EmitContext& ctx, IR::Inst* inst);

    // Terminal instruction emitters
    void EmitSetUpperLocationDescriptor(IR::LocationDescriptor new_location, IR::LocationDescriptor old_location);
    bool EmitLeafTerminal(IR::Term::LeafTerminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept override;
    bool EmitTerminal(IR::Term::Terminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept override;

    // Patching
    void Unpatch(const IR::LocationDescriptor& target_desc) override;
    void EmitPatchJg(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchJmp(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchMovRcx(CodePtr target_code_ptr = nullptr) override;

    const A32::UserConfig conf;
    RegAlloc reg_alloc; //reusable reg alloc
    BlockRangeInformation<u32> block_ranges;
    std::array<FastDispatchEntry, fast_dispatch_table_size> fast_dispatch_table;
    ::Common::unordered_map<u64, FastmemPatchInfo> fastmem_patch_info;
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
    static constexpr bool ps4_is_a64 = false;
#endif
    /// 0.4.0: see A64EmitX64 (the A32 JIT always has a private cache: immediates as before).
    void PS4MovUserConfigPtr(Xbyak::Reg64 reg);
    void PS4MovExclusiveAddressPtr(Xbyak::Reg64 reg);
    void PS4MovExclusiveValuePtr(Xbyak::Reg64 reg);
    boost::container::stable_vector<Xbyak::Label> shared_labels;
    void (*memory_read_128)() = nullptr;   // Dummy
    void (*memory_write_128)() = nullptr;  // Dummy
    const void* terminal_handler_pop_rsb_hint;
    const void* terminal_handler_fast_dispatch_hint = nullptr;
    FastDispatchEntry& (*fast_dispatch_table_lookup)(u64) = nullptr;
    A32::Jit* jit_interface;
};

}  // namespace Dynarmic::Backend::X64
