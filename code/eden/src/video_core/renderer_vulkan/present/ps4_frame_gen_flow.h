// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// 1.1.0 (agent BG) "Smooth frames" phase C: the optical-flow-lite generated frame (research/frame-gen/
// REPORT.md 2.4). Seven passes, recorded into the present thread's generated-frame command buffer:
// six compute passes at 1/4 and 1/16 resolution (luma, down, coarse, refine, median, final) and one
// fragment pass that draws the generated frame straight into the swap image (so no extra 1080p
// image: the only big image stays the history image). Algorithm and constants: the numpy reference
// src/tools/frame-gen-test/flow_ref.py (flow_test.py checks the shaders against it and a C++ port).
//
// Threads: Create/Release allocate and free (GPU thread, as the memory allocator wants); Record and
// the dump read-back run on the present thread while the images exist (the owner guarantees it, as
// for the history image). Images: 10 small storage images, 1.2 MiB for 1920x1080 (every one far
// below 8 MiB), plus a 1.2 MiB read-back buffer only with smooth-frames-dump.

#include <array>
#include <span>
#include <string>
#include <vector>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;

namespace PS4FrameGen {

class Flow {
public:
    explicit Flow(const Device& device);
    ~Flow();

    Flow(const Flow&) = delete;
    Flow& operator=(const Flow&) = delete;

    /// Whether the device can draw into the (linear) swap images: the warp pass needs it.
    static bool SwapImagesDrawable(const Device& device, VkFormat swap_format);

    /// GPU thread. Pipelines, samplers, descriptor sets and swap-image framebuffers once (a failure
    /// there is final: pipelines_failed); then the images for a frame of `extent` (a failure there,
    /// e.g. out of memory, leaves nothing allocated). why: what failed.
    bool Create(MemoryAllocator& allocator, VkFormat swap_format, std::span<const VkImage> swap_images,
                VkExtent2D extent, bool dump, std::string& why);
    /// GPU thread, after the GPU finished every use: frees the images (the pipelines stay).
    void Release();

    bool Ready() const {
        return images_ready;
    }
    bool PipelinesFailed() const {
        return pipelines_failed;
    }
    VkExtent2D Extent() const {
        return extent;
    }
    /// Bytes held by the images (and the dump buffer).
    u64 MemoryBytes() const {
        return memory_bytes;
    }

    /// Present thread. Records the generated frame between the history image (real frame k-1,
    /// sampled; history_layout in and out) and frame k (`frame_image`, GENERAL, sampled) into swap
    /// image `swap_index`, which is left in TRANSFER_DST_OPTIMAL for the overlay copies. With
    /// dump_now the flow images are also copied to the read-back buffer (TakeDump after the fence).
    void Record(const vk::CommandBuffer& cmdbuf, VkImage history, VkImageView history_view,
                VkImageLayout& history_layout, VkImage frame_image, VkImageView frame_view, size_t swap_index,
                VkImage swap_image, bool dump_now);

    /// Present thread, after the fence of a Record(dump_now = true): the dump file's bytes (header
    /// and the flow images; layout in flow_ref.py read_dump). Empty without a dump buffer.
    std::vector<u8> TakeDump(u32 generated_no);

private:
    enum Img : size_t { L0H, L0F, L1H, L1F, COARSE, FIELD, COST, MED, FINAL, GLOB, NUM_IMAGES };
    enum Pass : size_t { LUMA, DOWN, COARSE_PASS, REFINE, MEDIAN, FINAL_PASS, NUM_PASSES };

    struct Dims {
        s32 lv[4];   // W0, H0, W1, H1
        s32 grid[4]; // CW, CH, RW, RH
    };

    bool CreatePipelines(VkFormat swap_format, std::span<const VkImage> swap_images);
    VkExtent2D ImageExtent(size_t i) const;
    void WriteDescriptors(VkImageView history_view, VkImageView frame_view);

    const Device& device;
    bool pipelines_ready = false;
    bool pipelines_failed = false;
    bool images_ready = false;
    VkExtent2D extent{};
    Dims dims{};
    u64 memory_bytes = 0;

    vk::Sampler linear_sampler;
    vk::Sampler nearest_sampler;
    std::array<vk::ShaderModule, NUM_PASSES> modules;
    std::array<vk::DescriptorSetLayout, NUM_PASSES> set_layouts;
    std::array<vk::PipelineLayout, NUM_PASSES> layouts;
    std::array<vk::Pipeline, NUM_PASSES> pipelines;
    vk::ShaderModule warp_vert, warp_frag;
    vk::DescriptorSetLayout warp_set_layout;
    vk::PipelineLayout warp_layout;
    vk::RenderPass warp_pass;
    vk::Pipeline warp_pipeline;
    vk::DescriptorPool pool;
    vk::DescriptorSets sets; // NUM_PASSES compute sets, then the warp set (after pool: freed first)
    std::vector<vk::ImageView> swap_views;
    std::vector<vk::Framebuffer> swap_framebuffers;

    std::array<vk::Image, NUM_IMAGES> images;
    std::array<vk::ImageView, NUM_IMAGES> views;
    bool layouts_ready = false; // present thread: the images are in GENERAL

    vk::Buffer dump_buffer;
    std::array<VkDeviceSize, NUM_IMAGES> dump_offsets{};
    VkDeviceSize dump_size = 0;
};

} // namespace PS4FrameGen
} // namespace Vulkan
