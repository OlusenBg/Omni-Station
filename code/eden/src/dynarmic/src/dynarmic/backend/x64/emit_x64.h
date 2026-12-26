// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include "common/container/unordered_map.h"
#include "common/container/unordered_set.h"
#include "dynarmic/common/ps4_sharded_map.h"
#include <boost/container/stable_vector.hpp>
#include <boost/container/small_vector.hpp>

#include "dynarmic/backend/x64/xbyak.h"
#include "dynarmic/mcl/bit.hpp"
#include "dynarmic/backend/exception_handler.h"
#include "dynarmic/backend/x64/reg_alloc.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/ir/location_descriptor.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/value.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::IR {
class Block;
class Inst;
}  // namespace Dynarmic::IR

namespace Dynarmic {
enum class OptimizationFlag : u32;
}  // namespace Dynarmic

namespace Dynarmic::Backend::X64 {

class A64EmitX64;
class BlockOfCode;

using A64FullVectorWidth = std::integral_constant<size_t, 128>;

// Array alias that always sizes itself according to the given type T
// relative to the size of a vector register. e.g. T = u32 would result
// in a std::array<u32, 4>.
template<typename T>
using VectorArray = std::array<T, A64FullVectorWidth::value / mcl::bitsizeof<T>>;

template<typename T>
using HalfVectorArray = std::array<T, A64FullVectorWidth::value / mcl::bitsizeof<T> / 2>;

using SharedLabel = Xbyak::Label*;
// A U128 known to be zero above its low 64 (IsZeroExtendedLong) or 32 (IsZeroExtendedWord) bits:
// ZeroExtendLongToQuad (of ZeroExtendWordToLong), or a GetD/GetS load (movq/movd). These always
// clear the bits, whichever registers they used.
inline bool IsZeroExtendedWord(const IR::Value& value) {
    if (value.IsImmediate())
        return false;
    const IR::Inst* const inst = value.GetInstRecursive();
    if (inst->GetOpcode() == IR::Opcode::A64GetS)
        return true;
    if (inst->GetOpcode() != IR::Opcode::ZeroExtendLongToQuad)
        return false;
    const IR::Value along = inst->GetArg(0);
    return !along.IsImmediate() && along.GetInstRecursive()->GetOpcode() == IR::Opcode::ZeroExtendWordToLong;
}

inline bool IsZeroExtendedLong(const IR::Value& value) {
    if (value.IsImmediate())
        return false;
    const auto opcode = value.GetInstRecursive()->GetOpcode();
    return opcode == IR::Opcode::ZeroExtendLongToQuad || opcode == IR::Opcode::A64GetD || IsZeroExtendedWord(value);
}

/// A U32 in a vector register known to be zero above its low 32 bits (HostRegisterLocality):
/// a lane-0 VectorGetElement32 (an aliased clean source, an insertps, or a movd from a GPR), or a
/// scalar add/sub/mul/div of two such values - FPThreeOp keeps op1's upper lanes, and its NaN paths
/// write a zero-extended constant or op2 (hence both). Anything else counts as not known.
inline bool IsCleanScalar32(const IR::Value& value, int depth = 0) {
    if (value.IsImmediate() || depth > 8)
        return false;
    const IR::Inst* const inst = value.GetInstRecursive();
    switch (inst->GetOpcode()) {
    case IR::Opcode::VectorGetElement32:
        return inst->GetArg(1).IsImmediate() && inst->GetArg(1).GetU8() == 0;
    case IR::Opcode::FPAdd32:
    case IR::Opcode::FPSub32:
    case IR::Opcode::FPMul32:
    case IR::Opcode::FPDiv32:
        return IsCleanScalar32(inst->GetArg(0), depth + 1) && IsCleanScalar32(inst->GetArg(1), depth + 1);
    default:
        return false;
    }
}

/// For a value in a host register, the width (8/16/32) it is known to be zero-extended from to all
/// 64 bits, or 0 if that isn't known (HostRegisterLocality). Memory reads zero-extend on both their
/// fastmem (movzx / 32-bit mov) and callback paths (ZeroExtendFrom); a zero-extend's result is
/// clean by construction.
inline int ZeroExtendedFromBits(const IR::Value& value) {
    if (value.IsImmediate())
        return 0;
    switch (value.GetInstRecursive()->GetOpcode()) {
    case IR::Opcode::A64ReadMemory8:
    case IR::Opcode::A64ExclusiveReadMemory8:
    case IR::Opcode::A32ReadMemory8:
    case IR::Opcode::A32ExclusiveReadMemory8:
    case IR::Opcode::ZeroExtendByteToWord:
    case IR::Opcode::ZeroExtendByteToLong:
        return 8;
    case IR::Opcode::A64ReadMemory16:
    case IR::Opcode::A64ExclusiveReadMemory16:
    case IR::Opcode::A32ReadMemory16:
    case IR::Opcode::A32ExclusiveReadMemory16:
    case IR::Opcode::ZeroExtendHalfToWord:
    case IR::Opcode::ZeroExtendHalfToLong:
        return 16;
    case IR::Opcode::A64ReadMemory32:
    case IR::Opcode::A64ExclusiveReadMemory32:
    case IR::Opcode::A32ReadMemory32:
    case IR::Opcode::A32ExclusiveReadMemory32:
        return 32;
    default:
        return 0;
    }
}

struct EmitContext {
    EmitContext(RegAlloc& reg_alloc, IR::Block& block, boost::container::stable_vector<Xbyak::Label>& shared_labels);
    virtual ~EmitContext();
    virtual FP::FPCR FPCR(bool fpcr_controlled = true) const = 0;
    virtual bool HasOptimization(OptimizationFlag flag) const = 0;

