// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <algorithm>
#include <array>
#include <cstring>
#include <initializer_list>
#include <tuple>
#include <utility>

#include <fmt/format.h>
#include <fmt/ostream.h>
#include "dynarmic/mcl/integer_of_size.hpp"
#include "dynarmic/backend/x64/xbyak.h"

#include "dynarmic/backend/x64/a64_emit_x64.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/backend/x64/abi.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/emit_x64_memory.h"
#include "dynarmic/backend/x64/exclusive_monitor_friend.h"
#include "dynarmic/backend/x64/perf_map.h"
#include "dynarmic/common/spin_lock_x64.h"
#include "dynarmic/interface/exclusive_monitor.h"

namespace Dynarmic::Backend::X64 {

using namespace Xbyak::util;

void A64EmitX64::GenMemory128Accessors() {
    code.align();
    memory_read_128 = code.getCurr<void (*)()>();
#ifdef _WIN32
    Devirtualize<&A64::UserCallbacks::MemoryRead128>(conf.callbacks).EmitCallWithReturnPointer(code, [&](Xbyak::Reg64 return_value_ptr, [[maybe_unused]] RegList args) {
        code.mov(code.ABI_PARAM3, code.ABI_PARAM2);
        code.lea(rsp, ptr[rsp - (8 + 16 + ABI_SHADOW_SPACE)]);
        code.lea(return_value_ptr, ptr[rsp + ABI_SHADOW_SPACE]);
    });
    code.movups(xmm1, xword[code.ABI_RETURN]);
    code.add(rsp, 8 + 16 + ABI_SHADOW_SPACE);
#else
    code.lea(rsp, ptr[rsp - 8]);
    Devirtualize<&A64::UserCallbacks::MemoryRead128>(conf.callbacks).EmitCall(code);
    if (code.HasHostFeature(HostFeature::SSE41)) {
        code.movq(xmm1, code.ABI_RETURN);
        code.pinsrq(xmm1, code.ABI_RETURN2, 1);
    } else {
        code.movq(xmm1, code.ABI_RETURN);
        code.movq(xmm2, code.ABI_RETURN2);
        code.punpcklqdq(xmm1, xmm2);
    }
    code.add(rsp, 8);
#endif
    code.ret();
    PerfMapRegister(memory_read_128, code.getCurr(), "a64_memory_read_128");

    code.align();
    memory_write_128 = code.getCurr<void (*)()>();
#ifdef _WIN32
    code.lea(rsp, ptr[rsp - (8 + 16 + ABI_SHADOW_SPACE)]);
    code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
    code.movaps(xword[code.ABI_PARAM3], xmm1);
    Devirtualize<&A64::UserCallbacks::MemoryWrite128>(conf.callbacks).EmitCall(code);
    code.add(rsp, 8 + 16 + ABI_SHADOW_SPACE);
#else
    code.lea(rsp, ptr[rsp - 8]);
    if (code.HasHostFeature(HostFeature::SSE41)) {
        code.movq(code.ABI_PARAM3, xmm1);
        code.pextrq(code.ABI_PARAM4, xmm1, 1);
    } else {
        code.movq(code.ABI_PARAM3, xmm1);
        code.punpckhqdq(xmm1, xmm1);
        code.movq(code.ABI_PARAM4, xmm1);
    }
    Devirtualize<&A64::UserCallbacks::MemoryWrite128>(conf.callbacks).EmitCall(code);
    code.add(rsp, 8);
#endif
    code.ret();
    PerfMapRegister(memory_write_128, code.getCurr(), "a64_memory_write_128");

    code.align();
    memory_exclusive_write_128 = code.getCurr<void (*)()>();
#ifdef _WIN32
    code.lea(rsp, ptr[rsp - (8 + 32 + ABI_SHADOW_SPACE)]);
    code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
    code.lea(code.ABI_PARAM4, ptr[rsp + ABI_SHADOW_SPACE + 16]);
    code.movaps(xword[code.ABI_PARAM3], xmm1);
    code.movaps(xword[code.ABI_PARAM4], xmm2);
    Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive128>(conf.callbacks).EmitCall(code);
    code.add(rsp, 8 + 32 + ABI_SHADOW_SPACE);
#else
    code.lea(rsp, ptr[rsp - 8]);
    if (code.HasHostFeature(HostFeature::SSE41)) {
        code.movq(code.ABI_PARAM3, xmm1);
        code.pextrq(code.ABI_PARAM4, xmm1, 1);
        code.movq(code.ABI_PARAM5, xmm2);
        code.pextrq(code.ABI_PARAM6, xmm2, 1);
    } else {
        code.movq(code.ABI_PARAM3, xmm1);
        code.punpckhqdq(xmm1, xmm1);
        code.movq(code.ABI_PARAM4, xmm1);
        code.movq(code.ABI_PARAM5, xmm2);
        code.punpckhqdq(xmm2, xmm2);
        code.movq(code.ABI_PARAM6, xmm2);
    }
    Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive128>(conf.callbacks).EmitCall(code);
    code.add(rsp, 8);
#endif
    code.ret();
    PerfMapRegister(memory_exclusive_write_128, code.getCurr(), "a64_memory_exclusive_write_128");
}

void A64EmitX64::GenFastmemFallbacks() {
    const std::initializer_list<int> idxes{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const std::array<std::pair<size_t, ArgCallback>, 4> read_callbacks{{
        {8, Devirtualize<&A64::UserCallbacks::MemoryRead8>(conf.callbacks)},
        {16, Devirtualize<&A64::UserCallbacks::MemoryRead16>(conf.callbacks)},
        {32, Devirtualize<&A64::UserCallbacks::MemoryRead32>(conf.callbacks)},
        {64, Devirtualize<&A64::UserCallbacks::MemoryRead64>(conf.callbacks)},
    }};
    const std::array<std::pair<size_t, ArgCallback>, 4> write_callbacks{{
        {8, Devirtualize<&A64::UserCallbacks::MemoryWrite8>(conf.callbacks)},
        {16, Devirtualize<&A64::UserCallbacks::MemoryWrite16>(conf.callbacks)},
        {32, Devirtualize<&A64::UserCallbacks::MemoryWrite32>(conf.callbacks)},
        {64, Devirtualize<&A64::UserCallbacks::MemoryWrite64>(conf.callbacks)},
    }};
    const std::array<std::pair<size_t, ArgCallback>, 4> exclusive_write_callbacks{{
        {8, Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive8>(conf.callbacks)},
        {16, Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive16>(conf.callbacks)},
        {32, Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive32>(conf.callbacks)},
        {64, Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive64>(conf.callbacks)},
    }};

    for (auto const ordered : {false, true}) {
        for (auto const vaddr_idx : idxes) {
            if (vaddr_idx == 4 || vaddr_idx == 15) {
                continue;
            }

            for (int value_idx : idxes) {
                code.align();
                read_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(value_idx));
                if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                    code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                }
                if (ordered) {
                    code.mfence();
                }
                code.call(memory_read_128);
                if (value_idx != 1) {
                    code.movaps(Xbyak::Xmm{value_idx}, xmm1);
                }
                ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(value_idx));
                code.ret();
                PerfMapRegister(read_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)], code.getCurr(), "a64_read_fallback_128");

