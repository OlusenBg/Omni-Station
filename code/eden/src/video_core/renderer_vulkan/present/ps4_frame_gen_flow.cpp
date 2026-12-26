// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 1.1.0 (agent BG) Smooth frames phase C: optical-flow-lite (see ps4_frame_gen_flow.h).

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "video_core/host_shaders/full_screen_triangle_vert_spv.h"
#include "video_core/host_shaders/vulkan_ps4_fg_coarse_comp_spv.h"
#include "video_core/host_shaders/vulkan_ps4_fg_down_comp_spv.h"
#include "video_core/host_shaders/vulkan_ps4_fg_final_comp_spv.h"
#include "video_core/host_shaders/vulkan_ps4_fg_luma_comp_spv.h"
#include "video_core/host_shaders/vulkan_ps4_fg_median_comp_spv.h"
#include "video_core/host_shaders/vulkan_ps4_fg_refine_comp_spv.h"
#include "video_core/host_shaders/vulkan_ps4_fg_warp_frag_spv.h"
#include "video_core/renderer_vulkan/present/ps4_frame_gen_flow.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan::PS4FrameGen {

namespace {
constexpr VkImageSubresourceRange kColor{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
constexpr VkDeviceSize kDumpHeader = 64;

constexpr VkDeviceSize Align16(VkDeviceSize v) {
    return (v + 15) & ~VkDeviceSize(15);
}

VkImageMemoryBarrier ImageBarrier(VkImage image, VkAccessFlags src, VkAccessFlags dst, VkImageLayout from,
                                  VkImageLayout to) {
    return VkImageMemoryBarrier{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = src,
        .dstAccessMask = dst,
        .oldLayout = from,
        .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = kColor,
    };
}

void ComputeBarrier(const vk::CommandBuffer& cmdbuf, VkPipelineStageFlags dst_stage, VkAccessFlags dst_access) {
    const VkMemoryBarrier barrier{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = dst_access,
    };
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, dst_stage, 0, barrier);
}
} // namespace

Flow::Flow(const Device& device_) : device{device_} {}

Flow::~Flow() = default;

