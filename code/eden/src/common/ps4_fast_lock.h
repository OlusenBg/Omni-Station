// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// 1.1.0 (agent AT): gpu-fast-lock - a user-space lock for the GPU caches' mutexes.
//
// On the PS4 every std::mutex / std::recursive_mutex call is a libkernel pthread call, and even
// uncontended pairs are expensive: in Odyssey (profile-110b) the GPU emulation thread spends ~10%
// of its samples inside pthread lock/unlock, ~2% of it on the query cache's mutex, which only the
// GPU thread ever takes. The texture, buffer and query cache mutexes are taken many times per
// draw (FlushCaching/InnerInvalidation, Draw, FlushRegion for every safe command-list read, ...).
//
// PS4FastLock<Base> is a drop-in Lockable (lock / try_lock / unlock, recursive):
// - uncontended: one atomic compare-exchange to lock and one atomic decrement to unlock, no call
//   into libkernel;
// - contended: a short spin (the other holder is usually on another core), then a classic
//   "benaphore": the waiter counts itself in `count_` and sleeps on a semaphore (std::mutex +
//   std::condition_variable, only touched under contention); unlock hands the lock directly to
//   one sleeper (count_ never drops to 0 while someone waits, so a spinner can't steal it).
// - recursion: the owner is the thread's TCB address (%fs:0 on x86-64 FreeBSD/PS4 and Linux, the
//   same key kernel-tls-fast uses), so the owner check is one load.
//
// Flag: /data/switch-emu/gpu-fast-lock-off (host builds: EDEN_GPU_FAST_LOCK_OFF=1) makes every
// lock created afterwards use the original Base type exactly as before. The flag is read once.

//
// 1.1.0 (agent BI): lost-wakeup safety. The TotK dev24 soak froze after 47 min with CPU core 2 asleep
// forever in SemWait (buffer_cache.mutex, from RasterizerVulkan::OnCPUWrite) while no thread held or
// used the lock: the unlocker's notify (sent after releasing sem_mutex_) was lost - the PS4 condvar
// lost-wakeup class from 0.5.0/0.6.0 (cv-notify-locked, gpu-cv-timed). SemPost now notifies while
// holding sem_mutex_, and SemWait re-checks every 5 ms, so a lost notify costs <= 5 ms instead of a
// freeze. Counters below go into the hang dump (syncpoint_manager.cpp) and the boot trace.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <sys/stat.h>

extern "C" __attribute__((weak)) void ps4_boot_trace(const char* line); // externals/ps4sup/crashlog.cpp

namespace Common {

namespace FastLockDetail {

// Hang-dump counters (all locks together; relaxed, only touched on the contended path).
inline std::atomic<std::int64_t> sleepers{0};          // threads in SemWait now
inline std::atomic<std::int64_t> oldest_sleep_ms{0};   // NowMs() when the longest current sleep began (approx.)
inline std::atomic<std::uint64_t> sleeps_total{0};     // SemWait calls that had to sleep
inline std::atomic<std::uint64_t> lost_recovered{0};   // hand-offs found by the 5 ms re-check, post >= 3 ms old
inline std::atomic<std::uint64_t> late_rechecks{0};    // hand-offs found by the re-check, post < 3 ms old

inline std::int64_t NowMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

#if defined(__x86_64__) && (defined(__OPENORBIS__) || defined(__linux__) || defined(__FreeBSD__))
inline std::uintptr_t ThreadKey() noexcept {
    std::uintptr_t p;
    asm volatile("mov %%fs:0, %0" : "=r"(p));
    return p;
}
inline void CpuRelax() noexcept {
    __builtin_ia32_pause();
}
#else
inline std::uintptr_t ThreadKey() noexcept {
    return 0; // unsupported: Enabled() is false, the Base mutex is used
}
inline void CpuRelax() noexcept {}
#endif

inline bool Enabled() noexcept {
    static const bool on = [] {
#ifdef __OPENORBIS__
        struct stat st;
        const bool off = stat("/data/switch-emu/gpu-fast-lock-off", &st) == 0;
#else
        const char* e = std::getenv("EDEN_GPU_FAST_LOCK_OFF");
        const bool off = e != nullptr && e[0] == '1';
#endif
        const bool f = !off && ThreadKey() != 0;
        if (ps4_boot_trace)
            ps4_boot_trace(f ? "gpu: 1.1.0 gpu-fast-lock on: texture/buffer/query cache locks in user space "
                               "(off: gpu-fast-lock-off)"
                             : "gpu: 1.1.0 gpu-fast-lock off");
        return f;
    }();
    return on;
}

} // namespace FastLockDetail

template <typename Base>
class PS4FastLock {
public:
    PS4FastLock() : fast_{FastLockDetail::Enabled()} {}
    PS4FastLock(const PS4FastLock&) = delete;
    PS4FastLock& operator=(const PS4FastLock&) = delete;

