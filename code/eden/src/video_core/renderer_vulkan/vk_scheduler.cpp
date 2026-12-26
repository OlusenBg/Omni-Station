// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include <fmt/format.h>

#include "video_core/renderer_vulkan/vk_query_cache.h"

#include "common/settings.h"
#include "common/thread.h"
#include "video_core/gpu_logging/gpu_logging.h"
#include "video_core/ps4_hang_diag.h"
#include "video_core/ps4_wake_trim.h"
#include "video_core/renderer_vulkan/vk_command_pool.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_master_semaphore.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/texture_cache/ps4_memory.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

namespace {
// 0.8.2 vk-freeze-guard (video_core/ps4_hang_diag.h): how often the worker queue waits re-check.
namespace FG = VideoCommon::PS4HangDiag;
constexpr auto kFreezeGuardRecheck = std::chrono::milliseconds(5);
constexpr long long kFreezeGuardLostUs = 3000; // woke by the re-check this long after the event: lost wakeup
} // namespace

void Scheduler::CommandChunk::ExecuteAll(vk::CommandBuffer cmdbuf,
                                         vk::CommandBuffer upload_cmdbuf) {
    auto command = first;
    while (command != nullptr) {
        auto next = command->GetNext();
        command->Execute(cmdbuf, upload_cmdbuf);
        command->~Command();
        command = next;
    }
    submit = false;
    command_offset = 0;
    first = nullptr;
    last = nullptr;
}

Scheduler::Scheduler(const Device& device_, StateTracker& state_tracker_)
    : device{device_}, state_tracker{state_tracker_},
      master_semaphore{std::make_unique<MasterSemaphore>(device)},
      command_pool{std::make_unique<CommandPool>(*master_semaphore, device)} {

    AcquireNewChunk();
    AllocateWorkerCommandBuffer();
    worker_thread = std::jthread([this](std::stop_token token) { WorkerThread(token); });
}

Scheduler::~Scheduler() = default;

u64 Scheduler::Flush(VkSemaphore signal_semaphore, VkSemaphore wait_semaphore) {
    // When flushing, we only send data to the worker thread; no waiting is necessary.
    const u64 signal_value = SubmitExecution(signal_semaphore, wait_semaphore);
    AllocateNewContext();
    return signal_value;
}

void Scheduler::Finish(VkSemaphore signal_semaphore, VkSemaphore wait_semaphore) {
    // When finishing, we need to wait for the submission to have executed on the device.
    const u64 presubmit_tick = CurrentTick();
    SubmitExecution(signal_semaphore, wait_semaphore);
    Wait(presubmit_tick);
    AllocateNewContext();
}

void Scheduler::WaitWorker() {
    DispatchWork();

    // Ensure the queue is drained.
    {
        std::unique_lock ql{queue_mutex};
        ++ps4_gpu_waiters; // 1.1.0 gpu-wake-trim: the worker wakes us when its pop empties the queue
        if (FG::VkFreezeGuard()) {
            // 0.8.2 vk-freeze-guard: re-check every 5 ms instead of trusting the worker's wake-up
            // (a lost one froze Metroid Dread here for good), and wake the worker again if it is
            // asleep with work queued (its own wake-up was lost; it also re-checks by itself).
            const std::int64_t start_ms = FG::NowMs();
            FG::vk_wait_worker_calls.fetch_add(1, std::memory_order_relaxed);
            FG::vk_wait_worker_since_ms.store(start_ms, std::memory_order_relaxed);
            bool timed_out = false;
            std::int64_t next_report_ms = start_ms + 2000;
            while (!work_queue.empty()) {
                if (event_cv.wait_for(ql, kFreezeGuardRecheck) != std::cv_status::timeout) {
                    continue;
                }
                timed_out = true;
                if (!work_queue.empty() && FG::vk_worker_idle.load(std::memory_order_relaxed)) {
                    FG::vk_kicks.fetch_add(1, std::memory_order_relaxed);
                    event_cv.notify_all();
                }
                const std::int64_t now_ms = FG::NowMs();
                if (now_ms >= next_report_ms) {
                    next_report_ms = now_ms + 2000;
                    char line[200];
                    std::snprintf(line, sizeof(line),
                                  "gpu: freeze-guard: GPU thread waiting %lld ms for the Vulkan worker: %u chunks "
                                  "queued, worker %s, %llu kicks so far",
                                  static_cast<long long>(now_ms - start_ms), unsigned(work_queue.size()),
                                  FG::vk_worker_idle.load(std::memory_order_relaxed) ? "asleep" : "busy",
                                  static_cast<unsigned long long>(FG::vk_kicks.load(std::memory_order_relaxed)));
#ifdef __OPENORBIS__
                    if (ps4_boot_trace)
                        ps4_boot_trace(line);
#else
                    std::fprintf(stderr, "%s\n", line);
#endif
                }
            }
            if (timed_out) {
                const long long since_drained = FG::NowUs() - FG::vk_drained_us.load(std::memory_order_relaxed);
                if (since_drained >= kFreezeGuardLostUs) {
                    FG::NoteFreezeGuard("WaitWorker (GPU thread missed the queue-drained signal)",
                                        FG::vk_gpu_lost.fetch_add(1) + 1, since_drained, 0);
                }
            }
            FG::vk_wait_worker_since_ms.store(0, std::memory_order_relaxed);
        } else {
            event_cv.wait(ql, [this] { return work_queue.empty(); });
        }
        --ps4_gpu_waiters;
    }

    // Now wait for execution to finish.
    std::scoped_lock el{execution_mutex};
}