bool Flow::SwapImagesDrawable(const Device& device, VkFormat swap_format) {
    const VkFormatProperties props = device.GetPhysical().GetFormatProperties(swap_format);
    return (props.linearTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
}

VkExtent2D Flow::ImageExtent(size_t i) const {
    switch (i) {
    case L0H:
    case L0F:
        return {u32(dims.lv[0]), u32(dims.lv[1])};
    case L1H:
    case L1F:
        return {u32(dims.lv[2]), u32(dims.lv[3])};
    case COARSE:
        return {u32(dims.grid[0]), u32(dims.grid[1])};
    case GLOB:
        return {1, 1};
    default: // FIELD, COST, MED, FINAL
        return {u32(dims.grid[2]), u32(dims.grid[3])};
    }
}

bool Flow::CreatePipelines(VkFormat swap_format, std::span<const VkImage> swap_images) {
    auto& dld = device.GetLogical();
    linear_sampler = CreateWrappedSampler(device, VK_FILTER_LINEAR);
    nearest_sampler = CreateWrappedSampler(device, VK_FILTER_NEAREST);

    constexpr VkDescriptorType S = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    constexpr VkDescriptorType C = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    const std::array<std::span<const u32>, NUM_PASSES> code{
        std::span<const u32>(VULKAN_PS4_FG_LUMA_COMP_SPV),   std::span<const u32>(VULKAN_PS4_FG_DOWN_COMP_SPV),
        std::span<const u32>(VULKAN_PS4_FG_COARSE_COMP_SPV), std::span<const u32>(VULKAN_PS4_FG_REFINE_COMP_SPV),
        std::span<const u32>(VULKAN_PS4_FG_MEDIAN_COMP_SPV), std::span<const u32>(VULKAN_PS4_FG_FINAL_COMP_SPV),
    };
    static constexpr std::array<VkDescriptorType, 4> t_luma{C, C, S, S};
    static constexpr std::array<VkDescriptorType, 4> t_down{S, S, S, S};
    static constexpr std::array<VkDescriptorType, 3> t_coarse{S, S, S};
    static constexpr std::array<VkDescriptorType, 5> t_refine{S, S, S, S, S};
    static constexpr std::array<VkDescriptorType, 2> t_median{S, S};
    static constexpr std::array<VkDescriptorType, 4> t_final{S, S, S, S};
    const std::array<std::span<const VkDescriptorType>, NUM_PASSES> types{t_luma, t_down, t_coarse,
                                                                         t_refine, t_median, t_final};
    const VkPushConstantRange compute_push{
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = sizeof(Dims),
    };
    for (size_t p = 0; p < NUM_PASSES; p++) {
        modules[p] = BuildShader(device, code[p]);
        set_layouts[p] = CreateWrappedDescriptorSetLayout(device, types[p], VK_SHADER_STAGE_COMPUTE_BIT);
        layouts[p] = dld.CreatePipelineLayout(VkPipelineLayoutCreateInfo{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .setLayoutCount = 1,
            .pSetLayouts = set_layouts[p].address(),
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &compute_push,
        });
        pipelines[p] = CreateWrappedComputePipeline(device, layouts[p], *modules[p]);
    }

    // The warp pass: full_screen_triangle.vert + vulkan_ps4_fg_warp.frag into the swap image.
    warp_vert = BuildShader(device, FULL_SCREEN_TRIANGLE_VERT_SPV);
    warp_frag = BuildShader(device, VULKAN_PS4_FG_WARP_FRAG_SPV);
    warp_set_layout = CreateWrappedDescriptorSetLayout(device, {C, C, C, C}, VK_SHADER_STAGE_FRAGMENT_BIT);
    const std::array<VkPushConstantRange, 2> warp_push{{
        {VK_SHADER_STAGE_VERTEX_BIT, 0, 16},    // full_screen_triangle.vert: tex_scale, tex_offset
        {VK_SHADER_STAGE_FRAGMENT_BIT, 16, 16}, // the warp: block grid size
    }};
    warp_layout = dld.CreatePipelineLayout(VkPipelineLayoutCreateInfo{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = 1,
        .pSetLayouts = warp_set_layout.address(),
        .pushConstantRangeCount = u32(warp_push.size()),
        .pPushConstantRanges = warp_push.data(),
    });
    // Every pixel is written: nothing to load. The image is moved to and from the attachment layout
    // by explicit barriers around the pass.
    const VkAttachmentDescription attachment{
        .flags = 0,
        .format = swap_format,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    };
    constexpr VkAttachmentReference color_ref{
        .attachment = 0,
        .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    };
    const VkSubpassDescription subpass{
        .flags = 0,
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .inputAttachmentCount = 0,
        .pInputAttachments = nullptr,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color_ref,
        .pResolveAttachments = nullptr,
        .pDepthStencilAttachment = nullptr,
        .preserveAttachmentCount = 0,
        .pPreserveAttachments = nullptr,
    };
    warp_pass = dld.CreateRenderPass(VkRenderPassCreateInfo{
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .attachmentCount = 1,
        .pAttachments = &attachment,
        .subpassCount = 1,
        .pSubpasses = &subpass,
        .dependencyCount = 0,
        .pDependencies = nullptr,
    });
    const std::array<VkPipelineShaderStageCreateInfo, 2> stages{{
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, *warp_vert,
         "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, *warp_frag,
         "main", nullptr},
    }};
    constexpr VkPipelineVertexInputStateCreateInfo vertex_input{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .vertexBindingDescriptionCount = 0,
        .pVertexBindingDescriptions = nullptr,
        .vertexAttributeDescriptionCount = 0,
        .pVertexAttributeDescriptions = nullptr,
    };
    constexpr VkPipelineInputAssemblyStateCreateInfo input_assembly{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        .primitiveRestartEnable = VK_FALSE,
    };
    constexpr VkPipelineViewportStateCreateInfo viewport_state{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .viewportCount = 1,
        .pViewports = nullptr,
        .scissorCount = 1,
        .pScissors = nullptr,
    };
    constexpr VkPipelineRasterizationStateCreateInfo rasterization{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .depthClampEnable = VK_FALSE,
        .rasterizerDiscardEnable = VK_FALSE,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_CLOCKWISE,
        .depthBiasEnable = VK_FALSE,
        .depthBiasConstantFactor = 0.0f,
        .depthBiasClamp = 0.0f,
        .depthBiasSlopeFactor = 0.0f,
        .lineWidth = 1.0f,
    };
    constexpr VkPipelineMultisampleStateCreateInfo multisample{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
        .sampleShadingEnable = VK_FALSE,
        .minSampleShading = 0.0f,
        .pSampleMask = nullptr,
        .alphaToCoverageEnable = VK_FALSE,
        .alphaToOneEnable = VK_FALSE,
    };
    constexpr VkPipelineColorBlendAttachmentState no_blend{
        .blendEnable = VK_FALSE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ZERO,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                          VK_COLOR_COMPONENT_A_BIT,
    };
    const VkPipelineColorBlendStateCreateInfo color_blend{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .logicOpEnable = VK_FALSE,
        .logicOp = VK_LOGIC_OP_COPY,
        .attachmentCount = 1,
        .pAttachments = &no_blend,
        .blendConstants = {0.0f, 0.0f, 0.0f, 0.0f},
    };
    constexpr std::array dynamic_states{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    const VkPipelineDynamicStateCreateInfo dynamic{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .dynamicStateCount = u32(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };
    warp_pipeline = dld.CreateGraphicsPipeline(
        VkGraphicsPipelineCreateInfo{
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .stageCount = u32(stages.size()),
            .pStages = stages.data(),
            .pVertexInputState = &vertex_input,
            .pInputAssemblyState = &input_assembly,
            .pTessellationState = nullptr,
            .pViewportState = &viewport_state,
            .pRasterizationState = &rasterization,
            .pMultisampleState = &multisample,
            .pDepthStencilState = nullptr,
            .pColorBlendState = &color_blend,
            .pDynamicState = &dynamic,
            .layout = *warp_layout,
            .renderPass = *warp_pass,
            .subpass = 0,
            .basePipelineHandle = VK_NULL_HANDLE,
            .basePipelineIndex = 0,
        },
        device.StaticPipelineCache());

    pool = CreateWrappedDescriptorPool(device, 24, NUM_PASSES + 1, {C, S});
    std::array<VkDescriptorSetLayout, NUM_PASSES + 1> all_layouts{};
    for (size_t p = 0; p < NUM_PASSES; p++)
        all_layouts[p] = *set_layouts[p];
    all_layouts[NUM_PASSES] = *warp_set_layout;
    sets = CreateWrappedDescriptorSets(pool, all_layouts);

    // The swap images never change on the PS4 (fixed 1920x1080 VideoOut buffers).
    swap_views.clear();
    swap_framebuffers.clear();
    for (const VkImage image : swap_images) {
        swap_views.push_back(dld.CreateImageView(VkImageViewCreateInfo{
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .image = image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = swap_format,
            .components{},
            .subresourceRange = kColor,
        }));
    }
    return true;
}

bool Flow::Create(MemoryAllocator& allocator, VkFormat swap_format, std::span<const VkImage> swap_images,
                  VkExtent2D extent_, bool dump, std::string& why) {
    if (pipelines_failed) {
        why = "pipelines failed earlier";
        return false;
    }
    if (!pipelines_ready) {
        try {
            CreatePipelines(swap_format, swap_images);
            pipelines_ready = true;
        } catch (const vk::Exception& e) {
            pipelines_failed = true;
            why = std::string("pipelines: ") + e.what();
            return false;
        }
    }
    extent = extent_;
    const s32 w0 = s32(extent.width + 3) / 4, h0 = s32(extent.height + 3) / 4;
    const s32 w1 = (w0 + 3) / 4, h1 = (h0 + 3) / 4;
    dims = Dims{{w0, h0, w1, h1}, {(w1 + 3) / 4, (h1 + 3) / 4, (w0 + 7) / 8, (h0 + 7) / 8}};
    memory_bytes = 0;
    try {
        auto& dld = device.GetLogical();
        // Framebuffers for the swap images at this size.
        swap_framebuffers.clear();
        for (vk::ImageView& view : swap_views)
            swap_framebuffers.push_back(CreateWrappedFramebuffer(device, warp_pass, view, extent));
        VkDeviceSize offset = kDumpHeader;
        for (size_t i = 0; i < NUM_IMAGES; i++) {
            const VkExtent2D e = ImageExtent(i);
            const bool scalar = i <= L1F;
            const VkFormat format = scalar ? VK_FORMAT_R32_SFLOAT : VK_FORMAT_R32G32B32A32_SFLOAT;
            images[i] = allocator.CreateImage(VkImageCreateInfo{
                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .imageType = VK_IMAGE_TYPE_2D,
                .format = format,
                .extent = {e.width, e.height, 1},
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .tiling = VK_IMAGE_TILING_OPTIMAL,
                .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .queueFamilyIndexCount = 0,
                .pQueueFamilyIndices = nullptr,
                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            });
            if (!images[i])
                throw vk::Exception(VK_ERROR_OUT_OF_DEVICE_MEMORY);
            views[i] = dld.CreateImageView(VkImageViewCreateInfo{
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .image = *images[i],
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = format,
                .components{},
                .subresourceRange = kColor,
            });
            const VkDeviceSize bytes = VkDeviceSize(e.width) * e.height * (scalar ? 4 : 16);
            memory_bytes += bytes;
            dump_offsets[i] = offset;
            offset = Align16(offset + bytes);
        }
        dump_size = offset;
        if (dump) {
            dump_buffer = CreateWrappedBuffer(allocator, dump_size, MemoryUsage::Download);
            if (!dump_buffer || dump_buffer.Mapped().empty())
                dump_buffer = vk::Buffer{};
            else
                memory_bytes += dump_size;
        }
    } catch (const vk::Exception& e) {
        why = std::string("images: ") + e.what();
        Release();
        return false;
    }
    layouts_ready = false;
    images_ready = true;
    return true;
}

void Flow::Release() {
    images_ready = false;
    layouts_ready = false;
    dump_buffer = vk::Buffer{};
    swap_framebuffers.clear();
    for (size_t i = 0; i < NUM_IMAGES; i++) {
        views[i] = vk::ImageView{};
        images[i] = vk::Image{};
    }
    memory_bytes = 0;
}

void Flow::WriteDescriptors(VkImageView history_view, VkImageView frame_view) {
    // Per pass: the bindings in order (sampled or storage).
    struct Binding {
        size_t set;
        u32 binding;
        VkImageView view;
        bool sampled;
        VkSampler sampler;
        VkImageLayout layout;
    };
    const VkImageLayout G = VK_IMAGE_LAYOUT_GENERAL;
    const VkImageLayout R = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const VkSampler lin = *linear_sampler, near = *nearest_sampler;
    const auto st = [&](size_t set, u32 b, size_t img) { return Binding{set, b, *views[img], false, VK_NULL_HANDLE, G}; };
    const std::array<Binding, 26> list{{
        {LUMA, 0, history_view, true, lin, R},
        {LUMA, 1, frame_view, true, lin, G},
        st(LUMA, 2, L0H),
        st(LUMA, 3, L0F),
        st(DOWN, 0, L0H),
        st(DOWN, 1, L0F),
        st(DOWN, 2, L1H),
        st(DOWN, 3, L1F),
        st(COARSE_PASS, 0, L1H),
        st(COARSE_PASS, 1, L1F),
        st(COARSE_PASS, 2, COARSE),
        st(REFINE, 0, L0H),
        st(REFINE, 1, L0F),
        st(REFINE, 2, COARSE),
        st(REFINE, 3, FIELD),
        st(REFINE, 4, COST),
        st(MEDIAN, 0, FIELD),
        st(MEDIAN, 1, MED),
        st(FINAL_PASS, 0, MED),
        st(FINAL_PASS, 1, COST),
        st(FINAL_PASS, 2, FINAL),
        st(FINAL_PASS, 3, GLOB),
        {NUM_PASSES, 0, history_view, true, lin, R},
        {NUM_PASSES, 1, frame_view, true, lin, G},
        {NUM_PASSES, 2, *views[FINAL], true, near, G},
        {NUM_PASSES, 3, *views[GLOB], true, near, G},
    }};
    std::array<VkDescriptorImageInfo, list.size()> infos{};
    std::array<VkWriteDescriptorSet, list.size()> writes{};
    for (size_t i = 0; i < list.size(); i++) {
        const Binding& b = list[i];
        infos[i] = VkDescriptorImageInfo{.sampler = b.sampler, .imageView = b.view, .imageLayout = b.layout};
        writes[i] = VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .pNext = nullptr,
            .dstSet = sets[b.set],
            .dstBinding = b.binding,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = b.sampled ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .pImageInfo = &infos[i],
            .pBufferInfo = nullptr,
            .pTexelBufferView = nullptr,
        };
    }
    device.GetLogical().UpdateDescriptorSets(writes, {});
}

void Flow::Record(const vk::CommandBuffer& cmdbuf, VkImage history, VkImageView history_view,
                  VkImageLayout& history_layout, VkImage frame_image, VkImageView frame_view, size_t swap_index,
                  VkImage swap_image, bool dump_now) {
    // The previous use of these descriptor sets finished (the caller waited for its fence).
    WriteDescriptors(history_view, frame_view);

    // Inputs readable by the compute and fragment shaders; the flow images in GENERAL.
    std::array<VkImageMemoryBarrier, 2 + NUM_IMAGES> pre{};
    pre[0] = ImageBarrier(frame_image, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    pre[1] = ImageBarrier(history, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
                          history_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    for (size_t i = 0; i < NUM_IMAGES; i++) {
        pre[2 + i] = ImageBarrier(*images[i], layouts_ready ? VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT : 0,
                                  VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                                  layouts_ready ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_GENERAL);
    }
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, {}, {}, pre);
    layouts_ready = true;
    history_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    const auto run = [&](Pass p, u32 x, u32 y) {
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipelines[p]);
        const VkDescriptorSet set = sets[p];
        cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layouts[p], 0, set, {});
        cmdbuf.PushConstants(*layouts[p], VK_SHADER_STAGE_COMPUTE_BIT, dims);
        cmdbuf.Dispatch(x, y, 1);
    };
    const auto groups8 = [](s32 n) { return u32((n + 7) / 8); };
    run(LUMA, groups8(dims.lv[0]), groups8(dims.lv[1]));
    ComputeBarrier(cmdbuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    run(DOWN, groups8(dims.lv[2]), groups8(dims.lv[3]));
    ComputeBarrier(cmdbuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    run(COARSE_PASS, u32(dims.grid[0]), u32(dims.grid[1]));
    ComputeBarrier(cmdbuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    run(REFINE, u32(dims.grid[2]), u32(dims.grid[3]));
    ComputeBarrier(cmdbuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    run(MEDIAN, groups8(dims.grid[2]), groups8(dims.grid[3]));
    ComputeBarrier(cmdbuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    run(FINAL_PASS, 1, 1);

    if (dump_now && dump_buffer) {
        ComputeBarrier(cmdbuf, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        for (size_t i = 0; i < NUM_IMAGES; i++) {
            const VkExtent2D e = ImageExtent(i);
            const VkBufferImageCopy region{
                .bufferOffset = dump_offsets[i],
                .bufferRowLength = 0,
                .bufferImageHeight = 0,
                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                .imageOffset = {0, 0, 0},
                .imageExtent = {e.width, e.height, 1},
            };
            cmdbuf.CopyImageToBuffer(*images[i], VK_IMAGE_LAYOUT_GENERAL, *dump_buffer, region);
        }
        const VkMemoryBarrier to_host{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, to_host);
    }

    // The final field and the cut flag go to the fragment shader; the swap image becomes the target
    // (its last use was a copy one or more flips ago; its contents are not needed).
    const VkMemoryBarrier to_fragment{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
    };
    const VkImageMemoryBarrier to_attachment =
        ImageBarrier(swap_image, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
                           to_fragment, {}, to_attachment);

    vk::CommandBuffer pass_cmdbuf = cmdbuf; // BeginRenderPass takes a non-const handle
    BeginRenderPass(pass_cmdbuf, *warp_pass, *swap_framebuffers[swap_index], extent);
    cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, *warp_pipeline);
    const VkDescriptorSet warp_set = sets[NUM_PASSES];
    cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, *warp_layout, 0, warp_set, {});
    const std::array<float, 4> scale_offset{1.0f, 1.0f, 0.0f, 0.0f};
    const std::array<s32, 4> rdim{dims.grid[2], dims.grid[3], 0, 0};
    cmdbuf.PushConstants(*warp_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(scale_offset), scale_offset.data());
    cmdbuf.PushConstants(*warp_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 16, sizeof(rdim), rdim.data());
    cmdbuf.Draw(3, 1, 0, 0);
    cmdbuf.EndRenderPass();

    // Swap image -> transfer target (overlay / notice copies follow); history -> transfer source for
    // real frame k's copy into it (an execution dependency on the shader reads above).
    const std::array post{
        ImageBarrier(swap_image, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL),
        ImageBarrier(history, 0, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
    };
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, {}, {}, post);
    history_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
}

std::vector<u8> Flow::TakeDump(u32 generated_no) {
    if (!dump_buffer || dump_buffer.Mapped().size() < dump_size)
        return {};
    if (!dump_buffer.IsHostCoherent())
        dump_buffer.Invalidate();
    std::vector<u8> out(dump_buffer.Mapped().begin(), dump_buffer.Mapped().begin() + std::ptrdiff_t(dump_size));
    std::memset(out.data(), 0, size_t(kDumpHeader));
    std::memcpy(out.data(), "FGD1", 4);
    const s32 header[11] = {s32(extent.width), s32(extent.height), dims.lv[0], dims.lv[1], dims.lv[2], dims.lv[3],
                            dims.grid[0], dims.grid[1], dims.grid[2], dims.grid[3], s32(generated_no)};
    std::memcpy(out.data() + 4, header, sizeof(header));
    return out;
}

} // namespace Vulkan::PS4FrameGen
