// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2019 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <signal.h>
#ifdef __OPENORBIS__
#include <x86intrin.h>
#endif

#include <algorithm>
#include <bit>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>

#include "common/container/unordered_map.h"
#include <fmt/format.h>
#include <sys/mman.h>

#include "common/assert.h"
#include "common/logging.h"
#include "common/common_types.h"
#include "dynarmic/backend/exception_handler.h"
#include "dynarmic/common/context.h"
#if defined(ARCHITECTURE_x86_64)
#    include "dynarmic/backend/x64/block_of_code.h"
#elif defined(ARCHITECTURE_arm64)
#    include <oaknut/code_block.hpp>
#    include "dynarmic/backend/arm64/abi.h"
#elif defined(ARCHITECTURE_riscv64)
#    include "dynarmic/backend/riscv64/code_block.h"
#elif defined(ARCHITECTURE_loongarch64)
#    include "dynarmic/backend/loongarch64/code_block.h"
#else
#    error "Invalid architecture"
#endif

namespace Dynarmic::Backend {

namespace {

struct CodeBlockInfo {
    u64 size;
    std::function<FakeCall(u64)> cb;
};

class SigHandler {
    auto FindCodeBlockInfo(u64 offset) noexcept {
        return std::find_if(code_block_infos.begin(), code_block_infos.end(), [&](auto const& e) {
            return e.first <= offset && e.first + e.second.size > offset;
        });
    }

    ::Common::unordered_map<u64, CodeBlockInfo> code_block_infos;
    std::shared_mutex code_block_infos_mutex;
    struct sigaction old_sa_segv;
    struct sigaction old_sa_bus;
    std::unique_ptr<uint8_t[]> signal_stack_memory;
    bool supports_fast_mem = true;
public:
    SigHandler() noexcept {
        auto const stack_size = std::max<size_t>(SIGSTKSZ, 2 * 1024 * 1024);
        signal_stack_memory = std::make_unique<uint8_t[]>(stack_size);

        stack_t signal_stack{};
        signal_stack.ss_sp = signal_stack_memory.get();
        signal_stack.ss_size = stack_size;
        signal_stack.ss_flags = 0;
        if (sigaltstack(&signal_stack, nullptr) != 0) {
            fmt::print(stderr, "POSIX SigHandler: init failure at sigaltstack\n");
            supports_fast_mem = false;
            return;
        }

        struct sigaction sa{};
        sa.sa_handler = nullptr;
        sa.sa_sigaction = &SigHandler::SigAction;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGSEGV, &sa, &old_sa_segv) != 0) {
            fmt::print(stderr, "POSIX SigHandler: could not set SIGSEGV handler\n");
            supports_fast_mem = false;
            return;
        }
#if defined(__APPLE__) || defined(__OPENORBIS__)
        // The PS4's FreeBSD kernel may report protection faults as SIGBUS.
        if (sigaction(SIGBUS, &sa, &old_sa_bus) != 0) {
            fmt::print(stderr, "POSIX SigHandler: could not set SIGBUS handler\n");
            supports_fast_mem = false;
            return;
        }
#endif
    }

    void AddCodeBlock(u64 offset, CodeBlockInfo cbi) noexcept {
        std::unique_lock guard(code_block_infos_mutex);
        code_block_infos.insert_or_assign(offset, cbi);
    }
    void RemoveCodeBlock(u64 offset) noexcept {
        std::unique_lock guard(code_block_infos_mutex);
        code_block_infos.erase(offset);
    }

    [[nodiscard]] inline bool SupportsFastmem() const noexcept {
        return supports_fast_mem;
    }

    static void RegisterHandler();
    static void SigAction(int sig, siginfo_t* info, void* raw_context);
};

std::optional<SigHandler> sig_handler;

void SigHandler::RegisterHandler() {
    if (!sig_handler) {
        sig_handler.emplace();
    }
}

#ifdef __OPENORBIS__
// Eden's common/host_memory.cpp: commits emulated DRAM on first touch. Checked before the JIT
// lookup below, which takes every fault in JIT code for a fastmem access - inline page-table
// accesses from JIT code reach uncommitted DRAM too.
extern "C" bool ps4_dram_fault(uintptr_t address);
// 0.1.9: TSC ticks this handler spends on a JIT fastmem fault (externals/ps4sup/stub.cpp).
extern "C" __attribute__((weak)) void ps4_fault_handler_stat(unsigned long long ticks);
// 0.4.0 (agent R): the faulting host address, for the JIT's fault callback (the fault-region
// histogram, jit-fault-regions). Initial-exec TLS: nothing is allocated in the handler.
__attribute__((tls_model("initial-exec"))) thread_local unsigned long long t_ps4_fault_host_address = 0;
#endif

