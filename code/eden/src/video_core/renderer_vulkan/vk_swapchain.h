// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Layout {
struct FramebufferLayout;
}

namespace Vulkan {

class Device;
class Scheduler;

class Swapchain {
public:
    explicit Swapchain(
        VkSurfaceKHR_T* surface,
        const Device& device,
        Scheduler& scheduler,
        u32 width,
        u32 height);
    ~Swapchain();

    /// Creates (or recreates) the swapchain with a given size.
    void Create(
        VkSurfaceKHR_T* surface,
        u32 width,
        u32 height);

    /// Acquires the next image in the swapchain, waits as needed.
    bool AcquireNextImage();

    /// Presents the rendered image to the swapchain.
    void Present(VkSemaphore render_semaphore);

    /// Returns true when the swapchain needs to be recreated.
    bool NeedsRecreation() const {
        return IsSubOptimal() || NeedsPresentModeUpdate();
    }

    /// Returns true when the swapchain is outdated.
    bool IsOutDated() const {
        return is_outdated;
    }

    /// Returns true when the swapchain is suboptimal.
    bool IsSubOptimal() const {
        return is_suboptimal;
    }

    VkExtent2D GetSize() const {
        return extent;
    }

    std::size_t GetImageCount() const {
        return image_count;
    }

    std::size_t GetImageIndex() const {
        return image_index;
    }

    std::size_t GetFrameIndex() const {
        return frame_index;
    }

    VkImage GetImageIndex(std::size_t index) const {
        return images[index];
    }

    VkImage CurrentImage() const {
        return images[image_index];
    }

    VkFormat GetImageViewFormat() const {
        return image_view_format;
    }

    VkFormat GetImageFormat() const {
        return surface_format.format;
    }

    VkSemaphore CurrentPresentSemaphore() const {
        return *present_semaphores[frame_index];
    }

    VkSemaphore CurrentRenderSemaphore() const {
        return *render_semaphores[image_index];
    }

    u32 GetWidth() const {
        return width;
    }

    u32 GetHeight() const {
        return height;
    }

    VkExtent2D GetExtent() const {
        return extent;
    }

private:
    void CreateSwapchain(const VkSurfaceCapabilitiesKHR& capabilities);
    void CreateSemaphores();
    void CreateImageViews();

    void Destroy();

    bool NeedsPresentModeUpdate() const;

    VkSurfaceKHR_T* surface;

    const Device& device;
    Scheduler& scheduler;

    vk::SwapchainKHR swapchain;

    std::size_t image_count{};
    std::vector<VkImage> images;
    std::vector<u64> resource_ticks;
    std::vector<vk::Semaphore> present_semaphores;
    std::vector<vk::Semaphore> render_semaphores;

    u32 width;
    u32 height;

    u32 image_index{};
    u32 frame_index{};

    VkFormat image_view_format{};
    VkExtent2D extent{};
    VkPresentModeKHR present_mode{};
    VkSurfaceFormatKHR surface_format{};
#ifdef __OPENORBIS__
    // PS4: no VK_KHR_swapchain. Linear images in host-visible memory registered as VideoOut
    // buffers; presenting queues a VideoOut flip behind the GPU work (vk_swapchain.cpp).
    void CreatePS4();
    void DestroyPS4();
    void WaitForImageOffScreenPS4();
    std::vector<VkDeviceMemory> ps4_memory;
    int ps4_buffer_set{-1};
    u64 ps4_flips{};

public:
    // In-game Home menu (yuzu_cmd, emulation paused): draw into a swap image that is neither on
    // screen nor next for the game, flip it, and flip the game's frame back afterwards.
    // wait false (0.7.0, the frozen-game page): never blocks on a stuck GPU thread.
    bool OverlayBeginPS4(bool wait = true, bool gpu_hung = false); // gpu_hung: never wait for the GPU (0.9.0 agent AC)
    u64 FlipsPS4() const {
        return ps4_flips;
    }
    void OverlayDrawPS4(void (*draw)(uint32_t* dst, const uint32_t* src, int pitch, void* ctx), void* ctx);
    void OverlayEndPS4();

    // 1.1.0 (agent BF) async present / smooth-frames.
    /// Presenting from the VulkanPresent thread: AcquireNextImage must not Flush the scheduler (that
    /// is the GPU thread's); it only waits for ticks the GPU thread has already flushed.
    void SetPresentThreadPS4(bool on) {
        ps4_present_thread = on;
    }
    struct FlipTimingPS4 {
        int pending = -1;          ///< our flips not yet on screen (-1: flip status unreadable)
        long long us_to_vblank = -1; ///< until the next vblank (-1: unknown)
    };
    /// Flip queue state now (one sceVideoOutGetFlipStatus call). Presenting thread only.
    FlipTimingPS4 FlipTimingNowPS4() const;

private:
    int overlay_shown{-1}, overlay_spare{-1};
    bool ps4_present_thread{false};
#endif
    bool has_imm{false};
    bool has_mailbox{false};
    bool has_fifo_relaxed{false};

    bool is_outdated{};
    bool is_suboptimal{};
};

} // namespace Vulkan
