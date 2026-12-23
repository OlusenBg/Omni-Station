// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <new>
#include <thread>
#include <mutex>
#include <vector>

#include "common/alignment.h"
#include "common/assert.h"
#include "common/fiber.h"
#include "common/ps4_fixed_mem.h"

#include <boost/context/detail/fcontext.hpp>

#ifdef __OPENORBIS__
#include <sys/mman.h>
#endif

namespace Common {

#ifdef __OPENORBIS__
constexpr size_t DEFAULT_STACK_SIZE = 128 * 4096;
#else
constexpr size_t DEFAULT_STACK_SIZE = 512 * 4096;
#endif
constexpr u32 CANARY_VALUE = 0xDEADBEEF;

namespace {

// 0.8.2 (agent P) fiber stacks. Upstream gives every fiber two inline stacks (stack + rewind_stack)
// and zero-fills both; rewind_stack is never used, and thread fibers (ThreadToFiber) run on their
// host thread's own stack, so their inline stack is never used either. heap-census on Metroid
// Dread: 54 + 8 fibers x 1 MiB.
//  - fiber-slim (default on, off: fiber-slim-off): one stack per fiber, none for thread fibers.
//    Stack size unchanged (512 KiB on the PS4). Saves 512 KiB per fiber + 1 MiB per thread fiber.
//  - fiber-stack-kb (opt-in, file holds 64-512): stack size in KiB, with a 16 KiB no-access guard
//    page under each stack (an overflow faults instead of writing into the heap) and a report of
//    the deepest stack use every 30 s ("fiber stacks: ..."). Put 512 in the file to measure at the
//    normal size. If the guard page cannot be set, the normal size is used without a guard.
constexpr size_t GUARD_SIZE = 16 * 1024;
constexpr u8 FILL_BYTE = 0xA5;

struct StackConfig {
    bool slim = false;
    size_t size = DEFAULT_STACK_SIZE;
    bool guard = false; // also turns the watermark report on
};

const StackConfig& Config() {
    static const StackConfig config = [] {
        StackConfig c;
#ifdef __OPENORBIS__
        c.slim = PS4FixedMem::FlagDefaultOn(
            "fiber-slim", "one 512 KiB stack per fiber instead of two, none for thread fibers");
        const long kb = PS4FixedMem::FlagNumber("fiber-stack-kb", 64, 512);
        if (kb > 0 && c.slim) {
            c.size = Common::AlignUp(static_cast<size_t>(kb) * 1024, GUARD_SIZE);
            c.guard = true;
            PS4FixedMem::Trace("memory: 0.8.2 fiber-stack-kb on: fiber stacks %zu KiB with a 16 KiB guard "
                               "page, deepest use reported every 30 s",
                               c.size / 1024);
        }
#endif
        return c;
    }();
    return config;
}

std::atomic<bool> g_guard_failed{false};

struct StackRegistry {
    std::mutex mutex;
    std::vector<std::pair<const u8*, size_t>> stacks; // bottom, size (guarded stacks only)
    std::atomic<u32> yields{0};
    std::chrono::steady_clock::time_point last_report = std::chrono::steady_clock::now();
    size_t deepest_ever = 0;
};

StackRegistry& Registry() {
    static StackRegistry* const r = new StackRegistry(); // never destroyed (fibers may outlive statics)
    return *r;
}

/// Bytes used of a stack filled with FILL_BYTE at creation (it grows down from bottom + size).
size_t StackUsed(const u8* bottom, size_t size) {
    const volatile u8* p = bottom;
    size_t i = 0;
    while (i < size && p[i] == FILL_BYTE) {
        ++i;
    }
    return size - i;
}

void MaybeReportStacks() {
    StackRegistry& r = Registry();
    if ((r.yields.fetch_add(1, std::memory_order_relaxed) & 1023) != 0) {
        return;
    }
    std::unique_lock lk{r.mutex, std::try_to_lock};
    if (!lk.owns_lock()) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - r.last_report < std::chrono::seconds(30)) {
        return;
    }
    r.last_report = now;
    size_t deepest = 0;
    size_t over_75 = 0;
    size_t stack_size = 0;
    for (const auto& [bottom, size] : r.stacks) {
        const size_t used = StackUsed(bottom, size);
        deepest = (std::max)(deepest, used);
        over_75 += used * 4 > size * 3 ? 1 : 0;
        stack_size = size;
    }
    r.deepest_ever = (std::max)(r.deepest_ever, deepest);
    PS4FixedMem::Trace("memory: 0.8.2 fiber stacks: %zu of %zu KiB, deepest use now %zu KiB (ever %zu KiB), "
                       "%zu over 75%%",
                       r.stacks.size(), stack_size / 1024, deepest / 1024, r.deepest_ever / 1024, over_75);
}

} // namespace

