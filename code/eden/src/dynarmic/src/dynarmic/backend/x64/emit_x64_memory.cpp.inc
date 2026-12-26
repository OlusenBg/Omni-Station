/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#define CONCATENATE_TOKENS(x, y) CONCATENATE_TOKENS_IMPL(x, y)
#define CONCATENATE_TOKENS_IMPL(x, y) x##y

#define AxxEmitX64 CONCATENATE_TOKENS(Axx, EmitX64)

#ifdef __OPENORBIS__
// Eden's externals/ps4sup/stub.cpp: counts fastmem faults for the lag spike trace. (C linkage:
// this file is included inside dynarmic's namespace.)
extern "C" void ps4_count_fastmem_fault();
// 0.3.0 (agent N, common/host_memory.cpp): the kind of this thread's last fastmem fault, or -1.
extern "C" __attribute__((weak)) int ps4_fastmem_take_fault_kind();
// 0.4.0 (agent R): the host address of this thread's current fault (backend/exception_handler_posix.cpp)
// and the fault-region histogram (externals/ps4sup/stub.cpp, /data/switch-emu/jit-fault-regions).
extern "C" __attribute__((weak)) unsigned long long ps4_jit_fault_host_address();
extern "C" __attribute__((weak)) void ps4_fault_region_note(unsigned long long guest_address, int kind);
// 1.1.0 (agent AU, externals/ps4sup/stub.cpp): per-block fault table for the "jit: 1.1.0 fault blocks"
// line - the faulting block's guest PC, the guest address, the fault kind, and what the handler did
// (bit 0: the fault added a mark, bit 1: old copy, bit 2: the block was invalidated).
extern "C" __attribute__((weak)) void ps4_fault_pc_note(unsigned long long guest_pc, unsigned long long guest_address, int kind, int what);
#endif
#define AxxEmitContext CONCATENATE_TOKENS(Axx, EmitContext)
#define AxxJitState CONCATENATE_TOKENS(Axx, JitState)
#define AxxUserConfig Axx::UserConfig

namespace {
using Vector = std::array<u64, 2>;
}

#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4Fastmem (host builds: tests)
namespace {
/// 1.1.0 jit-base-mark (ps4_fastmem_share.h): the IR name of the value a memory access's address is
/// "+ immediate" from (Add32/Add64 with an immediate and no carry-in, followed a few levels), or of
/// the address itself; 0 for an immediate address (or an unnamed value).
const IR::Inst* PS4AddressRoot(const IR::Inst* inst) {
    IR::Value v = inst->GetArg(1);
    for (int depth = 0; depth < 8 && !v.IsImmediate(); depth++) {
        const IR::Inst* const a = v.GetInst();
        const IR::Opcode op = a->GetOpcode();
        if ((op == IR::Opcode::Add64 || op == IR::Opcode::Add32) && !a->GetArg(0).IsImmediate() && a->GetArg(1).IsImmediate()
            && a->GetArg(2).IsImmediate() && !a->GetArg(2).GetU1()) {
            v = a->GetArg(0);
            continue;
        }
        return a;
    }
    return v.IsImmediate() ? nullptr : v.GetInst();
}
unsigned PS4AddressBase(const IR::Inst* inst) {
    const IR::Inst* const root = PS4AddressRoot(inst);
    return root ? root->GetName() : 0;
}
/// 1.1.0 jit-sp-pagetable: the address is the guest SP + immediate.
bool PS4AddressIsSp(const IR::Inst* inst) {
    const IR::Inst* const root = PS4AddressRoot(inst);
    return root && root->GetOpcode() == IR::Opcode::A64GetSP;
}
}  // namespace
#endif

std::optional<AxxEmitX64::DoNotFastmemMarker> AxxEmitX64::ShouldFastmem(AxxEmitContext& ctx, IR::Inst* inst) const {
    if (!conf.fastmem_pointer || !exception_handler.SupportsFastmem()) {
        return std::nullopt;
    }

    const auto marker = std::make_tuple(ctx.Location(), inst->GetName());
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4Fastmem (host builds: tests)
    if (ps4_sp_pagetable_block && PS4AddressIsSp(inst)) // 1.1.0 jit-sp-pagetable (switched on)
        return std::nullopt;
#endif
    if (do_not_fastmem.count(marker) > 0) {
        return std::nullopt;
    }
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4Fastmem (host builds: tests)
    // PS4: an access (0.3.0, per-site mode) or a whole block that faulted once, on any core, uses
    // no fastmem (ps4_fastmem_share.h).
    if (!ps4_fault_legacy) {
        const u64 location = static_cast<IR::LocationDescriptor>(ctx.Location()).Value();
        bool marked;
        if (ps4_mark_cache) {
            // 1.1.0 (agent AV) jit-mark-cache: the block's marks once per Emit (PS4Fastmem::GetBlockMarks);
            // per-access lookups only when the block has site/base marks. Same answers as IsMarked.
            if (!ps4_mark_cache_valid || ps4_mark_cache_location != location) {
                const PS4Fastmem::BlockMarkState st = PS4Fastmem::GetBlockMarks(*conf.fastmem_pointer, location, ps4_is_a64);
                ps4_mark_cache_valid = true;
                ps4_mark_cache_location = location;
                ps4_mark_cache_block = st.block;
                ps4_mark_cache_sites = st.sites;
            }
            if (ps4_mark_cache_block)
                marked = true;
            else if (!ps4_per_site || !ps4_mark_cache_sites)
                marked = false;
            else
                marked = PS4Fastmem::IsMarked(*conf.fastmem_pointer, location, ps4_is_a64, inst->GetName(), ps4_per_site,
                                              ps4_base_mark ? PS4AddressBase(inst) : 0);
        } else {
            marked = PS4Fastmem::IsMarked(*conf.fastmem_pointer, location, ps4_is_a64, inst->GetName(), ps4_per_site,
                                          ps4_base_mark ? PS4AddressBase(inst) : 0);
        }
        if (marked)
            return std::nullopt;
    }
#endif
    return marker;
}