                code.align();
                write_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                ABI_PushCallerSaveRegistersAndAdjustStack(code);
                if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                    code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                }
                if (value_idx != 1) {
                    code.movaps(xmm1, Xbyak::Xmm{value_idx});
                }
                code.call(memory_write_128);
                if (ordered) {
                    code.mfence();
                }
                ABI_PopCallerSaveRegistersAndAdjustStack(code);
                code.ret();
                PerfMapRegister(write_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)], code.getCurr(), "a64_write_fallback_128");

                code.align();
                exclusive_write_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                if (value_idx != 1) {
                    code.movaps(xmm1, Xbyak::Xmm{value_idx});
                }
                if (code.HasHostFeature(HostFeature::SSE41)) {
                    code.movq(xmm2, rax);
                    code.pinsrq(xmm2, rdx, 1);
                } else {
                    code.movq(xmm2, rax);
                    code.movq(xmm0, rdx);
                    code.punpcklqdq(xmm2, xmm0);
                }
                if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                    code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                }
                code.call(memory_exclusive_write_128);
                ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                code.ret();
                PerfMapRegister(exclusive_write_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)], code.getCurr(), "a64_exclusive_write_fallback_128");

                if (value_idx == 4 || value_idx == 15) {
                    continue;
                }

                for (const auto& [bitsize, callback] : read_callbacks) {
                    code.align();
                    read_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                    ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(value_idx));
                    if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                        code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                    }
                    if (ordered) {
                        code.mfence();
                    }
                    callback.EmitCall(code);
                    if (value_idx != code.ABI_RETURN.getIdx()) {
                        code.mov(Xbyak::Reg64{value_idx}, code.ABI_RETURN);
                    }
                    ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(value_idx));
                    code.ZeroExtendFrom(bitsize, Xbyak::Reg64{value_idx});
                    code.ret();
                    PerfMapRegister(read_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)], code.getCurr(), fmt::format("a64_read_fallback_{}", bitsize));
                }

                for (const auto& [bitsize, callback] : write_callbacks) {
                    code.align();
                    write_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                    ABI_PushCallerSaveRegistersAndAdjustStack(code);
                    if (vaddr_idx == code.ABI_PARAM3.getIdx() && value_idx == code.ABI_PARAM2.getIdx()) {
                        code.xchg(code.ABI_PARAM2, code.ABI_PARAM3);
                    } else if (vaddr_idx == code.ABI_PARAM3.getIdx()) {
                        code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                    } else {
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                        if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                            code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        }
                    }
                    code.ZeroExtendFrom(bitsize, code.ABI_PARAM3);
                    callback.EmitCall(code);
                    if (ordered) {
                        code.mfence();
                    }
                    ABI_PopCallerSaveRegistersAndAdjustStack(code);
                    code.ret();
                    PerfMapRegister(write_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)], code.getCurr(), fmt::format("a64_write_fallback_{}", bitsize));
                }

                for (const auto& [bitsize, callback] : exclusive_write_callbacks) {
                    code.align();
                    exclusive_write_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                    ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                    if (vaddr_idx == code.ABI_PARAM3.getIdx() && value_idx == code.ABI_PARAM2.getIdx()) {
                        code.xchg(code.ABI_PARAM2, code.ABI_PARAM3);
                    } else if (vaddr_idx == code.ABI_PARAM3.getIdx()) {
                        code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                    } else {
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                        if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                            code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        }
                    }
                    code.ZeroExtendFrom(bitsize, code.ABI_PARAM3);
                    code.mov(code.ABI_PARAM4, rax);
                    code.ZeroExtendFrom(bitsize, code.ABI_PARAM4);
                    callback.EmitCall(code);
                    ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                    code.ret();
                    PerfMapRegister(exclusive_write_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)], code.getCurr(), fmt::format("a64_exclusive_write_fallback_{}", bitsize));
                }
            }
        }
    }
}