void Scheduler::DispatchWork() {
    if (chunk && !chunk->Empty()) {
        // 1.1.0 gpu-wake-trim: notify only when the worker waits for work (count read under the
        // same lock the worker holds while it checks the queue and starts waiting).
        bool wake = true;
        {
            std::scoped_lock ql{queue_mutex};
            if (FG::VkFreezeGuard()) {
                if (work_queue.empty()) {
                    FG::vk_first_queued_us.store(FG::NowUs(), std::memory_order_relaxed);
                }
                FG::vk_chunks_dispatched.fetch_add(1, std::memory_order_relaxed);
                FG::vk_queue_depth.store(u32(work_queue.size() + 1), std::memory_order_relaxed);
            }
            work_queue.push(std::move(chunk));
            if (VideoCommon::GpuWakeTrimEnabled()) {
                wake = ps4_worker_waiters != 0;
            }
        }
        if (wake) {
            event_cv.notify_all();
        }
        AcquireNewChunk();
    }
}

void Scheduler::BeginRenderPassImpl(const Framebuffer* framebuffer, VkRenderPass renderpass,
                                    const VkClearValue* clear_values, u32 clear_value_count) {
    const VkFramebuffer framebuffer_handle = framebuffer->Handle();
    const VkExtent2D render_area = framebuffer->RenderArea();
    state.renderpass = renderpass;
    state.framebuffer = framebuffer_handle;
    state.render_area = render_area;

    if (GPU::Logging::IsActive() && Settings::values.gpu_log_vulkan_calls.GetValue()) {
        const std::string render_pass_info =
            fmt::format("renderArea={}x{}, numImages={}", render_area.width, render_area.height,
                        framebuffer->NumImages());
        GPU::Logging::GPULogger::GetInstance().LogRenderPassBegin(render_pass_info);
    }

    std::array<VkClearValue, 9> values{};
    for (u32 i = 0; i < clear_value_count && i < values.size(); ++i) {
        values[i] = clear_values[i];
    }
    Record([renderpass, framebuffer_handle, render_area, values, clear_value_count](
               vk::CommandBuffer cmdbuf) {
        const VkRenderPassBeginInfo renderpass_bi{
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .pNext = nullptr,
            .renderPass = renderpass,
            .framebuffer = framebuffer_handle,
            .renderArea =
                {
                    .offset = {.x = 0, .y = 0},
                    .extent = render_area,
                },
            .clearValueCount = clear_value_count,
            .pClearValues = clear_value_count != 0 ? values.data() : nullptr,
        };
        cmdbuf.BeginRenderPass(renderpass_bi, VK_SUBPASS_CONTENTS_INLINE);
    });
    num_renderpass_images = framebuffer->NumImages();
    renderpass_images = framebuffer->Images();
    renderpass_image_ranges = framebuffer->ImageRanges();
    framebuffer->MarkResolveShadowsUpToDate();
}