FakeCall AxxEmitX64::FastmemCallback(u64 rip_) {
    const auto iter = fastmem_patch_info.find(rip_);
    if (iter != fastmem_patch_info.end()) {
#ifdef __OPENORBIS__
        ps4_count_fastmem_fault(); // lag spike diagnostics
#endif
        FakeCall result{
            .call_rip = iter->second.callback,
            .ret_rip = iter->second.resume_rip,
        };
        if (iter->second.recompile) {
            const auto marker = iter->second.marker;
            // (The PS4 build used to wait for 64 faults here, while its page-table path was broken
            // and every slow access was a callback; with that fixed, one signal per access site
            // is cheaper than repeated faults - each is a kernel signal on the PS4.)
            do_not_fastmem.insert(marker);
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4Fastmem (host builds: tests)
            bool invalidate = true;
            if (!ps4_fault_legacy) {
                // Is the faulting code this core's current copy of the block, or an older one (the
                // rest of the run that faulted first, or one entered through a stale RSB entry)?
                bool current = false;
                if (const auto it = block_descriptors.find(std::get<0>(marker)); it != block_descriptors.end()) {
                    const u64 entry = std::bit_cast<u64>(it->second.entrypoint);
                    current = rip_ >= entry && rip_ < entry + it->second.size;
                }
                // The whole block, for every core: one fault and one recompile per block per core
                // at most, instead of one per access site per core. 0.3.0 (per-site mode): only
                // this access, for every core (the whole block after a few distinct sites).
#ifdef __OPENORBIS__
                const int fault_kind = ps4_fastmem_take_fault_kind ? ps4_fastmem_take_fault_kind() : -1;
                if (ps4_fault_region_note && ps4_jit_fault_host_address) // (a no-op unless jit-fault-regions)
                    ps4_fault_region_note(ps4_jit_fault_host_address() - static_cast<unsigned long long>(*conf.fastmem_pointer),
                                          fault_kind);
#else
                const int fault_kind = std::getenv("EDEN_JIT_TEST_FAULT_KIND") ? std::atoi(std::getenv("EDEN_JIT_TEST_FAULT_KIND")) : -1;
#endif
                // jit-unmappable-block: the page can never be mapped - the whole block at once.
                const bool whole_block = !ps4_per_site || (ps4_unmappable_block && fault_kind == 4);
                bool new_mark = !whole_block
                    ? PS4Fastmem::MarkSite(*conf.fastmem_pointer, std::get<0>(marker).Value(), ps4_is_a64, std::get<1>(marker), this,
                                           ps4_base_mark ? iter->second.ps4_base : 0)
                    : PS4Fastmem::Mark(*conf.fastmem_pointer, std::get<0>(marker).Value(), ps4_is_a64, this);
                // 1.1.0 jit-sp-pagetable: count unmappable faults at SP-based accesses.
                if (fault_kind == 4 && iter->second.ps4_sp) {
                    PS4Fastmem::Stat(PS4Fastmem::SpFault);
                    if (ps4_sp_pagetable && PS4Fastmem::NoteSpFault())
                        PS4Fastmem::Stat(PS4Fastmem::SpPageTableActivated);
                }
                // 1.1.0 jit-base-mark: the page can never be mapped - the block's other accesses off
                // the same base hit it too; mark them now instead of one fault + recompile each.
                if (!whole_block && ps4_base_mark && fault_kind == 4 && iter->second.ps4_base != 0 &&
                    PS4Fastmem::MarkBase(*conf.fastmem_pointer, std::get<0>(marker).Value(), ps4_is_a64, iter->second.ps4_base, this)) {
                    PS4Fastmem::Stat(PS4Fastmem::BaseMarked);
                    new_mark = true; // (also when the site itself was marked before and its base was not)
                }
                if (new_mark) {
                    PS4Fastmem::Stat(PS4Fastmem::BlockMarked);
                } else {
                    PS4Fastmem::Stat(PS4Fastmem::StaleCopy);
                    PS4Fastmem::Stat(current ? PS4Fastmem::StaleOtherCore : PS4Fastmem::StaleOldCopy);
                }
                if (ps4_site_patch) {
                    // The rest of this copy (still running) takes the slow path without faulting.
                    PS4PatchBlockSites(rip_);
                    // An old copy: the current one (compiled after the mark, without fastmem) stays -
                    // unless this fault added a site mark the current copy was compiled without.
                    invalidate = current || (ps4_per_site && new_mark);
                } else if (ps4_stale_fix) {
                    // 1.1.0 jit-stale-fault (shared cache, no site patching there): the same rule.
                    // Every new mark invalidates the copy that is current at that moment (under the
                    // compile lock, which this handler holds), so a copy that is current now and
                    // isn't the faulting one was compiled after this site's mark: keep it.
                    invalidate = current || new_mark;
                    if (!invalidate)
                        PS4Fastmem::Stat(PS4Fastmem::StaleKept);
                }
                // jit-stale-fault: this core's next dispatch of the block must not jump straight back
                // into this (now dropped) copy through its fast dispatch table or RSB - each such
                // entry faulted again until the core happened to drain the invalidation log.
                if (ps4_stale_fix && ps4_fault_forget && ps4_fault_forget(this, std::get<0>(marker).Value()))
                    PS4Fastmem::Stat(PS4Fastmem::FaultRedispatch);
#ifdef __OPENORBIS__
                if (ps4_fault_pc_note && ps4_jit_fault_host_address)
                    ps4_fault_pc_note(static_cast<unsigned long long>(Axx::LocationDescriptor{std::get<0>(marker)}.PC()),
                                      ps4_jit_fault_host_address() - static_cast<unsigned long long>(*conf.fastmem_pointer), fault_kind,
                                      (new_mark ? 1 : 0) | (current ? 0 : 2) | (invalidate ? 4 : 0));
#endif
            }
            PS4Fastmem::Stat(PS4Fastmem::Recompile);
            if (invalidate) {
                PS4Fastmem::Stat(PS4Fastmem::Invalidated);
                InvalidateBasicBlocks({std::get<0>(marker)});
            }
#else
            InvalidateBasicBlocks({std::get<0>(marker)});
#endif
        }
        return result;
    }
    fmt::print("dynarmic: Segfault happened within JITted code at rip = {:016x}\n"
        "Segfault wasn't at a fastmem patch location!\n", rip_);
    UNREACHABLE(); //("iter != fastmem_patch_info.end()");
}