    void lock() {
        if (!fast_) {
            base_.lock();
            return;
        }
        const std::uintptr_t self = FastLockDetail::ThreadKey();
        if (owner_.load(std::memory_order_relaxed) == self) {
            ++depth_;
            return;
        }
        bool acquired = false;
        for (int i = 0; i < kSpin; ++i) {
            int expected = 0;
            if (count_.load(std::memory_order_relaxed) == 0 &&
                count_.compare_exchange_weak(expected, 1, std::memory_order_acquire, std::memory_order_relaxed)) {
                acquired = true;
                break;
            }
            FastLockDetail::CpuRelax();
        }
        if (!acquired && count_.fetch_add(1, std::memory_order_acquire) > 0) {
            SemWait(); // the unlocking thread hands the lock to us
        }
        owner_.store(self, std::memory_order_relaxed);
        depth_ = 1;
    }

    bool try_lock() {
        if (!fast_) {
            return base_.try_lock();
        }
        const std::uintptr_t self = FastLockDetail::ThreadKey();
        if (owner_.load(std::memory_order_relaxed) == self) {
            ++depth_;
            return true;
        }
        int expected = 0;
        if (count_.compare_exchange_strong(expected, 1, std::memory_order_acquire, std::memory_order_relaxed)) {
            owner_.store(self, std::memory_order_relaxed);
            depth_ = 1;
            return true;
        }
        return false;
    }

    void unlock() {
        if (!fast_) {
            base_.unlock();
            return;
        }
        if (--depth_ > 0) {
            return;
        }
        owner_.store(0, std::memory_order_relaxed);
        if (count_.fetch_sub(1, std::memory_order_release) > 1) {
            SemPost(); // someone is waiting (or about to): wake exactly one
        }
    }

private:
    static constexpr int kSpin = 64;

    void SemWait() {
        namespace D = FastLockDetail;
        std::unique_lock lk{sem_mutex_};
        if (sem_count_ == 0) {
            const std::int64_t start = D::NowMs();
            D::sleeps_total.fetch_add(1, std::memory_order_relaxed);
            if (D::sleepers.fetch_add(1, std::memory_order_relaxed) == 0)
                D::oldest_sleep_ms.store(start, std::memory_order_relaxed);
            std::uint64_t lost_no = 0;
            std::int64_t lost_age = 0;
            while (sem_count_ == 0) {
                // Timed: on the PS4 a notify can be lost; the re-check finds the hand-off anyway.
                if (sem_cv_.wait_for(lk, std::chrono::milliseconds(5)) == std::cv_status::timeout &&
                    sem_count_ > 0) {
                    const std::int64_t age = D::NowMs() - post_ms_;
                    if (age >= 3) {
                        lost_no = D::lost_recovered.fetch_add(1, std::memory_order_relaxed) + 1;
                        lost_age = age;
                    } else {
                        D::late_rechecks.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            if (D::sleepers.fetch_sub(1, std::memory_order_relaxed) == 1)
                D::oldest_sleep_ms.store(0, std::memory_order_relaxed);
            --sem_count_;
            lk.unlock();
            // We own the lock now (hand-off); trace outside sem_mutex_, first 20 then every 100th.
            if (lost_no != 0 && ps4_boot_trace && (lost_no <= 20 || lost_no % 100 == 0)) {
                char line[192];
                std::snprintf(line, sizeof(line),
                              "gpu: gpu-fast-lock: recovered a lost wakeup (hand-off %lld ms old, waited %lld ms; "
                              "%llu so far)",
                              static_cast<long long>(lost_age), static_cast<long long>(D::NowMs() - start),
                              static_cast<unsigned long long>(lost_no));
                ps4_boot_trace(line);
            }
            return;
        }
        --sem_count_;
    }

    void SemPost() {
        // Notify while holding sem_mutex_ (cv-notify-locked rule: an unlocked notify can be lost).
        std::scoped_lock lk{sem_mutex_};
        ++sem_count_;
        post_ms_ = FastLockDetail::NowMs();
        sem_cv_.notify_one();
    }

    const bool fast_;
    std::atomic<int> count_{0};               // holders (0/1) + threads waiting for the lock
    std::atomic<std::uintptr_t> owner_{0};    // ThreadKey() of the holder, 0 when free
    int depth_ = 0;                           // recursion depth, only touched by the holder
    std::mutex sem_mutex_;                    // the waiters' semaphore (contention only)
    std::condition_variable sem_cv_;
    int sem_count_ = 0;
    std::int64_t post_ms_ = 0;                // NowMs() of the last SemPost (under sem_mutex_)
    Base base_;                              // used instead of all of the above when !fast_
};

using PS4FastRecursiveMutex = PS4FastLock<std::recursive_mutex>;
using PS4FastMutex = PS4FastLock<std::mutex>;

} // namespace Common