    [[nodiscard]] inline Xbyak::Label* GenSharedLabel() noexcept {
        return &shared_labels.emplace_back();
    }

    std::vector<std::function<void()>> deferred_emits;
    /// Add64(base, imm) whose only use is a fastmem access's address: emitted as nothing (aliasing
    /// base), the access adds imm as its displacement (HostRegisterLocality, A64).
    std::vector<const IR::Inst*> folded_address_adds;
    bool IsFoldedAddressAdd(const IR::Inst* inst) const {
        return !folded_address_adds.empty()
            && std::find(folded_address_adds.begin(), folded_address_adds.end(), inst) != folded_address_adds.end();
    }
    /// 1.1.0 (agent AR) jit-nzcv-lookahead: the GetNZCVFromOp whose capture is skipped (its add/sub
    /// still sets the host flags, CF already as the ARM carry; the terminal stores NZCV from them
    /// on the paths that leave the JIT code). nullptr = none.
    const IR::Inst* elided_nzcv_get = nullptr;
    RegAlloc& reg_alloc;
    IR::Block& block;
    boost::container::stable_vector<Xbyak::Label>& shared_labels;
};

class EmitX64 {
public:
    struct BlockDescriptor {
        CodePtr entrypoint;  // Entrypoint of emitted code
        size_t size;         // Length in bytes of emitted code
    };
    static_assert(sizeof(BlockDescriptor) == 16);

    explicit EmitX64(BlockOfCode& code);
    virtual ~EmitX64();

    /// Looks up an emitted host block in the cache.
    std::optional<BlockDescriptor> GetBasicBlock(IR::LocationDescriptor descriptor) const;

    /// Empties the entire cache.
    virtual void ClearCache();

    /// Invalidates a selection of basic blocks.
    void InvalidateBasicBlocks(const ::Common::unordered_set<IR::LocationDescriptor>& locations);

//protected:
    // Microinstruction emitters
#define OPCODE(name, type, ...) void Emit##name(EmitContext& ctx, IR::Inst* inst);
#define A32OPC(...)
#define A64OPC(...)
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
    void EmitInvalid(EmitContext& ctx, IR::Inst* inst);