#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4Fastmem (host builds: tests)
// 0.1.9 (jit-sitepatch): link the plain fastmem sites of the block just emitted into a ring, so a
// fault at one of them can find the others.
void AxxEmitX64::PS4LinkBlockSites() {
    if (ps4_site_patch && !ps4_block_sites.empty()) {
        const std::size_t n = ps4_block_sites.size();
        for (std::size_t i = 0; i < n; i++) {
            if (const auto it = fastmem_patch_info.find(ps4_block_sites[i]); it != fastmem_patch_info.end())
                it->second.ps4_next = ps4_block_sites[(i + 1) % n];
        }
    }
    ps4_block_sites.clear();
}

// 0.1.9 (jit-sitepatch): a fault marked this block (or hit an old copy of a marked one). Rewrite
// each fastmem access of this copy as "jmp <its abort label>": the same slow path the fault
// handler sends it to (the label's code calls the fallback and continues after the access), minus
// the signal. Only this core's thread runs this code, and it is in this signal handler now, so the
// bytes can change under nobody. The bytes after the jmp are never reached (the slow path
// continues at the access's end label, which follows them) and become NOPs.
void AxxEmitX64::PS4PatchBlockSites(u64 rip) {
    const auto first = fastmem_patch_info.find(rip);
    if (first == fastmem_patch_info.end() || first->second.ps4_next == 0)
        return;
    u64 site = rip;
    for (std::size_t guard = 0; guard < 4096; guard++) {
        const auto it = fastmem_patch_info.find(site);
        if (it == fastmem_patch_info.end())
            break;
        FastmemPatchInfo& info = it->second;
        if (!info.ps4_patched && info.ps4_slow != 0) {
            info.ps4_patched = true;
            const s64 rel = static_cast<s64>(info.ps4_slow) - static_cast<s64>(site + 5);
            if (info.ps4_len >= 5 && rel == static_cast<s32>(rel)) {
                u8* const p = std::bit_cast<u8*>(site);
                const s32 rel32 = static_cast<s32>(rel);
                for (std::size_t i = 5; i < info.ps4_len; i++)
                    p[i] = 0x90;
                std::memcpy(p + 1, &rel32, sizeof(rel32));
                p[0] = 0xE9;
                PS4Fastmem::Stat(PS4Fastmem::SitePatched);
            } else {
                PS4Fastmem::Stat(PS4Fastmem::SiteTooShort);
            }
        }
        site = info.ps4_next;
        if (site == rip || site == 0)
            break;
    }
}

