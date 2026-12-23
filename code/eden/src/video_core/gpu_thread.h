// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <variant>

#include "common/bounded_threadsafe_queue.h"
#include "common/polyfill_thread.h"
#include "video_core/dma_pusher.h"
#include "video_core/framebuffer_config.h"
#include "video_core/ps4_hang_diag.h"

namespace Tegra {
struct FramebufferConfig;
namespace Control {
class Scheduler;
}
} // namespace Tegra

namespace Core {
namespace Frontend {
class GraphicsContext;
}
class System;
} // namespace Core

namespace VideoCore {
class RasterizerInterface;
class RendererBase;
} // namespace VideoCore

namespace VideoCommon::GPUThread {

/// Command to signal to the GPU thread that a command list is ready for processing
struct SubmitListCommand final {
    explicit SubmitListCommand(s32 channel_, Tegra::CommandList&& entries_)
        : channel{channel_}, entries{std::move(entries_)} {}

    s32 channel;
    Tegra::CommandList entries;
};

/// Command to signal to the GPU thread to flush a region
struct FlushRegionCommand final {
    explicit constexpr FlushRegionCommand(DAddr addr_, u64 size_) : addr{addr_}, size{size_} {}

    DAddr addr;
    u64 size;
};

/// Command to signal to the GPU thread to invalidate a region
struct InvalidateRegionCommand final {
    explicit constexpr InvalidateRegionCommand(DAddr addr_, u64 size_) : addr{addr_}, size{size_} {}

    DAddr addr;
    u64 size;
};

/// Command to signal to the GPU thread to flush and invalidate a region
struct FlushAndInvalidateRegionCommand final {
    explicit constexpr FlushAndInvalidateRegionCommand(DAddr addr_, u64 size_)
        : addr{addr_}, size{size_} {}

    DAddr addr;
    u64 size;
};

/// Command to make the gpu look into pending requests
struct GPUTickCommand final {};

using CommandData =
    std::variant<std::monostate, SubmitListCommand, FlushRegionCommand, InvalidateRegionCommand,
                 FlushAndInvalidateRegionCommand, GPUTickCommand>;

struct CommandDataContainer {
    CommandDataContainer() = default;

    explicit CommandDataContainer(CommandData&& data_, u64 next_fence_, bool block_)
        : data{std::move(data_)}, fence{next_fence_}, block(block_) {}

    CommandData data;
    u64 fence{};
    bool block{};
};

/// 0.8.2 gpu-queue-small (agent P; PS4 OPT-IN, on: flag file gpu-queue-small; PM: default off). Each queued
/// command holds a Tegra::CommandList with two 512-entry inline small_vectors (~6 KiB), so the
/// upstream 4096-slot queue is 24 MiB of fixed heap. The PS4 uses 1024 slots (6 MiB). When the queue
/// is full the CPU side waits for the GPU thread, exactly as upstream does at 4096 (counted in
/// "gpu: 0.8.2 GPU command queue full ..." lines); a command is never dropped or overwritten.
class CommandQueue {
public:
    using Big = Common::SPSCQueue<CommandDataContainer>; // upstream: 0x1000 slots
    using Small = Common::SPSCQueue<CommandDataContainer, 0x400>;

    CommandQueue();

    template <typename... Args>
    void EmplaceWait(Args&&... args) noexcept {
        if (small) {
            if (!small->TryEmplace(std::forward<Args>(args)...)) {
                NoteFull();
                if (PS4HangDiag::VkFreezeGuard()) {
                    EmplaceGuarded(*small, std::forward<Args>(args)...);
                } else {
                    small->EmplaceWait(std::forward<Args>(args)...);
                }
            }
        } else if (PS4HangDiag::VkFreezeGuard()) {
            EmplaceGuarded(*big, std::forward<Args>(args)...);
        } else {
            big->EmplaceWait(std::forward<Args>(args)...);
        }
    }

    void PopWait(CommandDataContainer& t, const std::stop_token stop_token) noexcept {
        if (small) {
            small->PopWait(t, stop_token);
        } else {
            big->PopWait(t, stop_token);
        }
    }

    template <typename Rep, typename Period>
    bool PopWaitRecheck(CommandDataContainer& t, const std::stop_token stop_token,
                        std::chrono::duration<Rep, Period> recheck, bool* recovered) noexcept {
        return small ? small->PopWaitRecheck(t, stop_token, recheck, recovered)
                     : big->PopWaitRecheck(t, stop_token, recheck, recovered);
    }

private:
    void NoteFull();

    /// 0.8.3 vk-freeze-guard: a full queue waits for a slot in 5 ms steps instead of an untimed wait.
    /// TryEmplace constructs nothing when it fails, so the arguments can be offered again.
    template <typename Q, typename... Args>
    static void EmplaceGuarded(Q& q, Args&&... args) noexcept {
        while (!q.TryEmplace(std::forward<Args>(args)...)) {
            if (q.WaitNotFullFor(PS4HangDiag::kGuardRecheck)) {
                PS4HangDiag::NoteGuardRecheck("a CPU thread waiting for a slot in the full GPU command queue",
                                              PS4HangDiag::gpu_popped_us);
            }
        }
    }

    std::unique_ptr<Big> big;
    std::unique_ptr<Small> small;
    u64 full_count{};
};

/// Struct used to synchronize the GPU thread
struct SynchState final {
    std::mutex write_lock;
    CommandQueue queue;
    u64 last_fence{};
    std::atomic<u64> signaled_fence{};
    std::condition_variable_any cv;
};

/// Class used to manage the GPU thread
class ThreadManager final {
public:
    explicit ThreadManager(Core::System& system_);
    ~ThreadManager();

    /// Creates and starts the GPU thread.
    void StartThread(VideoCore::RendererBase& renderer, Core::Frontend::GraphicsContext& context,
                     Tegra::Control::Scheduler& scheduler);

    /// Push GPU command entries to be processed
    void SubmitList(s32 channel, Tegra::CommandList&& entries, bool is_async);

    /// Notify rasterizer that any caches of the specified region should be flushed to Switch memory
    void FlushRegion(DAddr addr, u64 size, bool is_async);

    /// Notify rasterizer that any caches of the specified region should be invalidated
    void InvalidateRegion(DAddr addr, u64 size);

    /// Notify rasterizer that any caches of the specified region should be flushed and invalidated
    void FlushAndInvalidateRegion(DAddr addr, u64 size, bool is_async);

    void TickGPU(bool is_async);

private:
    /// Pushes a command to be executed by the GPU thread
    u64 PushCommand(CommandData&& command_data, bool block, bool is_async);

    Core::System& system;
    VideoCore::RasterizerInterface* rasterizer = nullptr;
    SynchState state;
    std::jthread thread;
};

} // namespace VideoCommon::GPUThread