    // Helpers
    virtual std::string LocationDescriptorToFriendlyName(const IR::LocationDescriptor&) const = 0;
    void EmitAddCycles(size_t cycles);
    Xbyak::Label EmitCond(IR::Cond cond);
    /// Set around EmitTerminal when the host flags still hold the guest NZCV just stored (see
    /// A64EmitX64::Emit): the next EmitCond uses them instead of reloading them.
    bool nzcv_in_host_flags = false;
    BlockDescriptor RegisterBlock(const IR::LocationDescriptor& location_descriptor, CodePtr entrypoint, size_t size);
    void PushRSBHelper(Xbyak::Reg64 loc_desc_reg, Xbyak::Reg64 index_reg, IR::LocationDescriptor target);

#ifndef NDEBUG
    void EmitVerboseDebuggingOutput(RegAlloc& reg_alloc);
#endif
    virtual bool EmitLeafTerminal(IR::Term::LeafTerminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept = 0;
    virtual bool EmitTerminal(IR::Term::Terminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept = 0;

    // Patching
    /// 0.4.0 (agent P): the patch sites that jump to one target, packed into one u64 each - bits 0-1
    /// the kind, 2-32 the site's offset in the code buffer, 33-63 the offset of its unlinked-target
    /// stub (shared code cache; 0 = none). It was four small_vector<CodePtr, 4> (232 bytes per
    /// target with the key): with the shared cache's ~1M link targets the map alone grew to a
    /// single 229 MB allocation and ran the PS4's app heap out (Metroid/Zelda dev3 crashes).
    enum class PatchKind : u64 { Jg = 0, Jz = 1, Jmp = 2, MovRcx = 3 };
    struct PatchInformation {
        boost::container::small_vector<u64, 2> sites;
    };
    void AddPatchSite(const IR::LocationDescriptor& target, PatchKind kind, CodePtr location, CodePtr stub = nullptr);
    PatchKind PatchSiteKind(u64 site) const { return PatchKind(site & 3); }
    CodePtr PatchSiteLocation(u64 site) const;
    CodePtr PatchSiteStub(u64 site) const;
    void Patch(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr);
    virtual void Unpatch(const IR::LocationDescriptor& target_desc);
    virtual void EmitPatchJg(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) = 0;
    virtual void EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) = 0;
    virtual void EmitPatchJmp(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) = 0;
    virtual void EmitPatchMovRcx(CodePtr target_code_ptr = nullptr) = 0;

    // State
    BlockOfCode& code;
    ExceptionHandler exception_handler;
    ::Common::unordered_map<IR::LocationDescriptor, BlockDescriptor> block_descriptors;
    /// 0.6.0 (agent M): sharded on the PS4 (jit-sharded-tables, see ps4_sharded_map.h; one shard = as before).
    PS4ShardedMap<IR::LocationDescriptor, PatchInformation> patch_information;
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
    /// 0.3.0 (agent N): blocks thrown away by InvalidateBasicBlocks (fault recompiles, jit-xcore drops,
    /// guest cache maintenance) and their code bytes, which stay in the code cache as dead code until
    /// it is cleared (or, with the ring cache, until their segment is reused). For the cache statistics.
    u64 ps4_dead_blocks = 0;
    u64 ps4_dead_bytes = 0;

    /// 0.4.0 (agent P, /data/switch-emu/jit-shared-cache; a64_interface.cpp): this emitter and its
    /// code are shared by the cores of a process. Everything here is then guarded by
    /// *ps4_shared_mutex (the compile lock), except what the log comments say.
    /// Links between blocks are patched with one atomic store of an aligned field (a jz/jmp rel32,
    /// or the imm64 of the RSB push), because another core may be executing the code: an unlinked
    /// jz/jmp goes to a stub of its own block (kept in its PatchInformation site), which stores
    /// the target PC and returns to the dispatcher.
    bool ps4_shared = false;
    std::mutex* ps4_shared_mutex = nullptr;
    /// 1.1.0 (agent AU, ps4_fastmem_share.h): jit-base-mark (both cache kinds) and jit-stale-fault
    /// (shared cache only), set when the emitter is created.
    bool ps4_base_mark = false;
    bool ps4_stale_fix = false;
    /// 1.1.0 jit-sp-pagetable (A64): flag on, and sp_pagetable_active as read at the start of the
    /// block being emitted (one decision per block: FoldFastmemAddresses, the ldp-walk plan and the
    /// accesses must agree).
    bool ps4_sp_pagetable = false;
    bool ps4_sp_pagetable_block = false;
    /// 1.1.0 (agent AV) jit-mark-cache (common/ps4_codegen_flags.h): ShouldFastmem reads the block's
    /// mark state once per Emit (one lock) and does the per-access lookups only for a block that has
    /// site/base marks. Reset at the start of every Emit (A64/A32), so a recompile sees new marks.
    bool ps4_mark_cache = false;
    mutable bool ps4_mark_cache_valid = false;
    mutable bool ps4_mark_cache_block = false;
    mutable bool ps4_mark_cache_sites = false;
    mutable u64 ps4_mark_cache_location = 0;
    /// jit-stale-fault: set by A64::Jit (a64_interface.cpp) for a shared cache. Called from the fault
    /// handler, on the faulting core's thread: clears that core's fast dispatch entry for the block
    /// `descriptor` and its RSB (only that core's own tables - nothing another core reads). False if
    /// no core of this emitter is running on this thread.
    bool (*ps4_fault_forget)(const void* emitter, u64 descriptor) = nullptr;
    /// Pads with NOPs so that the field `field_offset` bytes into the next instruction is
    /// `align`-byte aligned (atomic to patch while other cores run the code).
    void PS4AlignPatchField(size_t field_offset, size_t align);
    void PS4PatchShared(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr);
    /// Points the rel32 that ends `length` bytes into the jz/jmp at `location` at `target` (one
    /// aligned 4-byte store).
    void PS4WriteLinkRel32(CodePtr location, size_t length, CodePtr target);

    /// Shared mode: every descriptor removed from block_descriptors is appended here (a ring of
    /// positions; written under the compile lock, read without it). Each core drains it at its
    /// quiescent points (its own lookup map, fast dispatch table and RSB). A writer raises
    /// ps4_log_reserve before it overwrites a slot, so a reader that lags by more than the capacity,
    /// or was overtaken while reading, can tell and flush everything instead.
    static constexpr u64 ps4_log_capacity = u64(1) << 18;
    std::unique_ptr<std::atomic<u64>[]> ps4_log;
    std::atomic<u64> ps4_log_reserve{0};
    std::atomic<u64> ps4_log_end{0};
    void PS4LogInvalidated(u64 descriptor) {
        const u64 pos = ps4_log_end.load(std::memory_order_relaxed);
        ps4_log_reserve.store(pos + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        ps4_log[pos & (ps4_log_capacity - 1)].store(descriptor, std::memory_order_relaxed);
        ps4_log_end.store(pos + 1, std::memory_order_release);
    }
#endif

    // We need materialized protected members
    friend class A64EmitX64;
};

}  // namespace Dynarmic::Backend::X64