// 0.1.9 (jit-xcore): drop this core's copies of blocks other cores marked since the last call.
// Called from the block lookup (between blocks, on this core's thread - where blocks are compiled
// and linked anyway). True when something was dropped (the caller then resets the RSB).
bool AxxEmitX64::PS4DrainSharedMarks() {
    if (!ps4_xcore)
        return false;
    const std::size_t n = PS4Fastmem::log_size.load(std::memory_order_acquire);
    if (n == ps4_mark_cursor)
        return false;
    ::Common::unordered_set<IR::LocationDescriptor> drop;
    std::size_t end = n;
    {
        std::scoped_lock lk{PS4Fastmem::mutex};
        const std::uintptr_t arena = *conf.fastmem_pointer;
        const std::size_t ring = PS4Fastmem::log_ring;
        std::size_t start = ps4_mark_cursor;
        if (ring != 0) {
            // 0.6.0 jit-mark-ring: everything logged so far (writers hold the mutex too); marks
            // already overwritten are skipped (those copies just fault once more).
            end = PS4Fastmem::log_size.load(std::memory_order_relaxed);
            if (end - start > ring)
                start = end - ring;
        }
        for (std::size_t i = start; i < end && (ring != 0 || i < PS4Fastmem::log.size()); i++) {
            const auto& e = PS4Fastmem::log[ring != 0 ? (i & (ring - 1)) : i];
            if (e.owner == this || e.key.arena != arena || e.key.a64 != ps4_is_a64)
                continue;
            const IR::LocationDescriptor loc{e.key.location};
            if (block_descriptors.count(loc) != 0)
                drop.insert(loc);
        }
    }
    ps4_mark_cursor = end;
    if (drop.empty())
        return false;
    for (std::size_t i = 0; i < drop.size(); i++)
        PS4Fastmem::Stat(PS4Fastmem::XcoreDropped);
    InvalidateBasicBlocks(drop);
    return true;
}
#endif

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitMemoryRead(AxxEmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[2].GetImmediateAccType());
    const auto fastmem_marker = ShouldFastmem(ctx, inst);

    if (!conf.page_table && !fastmem_marker) {
        // Neither fastmem nor page table: Use callbacks
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.HostCall(code, nullptr, {}, args[1]);
            if (ordered) {
                code.mfence();
            }
            code.CallFunction(memory_read_128);
            ctx.reg_alloc.DefineValue(code, inst, xmm1);
        } else {
            ctx.reg_alloc.HostCall(code, inst, {}, args[1]);
            if (ordered) {
                code.mfence();
            }
            Devirtualize<callback>(conf.callbacks).EmitCall(code);
            code.ZeroExtendFrom(bitsize, code.ABI_RETURN);
        }
        EmitCheckMemoryAbort(ctx, inst);
        return;
    }

    if (ordered && bitsize == 128) {
        // Required for atomic 128-bit loads/stores
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RDX);
    }

    Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
    // The address's "+ imm" when FoldFastmemAddresses folded it into this access (vaddr = base).
    s64 disp = !inst->GetArg(1).IsImmediate() && ctx.IsFoldedAddressAdd(inst->GetArg(1).GetInst())
        ? static_cast<s64>(inst->GetArg(1).GetInst()->GetArg(1).GetImmediateAsU64()) : 0;
    if (disp != 0 && !fastmem_marker) { // (not expected: the fold checks this) form the address
        const Xbyak::Reg64 full = ctx.reg_alloc.ScratchGpr(code);
        code.lea(full, code.ptr[vaddr + disp]);
        vaddr = full;
        disp = 0;
    }
    const int value_idx = bitsize == 128 ? ctx.reg_alloc.ScratchXmm(code).getIdx() : ctx.reg_alloc.ScratchGpr(code).getIdx();

    const auto wrapped_fn = read_fallbacks[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value_idx)];

    SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();

    if (fastmem_marker) {
        // Use fastmem
        bool require_abort_handling = false;
        const auto src_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling);

        const auto location = EmitReadMemoryMov<bitsize>(code, value_idx, src_ptr + static_cast<size_t>(disp), ordered);
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4Fastmem (host builds: tests)
        const std::size_t ps4_len = static_cast<std::size_t>(code.getCurr() - static_cast<const u8*>(location));
        const u32 ps4_base = ps4_base_mark ? PS4AddressBase(inst) : 0;
        const bool ps4_sp = PS4AddressIsSp(inst);
#endif

        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            code.L(*abort);
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4Fastmem (host builds: tests)
            const u64 ps4_slow = std::bit_cast<u64>(code.getCurr());
