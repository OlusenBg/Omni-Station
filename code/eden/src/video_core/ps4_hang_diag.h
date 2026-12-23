// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// 0.5.0 (agent X, research/pico-hang-0.5.0.md): counters for the Pico Park hang, where the guest
// waits on a GPU syncpoint the GPU thread never reaches while the GPU thread sleeps on an empty
// (?) command queue. Printed with the hang dump's "GPU syncpoints:" line
// (host1x/syncpoint_manager.cpp DebugSummary), they tell apart:
//   - commands still in the GPU thread's queue (pushed > popped): a lost wakeup;
//   - all popped, but the DMA pusher holds unfinished method data (method_count != 0) or
//     queued command lists: the syncpoint-increment words were swallowed as method data;
//   - all popped, nothing pending: the increment was never pushed.
// Diagnostic only, no behaviour change: relaxed stores, a few per GPU command.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <stop_token>
#ifdef __OPENORBIS__
#include <sys/stat.h>
extern "C" __attribute__((weak)) void ps4_boot_trace(const char* line); // externals/ps4sup/crashlog.cpp
#endif

namespace VideoCommon::PS4HangDiag {

inline std::atomic<std::uint64_t> gpu_cmds_pushed{0};  // ThreadManager::PushCommand
inline std::atomic<std::uint64_t> gpu_cmds_popped{0};  // GPU thread, after PopWait
inline std::atomic<std::uint32_t> gpu_last_kind{0};    // variant index of the last popped command
inline std::atomic<std::uint64_t> gpu_cmds_done{0};    // GPU thread, after handling a command
// DmaPusher state after its last DispatchCalls (any channel).
inline std::atomic<std::uint32_t> dma_method{0};
inline std::atomic<std::uint32_t> dma_subchannel{0};
inline std::atomic<std::uint32_t> dma_method_count{0};
inline std::atomic<std::uint32_t> dma_non_incrementing{0};
inline std::atomic<std::uint64_t> dma_lists_left{0};
inline std::atomic<std::uint64_t> dma_dispatches{0};

// 0.5.0 (agent X) /data/switch-emu/gpu-cv-timed (host builds: EDEN_GPU_CV_TIMED=1), default off.
// The Pico Park freezes (034816, 025557, 0.4.0-dev5 031957) are lost condition-variable wakeups:
// the fence thread sleeps in FenceManager::ReleaseThreadFunc's cv.wait with a fence queued, while
// the GPU thread waits for that fence (WaitPendingFences). With the flag, the fence thread and the
// GPU thread's command-queue wait re-check their condition every few ms, so a lost wakeup costs
// a few ms instead of freezing the game. Each such recovery is counted (printed in the hang dump's
// "GPU syncpoints:" line) and the first ones are logged.
inline bool GpuCvTimed() {
    static const bool on = [] {
#ifdef __OPENORBIS__
        struct stat st;
        // 0.6.0: default ON; off switch /data/switch-emu/gpu-cv-timed-off
        const bool f = stat("/data/switch-emu/gpu-cv-timed-off", &st) != 0;
        if (ps4_boot_trace)
            ps4_boot_trace(f ? "gpu: gpu-cv-timed on: fence thread and GPU command queue re-check every 5 ms "
                               "(lost-wakeup recovery)"
                             : "gpu: gpu-cv-timed off (flag file gpu-cv-timed-off)");
        return f;
#else
        const char* e = std::getenv("EDEN_GPU_CV_TIMED");
        return e == nullptr || e[0] != '0';
#endif
    }();
    return on;
}
// 0.6.0 (agent X) /data/switch-emu/cv-notify-locked (host builds: EDEN_CV_NOTIFY_LOCKED=1), default
// off: notify the fence thread while still holding its mutex (FenceManager::SignalFence). The same
// flag covers the HLE service threads' wake-up (core/hle/kernel/k_thread.cpp, which logs the
// status line). Tests the guess that the PS4's pthread_cond loses a signal sent after the unlock.
inline bool CvNotifyLocked() {
    static const bool on = [] {
#ifdef __OPENORBIS__
        struct stat st;
        return stat("/data/switch-emu/cv-notify-locked-off", &st) != 0; // 0.6.0: default ON
#else
        const char* e = std::getenv("EDEN_CV_NOTIFY_LOCKED");
        return e == nullptr || e[0] != '0';
#endif
    }();
    return on;
}
inline std::int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
// 0.6.0: when the fence queue / GPU command queue last went from empty to non-empty. A recovery
// counts as a real lost wakeup only when the work had waited 50 ms or more (benign timer races,
// ~16/s on 0.5.0-dev6, are sub-millisecond).
inline std::atomic<std::int64_t> fence_first_push_ms{0};
inline std::atomic<std::int64_t> gpu_last_push_ms{0};
inline std::atomic<std::uint64_t> fence_cv_lost{0}; // recoveries with the fence queued >= 50 ms
inline std::atomic<std::uint64_t> gpu_queue_lost{0}; // recoveries with a command queued >= 50 ms
inline std::atomic<std::uint64_t> fence_cv_recovered{0}; // fence thread woke by timeout with a fence queued
inline std::atomic<std::uint64_t> gpu_queue_recovered{0}; // GPU thread woke by timeout with a command queued

/// Logs a recovered lost wakeup (the first 20 of each kind, then every 100th).
inline void NoteRecovered(const char* where, std::uint64_t count) {
    if (count > 20 && count % 100 != 0)
        return;
    char line[160];
    std::snprintf(line, sizeof(line), "gpu: gpu-cv-timed: recovered a lost wakeup in %s (%llu so far)", where,
                  static_cast<unsigned long long>(count));
#ifdef __OPENORBIS__
    if (ps4_boot_trace)
        ps4_boot_trace(line);
#else
    std::fprintf(stderr, "%s\n", line);
#endif
}

// 0.8.2 (agent Q) /data/switch-emu/vk-freeze-guard-off (host builds: EDEN_VK_FREEZE_GUARD=0), default ON.
// Metroid Dread froze after 63 min on 0.8.2-dev4 (ps4-logs/dread-crash3-1212): the GPU thread slept in
// Vulkan::Scheduler::WaitWorker (waiting for the work queue to drain, called from PresentManager::Present
// under the syncpoint lock) while the VulkanWorker slept in its own wait - both on event_cv, whose two
// conditions (queue empty / queue not empty) can't both be false: a lost condition-variable wake-up, the
// same PS4 problem gpu-cv-timed covers for the GPU command queue (6 recoveries in that same session).
// event_cv had no timed re-check, so one lost wake-up froze the game for good. With the flag the worker
// and WaitWorker re-check every 5 ms; WaitWorker also wakes the worker again if it sleeps with work queued.
inline bool VkFreezeGuard() {
    static const bool on = [] {
#ifdef __OPENORBIS__
        struct stat st;
        const bool f = stat("/data/switch-emu/vk-freeze-guard-off", &st) != 0;
        if (ps4_boot_trace)
            ps4_boot_trace(f ? "gpu: 0.8.2 vk-freeze-guard on (default; off: vk-freeze-guard-off): Vulkan worker "
                               "queue waits re-check every 5 ms (lost-wakeup recovery); 0.8.3: also fence/tick, pipeline-build, "
                               "present-queue and GPU-command waits"
                             : "gpu: 0.8.2 vk-freeze-guard off (flag file vk-freeze-guard-off)");
        return f;
#else
        const char* e = std::getenv("EDEN_VK_FREEZE_GUARD");
        return e == nullptr || e[0] != '0';
#endif
    }();
    return on;
}
inline std::int64_t NowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
// Vulkan scheduler work queue (vk_scheduler.cpp; written under its queue_mutex, read lock-free by the hang dump).
inline std::atomic<std::uint32_t> vk_queue_depth{0};        // chunks queued for the worker
inline std::atomic<bool> vk_worker_idle{false};              // worker asleep in its wait
inline std::atomic<std::int64_t> vk_first_queued_us{0};      // queue went empty -> non-empty
inline std::atomic<std::int64_t> vk_drained_us{0};           // worker took the last queued chunk
inline std::atomic<std::int64_t> vk_wait_worker_since_ms{0}; // GPU thread inside WaitWorker since (0: not)
inline std::atomic<std::uint64_t> vk_wait_worker_calls{0};
inline std::atomic<std::uint64_t> vk_chunks_dispatched{0};
inline std::atomic<std::uint64_t> vk_chunks_executed{0};
inline std::atomic<std::uint64_t> vk_worker_lost{0};  // worker woke by the re-check with work queued >= 3 ms
inline std::atomic<std::uint64_t> vk_gpu_lost{0};     // WaitWorker woke by the re-check, queue drained >= 3 ms before
inline std::atomic<std::uint64_t> vk_kicks{0};        // WaitWorker re-woke a worker asleep with work queued
// Syncpoint lock (host1x/syncpoint_manager.cpp): what holds it now (nullptr: free), and the last
// syncpoint Increment ran actions for (id, +0x10000 for host syncpoints).
inline std::atomic<const char*> sp_lock_holder{nullptr};
inline std::atomic<std::uint32_t> sp_increment_id{0};
inline std::atomic<std::uint32_t> sp_actions_run{0}; // actions run by the current/last Increment

/// "gpu: freeze-guard: ..." line: the first 20, then every 100th.
inline void NoteFreezeGuard(const char* what, std::uint64_t count, long long waited_us, unsigned queued) {
    if (count > 20 && count % 100 != 0)
        return;
    char line[220];
    std::snprintf(line, sizeof(line),
                  "gpu: freeze-guard: recovered a lost wakeup in %s (waited %lld.%lld ms, %u chunks queued; %llu so far)",
                  what, waited_us / 1000, (waited_us % 1000) / 100, queued, static_cast<unsigned long long>(count));
#ifdef __OPENORBIS__
    if (ps4_boot_trace)
        ps4_boot_trace(line);
#else
    std::fprintf(stderr, "%s\n", line);
#endif
}

// 0.8.3 (agent S): the other untimed condition-variable waits on the GPU/present path get the same
// vk-freeze-guard treatment (same flag, same off switch): MasterSemaphore's fence wait thread and
// tick wait (path without timeline semaphores), the VulkanWorker waiting for an async pipeline build,
// PresentManager's frame queues, the CPU side waiting for a blocking GPU command and for a slot in a
// full GPU command queue. With the guard each re-checks its condition every 5 ms. A wait that the
// re-check ends is counted as a lost wakeup (vk_other_lost, in the hang dump's "vulkan worker" part,
// and "gpu: freeze-guard: recovered a lost wakeup in <site>") only if the event it waited for (stored
// by the notifier in one of the *_us stamps below) happened >= 3 ms earlier: 5 ms timed waits often
// time out just as the notify arrives (research/pico-hang-0.5.0.md 8.3), which is not a lost wakeup.
// Stamps shared by several events are conservative (the newest event wins: never a false count).
// Off (vk-freeze-guard-off): exactly the upstream untimed wait, no stamps.
inline std::atomic<std::uint64_t> vk_other_lost{0};
inline std::atomic<std::int64_t> vk_sem_queued_us{0};       // MasterSemaphore: fence queued for WaitThread
inline std::atomic<std::int64_t> vk_sem_tick_us{0};         // MasterSemaphore: gpu_tick advanced
inline std::atomic<std::int64_t> vk_pipeline_built_us{0};   // any async pipeline build finished
inline std::atomic<std::int64_t> vk_present_event_us{0};    // present/free frame queue changed
inline std::atomic<std::int64_t> gpu_fence_signal_us{0};    // GPU thread signalled a blocking command
inline std::atomic<std::int64_t> gpu_popped_us{0};          // GPU thread took a command (queue slot freed)
constexpr auto kGuardRecheck = std::chrono::milliseconds(5);
constexpr long long kGuardLostUs = 3000;

/// Notifier side: stamp the event (only with the guard on).
inline void StampGuardEvent(std::atomic<std::int64_t>& stamp) {
    if (VkFreezeGuard()) {
        stamp.store(NowUs(), std::memory_order_relaxed);
    }
}

/// Waiter side, after a re-check timeout found the condition true.
inline void NoteGuardRecheck(const char* where, const std::atomic<std::int64_t>& stamp) {
    const long long age_us = NowUs() - stamp.load(std::memory_order_relaxed);
    if (age_us >= kGuardLostUs) {
        NoteFreezeGuard(where, vk_other_lost.fetch_add(1) + 1, age_us, 0);
    }
}

/// cv.wait(lock, pred), re-checked every 5 ms with the guard on.
template <typename Cv, typename Lock, typename Pred>
inline void GuardedWait(Cv& cv, Lock& lock, Pred pred, const char* where, const std::atomic<std::int64_t>& stamp) {
    if (!VkFreezeGuard()) {
        cv.wait(lock, pred);
        return;
    }
    while (!pred()) {
        if (cv.wait_for(lock, kGuardRecheck) == std::cv_status::timeout && pred()) {
            NoteGuardRecheck(where, stamp);
        }
    }
}

/// cv.wait(lock, token, pred) (std::condition_variable_any), re-checked every 5 ms with the guard on.
/// Returns pred() like the upstream call (false only when a stop was requested first).
template <typename Lock, typename Pred>
inline bool GuardedWaitStop(std::condition_variable_any& cv, Lock& lock, std::stop_token token, Pred pred,
                            const char* where, const std::atomic<std::int64_t>& stamp) {
    if (!VkFreezeGuard()) {
        return cv.wait(lock, token, pred);
    }
    while (!pred()) {
        if (token.stop_requested()) {
            return false;
        }
        const auto deadline = std::chrono::steady_clock::now() + kGuardRecheck;
        if (cv.wait_until(lock, token, deadline, pred) && std::chrono::steady_clock::now() >= deadline) {
            NoteGuardRecheck(where, stamp);
        }
    }
    return true;
}

} // namespace VideoCommon::PS4HangDiag