#define Axx A64
#include "dynarmic/backend/x64/emit_x64_memory.cpp.inc"
#undef Axx

// Loads and stores at base + immediate (LDR X0, [X1, #8] and the like): the addition goes into the
// access's displacement ([r13 + base + imm]) instead of a lea into a register first. Only with
// unchecked fastmem (no bounds test on the full address) and plain (unordered) accesses; the fault
// path forms the full address for the fallback itself (EmitMemoryRead/Write).
void A64EmitX64::FoldFastmemAddresses(A64EmitContext& ctx) {
    ctx.folded_address_adds.clear();
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4 (host builds: tests)
    // 1.1.0 jit-sp-pagetable: decided once per block, here at the start of Emit (before anything calls
    // ShouldFastmem for this block).
    ps4_sp_pagetable_block = ps4_sp_pagetable && PS4Fastmem::sp_pagetable_active.load(std::memory_order_relaxed);
#endif
    if (!conf.HasOptimization(OptimizationFlag::HostRegisterLocality) || !conf.fastmem_pointer
        || conf.fastmem_address_space_bits != 64) {
        return;
    }
    for (auto& inst : ctx.block.instructions) {
        const auto op = inst.GetOpcode();
        const bool read = op == IR::Opcode::A64ReadMemory8 || op == IR::Opcode::A64ReadMemory16
            || op == IR::Opcode::A64ReadMemory32 || op == IR::Opcode::A64ReadMemory64 || op == IR::Opcode::A64ReadMemory128;
        const bool write = op == IR::Opcode::A64WriteMemory8 || op == IR::Opcode::A64WriteMemory16
            || op == IR::Opcode::A64WriteMemory32 || op == IR::Opcode::A64WriteMemory64 || op == IR::Opcode::A64WriteMemory128;
        if ((!read && !write) || IsOrdered(inst.GetArg(read ? 2 : 3).GetAccType()) || inst.GetArg(1).IsImmediate()) {
            continue;
        }
        const IR::Inst* const add = inst.GetArg(1).GetInst();
        if (add->GetOpcode() != IR::Opcode::Add64 || add->UseCount() != 1 || add->GetArg(0).IsImmediate()
            || !add->GetArg(1).IsImmediate() || !add->GetArg(2).IsImmediate() || add->GetArg(2).GetU1()) {
            continue;
        }
        const s64 disp = static_cast<s64>(add->GetArg(1).GetImmediateAsU64());
        if (disp == 0 || disp < -0x40000000 || disp > 0x40000000 || !ShouldFastmem(ctx, &inst)) {
            continue;
        }
        ctx.folded_address_adds.push_back(add);
    }
}