#endif
            // A folded displacement: the fallback takes the full address in vaddr's register, which
            // is put back afterwards (lea: the host flags may hold the guest's).
            if (disp != 0) {
                code.lea(vaddr, code.ptr[vaddr + disp]);
            }
            code.call(wrapped_fn);
            const u64 resume = std::bit_cast<u64>(code.getCurr());
            if (disp != 0) {
                code.lea(vaddr, code.ptr[vaddr - disp]);
            }
            EmitCheckMemoryAbort(ctx, inst, end);
            code.jmp(*end, code.T_NEAR);
            u64 fault_entry = std::bit_cast<u64>(wrapped_fn);
            if (disp != 0) { // a fault "calls" this, returning to resume
                fault_entry = std::bit_cast<u64>(code.getCurr());
                code.lea(vaddr, code.ptr[vaddr + disp]);
                code.jmp(reinterpret_cast<const void*>(wrapped_fn), code.T_NEAR);
            }

            [[maybe_unused]] const auto ps4_emplaced = fastmem_patch_info.emplace(
                std::bit_cast<u64>(location),
                FastmemPatchInfo{
                    resume,
                    fault_entry,
                    *fastmem_marker,
                    conf.recompile_on_fastmem_failure,
                });
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4Fastmem (host builds: tests)
            if (ps4_emplaced.second) {
                ps4_emplaced.first->second.ps4_base = ps4_base; // 1.1.0 jit-base-mark
                ps4_emplaced.first->second.ps4_sp = ps4_sp;     // 1.1.0 jit-sp-pagetable
            }
            if (ps4_site_patch && ps4_emplaced.second) {
                ps4_emplaced.first->second.ps4_slow = ps4_slow;
                ps4_emplaced.first->second.ps4_len = static_cast<u8>(std::min<std::size_t>(ps4_len, 255));
                ps4_block_sites.push_back(std::bit_cast<u64>(location));
            }
#endif
        });
    } else {
        // Use page table
        ASSERT(conf.page_table);
        const auto src_ptr = EmitVAddrLookup(code, ctx, bitsize, *abort, vaddr);
        EmitReadMemoryMov<bitsize>(code, value_idx, src_ptr, ordered);

        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            code.L(*abort);
            code.call(wrapped_fn);
            EmitCheckMemoryAbort(ctx, inst, end);
            code.jmp(*end, code.T_NEAR);
        });
    }
    code.L(*end);

    if constexpr (bitsize == 128) {
        ctx.reg_alloc.DefineValue(code, inst, Xbyak::Xmm{value_idx});
    } else {
        ctx.reg_alloc.DefineValue(code, inst, Xbyak::Reg64{value_idx});
    }
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitMemoryWrite(AxxEmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[3].GetImmediateAccType());
    const auto fastmem_marker = ShouldFastmem(ctx, inst);

    if (!conf.page_table && !fastmem_marker) {
        // Neither fastmem nor page table: Use callbacks
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.Use(code, args[1], ABI_PARAM2);
            ctx.reg_alloc.Use(code, args[2], HostLoc::XMM1);
            ctx.reg_alloc.EndOfAllocScope();
            ctx.reg_alloc.HostCall(code, nullptr);
            code.CallFunction(memory_write_128);
        } else {
            ctx.reg_alloc.HostCall(code, nullptr, {}, args[1], args[2]);
            Devirtualize<callback>(conf.callbacks).EmitCall(code);
        }
        if (ordered) {
            code.mfence();
        }
        EmitCheckMemoryAbort(ctx, inst);
        return;
    }

    if (ordered && bitsize == 128) {
        // Required for atomic 128-bit loads/stores
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RDX);
    }

    Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
    const int value_idx = bitsize == 128
                            ? ctx.reg_alloc.UseXmm(code, args[2]).getIdx()
                            : (ordered ? ctx.reg_alloc.UseScratchGpr(code, args[2]).getIdx() : ctx.reg_alloc.UseGpr(code, args[2]).getIdx());
    // The address's "+ imm" when FoldFastmemAddresses folded it into this access (vaddr = base).
    s64 disp = !inst->GetArg(1).IsImmediate() && ctx.IsFoldedAddressAdd(inst->GetArg(1).GetInst())
        ? static_cast<s64>(inst->GetArg(1).GetInst()->GetArg(1).GetImmediateAsU64()) : 0;
    if (disp != 0 && (!fastmem_marker || (bitsize != 128 && vaddr.getIdx() == value_idx))) {
        // Form the address in a register of its own: the fault path can't move vaddr when it is
        // also the value stored (STR X1, [X1, #8]).
        const Xbyak::Reg64 full = ctx.reg_alloc.ScratchGpr(code);
        code.lea(full, code.ptr[vaddr + disp]);
        vaddr = full;
        disp = 0;
    }

    const auto wrapped_fn = write_fallbacks[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value_idx)];

    SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();

    if (fastmem_marker) {
        // Use fastmem
        bool require_abort_handling = false;
        const auto dest_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling);

        const auto location = EmitWriteMemoryMov<bitsize>(code, dest_ptr + static_cast<size_t>(disp), value_idx, ordered);
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4Fastmem (host builds: tests)
        const std::size_t ps4_len = static_cast<std::size_t>(code.getCurr() - static_cast<const u8*>(location));
        const u32 ps4_base = ps4_base_mark ? PS4AddressBase(inst) : 0;
        const bool ps4_sp = PS4AddressIsSp(inst);