void Scheduler::RealizeDeferredClear() {
    if (deferred_clear.framebuffer == nullptr) {
        return;
    }
    const DeferredClear dc = deferred_clear;
    deferred_clear = {};

    std::array<VkClearValue, 9> clear_values{};
    u32 count = 0;
    const RenderPassKey& base = dc.framebuffer->RenderPassKeyBase();
    for (u32 slot = 0; slot < 8; ++slot) {
        if (base.color_formats[slot] == VideoCore::Surface::PixelFormat::Invalid) {
            continue;
        }
        clear_values[count++] = dc.color_values[slot];
    }
    if (base.depth_format != VideoCore::Surface::PixelFormat::Invalid) {
        clear_values[count++] = dc.depth_stencil_value;
    }
    const u32 color_discard_mask =
        dc.framebuffer->DiscardsMsaaColor() ? dc.color_clear_mask : 0u;
    const bool depth_stencil_discard =
        dc.depth_stencil && dc.framebuffer->DiscardsMsaaDepthStencil();
    const VkRenderPass renderpass = dc.framebuffer->RenderPassVariant(
        dc.color_clear_mask, dc.depth_stencil, color_discard_mask, depth_stencil_discard);
    EndRenderPass();
    BeginRenderPassImpl(dc.framebuffer, renderpass, clear_values.data(), count);
}

bool Scheduler::DeferColorClear(const Framebuffer* framebuffer, u32 rt_slot,
                                const VkClearValue& value) {
    if (IsRenderPassActive()) {
        return false;
    }
    if (deferred_clear.framebuffer != nullptr && deferred_clear.framebuffer != framebuffer) {
        RealizeDeferredClear();
        EndRenderPass();
    }
    deferred_clear.framebuffer = framebuffer;
    deferred_clear.color_clear_mask |= 1u << rt_slot;
    deferred_clear.color_values[rt_slot] = value;
    return true;
}

bool Scheduler::DeferDepthStencilClear(const Framebuffer* framebuffer, const VkClearValue& value) {
    if (IsRenderPassActive()) {
        return false;
    }
    if (deferred_clear.framebuffer != nullptr && deferred_clear.framebuffer != framebuffer) {
        RealizeDeferredClear();
        EndRenderPass();
    }
    deferred_clear.framebuffer = framebuffer;
    deferred_clear.depth_stencil = true;
    deferred_clear.depth_stencil_value = value;
    return true;
}

void Scheduler::FlushDeferredClear() {
    if (deferred_clear.framebuffer == nullptr) {
        return;
    }
    RealizeDeferredClear();
    EndRenderPass();
}

void Scheduler::RequestRenderpass(const Framebuffer* framebuffer) {
    if (deferred_clear.framebuffer == framebuffer) {
        RealizeDeferredClear();
        return;
    }
    const VkRenderPass renderpass = framebuffer->RenderPass();
    const VkFramebuffer framebuffer_handle = framebuffer->Handle();
    const VkExtent2D render_area = framebuffer->RenderArea();
    if (renderpass == state.renderpass && framebuffer_handle == state.framebuffer &&
        render_area.width == state.render_area.width &&
        render_area.height == state.render_area.height) {
        return;
    }
    // Ends any active pass and realizes a deferred clear
    EndRenderPass();
    BeginRenderPassImpl(framebuffer, renderpass, nullptr, 0);
}

void Scheduler::RequestOutsideRenderPassOperationContext() {
    EndRenderPass();
}

bool Scheduler::UpdateGraphicsPipeline(GraphicsPipeline* pipeline) {
    if (state.graphics_pipeline == pipeline) {
        if (pipeline && pipeline->UsesExtendedDynamicState() &&
            state.needs_state_enable_refresh) {
            state_tracker.InvalidateStateEnableFlag();
            state.needs_state_enable_refresh = false;
        }
        return false;
    }

    state.graphics_pipeline = pipeline;

    if (!pipeline) {
        return true;
    }

    if (!pipeline->UsesExtendedDynamicState()) {
        state.needs_state_enable_refresh = true;
    } else if (state.needs_state_enable_refresh) {
        state_tracker.InvalidateStateEnableFlag();
        state.needs_state_enable_refresh = false;
    }

    return true;
}