// 1.1.0 (agent AR) jit-ldp-walk (common/ps4_codegen_flags.h). Groups of 2-4 plain (unordered) 32/64-bit
// loads, or stores, that use the page-table walk (no fastmem: a page-table-only config, or a block or
// access site marked after a fastmem fault), at consecutive addresses base+off, base+off+size, ...
// (ldp/stp give exactly that IR: the second address is Add64(first, size)). Between the members only
// guest-register gets/sets and plain address arithmetic may come, and no use of an earlier member's
// loaded value. The whole group is then emitted at its last member's place (PS4EmitMemoryGroup):
// moving the loads/stores down past those instructions changes nothing they could see. Off with the
// debugger's memory-abort checks (an abort exits at the access's own PC).
void A64EmitX64::PS4PlanMemoryGroups(A64EmitContext& ctx) {
    ps4_mem_groups.clear();
    if (!CodegenLdpWalk() || !conf.page_table || !conf.absolute_offset_page_table || conf.check_halt_on_memory_access)
        return;
    const auto kind = [](IR::Opcode op, bool& write, size_t& bits) {
        switch (op) {
        case IR::Opcode::A64ReadMemory32: write = false; bits = 32; return true;
        case IR::Opcode::A64ReadMemory64: write = false; bits = 64; return true;
        case IR::Opcode::A64WriteMemory32: write = true; bits = 32; return true;
        case IR::Opcode::A64WriteMemory64: write = true; bits = 64; return true;
        default: return false;
        }
    };
    // base + off of an address value (Add64(base, imm) with no carry-in), or (value, 0)
    struct Addr {
        const IR::Inst* value = nullptr;  ///< the address itself
        const IR::Inst* base = nullptr;
        u64 off = 0;
    };
    const auto decompose = [](const IR::Value& v, Addr& a) {
        if (v.IsImmediate())
            return false;
        a.value = v.GetInst();
        a.base = a.value;
        a.off = 0;
        if (a.value->GetOpcode() == IR::Opcode::Add64 && !a.value->GetArg(0).IsImmediate() && a.value->GetArg(1).IsImmediate()
            && a.value->GetArg(2).IsImmediate() && !a.value->GetArg(2).GetU1()) {
            a.base = a.value->GetArg(0).GetInst();
            a.off = a.value->GetArg(1).GetImmediateAsU64();
        }
        return true;
    };
    const auto plain_access = [&](IR::Inst& inst, bool write) {
        const IR::AccType acc = inst.GetArg(write ? 3 : 2).GetAccType();
        return (acc == IR::AccType::NORMAL || acc == IR::AccType::VEC) && !ShouldFastmem(ctx, &inst)
            && (inst.GetArg(1).IsImmediate() || !ctx.IsFoldedAddressAdd(inst.GetArg(1).GetInst()));
    };
    // instructions allowed between members: no memory, no host calls, no flags, no exits
    const auto neutral = [](const IR::Inst& inst) {
        switch (inst.GetOpcode()) {
        case IR::Opcode::A64GetX:
        case IR::Opcode::A64GetW:
        case IR::Opcode::A64GetSP:
        case IR::Opcode::A64SetX:
        case IR::Opcode::A64SetW:
        case IR::Opcode::A64SetSP:
        case IR::Opcode::LeastSignificantWord:
        case IR::Opcode::SignExtendWordToLong:
        case IR::Opcode::ZeroExtendWordToLong:
            return true;
        case IR::Opcode::Add32:
        case IR::Opcode::Add64:
        case IR::Opcode::Sub32:
        case IR::Opcode::Sub64:
            return !inst.HasAssociatedPseudoOperation();
        default:
            return false;
        }
    };

    auto& insts = ctx.block.instructions;
    for (auto it = insts.begin(); it != insts.end(); ++it) {
        bool write = false;
        size_t bits = 0;
        if (!kind(it->GetOpcode(), write, bits) || !plain_access(*it, write))
            continue;
        Addr lead;
        if (!decompose(it->GetArg(1), lead))
            continue;
        PS4MemGroup group;
        group.members[0] = &*it;
        group.count = 1;
        group.bitsize = bits;
        group.write = write;
        auto last = it;
        for (auto jt = std::next(it); jt != insts.end() && group.count < group.members.size(); ++jt) {
            bool w2 = false;
            size_t b2 = 0;
            if (kind(jt->GetOpcode(), w2, b2)) {
                if (w2 != write || b2 != bits || !plain_access(*jt, w2))
                    break;
                Addr a;
                if (!decompose(jt->GetArg(1), a))
                    break;
                // offset from the leader's address: Add64(leader address, k) or Add64(same base, off + k)
                u64 rel;
                if (a.base == lead.value)
                    rel = a.off;
                else if (a.base == lead.base)
                    rel = a.off - lead.off;
                else
                    break;
                if (rel != group.count * (bits / 8))
                    break;
                group.members[group.count++] = &*jt;
                last = jt;
                continue;
            }
            if (!neutral(*jt))
                break;
            if (!write) { // an earlier member's value used before the last member: the group ends here
                bool uses = false;
                for (size_t a = 0; a < jt->NumArgs(); a++) {
                    const IR::Value v = jt->GetArg(a);
                    if (!v.IsImmediate())
                        for (size_t m = 0; m < group.count; m++)
                            uses |= v.GetInst() == group.members[m];
                }
                if (uses)
                    break;
            }
        }
        if (group.count >= 2) {
            ps4_mem_groups.push_back(group);
            it = last;
        }
    }
}