#endif

        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            code.L(*abort);
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4Fastmem (host builds: tests)
            const u64 ps4_slow = std::bit_cast<u64>(code.getCurr());
#endif
            // A folded displacement: the fallback takes the full address in vaddr's register, which
            // is put back afterwards (lea: the host flags may hold the guest's).
            if (disp != 0) {
                code.lea(vaddr, code.ptr[vaddr + disp]);
            }
            code.call(wrapped_fn);
            const u64 resume = std::bit_cast<u64>(code.getCurr());
            if (disp != 0) {
                code.lea(vaddr, code.ptr[vaddr - disp]);
            }
            EmitCheckMemoryAbort(ctx, inst, end);
            code.jmp(*end, code.T_NEAR);
            u64 fault_entry = std::bit_cast<u64>(wrapped_fn);
            if (disp != 0) { // a fault "calls" this, returning to resume
                fault_entry = std::bit_cast<u64>(code.getCurr());
                code.lea(vaddr, code.ptr[vaddr + disp]);
                code.jmp(reinterpret_cast<const void*>(wrapped_fn), code.T_NEAR);
            }

            [[maybe_unused]] const auto ps4_emplaced = fastmem_patch_info.emplace(
                std::bit_cast<u64>(location),
                FastmemPatchInfo{
                    resume,
                    fault_entry,
                    *fastmem_marker,
                    conf.recompile_on_fastmem_failure,
                });
#if defined(__OPENORBIS__) || defined(DYNARMIC_PS4_FASTMEM_HOST_TEST) // PS4Fastmem (host builds: tests)
            if (ps4_emplaced.second) {
                ps4_emplaced.first->second.ps4_base = ps4_base; // 1.1.0 jit-base-mark
                ps4_emplaced.first->second.ps4_sp = ps4_sp;     // 1.1.0 jit-sp-pagetable
            }
            if (ps4_site_patch && ps4_emplaced.second) {
                ps4_emplaced.first->second.ps4_slow = ps4_slow;
                ps4_emplaced.first->second.ps4_len = static_cast<u8>(std::min<std::size_t>(ps4_len, 255));
                ps4_block_sites.push_back(std::bit_cast<u64>(location));
            }
