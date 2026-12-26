// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <fmt/format.h>

#include "common/ps4_fast_lock.h"
#include "video_core/host1x/syncpoint_manager.h"
#include "video_core/ps4_hang_diag.h"

// 0.6.0 (agent X): kernel-side hang diagnostics (core/hle/kernel k_thread.cpp, k_server_session.cpp).
extern "C" __attribute__((weak)) int ps4_kernel_dummy_threads_debug(char* buf, int size);
extern "C" __attribute__((weak)) int ps4_kernel_ipc_debug(char* buf, int size);

namespace Tegra {

namespace Host1x {

namespace {
// 0.8.2 (agent Q): what holds the syncpoint lock, for the hang dump (relaxed stores, no behaviour change).
// Declared after the scoped_lock, so it is cleared before the lock is released.
struct HolderMark {
    explicit HolderMark(const char* what) {
        VideoCommon::PS4HangDiag::sp_lock_holder.store(what, std::memory_order_relaxed);
    }
    ~HolderMark() {
        VideoCommon::PS4HangDiag::sp_lock_holder.store(nullptr, std::memory_order_relaxed);
    }
};
} // namespace

SyncpointManager::ActionHandle SyncpointManager::RegisterAction(
    std::atomic<u32>& syncpoint, std::list<RegisteredAction>& action_storage, u32 expected_value,
    std::function<void()>&& action) {
    if (syncpoint.load(std::memory_order_acquire) >= expected_value) {
        action();
        return {};
    }

    std::scoped_lock lk(guard);
    HolderMark mark("RegisterAction");
    if (syncpoint.load(std::memory_order_relaxed) >= expected_value) {
        action();
        return {};
    }
    auto it = action_storage.begin();
    while (it != action_storage.end()) {
        if (it->expected_value >= expected_value) {
            break;
        }
        ++it;
    }
    return action_storage.emplace(it, expected_value, std::move(action));
}

void SyncpointManager::DeregisterAction(std::list<RegisteredAction>& action_storage,
                                        const ActionHandle& handle) {
    std::scoped_lock lk(guard);
    HolderMark mark("DeregisterAction");

    // We want to ensure the iterator still exists prior to erasing it
    // Otherwise, if an invalid iterator was passed in then it could lead to UB
    // It is important to avoid UB in that case since the deregister isn't called from a locked
    // context
    for (auto it = action_storage.begin(); it != action_storage.end(); it++) {
        if (it == handle) {
            action_storage.erase(it);
            return;
        }
    }
}

void SyncpointManager::DeregisterGuestAction(u32 syncpoint_id, const ActionHandle& handle) {
    DeregisterAction(guest_action_storage[syncpoint_id], handle);
}

void SyncpointManager::DeregisterHostAction(u32 syncpoint_id, const ActionHandle& handle) {
    DeregisterAction(host_action_storage[syncpoint_id], handle);
}

void SyncpointManager::IncrementGuest(u32 syncpoint_id) {
    VideoCommon::PS4HangDiag::sp_increment_id.store(syncpoint_id, std::memory_order_relaxed);
    Increment(syncpoints_guest[syncpoint_id], wait_guest_cv, guest_action_storage[syncpoint_id]);
}

void SyncpointManager::IncrementHost(u32 syncpoint_id) {
    VideoCommon::PS4HangDiag::sp_increment_id.store(syncpoint_id + 0x10000, std::memory_order_relaxed);
    Increment(syncpoints_host[syncpoint_id], wait_host_cv, host_action_storage[syncpoint_id]);
}

void SyncpointManager::WaitGuest(u32 syncpoint_id, u32 expected_value) {
    Wait(syncpoints_guest[syncpoint_id], wait_guest_cv, expected_value);
}

void SyncpointManager::WaitHost(u32 syncpoint_id, u32 expected_value) {
    Wait(syncpoints_host[syncpoint_id], wait_host_cv, expected_value);
}

void SyncpointManager::Increment(std::atomic<u32>& syncpoint, std::condition_variable& wait_cv,
                                 std::list<RegisteredAction>& action_storage) {
    auto new_value{syncpoint.fetch_add(1, std::memory_order_acq_rel) + 1};

    std::scoped_lock lk(guard);
    HolderMark mark("Increment (running syncpoint actions, e.g. a frame composite)");
    VideoCommon::PS4HangDiag::sp_actions_run.store(0, std::memory_order_relaxed);
    auto it = action_storage.begin();
    while (it != action_storage.end()) {
        if (it->expected_value > new_value) {
            break;
        }
        VideoCommon::PS4HangDiag::sp_actions_run.fetch_add(1, std::memory_order_relaxed);
        it->action();
        it = action_storage.erase(it);
    }
    wait_cv.notify_all();
}

void SyncpointManager::Wait(std::atomic<u32>& syncpoint, std::condition_variable& wait_cv,
                            u32 expected_value) {
    const auto pred = [&]() { return syncpoint.load(std::memory_order_acquire) >= expected_value; };
    if (pred()) {
        return;
    }

    std::unique_lock lk(guard);
    wait_cv.wait(lk, pred);
}

// 1.1.0 (agent BI): gpu-fast-lock waiters (texture/buffer/query cache locks) for the hang dump.
static std::string FastLockSummary() {
    namespace F = Common::FastLockDetail;
    const auto r = std::memory_order_relaxed;
    const std::int64_t n = F::sleepers.load(r);
    const std::int64_t since = F::oldest_sleep_ms.load(r);
    return fmt::format("; gpu-fast-lock: {} threads asleep{}, sleeps {}, lost wakeups recovered {} (late re-checks {})",
                       n, (n > 0 && since) ? fmt::format(" (longest ~{} ms)", F::NowMs() - since) : std::string(),
                       F::sleeps_total.load(r), F::lost_recovered.load(r), F::late_rechecks.load(r));
}

// 0.8.2 (agent Q): Vulkan scheduler work queue state for the hang dump (vk-freeze-guard counters).
static std::string VulkanQueueSummary() {
    namespace D = VideoCommon::PS4HangDiag;
    const auto r = std::memory_order_relaxed;
    const std::int64_t since = D::vk_wait_worker_since_ms.load(r);
    return fmt::format("; vulkan worker (vk-freeze-guard {}): queue {} chunks, worker {}, GPU thread {}; chunks "
                       "dispatched {} executed {}, WaitWorker calls {}; lost wakeups recovered: worker {}, "
                       "WaitWorker {}, kicks {}, other GPU/present waits {}",
                       D::VkFreezeGuard() ? "on" : "off", D::vk_queue_depth.load(r),
                       D::vk_worker_idle.load(r) ? "asleep" : "busy",
                       since ? fmt::format("in WaitWorker for {} ms", D::NowMs() - since) : std::string("not in WaitWorker"),
                       D::vk_chunks_dispatched.load(r), D::vk_chunks_executed.load(r), D::vk_wait_worker_calls.load(r),
                       D::vk_worker_lost.load(r), D::vk_gpu_lost.load(r), D::vk_kicks.load(r),
                       D::vk_other_lost.load(r)) +
           FastLockSummary();
}

std::string SyncpointManager::DebugSummary() {
    std::string out;
    // Only if free: a thread stuck holding it must not take the caller (the main loop) down too.
    std::unique_lock lk{guard, std::try_to_lock};
    if (!lk.owns_lock()) {
        // 0.8.2 (agent Q): still print the lock-free counters (no kernel calls: those take locks).
        namespace D = VideoCommon::PS4HangDiag;
        const auto r = std::memory_order_relaxed;
        const char* holder = D::sp_lock_holder.load(r);
        const u32 sp = D::sp_increment_id.load(r);
        out = fmt::format(" (syncpoint lock held by another thread: {}; last increment {} syncpoint {}, action {})",
                          holder ? holder : "unknown", sp >= 0x10000 ? "host" : "guest", sp & 0xffff,
                          D::sp_actions_run.load(r));
        out += fmt::format("; gpu thread: commands pushed {} popped {} done {} (last kind {}); dma: method {:#x} "
                           "subchannel {} method_count {}",
                           D::gpu_cmds_pushed.load(r), D::gpu_cmds_popped.load(r), D::gpu_cmds_done.load(r),
                           D::gpu_last_kind.load(r), D::dma_method.load(r), D::dma_subchannel.load(r),
                           D::dma_method_count.load(r));
        out += VulkanQueueSummary();
        return out;
    }
    for (size_t id = 0; id < NUM_MAX_SYNCPOINTS; id++) {
        const u32 guest = syncpoints_guest[id].load(std::memory_order_acquire);
        const u32 host = syncpoints_host[id].load(std::memory_order_acquire);
        if (guest == 0 && host == 0 && guest_action_storage[id].empty() && host_action_storage[id].empty())
            continue;
        out += fmt::format(" [{}: guest {} host {}", id, guest, host);
        for (const auto& action : guest_action_storage[id])
            out += fmt::format(", guest waits {}", action.expected_value);
        for (const auto& action : host_action_storage[id])
            out += fmt::format(", host waits {}", action.expected_value);
        out += "]";
    }
    { // 0.5.0 hang diagnostic (research/pico-hang-0.5.0.md)
        namespace D = VideoCommon::PS4HangDiag;
        const auto r = std::memory_order_relaxed;
        out += fmt::format("; gpu thread: commands pushed {} popped {} done {} (last kind {}); dma: dispatches {}, "
                           "lists left {}, method {:#x} subchannel {} method_count {} non_incrementing {}",
                           D::gpu_cmds_pushed.load(r), D::gpu_cmds_popped.load(r), D::gpu_cmds_done.load(r),
                           D::gpu_last_kind.load(r), D::dma_dispatches.load(r), D::dma_lists_left.load(r),
                           D::dma_method.load(r), D::dma_subchannel.load(r), D::dma_method_count.load(r),
                           D::dma_non_incrementing.load(r));
        out += fmt::format("; gpu-cv-timed {}: timeout re-checks with work: fence thread {} ({} waited >= 50 ms), "
                           "GPU queue {} ({} waited >= 50 ms); cv-notify-locked {}",
                           D::GpuCvTimed() ? "on" : "off", D::fence_cv_recovered.load(r), D::fence_cv_lost.load(r),
                           D::gpu_queue_recovered.load(r), D::gpu_queue_lost.load(r),
                           D::CvNotifyLocked() ? "on" : "off");
        out += VulkanQueueSummary();
        char kbuf[1536];
        if (ps4_kernel_ipc_debug && ps4_kernel_ipc_debug(kbuf, sizeof(kbuf)) > 0)
            out += fmt::format("; {}", kbuf);
        if (ps4_kernel_dummy_threads_debug && ps4_kernel_dummy_threads_debug(kbuf, sizeof(kbuf)) > 0)
            out += fmt::format("; {}", kbuf);
    }
    return out;
}

} // namespace Host1x

} // namespace Tegra