bool Scheduler::UpdateRescaling(bool is_rescaling) {
    if (state.rescaling_defined && is_rescaling == state.is_rescaling) {
        return false;
    }
    state.rescaling_defined = true;
    state.is_rescaling = is_rescaling;
    return true;
}

bool Scheduler::UpdateDescriptorBufferChunk(u32 descriptor_chunk) {
    if (state.descriptor_buffer_bound && descriptor_chunk == state.descriptor_buffer_chunk) {
        return false;
    }
    state.descriptor_buffer_bound = true;
    state.descriptor_buffer_chunk = descriptor_chunk;
    return true;
}

void Scheduler::WorkerThread(std::stop_token stop_token) {
    Common::SetCurrentThreadName("VulkanWorker");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Critical);
    Common::SetCurrentThreadToPerformanceCores();

    const auto TryPopQueue{[this](auto& work) -> bool {
        if (work_queue.empty()) {
            return false;
        }

        work = std::move(work_queue.front());
        work_queue.pop();
        if (FG::VkFreezeGuard()) {
            FG::vk_queue_depth.store(u32(work_queue.size()), std::memory_order_relaxed);
            if (work_queue.empty()) {
                FG::vk_drained_us.store(FG::NowUs(), std::memory_order_relaxed);
            }
        }
        // 1.1.0 gpu-wake-trim: only WaitWorker waits for a pop, and only for an empty queue.
        if (!VideoCommon::GpuWakeTrimEnabled() || (work_queue.empty() && ps4_gpu_waiters != 0)) {
            event_cv.notify_all();
        }
        return true;
    }};

    while (!stop_token.stop_requested()) {
        std::unique_ptr<CommandChunk> work;

        {
            std::unique_lock lk{queue_mutex};

            // Wait for work.
            if (FG::VkFreezeGuard()) {
                // 0.8.2 vk-freeze-guard: re-check every 5 ms, so a lost wake-up costs 5 ms, not the game.
                while (!TryPopQueue(work)) {
                    if (stop_token.stop_requested()) {
                        break;
                    }
                    FG::vk_worker_idle.store(true, std::memory_order_relaxed);
                    const auto deadline = std::chrono::steady_clock::now() + kFreezeGuardRecheck;
                    ++ps4_worker_waiters; // 1.1.0 gpu-wake-trim (under lk, like the queue check)
                    event_cv.wait_until(lk, stop_token, deadline, [this] { return !work_queue.empty(); });
                    --ps4_worker_waiters;
                    FG::vk_worker_idle.store(false, std::memory_order_relaxed);
                    if (!work_queue.empty() && std::chrono::steady_clock::now() >= deadline) {
                        const long long queued_us =
                            FG::NowUs() - FG::vk_first_queued_us.load(std::memory_order_relaxed);
                        if (queued_us >= kFreezeGuardLostUs) {
                            FG::NoteFreezeGuard("the Vulkan worker (slept with work queued)",
                                                FG::vk_worker_lost.fetch_add(1) + 1, queued_us,
                                                unsigned(work_queue.size()));
                        }
                    }
                }
            } else {
                ++ps4_worker_waiters; // 1.1.0 gpu-wake-trim
                event_cv.wait(lk, stop_token, [&] { return TryPopQueue(work); });
                --ps4_worker_waiters;
            }

            // If we've been asked to stop, we're done.
            if (stop_token.stop_requested()) {
                return;
            }

            // Exchange lock ownership so that we take the execution lock before
            // the queue lock goes out of scope. This allows us to force execution
            // to complete in the next step.
            void(std::exchange(lk, std::unique_lock{execution_mutex}));

            // Perform the work, tracking whether the chunk was a submission
            // before executing.
            const bool has_submit = work->HasSubmit();
            work->ExecuteAll(current_cmdbuf, current_upload_cmdbuf);
            FG::vk_chunks_executed.fetch_add(1, std::memory_order_relaxed);

            // If the chunk was a submission, reallocate the command buffer.
            if (has_submit) {
                AllocateWorkerCommandBuffer();
            }
        }

        {
            std::scoped_lock rl{reserve_mutex};

            // Recycle the chunk back to the reserve.
            chunk_reserve.emplace_back(std::move(work));
        }
    }
}