#endif
        });
    } else {
        // Use page table
        ASSERT(conf.page_table);
        const auto dest_ptr = EmitVAddrLookup(code, ctx, bitsize, *abort, vaddr);
        EmitWriteMemoryMov<bitsize>(code, dest_ptr, value_idx, ordered);

        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            code.L(*abort);
            code.call(wrapped_fn);
            EmitCheckMemoryAbort(ctx, inst, end);
            code.jmp(*end, code.T_NEAR);
        });
    }
    code.L(*end);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveReadMemory(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor != nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[2].GetImmediateAccType());

    if constexpr (bitsize != 128) {
        using T = mcl::unsigned_integer_of_size<bitsize>;

        ctx.reg_alloc.HostCall(code, inst, {}, args[1]);

        code.mov(code.byte[code.ABI_JIT_PTR + offsetof(AxxJitState, exclusive_state)], u8(1));
        PS4MovUserConfigPtr(code.ABI_PARAM1); // P: shared-cache (per-core conf)
        if (ordered) {
            code.mfence();
        }
        code.CallLambda(
            [](AxxUserConfig& conf, Axx::VAddr vaddr) -> T {
                return conf.global_monitor->ReadAndMark<T>(conf.processor_id, vaddr, [&]() -> T {
                    return (conf.callbacks->*callback)(vaddr);
                });
            });
        code.ZeroExtendFrom(bitsize, code.ABI_RETURN);
    } else {
        const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm(code);
        ctx.reg_alloc.Use(code, args[1], ABI_PARAM2);
        ctx.reg_alloc.EndOfAllocScope();
        ctx.reg_alloc.HostCall(code, nullptr);

        code.mov(code.byte[code.ABI_JIT_PTR + offsetof(AxxJitState, exclusive_state)], u8(1));
        PS4MovUserConfigPtr(code.ABI_PARAM1); // P: shared-cache (per-core conf)
        ctx.reg_alloc.AllocStackSpace(code, 16 + ABI_SHADOW_SPACE);
        code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
        if (ordered) {
            code.mfence();
        }
        code.CallLambda(
            [](AxxUserConfig& conf, Axx::VAddr vaddr, Vector& ret) {
                ret = conf.global_monitor->ReadAndMark<Vector>(conf.processor_id, vaddr, [&]() -> Vector {
                    return (conf.callbacks->*callback)(vaddr);
                });
            });
        code.movups(result, xword[rsp + ABI_SHADOW_SPACE]);
        ctx.reg_alloc.ReleaseStackSpace(code, 16 + ABI_SHADOW_SPACE);

        ctx.reg_alloc.DefineValue(code, inst, result);
    }

    EmitCheckMemoryAbort(ctx, inst);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveWriteMemory(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor != nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[3].GetImmediateAccType());

    if constexpr (bitsize == 128) {
        ctx.reg_alloc.Use(code, args[1], ABI_PARAM2);
        ctx.reg_alloc.Use(code, args[2], HostLoc::XMM1);
        ctx.reg_alloc.EndOfAllocScope();
        ctx.reg_alloc.HostCall(code, inst);
    } else {
        ctx.reg_alloc.HostCall(code, inst, {}, args[1], args[2]);
    }

    const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr(code);
    Xbyak::Label end;
    code.mov(code.ABI_RETURN, u32(1));
    code.movzx(tmp.cvt32(), code.byte[code.ABI_JIT_PTR + offsetof(AxxJitState, exclusive_state)]);
    code.test(tmp.cvt8(), tmp.cvt8());
    code.je(end);
    code.xor_(tmp.cvt32(), tmp.cvt32());
    code.xchg(tmp.cvt8(), code.byte[code.ABI_JIT_PTR + offsetof(AxxJitState, exclusive_state)]);
    PS4MovUserConfigPtr(code.ABI_PARAM1); // P: shared-cache (per-core conf)
    if constexpr (bitsize != 128) {
        using T = mcl::unsigned_integer_of_size<bitsize>;
        code.CallLambda([](AxxUserConfig& conf, Axx::VAddr vaddr, T value) -> u32 {
            return conf.global_monitor->DoExclusiveOperation<T>(conf.processor_id, vaddr, [&](T expected) -> bool {
                return (conf.callbacks->*callback)(vaddr, value, expected);
            }) ? 0 : 1;
        });
        if (ordered) {
            code.mfence();
        }
    } else {
        ctx.reg_alloc.AllocStackSpace(code, 16 + ABI_SHADOW_SPACE);
        code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
        code.movaps(xword[code.ABI_PARAM3], xmm1);
        code.CallLambda([](AxxUserConfig& conf, Axx::VAddr vaddr, Vector& value) -> u32 {
            return conf.global_monitor->DoExclusiveOperation<Vector>(conf.processor_id, vaddr, [&](Vector expected) -> bool {
                return (conf.callbacks->*callback)(vaddr, value, expected);
            }) ? 0 : 1;
        });
        if (ordered) {
            code.mfence();
        }
        ctx.reg_alloc.ReleaseStackSpace(code, 16 + ABI_SHADOW_SPACE);
    }
    code.L(end);

    EmitCheckMemoryAbort(ctx, inst);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveReadMemoryInline(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor && conf.fastmem_pointer);
    if (!exception_handler.SupportsFastmem()) {
        EmitExclusiveReadMemory<bitsize, callback>(ctx, inst);
        return;
    }

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    constexpr bool ordered = true;

    if constexpr (ordered && bitsize == 128) {
        // Required for atomic 128-bit loads/stores
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RDX);
    }

    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
    const int value_idx = bitsize == 128 ? ctx.reg_alloc.ScratchXmm(code).getIdx() : ctx.reg_alloc.ScratchGpr(code).getIdx();
    const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr(code);
    const Xbyak::Reg64 tmp2 = ctx.reg_alloc.ScratchGpr(code);

    const auto wrapped_fn = read_fallbacks[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value_idx)];

    EmitExclusiveLock(code, conf, tmp, tmp2.cvt32());

    code.mov(code.byte[code.ABI_JIT_PTR + offsetof(AxxJitState, exclusive_state)], u8(1));
    PS4MovExclusiveAddressPtr(tmp); // P: shared-cache (per-core monitor slot)
    code.mov(qword[tmp], vaddr);

    const auto fastmem_marker = ShouldFastmem(ctx, inst);
    if (fastmem_marker) {
        SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();
        bool require_abort_handling = false;

        const auto src_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling);

        const auto location = EmitReadMemoryMov<bitsize>(code, value_idx, src_ptr, ordered);

        fastmem_patch_info.emplace(
            std::bit_cast<u64>(location),
            FastmemPatchInfo{
                std::bit_cast<u64>(code.getCurr()),
                std::bit_cast<u64>(wrapped_fn),
                *fastmem_marker,
                conf.recompile_on_exclusive_fastmem_failure,
            });

        code.L(*end);

        if (require_abort_handling) {
            ctx.deferred_emits.emplace_back([=, this] {
                code.L(*abort);
                code.call(wrapped_fn);
                code.jmp(*end, code.T_NEAR);
            });
        }
    } else {
        code.call(wrapped_fn);
    }

    PS4MovExclusiveValuePtr(tmp); // P: shared-cache (per-core monitor slot)
    EmitWriteMemoryMov<bitsize>(code, tmp, value_idx, false);

    EmitExclusiveUnlock(code, conf, tmp, tmp2.cvt32());

    if constexpr (bitsize == 128) {
        ctx.reg_alloc.DefineValue(code, inst, Xbyak::Xmm{value_idx});
    } else {
        ctx.reg_alloc.DefineValue(code, inst, Xbyak::Reg64{value_idx});
    }

    EmitCheckMemoryAbort(ctx, inst);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveWriteMemoryInline(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor && conf.fastmem_pointer);
    if (!exception_handler.SupportsFastmem()) {
        EmitExclusiveWriteMemory<bitsize, callback>(ctx, inst);
        return;
    }

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    constexpr bool ordered = true;

    const auto value = [&] {
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
            ctx.reg_alloc.ScratchGpr(code, HostLoc::RBX);
            ctx.reg_alloc.ScratchGpr(code, HostLoc::RCX);
            ctx.reg_alloc.ScratchGpr(code, HostLoc::RDX);
            return ctx.reg_alloc.UseXmm(code, args[2]);
        } else {
            ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
            return ctx.reg_alloc.UseGpr(code, args[2]);
        }
    }();
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
    const Xbyak::Reg32 status = ctx.reg_alloc.ScratchGpr(code).cvt32();
    const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr(code);
    const Xbyak::Reg64 tmp2 = ctx.reg_alloc.ScratchGpr(code);

    const auto wrapped_fn = exclusive_write_fallbacks[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value.getIdx())];

    EmitExclusiveLock(code, conf, tmp, tmp2.cvt32());

    SharedLabel end = ctx.GenSharedLabel();

    code.mov(status, u32(1));
    code.movzx(tmp.cvt32(), code.byte[code.ABI_JIT_PTR + offsetof(AxxJitState, exclusive_state)]);
    code.test(tmp.cvt8(), tmp.cvt8());
    code.je(*end, code.T_NEAR);
    PS4MovExclusiveAddressPtr(tmp); // P: shared-cache (per-core monitor slot)
    code.cmp(qword[tmp], vaddr);
    code.jne(*end, code.T_NEAR);

    EmitExclusiveTestAndClear(code, conf, vaddr, tmp, rax);

    code.mov(code.byte[code.ABI_JIT_PTR + offsetof(AxxJitState, exclusive_state)], u8(0));
    PS4MovExclusiveValuePtr(tmp); // P: shared-cache (per-core monitor slot)

    if constexpr (bitsize == 128) {
        code.mov(rax, qword[tmp + 0]);
        code.mov(rdx, qword[tmp + 8]);
        if (code.HasHostFeature(HostFeature::SSE41)) {
            code.movq(rbx, value);
            code.pextrq(rcx, value, 1);
        } else {
            code.movaps(xmm0, value);
            code.movq(rbx, xmm0);
            code.punpckhqdq(xmm0, xmm0);
            code.movq(rcx, xmm0);
        }
    } else {
        EmitReadMemoryMov<bitsize>(code, rax.getIdx(), tmp, false);
    }

    const auto fastmem_marker = ShouldFastmem(ctx, inst);
    if (fastmem_marker) {
        SharedLabel abort = ctx.GenSharedLabel();
        bool require_abort_handling = false;

        const auto dest_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling, tmp);

        const auto location = code.getCurr();

        switch (bitsize) {
        case 8:
            code.lock();
            code.cmpxchg(code.byte[dest_ptr], value.cvt8());
            break;
        case 16:
            code.lock();
            code.cmpxchg(word[dest_ptr], value.cvt16());
            break;
        case 32:
            code.lock();
            code.cmpxchg(dword[dest_ptr], value.cvt32());
            break;
        case 64:
            code.lock();
            code.cmpxchg(qword[dest_ptr], value.cvt64());
            break;
        case 128:
            code.lock();
            code.cmpxchg16b(ptr[dest_ptr]);
            break;
        default:
            UNREACHABLE();
        }

        code.setnz(status.cvt8());
        ctx.deferred_emits.emplace_back([=, this] {
            code.L(*abort);
            code.call(wrapped_fn);

            fastmem_patch_info.emplace(
                std::bit_cast<u64>(location),
                FastmemPatchInfo{
                    std::bit_cast<u64>(code.getCurr()),
                    std::bit_cast<u64>(wrapped_fn),
                    *fastmem_marker,
                    conf.recompile_on_exclusive_fastmem_failure,
                });

            code.xor_(status.cvt32(), status.cvt32()); //dep-break
            code.test(code.al, code.al);
            code.setz(status.cvt8());
            code.jmp(*end, code.T_NEAR);
        });
    } else {
        code.call(wrapped_fn);
        code.xor_(status.cvt32(), status.cvt32()); //dep-break
        code.test(code.al, code.al);
        code.setz(status.cvt8());
    }

    code.L(*end);
    EmitExclusiveUnlock(code, conf, tmp, eax);
    ctx.reg_alloc.DefineValue(code, inst, status);
    EmitCheckMemoryAbort(ctx, inst);
}

#undef AxxEmitX64
#undef AxxEmitContext
#undef AxxJitState
#undef AxxUserConfig