void SigHandler::SigAction(int sig, siginfo_t* info, void* raw_context) {
    DEBUG_ASSERT(sig == SIGSEGV || sig == SIGBUS);
#ifdef __OPENORBIS__
    const unsigned long long ps4_t0 = __rdtsc();
    if (ps4_dram_fault(reinterpret_cast<uintptr_t>(info->si_addr)))
        return;
#endif
    CTX_DECLARE(raw_context);
    {
        std::shared_lock guard(sig_handler->code_block_infos_mutex);
        if (auto const iter = sig_handler->FindCodeBlockInfo(CTX_PC); iter != sig_handler->code_block_infos.end()) {
#ifdef __OPENORBIS__
            t_ps4_fault_host_address = reinterpret_cast<uintptr_t>(info->si_addr);
#endif
            FakeCall fc = iter->second.cb(CTX_PC);
#if defined(ARCHITECTURE_x86_64)
            CTX_SP -= sizeof(u64);
            *std::bit_cast<u64*>(CTX_SP) = fc.ret_rip;
            CTX_PC = fc.call_rip;
#ifdef __OPENORBIS__
            if (ps4_fault_handler_stat)
                ps4_fault_handler_stat(__rdtsc() - ps4_t0);
#endif
#elif defined(ARCHITECTURE_arm64)
            CTX_PC = fc.call_pc;
#elif defined(ARCHITECTURE_riscv64)
            CTX_PC = fc.call_sepc;
#elif defined(ARCHITECTURE_loongarch64)
            CTX_PC = fc.call_pc;
#else
            ASSERT(false);
#endif
            return;
        }
    }
#ifndef __OPENORBIS__
    // (PS4: faults in the on-demand "void" regions come through here all the time; the next
    // handler deals with them, and the crash logger reports real crashes.)
    LOG_ERROR(Core, "Unhandled {} at {:#018x}\n", sig == SIGSEGV ? "SIGSEGV" : "SIGBUS", CTX_PC);
#endif

    {
    struct sigaction* retry_sa = sig == SIGSEGV ? &sig_handler->old_sa_segv : &sig_handler->old_sa_bus;
    if (retry_sa->sa_flags & SA_SIGINFO) {
        retry_sa->sa_sigaction(sig, info, raw_context);
        return;
    }
    if (retry_sa->sa_handler == SIG_DFL) {
        signal(sig, SIG_DFL);
        return;
    }
    if (retry_sa->sa_handler == SIG_IGN) {
        return;
    }
    retry_sa->sa_handler(sig);
    }
}

}  // anonymous namespace

#ifdef __OPENORBIS__
// (outside the anonymous namespace: C linkage, visible to the emitters)
extern "C" unsigned long long ps4_jit_fault_host_address() {
    return t_ps4_fault_host_address;
}
#endif

struct ExceptionHandler::Impl final {
    Impl(u64 offset_, u64 size_)
        : offset(offset_)
        , size(size_)
    {
        SigHandler::RegisterHandler();
    }

    void SetCallback(std::function<FakeCall(u64)> cb) {
        sig_handler->AddCodeBlock(offset, CodeBlockInfo{
            .size = size,
            .cb = cb
        });
    }

    ~Impl() {
        sig_handler->RemoveCodeBlock(offset);
    }

private:
    u64 offset;
    u64 size;
};

ExceptionHandler::ExceptionHandler() = default;
ExceptionHandler::~ExceptionHandler() = default;

#if defined(ARCHITECTURE_x86_64)
void ExceptionHandler::Register(X64::BlockOfCode& code) {
    impl = std::make_unique<Impl>(std::bit_cast<u64>(code.getCode()), code.GetTotalCodeSize());
}
#elif defined(ARCHITECTURE_arm64)
void ExceptionHandler::Register(oaknut::CodeBlock& mem, std::size_t size) {
    impl = std::make_unique<Impl>(std::bit_cast<u64>(mem.ptr()), size);
}
#elif defined(ARCHITECTURE_riscv64)
void ExceptionHandler::Register(RV64::CodeBlock& mem, std::size_t size) {
    impl = std::make_unique<Impl>(std::bit_cast<u64>(mem.ptr<u64>()), size);
}
#elif defined(ARCHITECTURE_loongarch64)
void ExceptionHandler::Register(LoongArch64::CodeBlock& mem, std::size_t size) {
    impl = std::make_unique<Impl>(std::bit_cast<u64>(mem.ptr<u64>()), size);
}
#else
#    error "Invalid architecture"
#endif

bool ExceptionHandler::SupportsFastmem() const noexcept {
    return bool(impl) && sig_handler->SupportsFastmem();
}

void ExceptionHandler::SetFastmemCallback(std::function<FakeCall(u64)> cb) {
    impl->SetCallback(cb);
}

}  // namespace Dynarmic::Backend