void Scheduler::AllocateWorkerCommandBuffer() {
    current_cmdbuf = vk::CommandBuffer(command_pool->Commit(), device.GetDispatchLoader());
    current_cmdbuf.Begin({
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    });
    current_upload_cmdbuf = vk::CommandBuffer(command_pool->Commit(), device.GetDispatchLoader());
    current_upload_cmdbuf.Begin({
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    });
}

u64 Scheduler::SubmitExecution(VkSemaphore signal_semaphore, VkSemaphore wait_semaphore) {
    EndPendingOperations();
    InvalidateState();

    const u64 signal_value = master_semaphore->NextTick();
    RecordWithUploadBuffer([signal_semaphore, wait_semaphore, signal_value,
                            this](vk::CommandBuffer cmdbuf, vk::CommandBuffer upload_cmdbuf) {
        static constexpr VkMemoryBarrier WRITE_BARRIER{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        };
        upload_cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, WRITE_BARRIER);
        upload_cmdbuf.End();
        cmdbuf.End();

        if (on_submit) {
            on_submit();
        }

        std::scoped_lock lock{submit_mutex};
        VkResult submit_result =
            master_semaphore->SubmitQueue(cmdbuf, upload_cmdbuf, signal_semaphore, wait_semaphore, signal_value);
#ifdef __OPENORBIS__
        // 1.1.0 submit-oom-wait (agent AM; texture_cache/ps4_memory.h): TotK dev5 aborted here on
        // VK_ERROR_OUT_OF_DEVICE_MEMORY (RADV needs memory at submit time, e.g. a bigger scratch or
        // preamble buffer). A failed vkQueueSubmit leaves the command buffers and semaphores as
        // they were, so the same submission can simply be tried again once memory comes back:
        // free the app heap's idle ends and flag a texture-guard emergency (both safe off the GPU
        // thread), wait 100 ms, retry, for up to 3 s. submit_mutex stays held, so nothing (a
        // present waiting on this submission's semaphore) can get in between. Then as before.
        if ((submit_result == VK_ERROR_OUT_OF_DEVICE_MEMORY || submit_result == VK_ERROR_OUT_OF_HOST_MEMORY) &&
            VideoCommon::PS4Mem::GetFlags().submit_oom_wait) {
            const u64 start_ms = VideoCommon::PS4Mem::NowMs();
            int tries = 0;
            while ((submit_result == VK_ERROR_OUT_OF_DEVICE_MEMORY ||
                    submit_result == VK_ERROR_OUT_OF_HOST_MEMORY) &&
                   VideoCommon::PS4Mem::NowMs() - start_ms < 3000) {
                ++tries;
                // Not RelieveGpuMemoryPressure: its VMA statistics are not safe off the GPU thread
                // (the allocator is externally synchronised). Only the thread-safe parts here.
                VideoCommon::PS4Mem::oom_emergency_until.store(VideoCommon::PS4Mem::NowMs() + 5000,
                                                               std::memory_order_relaxed);
                if (ps4_heap_trim && (tries == 1 || tries % 10 == 0)) {
                    ps4_heap_trim(1);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                submit_result = master_semaphore->SubmitQueue(cmdbuf, upload_cmdbuf, signal_semaphore,
                                                              wait_semaphore, signal_value);
            }
            static std::atomic<int> lines{0};
            if (lines.fetch_add(1, std::memory_order_relaxed) < 16) {
                VideoCommon::PS4Mem::Trace("gpumem: 1.1.0 submit-oom-wait: vkQueueSubmit was out of memory; %s after "
                                           "%d retries in %llu ms",
                                           submit_result == VK_SUCCESS ? "went through" : "still failing, giving up",
                                           tries,
                                           (unsigned long long)(VideoCommon::PS4Mem::NowMs() - start_ms));
            }
        }
#endif
        switch (const VkResult result = submit_result) {
        case VK_SUCCESS:
            // Log successful queue submission
            if (GPU::Logging::IsActive() &&
                Settings::values.gpu_log_vulkan_calls.GetValue()) {
                GPU::Logging::GPULogger::GetInstance().LogVulkanCall(
                    "vkQueueSubmit", "", VK_SUCCESS);
            }
            break;
        case VK_ERROR_DEVICE_LOST:
            device.ReportLoss();
            [[fallthrough]];
        default:
            vk::Check(result);
            break;
        }
    });
    chunk->MarkSubmit();
    DispatchWork();
    return signal_value;
}

