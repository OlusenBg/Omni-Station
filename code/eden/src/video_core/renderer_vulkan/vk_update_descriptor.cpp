// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <variant>
#include <boost/container/static_vector.hpp>

#include "common/assert.h"
#include "common/logging.h"
#include "common/ps4_fixed_mem.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

namespace {
bool DescQueueSmall() {
    static const bool on = Common::PS4FixedMem::FlagDefaultOn(
        "desc-queue-small", "descriptor update queues 24 + 6 MiB instead of 96 + 24 MiB (overflow waits "
                            "for the GPU worker; lines 'descriptor queue full' count it)");
    return on;
}
} // namespace

size_t UpdateDescriptorQueue::GuestFramePayloadSize() {
    return DescQueueSmall() ? PS4_GUEST_FRAME_PAYLOAD_SIZE : GUEST_FRAME_PAYLOAD_SIZE;
}

size_t UpdateDescriptorQueue::ComputeFramePayloadSize() {
    return DescQueueSmall() ? PS4_COMPUTE_FRAME_PAYLOAD_SIZE : COMPUTE_FRAME_PAYLOAD_SIZE;
}

UpdateDescriptorQueue::UpdateDescriptorQueue(const Device& device_, size_t frame_payload_size_,
                                             bool supports_descriptor_buffer_)
    : device{device_}, frame_payload_size{frame_payload_size_},
      supports_descriptor_buffer{supports_descriptor_buffer_},
      payload(frame_payload_size_ * FRAMES_IN_FLIGHT)
{
    payload_start = payload.data();
    payload_cursor = payload.data();
}

UpdateDescriptorQueue::~UpdateDescriptorQueue() = default;

void UpdateDescriptorQueue::TickFrame() {
    // 0.8.2 (agent P): report a new per-frame peak once it grows by a quarter (rare lines), so the
    // PM can see how close a game gets to the PS4 frame capacity.
    const size_t used = static_cast<size_t>(std::distance(payload_start, payload_cursor));
    if (used > frame_peak) {
        frame_peak = used;
    }
    if (frame_peak > reported_peak + reported_peak / 4 && frame_peak >= frame_payload_size / 8) {
        reported_peak = frame_peak;
        Common::PS4FixedMem::Trace("gpu: 0.8.2 descriptor queue (%zu per frame): new frame peak %zu entries",
                                   frame_payload_size, frame_peak);
    }
    if (++frame_index >= FRAMES_IN_FLIGHT) {
        frame_index = 0;
    }
    payload_start = payload.data() + frame_index * frame_payload_size;
    payload_cursor = payload_start;
}

void UpdateDescriptorQueue::Acquire(Scheduler& scheduler, size_t required_entries,
                                    bool use_descriptor_buffer_) {
    use_descriptor_buffer = supports_descriptor_buffer && use_descriptor_buffer_;
    static constexpr size_t DEFAULT_REQUIRED_ENTRIES = 0x400;
    const size_t reserve = required_entries > 0 ? required_entries : DEFAULT_REQUIRED_ENTRIES;
    ASSERT_MSG(reserve < frame_payload_size, "Descriptor reservation {} >= frame capacity {}",
               reserve, frame_payload_size);
    const size_t used = static_cast<size_t>(std::distance(payload_start, payload_cursor));
    if (used + reserve >= frame_payload_size) {
        LOG_WARNING(Render_Vulkan, "Payload overflow (used={}, reserve={}, capacity={})",
                    used, reserve, frame_payload_size);
        static size_t s_full_count = 0; // GPU thread only
        ++s_full_count;
        if (s_full_count == 1 || s_full_count % 100 == 0) {
            Common::PS4FixedMem::Trace("gpu: 0.8.2 descriptor queue full %zu times (capacity %zu per frame, "
                                       "used %zu, need %zu): waited for the GPU worker",
                                       s_full_count, frame_payload_size, used, reserve);
        }
        frame_peak = (std::max)(frame_peak, used + reserve);
        scheduler.WaitWorker();
        payload_cursor = payload_start;
    }
    upload_start = payload_cursor;
}

} // namespace Vulkan