struct Fiber::FiberImpl {
    explicit FiberImpl(bool needs_stack) {
        const StackConfig& config = Config();
        if (!config.slim) {
            // Upstream layout: stack + (unused) rewind stack, zero-filled.
            stack_size = DEFAULT_STACK_SIZE;
            alloc_size = 2 * DEFAULT_STACK_SIZE;
            alloc = new u8[alloc_size]();
            stack_limit = alloc;
            return;
        }
        if (!needs_stack) {
            return; // thread fiber: runs on its host thread's stack
        }
#ifdef __OPENORBIS__
        if (config.guard && !g_guard_failed.load(std::memory_order_relaxed)) {
            alloc_size = GUARD_SIZE + config.size;
            alloc = static_cast<u8*>(::operator new(alloc_size, std::align_val_t{GUARD_SIZE}));
            if (mprotect(alloc, GUARD_SIZE, PROT_NONE) == 0) {
                guarded = true;
                stack_size = config.size;
                stack_limit = alloc + GUARD_SIZE;
                std::memset(stack_limit, FILL_BYTE, stack_size);
                StackRegistry& r = Registry();
                std::scoped_lock lk{r.mutex};
                r.stacks.emplace_back(stack_limit, stack_size);
                return;
            }
            ::operator delete(alloc, std::align_val_t{GUARD_SIZE});
            alloc = nullptr;
            if (!g_guard_failed.exchange(true)) {
                PS4FixedMem::Trace("memory: 0.8.2 fiber-stack-kb: guard page could not be set (errno %d), "
                                   "using normal %zu KiB stacks without a guard",
                                   errno, DEFAULT_STACK_SIZE / 1024);
            }
        }
#endif
        stack_size = DEFAULT_STACK_SIZE;
        alloc_size = DEFAULT_STACK_SIZE;
        alloc = new u8[alloc_size]; // no zero-fill: a stack needs none
        stack_limit = alloc;
    }

    ~FiberImpl() {
        if (!alloc) {
            return;
        }
#ifdef __OPENORBIS__
        if (guarded) {
            {
                StackRegistry& r = Registry();
                std::scoped_lock lk{r.mutex};
                std::erase(r.stacks, std::pair<const u8*, size_t>{stack_limit, stack_size});
            }
            mprotect(alloc, GUARD_SIZE, PROT_READ | PROT_WRITE);
            ::operator delete(alloc, std::align_val_t{GUARD_SIZE});
            return;
        }
#endif
        delete[] alloc;
    }

    FiberImpl(const FiberImpl&) = delete;
    FiberImpl& operator=(const FiberImpl&) = delete;

    u32 canary_1 = CANARY_VALUE;
    u8* alloc = nullptr;      // stack memory (owned)
    size_t alloc_size = 0;
    size_t stack_size = 0;
    bool guarded = false;
    u32 canary_2 = CANARY_VALUE;

    boost::context::detail::fcontext_t context{};
    boost::context::detail::fcontext_t rewind_context{};

    std::mutex guard;
    std::function<void()> entry_point;
    std::function<void()> rewind_point;
    std::shared_ptr<Fiber> previous_fiber;

    u8* stack_limit = nullptr;
    bool is_thread_fiber = false;
    bool released = false;
};

void Fiber::SetRewindPoint(std::function<void()>&& rewind_func) {
    impl->rewind_point = std::move(rewind_func);
}

Fiber::Fiber(std::function<void()>&& entry_point_func)
    : impl{std::make_unique<FiberImpl>(true)} {
    impl->entry_point = std::move(entry_point_func);
    u8* stack_base = impl->stack_limit + impl->stack_size;
    impl->context = boost::context::detail::make_fcontext(stack_base, impl->stack_size, [](boost::context::detail::transfer_t transfer) -> void {
        auto* fiber = static_cast<Fiber*>(transfer.data);
        ASSERT(fiber && fiber->impl && fiber->impl->previous_fiber && fiber->impl->previous_fiber->impl);
        ASSERT(fiber->impl->canary_1 == CANARY_VALUE);
        ASSERT(fiber->impl->canary_2 == CANARY_VALUE);
        fiber->impl->previous_fiber->impl->context = transfer.fctx;
        fiber->impl->previous_fiber->impl->guard.unlock();
        fiber->impl->previous_fiber.reset();
        fiber->impl->entry_point();
        UNREACHABLE();
    });
}

Fiber::Fiber() : impl{std::make_unique<FiberImpl>(false)} {}

Fiber::~Fiber() {
    if (!impl->released) {
        // Make sure the Fiber is not being used
        const bool locked = impl->guard.try_lock();
        ASSERT_MSG(locked, "Destroying a fiber that's still running");
        if (locked) {
            impl->guard.unlock();
        }
    }
}

void Fiber::Exit() {
    ASSERT_MSG(impl->is_thread_fiber, "Exiting non main thread fiber");
    if (impl->is_thread_fiber) {
        impl->guard.unlock();
        impl->released = true;
    }
}

void Fiber::YieldTo(std::weak_ptr<Fiber> weak_from, Fiber& to) {
    if (Config().guard) {
        MaybeReportStacks();
    }
    to.impl->guard.lock();
    to.impl->previous_fiber = weak_from.lock();

    auto transfer = boost::context::detail::jump_fcontext(to.impl->context, &to);
    // "from" might no longer be valid if the thread was killed
    if (auto from = weak_from.lock()) {
        if (from->impl->previous_fiber == nullptr) {
            ASSERT(false && "previous_fiber is nullptr!");
        } else {
            from->impl->previous_fiber->impl->context = transfer.fctx;
            from->impl->previous_fiber->impl->guard.unlock();
            from->impl->previous_fiber.reset();
        }
    }
}

std::shared_ptr<Fiber> Fiber::ThreadToFiber() {
    std::shared_ptr<Fiber> fiber = std::shared_ptr<Fiber>{new Fiber()};
    fiber->impl->guard.lock();
    fiber->impl->is_thread_fiber = true;
    return fiber;
}

} // namespace Common