// The members' addresses are leader + k*size by construction (PS4PlanMemoryGroups). Fast path: one
// walk for the leader (with its misalignment and marked-page checks), then a check that the last
// byte of the group is in the same page, then all accesses through that page. Otherwise (walk
// failed, page crossed): each member's own fallback, in program order - exactly the per-access
// slow paths.
void A64EmitX64::PS4EmitMemoryGroup(A64EmitContext& ctx, const PS4MemGroup& group) {
    const size_t n = group.count;
    const size_t bytes = group.bitsize / 8;
    boost::container::static_vector<RegAlloc::ArgumentInfo, 4> args;
    for (size_t k = 0; k < n; k++)
        args.push_back(ctx.reg_alloc.GetArgumentInfo(group.members[k]));
    std::array<Xbyak::Reg64, 4> vaddr;  // (Reg64() is explicit: no {} here)
    std::array<int, 4> value_idx{};
    for (size_t k = 0; k < n; k++)
        vaddr[k] = ctx.reg_alloc.UseGpr(code, args[k][1]);
    for (size_t k = 0; k < n; k++)
        value_idx[k] = group.write ? ctx.reg_alloc.UseGpr(code, args[k][2]).getIdx() : ctx.reg_alloc.ScratchGpr(code).getIdx();
    const Xbyak::Reg64 span = ctx.reg_alloc.ScratchGpr(code);

    SharedLabel slow = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();
    const auto page_ptr = EmitVAddrLookup(code, ctx, group.bitsize, *slow, vaddr[0]);  // page + vaddr[0]
    code.lea(span, code.ptr[vaddr[0] + int(n * bytes - 1)]);
    code.xor_(span, vaddr[0]);
    code.test(span, u32(0xFFFFF000));  // sign-extended: bits 12-63 (the page) differ?
    code.jnz(*slow, code.T_NEAR);
    for (size_t k = 0; k < n; k++) {
        const auto addr = page_ptr + k * bytes;
        if (group.bitsize == 64) {
            if (group.write)
                EmitWriteMemoryMov<64>(code, addr, value_idx[k], false);
            else
                EmitReadMemoryMov<64>(code, value_idx[k], addr, false);
        } else {
            if (group.write)
                EmitWriteMemoryMov<32>(code, addr, value_idx[k], false);
            else
                EmitReadMemoryMov<32>(code, value_idx[k], addr, false);
        }
    }
    std::array<void (*)(), 4> fallback{};
    for (size_t k = 0; k < n; k++) {
        const auto key = std::make_tuple(false, group.bitsize, vaddr[k].getIdx(), value_idx[k]);
        fallback[k] = group.write ? write_fallbacks[key] : read_fallbacks[key];
    }
    ctx.deferred_emits.emplace_back([=, this] {
        code.L(*slow);
        for (size_t k = 0; k < n; k++)
            code.call(fallback[k]);
        code.jmp(*end, code.T_NEAR);
    });
    code.L(*end);
    if (!group.write) {
        for (size_t k = 0; k < n; k++)
            ctx.reg_alloc.DefineValue(code, group.members[k], Xbyak::Reg64{value_idx[k]});
    }
    ps4_mem_groups_emitted++;
    PS4ArStatBump(2);
}

