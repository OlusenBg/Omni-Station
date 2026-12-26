// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <boost/container/deque.hpp>

#include "common/common_types.h"
#include "common/polyfill_thread.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Core::Frontend {
class EmuWindow;
} // namespace Core::Frontend

namespace Vulkan {

class Device;
class Scheduler;
class Swapchain;
#ifdef __OPENORBIS__
struct PS4FrameGenState; // 1.1.0 smooth-frames (vk_present_manager.cpp)
#endif

struct Frame {
    u32 width;
    u32 height;
    u32 index;
    vk::Image image;
    vk::ImageView image_view;
    vk::ImageView storage_view;
    vk::Framebuffer framebuffer;
    vk::CommandBuffer cmdbuf;
    vk::Semaphore render_ready;
    vk::Fence present_done;
};

class PresentManager {
public:
    PresentManager(const vk::Instance& instance,
                   Core::Frontend::EmuWindow& render_window,
                   const Device& device,
                   MemoryAllocator& memory_allocator,
                   Scheduler& scheduler,
                   Swapchain& swapchain,
                   vk::SurfaceKHR& surface);
    ~PresentManager();

    /// Returns the last used presentation frame
    Frame* GetRenderFrame();

    /// Pushes a frame for presentation
    void Present(Frame* frame);

    /// Recreates the present frame to match the provided parameters
    void RecreateFrame(Frame* frame, u32 width, u32 height, VkFormat image_view_format,
                       VkRenderPass rd);

    /// Waits for the present thread to finish presenting all queued frames.
    void WaitPresent();

    /// How many additional frames can be queued without stalling the render thread
    [[nodiscard]] size_t MaxExtraFrames() const;

private:
    void PresentThread(std::stop_token token);

    void CopyToSwapchain(Frame* frame);

    void CopyToSwapchainImpl(Frame* frame);

    void RecreateSwapchain(Frame* frame);

    void SetImageCount();

#ifdef __OPENORBIS__
    // 1.1.0 (agent BF) smooth-frames: "mbox2" frame generation on the VulkanPresent thread.
    void PS4FrameGenOnPresent(Frame* frame);   // GPU thread: the gate, history image create/free
    bool PS4FrameGenCreate(Frame* frame);      // GPU thread
    void PS4FrameGenRelease(const char* why);  // GPU thread
    void PS4PresentFrame(Frame* frame);        // present thread: generated frame (maybe), then the real one
    void PS4CopyGenerated(Frame* frame);       // present thread
    void PS4RecordHistoryCopy(const vk::CommandBuffer& cmdbuf, Frame* frame); // present thread
    void PS4FrameGenReport();                  // present thread, every 5 s
#endif

private:
    const vk::Instance& instance;
    Core::Frontend::EmuWindow& render_window;
    const Device& device;
    MemoryAllocator& memory_allocator;
    Scheduler& scheduler;
    Swapchain& swapchain;
    vk::SurfaceKHR& surface;
    vk::CommandPool cmdpool;
    std::vector<Frame> frames;
    boost::container::deque<Frame*> present_queue;
    boost::container::deque<Frame*> free_queue;
    std::condition_variable_any frame_cv;
    std::condition_variable free_cv;
    std::mutex swapchain_mutex;
    std::mutex queue_mutex;
    std::mutex free_mutex;
    std::jthread present_thread;
    bool blit_supported;
    bool storage_supported;
    bool use_present_thread;
    std::size_t image_count{};
#ifdef __OPENORBIS__
    std::unique_ptr<PS4FrameGenState> fg;  ///< null unless /data/switch-emu/smooth-frames
    std::atomic<size_t> present_queue_size{0}; ///< frames in present_queue (read without its lock)
    bool fg_copy_history{false};           ///< present thread: CopyToSwapchainImpl also copies to history
#endif
};

} // namespace Vulkan