void Scheduler::AllocateNewContext() {
    // Enable counters once again. These are disabled when a command buffer is finished.
}

void Scheduler::InvalidateState() {
    state.graphics_pipeline = nullptr;
    state.rescaling_defined = false;
    state.descriptor_buffer_bound = false;
    state_tracker.InvalidateCommandBufferState();
}

void Scheduler::EndPendingOperations() {
    query_cache->CounterReset(VideoCommon::QueryType::ZPassPixelCount64);
    EndRenderPass();
}

void Scheduler::EndRenderPass()
    {
        RealizeDeferredClear();
        if (!state.renderpass) {
            return;
        }

        query_cache->CounterClose(VideoCommon::QueryType::StreamingByteCount);

        // Log render pass end
        if (GPU::Logging::IsActive() &&
            Settings::values.gpu_log_vulkan_calls.GetValue()) {
            GPU::Logging::GPULogger::GetInstance().LogRenderPassEnd();
        }

        query_cache->CounterEnable(VideoCommon::QueryType::ZPassPixelCount64, false);
        query_cache->NotifySegment(false);

        Record([num_images = num_renderpass_images,
                       images = renderpass_images,
                       ranges = renderpass_image_ranges,
                       has_transform_feedback = device.IsExtTransformFeedbackSupported()](
                          vk::CommandBuffer cmdbuf) {
            std::array<VkImageMemoryBarrier, 9> barriers;
            for (size_t i = 0; i < num_images; ++i) {
                const VkImageSubresourceRange& range = ranges[i];
                const bool is_color = (range.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) != 0;
                const bool is_depth_stencil = (range.aspectMask
                                              & (VK_IMAGE_ASPECT_DEPTH_BIT
                                                 | VK_IMAGE_ASPECT_STENCIL_BIT)) !=0;

                VkAccessFlags src_access = 0;

                if (is_color)
                    src_access |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                else if (is_depth_stencil)
                    src_access |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                else
                    src_access |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                                  | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

                barriers[i] = VkImageMemoryBarrier{
                        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                        .pNext = nullptr,
                        .srcAccessMask = src_access,
                        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT
                                         | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
                                         | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                                         | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                                         | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .image = images[i],
                        .subresourceRange = range,
                };
            }
            cmdbuf.EndRenderPass();
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                                   VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, vk::PIPELINE_STAGE_GRAPHICS_COMPUTE,
                                   0, nullptr, nullptr, vk::Span(barriers.data(), num_images));
            if (has_transform_feedback) {
                static constexpr VkMemoryBarrier XFB_OUTPUT_BARRIER{
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = VK_ACCESS_TRANSFORM_FEEDBACK_WRITE_BIT_EXT,
                    .dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                };
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT,
                                       VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                       0, XFB_OUTPUT_BARRIER);
            }
        });

        state.renderpass = VkRenderPass{};
        num_renderpass_images = 0;
    }


void Scheduler::AcquireNewChunk() {
    std::scoped_lock rl{reserve_mutex};

    if (chunk_reserve.empty()) {
        // If we don't have anything reserved, we need to make a new chunk.
        chunk = std::make_unique<CommandChunk>();
    } else {
        // Otherwise, we can just take from the reserve.
        chunk = std::move(chunk_reserve.back());
        chunk_reserve.pop_back();
    }
}

} // namespace Vulkan