void A64EmitX64::EmitA64ReadMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<8, &A64::UserCallbacks::MemoryRead8>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<16, &A64::UserCallbacks::MemoryRead16>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<32, &A64::UserCallbacks::MemoryRead32>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<64, &A64::UserCallbacks::MemoryRead64>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<8, &A64::UserCallbacks::MemoryWrite8>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<16, &A64::UserCallbacks::MemoryWrite16>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<32, &A64::UserCallbacks::MemoryWrite32>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<64, &A64::UserCallbacks::MemoryWrite64>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<128, &A64::UserCallbacks::MemoryWrite64>(ctx, inst);
}

void A64EmitX64::EmitA64ClearExclusive(A64EmitContext&, IR::Inst*) {
    code.mov(code.byte[code.ABI_JIT_PTR + offsetof(A64JitState, exclusive_state)], u8(0));
}

void A64EmitX64::EmitA64ExclusiveReadMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<8, &A64::UserCallbacks::MemoryRead8>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<8, &A64::UserCallbacks::MemoryRead8>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<16, &A64::UserCallbacks::MemoryRead16>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<16, &A64::UserCallbacks::MemoryRead16>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<32, &A64::UserCallbacks::MemoryRead32>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<32, &A64::UserCallbacks::MemoryRead32>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<64, &A64::UserCallbacks::MemoryRead64>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<64, &A64::UserCallbacks::MemoryRead64>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<8, &A64::UserCallbacks::MemoryWriteExclusive8>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<8, &A64::UserCallbacks::MemoryWriteExclusive8>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<16, &A64::UserCallbacks::MemoryWriteExclusive16>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<16, &A64::UserCallbacks::MemoryWriteExclusive16>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<32, &A64::UserCallbacks::MemoryWriteExclusive32>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<32, &A64::UserCallbacks::MemoryWriteExclusive32>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<64, &A64::UserCallbacks::MemoryWriteExclusive64>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<64, &A64::UserCallbacks::MemoryWriteExclusive64>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<128, &A64::UserCallbacks::MemoryWriteExclusive128>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<128, &A64::UserCallbacks::MemoryWriteExclusive128>(ctx, inst);
    }
}

void A64EmitX64::EmitCheckMemoryAbort(A64EmitContext&, IR::Inst* inst, Xbyak::Label* end) {
    if (!conf.check_halt_on_memory_access) {
        return;
    }

    Xbyak::Label skip;

    const A64::LocationDescriptor current_location{IR::LocationDescriptor{inst->GetArg(0).GetU64()}};

    code.test(dword[code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)], static_cast<u32>(HaltReason::MemoryAbort));
    if (end) {
        code.jz(*end, code.T_NEAR);
    } else {
        code.jz(skip, code.T_NEAR);
    }
    code.mov(rax, current_location.PC());
    code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
    code.ForceReturnFromRunCode();
    code.L(skip);
}

}  // namespace Dynarmic::Backend::X64
