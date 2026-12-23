// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/assert.h"
#include "common/ps4_fixed_mem.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/thread.h"
#include "core/core.h"
#include "core/frontend/graphics_context.h"
#include "video_core/control/scheduler.h"
#include "video_core/dma_pusher.h"
#include "video_core/gpu.h"
#include "video_core/gpu_thread.h"
#include "video_core/host1x/host1x.h"
#include "video_core/ps4_hang_diag.h"
#include "video_core/renderer_base.h"

namespace VideoCommon::GPUThread {

CommandQueue::CommandQueue() {
    static const bool use_small = Common::PS4FixedMem::FlagOptIn(
        "gpu-queue-small", "GPU thread command queue 1024 slots (6 MiB) instead of 4096 (24 MiB)");
    if (use_small) {
        small = std::make_unique<Small>();
    } else {
        big = std::make_unique<Big>();
    }
}

void CommandQueue::NoteFull() {
    // Called with SynchState::write_lock held (single producer).
    ++full_count;
    if (full_count == 1 || full_count % 1000 == 0) {
        Common::PS4FixedMem::Trace("gpu: 0.8.2 GPU command queue full %llu times (1024 slots): the CPU side "
                                   "waited for the GPU thread",
                                   static_cast<unsigned long long>(full_count));
    }
}

ThreadManager::ThreadManager(Core::System& system_)
    : system{system_}
{}

ThreadManager::~ThreadManager() = default;

void ThreadManager::StartThread(VideoCore::RendererBase& renderer, Core::Frontend::GraphicsContext& context, Tegra::Control::Scheduler& scheduler) {
    rasterizer = renderer.ReadRasterizer();
    thread = std::jthread([&](std::stop_token stop_token) {
        Common::SetCurrentThreadName("GPU");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Critical);
        Common::SetCurrentThreadToPerformanceCores();
        system.RegisterHostThread();

        auto current_context = context.Acquire();
        CommandDataContainer next;
        while (!stop_token.stop_requested()) {
            if (PS4HangDiag::GpuCvTimed()) {
                // 0.5.0 gpu-cv-timed: re-check every 5 ms (lost-wakeup recovery).
                bool recovered = false;
                if (!state.queue.PopWaitRecheck(next, stop_token, std::chrono::milliseconds(5), &recovered)) {
                    break;
                }
                if (recovered) {
                    PS4HangDiag::gpu_queue_recovered.fetch_add(1);
                    if (PS4HangDiag::NowMs() - PS4HangDiag::gpu_last_push_ms.load() >= 50)
                        PS4HangDiag::NoteRecovered("the GPU command queue (command queued >= 50 ms)",
                                                   PS4HangDiag::gpu_queue_lost.fetch_add(1) + 1);
                }
            } else {
                state.queue.PopWait(next, stop_token);
            }
            if (stop_token.stop_requested()) {
                break;
            }
            PS4HangDiag::gpu_cmds_popped.fetch_add(1, std::memory_order_relaxed); // 0.5.0 hang diagnostic
            PS4HangDiag::StampGuardEvent(PS4HangDiag::gpu_popped_us); // 0.8.3: a queue slot freed
            PS4HangDiag::gpu_last_kind.store(u32(next.data.index()), std::memory_order_relaxed);
            if (auto* submit_list = std::get_if<SubmitListCommand>(&next.data)) {
                scheduler.Push(system.GPU(), submit_list->channel, std::move(submit_list->entries));
            } else if (std::holds_alternative<GPUTickCommand>(next.data)) {
                system.GPU().TickWork();
            } else if (const auto* flush = std::get_if<FlushRegionCommand>(&next.data)) {
                renderer.ReadRasterizer()->FlushRegion(flush->addr, flush->size);
            } else if (const auto* invalidate = std::get_if<InvalidateRegionCommand>(&next.data)) {
                renderer.ReadRasterizer()->OnCacheInvalidation(invalidate->addr, invalidate->size);
            } else {
                ASSERT(false);
            }
            state.signaled_fence.store(next.fence);
            PS4HangDiag::gpu_cmds_done.fetch_add(1, std::memory_order_relaxed);
            if (next.block) {
                PS4HangDiag::StampGuardEvent(PS4HangDiag::gpu_fence_signal_us);
                // We have to lock the write_lock to ensure that the condition_variable wait not get a
                // race between the check and the lock itself.
                std::scoped_lock lk{state.write_lock};
                state.cv.notify_all();
            }
        }
    });
}

void ThreadManager::SubmitList(s32 channel, Tegra::CommandList&& entries, bool is_async) {
    PushCommand(SubmitListCommand(channel, std::move(entries)), false, is_async);
}

void ThreadManager::FlushRegion(DAddr addr, u64 size, bool is_async) {
    if (!is_async) {
        // Always flush with synchronous GPU mode
        PushCommand(FlushRegionCommand(addr, size), false, is_async);
    }
}

void ThreadManager::TickGPU(bool is_async) {
    PushCommand(GPUTickCommand(), false, is_async);
}

void ThreadManager::InvalidateRegion(DAddr addr, u64 size) {
    rasterizer->OnCacheInvalidation(addr, size);
}

void ThreadManager::FlushAndInvalidateRegion(DAddr addr, u64 size, bool is_async) {
    if (Settings::IsGPULevelHigh()) {
        if (!is_async) {
            PushCommand(FlushRegionCommand(addr, size), false, is_async);
        } else {
            auto& gpu = system.GPU();
            const u64 fence = gpu.RequestFlush(addr, size);
            TickGPU(is_async);
            gpu.WaitForSyncOperation(fence);
        }
    }
    rasterizer->OnCacheInvalidation(addr, size);
}

u64 ThreadManager::PushCommand(CommandData&& command_data, bool block, bool is_async) {
    if (!is_async) {
        // In synchronous GPU mode, block the caller until the command has executed
        block = true;
    }

    std::unique_lock lk(state.write_lock);
    const u64 fence{++state.last_fence};
    state.queue.EmplaceWait(std::move(command_data), fence, block);
    PS4HangDiag::gpu_cmds_pushed.fetch_add(1, std::memory_order_relaxed); // 0.5.0 hang diagnostic
    PS4HangDiag::gpu_last_push_ms.store(PS4HangDiag::NowMs(), std::memory_order_relaxed);

    if (block) {
        // 0.8.3 vk-freeze-guard: 5 ms re-checks (off: upstream untimed wait).
        PS4HangDiag::GuardedWaitStop(
            state.cv, lk, thread.get_stop_token(),
            [this, fence] { return fence <= state.signaled_fence.load(std::memory_order_relaxed); },
            "a CPU thread waiting for a blocking GPU command", PS4HangDiag::gpu_fence_signal_us);
    }

    return fence;
}

} // namespace VideoCommon::GPUThread
