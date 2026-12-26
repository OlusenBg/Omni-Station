// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/settings.h"
#include "common/thread.h"
#include "core/frontend/emu_window.h"
#ifdef HAS_LSFG
#include "video_core/renderer_vulkan/present/lsfg_common.h"
#endif
#include "video_core/renderer_vulkan/vk_present_manager.h"
#include "video_core/ps4_hang_diag.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_surface.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

#ifdef __OPENORBIS__
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <sys/stat.h>
#include "ps4_launcher.h" // externals/ps4sup: the overlay panel renderer
#include "video_core/host_shaders/blit_color_float_frag_spv.h"
#include "video_core/host_shaders/full_screen_triangle_vert_spv.h"
#include "video_core/renderer_vulkan/present/ps4_frame_gen_flow.h" // 1.1.0 (agent BG) phase C
#include "video_core/renderer_vulkan/present/ps4_frame_gen_pacer.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/ps4_memory.h" // smooth-frames: memory pressure (alloc-guard, mem-guard2)
extern "C" {
__attribute__((weak)) void ps4_boot_trace(const char* stage); // externals/ps4sup/crashlog.cpp
unsigned long long ps4_gpu_wait_us(); // vk_swapchain.cpp
size_t sceKernelGetDirectMemorySize();
int32_t sceKernelAvailableDirectMemorySize(off_t start, off_t end, size_t align, off_t* start_out, size_t* size_out);
}
extern std::atomic<unsigned long long> ps4_pipelines_built; // externals/ps4sup/stub.cpp
#endif

namespace Vulkan {

#ifdef __OPENORBIS__
// In-game performance overlay: a small panel (frame rate, frame times, GPU wait, shaders, GPU
// memory) drawn by the CPU twice a second and copied into the corner of each swap image right
// after the game's frame. One upload buffer per swap image, so the CPU never rewrites one the
// GPU may still be reading.
namespace {
std::atomic<int> g_overlay_mode{kOverlayOff}, g_overlay_corner{kOverlayTopRight};
struct OverlayState {
    std::array<vk::Buffer, 3> buffers;
    std::array<int, 3> version{-1, -1, -1};
    int version_now = 0;
    int mode_built = -1;
    std::chrono::steady_clock::time_point window_start{}, last_frame{};
    int frames = 0;
    float worst_ms = 0;
    unsigned long long gpu_wait_start = 0;
    std::array<float, std::size(Ps4OverlayStats{}.history)> gaps{}; // ring of frame gaps (ms)
    size_t gaps_next = 0, gaps_count = 0;
    Ps4OverlayStats stats{};
    std::vector<uint32_t> pixels;
};
OverlayState g_overlay;

void RecordPS4Overlay(MemoryAllocator& allocator, const vk::CommandBuffer& cmdbuf, VkImage image, VkExtent2D extent,
                      size_t image_index, bool count_frame = true) {
    auto& o = g_overlay;
    const auto now = std::chrono::steady_clock::now();
    // 1.1.0 smooth-frames: a generated frame gets the panel too but is not counted (the panel
    // shows the game's real frame rate).
    if (!count_frame) {
    } else if (o.last_frame.time_since_epoch().count() != 0) {
        const float gap = std::chrono::duration<float, std::milli>(now - o.last_frame).count();
        o.worst_ms = std::max(o.worst_ms, gap);
        o.frames++;
        o.gaps[o.gaps_next] = gap;
        o.gaps_next = (o.gaps_next + 1) % o.gaps.size();
        o.gaps_count = std::min(o.gaps_count + 1, o.gaps.size());
    } else {
        o.window_start = now;
        o.gpu_wait_start = ps4_gpu_wait_us();
    }
    if (count_frame)
        o.last_frame = now;
    const float window = std::chrono::duration<float>(now - o.window_start).count();
    if (count_frame && window >= 0.5f && o.frames > 0) {
        const unsigned long long wait = ps4_gpu_wait_us();
        o.stats.fps = float(o.frames) / window;
        o.stats.frame_ms = window * 1000.0f / float(o.frames);
        o.stats.worst_ms = o.worst_ms;
        o.stats.gpu_wait = std::min(1.0f, float(wait - o.gpu_wait_start) / (window * 1e6f));
        o.stats.new_shaders = int(ps4_pipelines_built.load(std::memory_order_relaxed));
        off_t at = 0;
        size_t free_bytes = 0;
        sceKernelAvailableDirectMemorySize(0, off_t(sceKernelGetDirectMemorySize()), 16 * 1024, &at, &free_bytes);
        o.stats.gpu_free_mb = int(free_bytes >> 20);
        o.stats.history_count = int(o.gaps_count);
        for (size_t i = 0; i < o.gaps_count; i++) // oldest first
            o.stats.history[i] = o.gaps[(o.gaps_next + o.gaps.size() - o.gaps_count + i) % o.gaps.size()];
        o.window_start = now;
        o.gpu_wait_start = wait;
        o.frames = 0;
        o.worst_ms = 0;
        o.version_now++;
    }
    const int mode = g_overlay_mode.load(std::memory_order_relaxed);
    if (mode == kOverlayOff)
        return;
    if (mode != o.mode_built) { // size changed: redraw every buffer
        o.version = {-1, -1, -1};
        o.mode_built = mode;
    }
    const u32 w = mode == kOverlayFps ? kOverlayFpsW : kOverlayDetailW;
    const u32 h = mode == kOverlayFps ? kOverlayFpsH : kOverlayDetailH;
    if (extent.width < w + 64 || extent.height < h + 64)
        return;
    const size_t index = image_index % o.buffers.size();
    vk::Buffer& buffer = o.buffers[index];
    if (!buffer) {
        const VkBufferCreateInfo ci{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = VkDeviceSize(kOverlayDetailW) * kOverlayDetailH * 4,
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        buffer = allocator.CreateBuffer(ci, MemoryUsage::Upload);
        if (!buffer || buffer.Mapped().empty())
            return;
    }
    if (o.version[index] != o.version_now) {
        o.stats.mode = mode;
        o.pixels.resize(size_t(w) * h);
        ps4_status_render_overlay(o.pixels.data(), int(w), int(h), &o.stats);
        std::memcpy(buffer.Mapped().data(), o.pixels.data(), o.pixels.size() * 4);
        if (!buffer.IsHostCoherent())
            buffer.Flush();
        o.version[index] = o.version_now;
    }
    const int corner = g_overlay_corner.load(std::memory_order_relaxed);
    constexpr u32 kMargin = 28;
    const s32 x = s32((corner & 1) ? extent.width - w - kMargin : kMargin);
    const s32 y = s32((corner & 2) ? extent.height - h - kMargin : kMargin);
    // After the game frame's copy into the same image: write after write.
    const VkMemoryBarrier after_frame{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
    };
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, after_frame);
    const VkBufferImageCopy region{
        .bufferOffset = 0,
        .bufferRowLength = w,
        .bufferImageHeight = h,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageOffset = {x, y, 0},
        .imageExtent = {w, h, 1},
    };
    cmdbuf.CopyBufferToImage(*buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, region);
}

// In-game notice (externals/ps4sup's ps4_status_notice: e.g. a feature the PS4 can't run): a
// panel sliding down at the top centre for a few seconds. Drawn by the CPU once per notice and
// upload buffer, then copied into each swap image like the overlay (only the rows on screen).
struct NoticeState {
    std::array<vk::Buffer, 3> buffers;
    std::array<unsigned, 3> version{~0u, ~0u, ~0u};
    std::vector<uint32_t> pixels;
};
NoticeState g_notice;

void RecordPS4Notice(MemoryAllocator& allocator, const vk::CommandBuffer& cmdbuf, VkImage image, VkExtent2D extent,
                     size_t image_index) {
    unsigned version = 0;
    float slide = 0;
    if (!ps4_status_notice_active(&version, &slide))
        return;
    constexpr u32 w = kNoticeW, h = kNoticeH, kTop = 40;
    if (extent.width < w + 64 || extent.height < h + kTop + 64)
        return;
    auto& n = g_notice;
    const size_t index = image_index % n.buffers.size();
    vk::Buffer& buffer = n.buffers[index];
    if (!buffer) {
        const VkBufferCreateInfo ci{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = VkDeviceSize(w) * h * 4,
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        buffer = allocator.CreateBuffer(ci, MemoryUsage::Upload);
        if (!buffer || buffer.Mapped().empty())
            return;
    }
    if (n.version[index] != version) {
        n.pixels.resize(size_t(w) * h);
        ps4_status_render_notice(n.pixels.data(), int(w), int(h));
        std::memcpy(buffer.Mapped().data(), n.pixels.data(), n.pixels.size() * 4);
        if (!buffer.IsHostCoherent())
            buffer.Flush();
        n.version[index] = version;
    }
    // Slid down from above the top edge: y runs from -h (hidden) to kTop.
    const s32 y = s32(-float(h) + float(kTop + h) * std::clamp(slide, 0.0f, 1.0f));
    const u32 skip = y < 0 ? u32(-y) : 0;
    if (skip >= h)
        return;
    const VkMemoryBarrier after_frame{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
    };
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, after_frame);
    const VkBufferImageCopy region{
        .bufferOffset = VkDeviceSize(skip) * w * 4,
        .bufferRowLength = w,
        .bufferImageHeight = h,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageOffset = {s32((extent.width - w) / 2), std::max(y, 0), 0},
        .imageExtent = {w, h - skip, 1},
    };
    cmdbuf.CopyBufferToImage(*buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, region);
}

// gpu-async-present: the overlay and notice upload buffers are created up front, on the GPU
// thread, instead of lazily on the present thread (the memory allocator is externally synchronized).
void PrecreatePS4PresentBuffers(MemoryAllocator& allocator) {
    const auto make = [&](vk::Buffer& buffer, VkDeviceSize size) {
        if (buffer)
            return;
        const VkBufferCreateInfo ci{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = size,
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        buffer = allocator.CreateBuffer(ci, MemoryUsage::Upload);
        if (buffer && buffer.Mapped().empty())
            buffer = vk::Buffer{}; // unusable: the recorder tries again later, as before
    };
    for (auto& buffer : g_overlay.buffers)
        make(buffer, VkDeviceSize(kOverlayDetailW) * kOverlayDetailH * 4);
    for (auto& buffer : g_notice.buffers)
        make(buffer, VkDeviceSize(kNoticeW) * kNoticeH * 4);
}
} // namespace
#endif


namespace {

constexpr size_t MAX_FRAMES_IN_FLIGHT = 7;
#ifdef HAS_LSFG
static_assert(MAX_FRAMES_IN_FLIGHT <= LSFG_MAX_TARGETS);
#endif

bool CanStoreToFrame(const vk::PhysicalDevice& physical_device, VkFormat format) {
#ifdef HAS_LSFG
    if (!Settings::values.frame_gen.GetValue()) {
        return false;
    }
    const VkFormatProperties props{physical_device.GetFormatProperties(format)};
    return (props.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
#else
    return false;
#endif
}

bool CanBlitToSwapchain(const vk::PhysicalDevice& physical_device, VkFormat format) {
    const VkFormatProperties props{physical_device.GetFormatProperties(format)};
    return (props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT);
}

[[nodiscard]] VkImageSubresourceLayers MakeImageSubresourceLayers() {
    return VkImageSubresourceLayers{
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .mipLevel = 0,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
}

[[nodiscard]] VkImageBlit MakeImageBlit(s32 frame_width, s32 frame_height, s32 swapchain_width,
                                        s32 swapchain_height) {
    return VkImageBlit{
        .srcSubresource = MakeImageSubresourceLayers(),
        .srcOffsets =
            {
                {
                    .x = 0,
                    .y = 0,
                    .z = 0,
                },
                {
                    .x = frame_width,
                    .y = frame_height,
                    .z = 1,
                },
            },
        .dstSubresource = MakeImageSubresourceLayers(),
        .dstOffsets =
            {
                {
                    .x = 0,
                    .y = 0,
                    .z = 0,
                },
                {
                    .x = swapchain_width,
                    .y = swapchain_height,
                    .z = 1,
                },
            },
    };
}

[[nodiscard]] VkImageCopy MakeImageCopy(u32 frame_width, u32 frame_height, u32 swapchain_width,
                                        u32 swapchain_height) {
    return VkImageCopy{
        .srcSubresource = MakeImageSubresourceLayers(),
        .srcOffset =
            {
                .x = 0,
                .y = 0,
                .z = 0,
            },
        .dstSubresource = MakeImageSubresourceLayers(),
        .dstOffset =
            {
                .x = 0,
                .y = 0,
                .z = 0,
            },
        .extent =
            {
                .width = (std::min)(frame_width, swapchain_width),
                .height = (std::min)(frame_height, swapchain_height),
                .depth = 1,
            },
    };
}

} // Anonymous namespace

#ifdef __OPENORBIS__
// 1.1.0 (agent BF) smooth-frames (research/frame-gen/REPORT.md phases A+B). Opt-in flag file
// /data/switch-emu/smooth-frames (default off). With it, presentation runs on the VulkanPresent thread
// and, while the gate is armed (a steady 25-58 fps for 2 s), the present thread puts a generated frame
// (phase B: a plain 50/50 blend of real frames k-1 and k) on screen between two real frames when that
// costs real frame k exactly one vblank and nothing more (present/ps4_frame_gen_pacer.h, host-tested
// in src/tools/frame-gen-test). The blend is drawn into the history image (which holds frame k-1)
// with fixed-function blending, then copied into the swap image like a real frame, then the overlay.
// After each real frame the history image gets a copy of it. Resources:
//  - pipeline objects, a command pool/buffer and a fence: created once, at the first arming;
//  - the history image (1920x1080 RGBA8 = 7.9 MiB, < 8 MiB: never a dedicated allocation): created
//    on the GPU thread when the gate arms, freed on memory pressure (alloc-guard / mem-guard2 short /
//    gpu-oom-relief / largest free block < 192 MiB) and after 10 s disarmed. No arming for 30 s
//    after pressure.
// Thread rules: everything that allocates runs on the GPU thread (the allocator is the GPU thread's);
// the present thread only records and submits. The history image is only freed after the present
// thread went idle (WaitPresent) and its last GPU use finished.
struct PS4FrameGenState {
    PS4FrameGen::Gate gate;
    bool blend_forced = false;
    int64_t gen_budget_us = 2000;
    // 1.1.0 (agent BG) phase C: optical-flow-lite (default) instead of the blend. Created and freed
    // with the history image (GPU thread); used by the present thread while armed.
    std::unique_ptr<PS4FrameGen::Flow> flow; ///< null: blend only (smooth-frames-blend, or not drawable)
    bool flow_allocated = false;            ///< GPU thread: flow images exist with the history image
    std::atomic<bool> flow_usable{false};   ///< present thread may use the flow (armed epoch)
    bool dump = false;                      ///< smooth-frames-dump: a few flow dumps to logs/
    u32 dumps_written = 0;                  ///< present thread
    u64 flow_total = 0;                     ///< present thread: flow frames this session
    u64 report_flow = 0, report_blend = 0;  ///< present thread: per 5 s report
    // Created once (GPU thread), used by the present thread.
    bool pipeline_ready = false;
    vk::ShaderModule vert, frag;
    vk::Sampler sampler;
    vk::DescriptorSetLayout set_layout;
    vk::DescriptorPool desc_pool;
    vk::DescriptorSets sets; // after desc_pool: freed into it first
    vk::PipelineLayout layout;
    vk::RenderPass render_pass;
    vk::Pipeline pipeline;
    vk::CommandPool cmd_pool; // the present thread's own pool (frames' pool belongs to their recorder)
    vk::CommandBuffers cmdbufs;
    vk::Fence fence;
    // The history image (GPU thread creates/frees; present thread uses while armed).
    bool allocated = false;
    u32 width = 0, height = 0;
    vk::Image history;
    vk::ImageView history_view;
    vk::Framebuffer framebuffer;
    std::atomic<bool> armed{false}; ///< resources valid and the gate armed (GPU thread writes)
    std::atomic<u32> epoch{0};      ///< bumped at each arming: the history must be refilled
    std::atomic<bool> failed{false}; ///< a Vulkan error: off for the rest of the session
    // Present thread only.
    u32 epoch_seen = ~0u;
    bool history_valid = false;
    VkImageLayout history_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool gen_submitted = false;
    std::chrono::steady_clock::time_point report_start{};
    u64 report_flips = 0;
    u64 real = 0, gens = 0, phase_known = 0, phase_asked = 0;
    u64 drops[size_t(PS4FrameGen::Drop::Count)] = {};
    // Published by the GPU thread for the 5 s report.
    std::atomic<int> reason{int(PS4FrameGen::Reason::Warmup)};
    std::atomic<u32> gate_fps_x10{0}, gate_ratio_x100{0};
    std::atomic<u32> pressure_events{0}, allocs{0}, frees{0};
    // GPU thread only.
    u64 seen_alloc_triggers = 0;
    u32 transitions = 0;
};

namespace {
// Boot-trace lines cost ~25 ms each (kernel log copy): written from a short-lived thread so neither
// the GPU thread nor the present thread waits for them.
void PS4AsyncTrace(std::string line) {
    if (!ps4_boot_trace)
        return;
    try {
        std::thread([l = std::move(line)] { ps4_boot_trace(l.c_str()); }).detach();
    } catch (...) {
    }
}

// Memory pressure as AS's guards see it (GPU thread: guard2 is the texture cache's, same thread).
bool PS4FrameGenPressure(PS4FrameGenState& s, const char** why) {
    using namespace VideoCommon::PS4Mem;
    const u64 triggers = alloc_pressure.triggers.load(std::memory_order_relaxed);
    const bool alloc_guard = triggers != s.seen_alloc_triggers;
    s.seen_alloc_triggers = triggers;
    if (alloc_guard || alloc_pressure.pending.load(std::memory_order_relaxed) != 0) {
        *why = "alloc-guard";
        return true;
    }
    if (OomEmergency(NowMs())) {
        *why = "gpu-oom-relief";
        return true;
    }
    if (guard2.short_state) {
        *why = "mem-guard2 short";
        return true;
    }
    if (DirectMemoryFree() < kDramGuardTrigger) {
        *why = "largest free block < 192 MiB";
        return true;
    }
    return false;
}
} // namespace
#endif

PresentManager::PresentManager(const vk::Instance& instance_,
                               Core::Frontend::EmuWindow& render_window_,
                               const Device& device_,
                               MemoryAllocator& memory_allocator_,
                               Scheduler& scheduler_,
                               Swapchain& swapchain_,
                               vk::SurfaceKHR& surface_)
    : instance{instance_}
    , render_window{render_window_}
    , device{device_}
    , memory_allocator{memory_allocator_}
    , scheduler{scheduler_}
    , swapchain{swapchain_}
    , surface{surface_}
    , blit_supported{CanBlitToSwapchain(device.GetPhysical(), swapchain.GetImageViewFormat())}
    , storage_supported{CanStoreToFrame(device.GetPhysical(), swapchain.GetImageFormat())}
    , use_present_thread{Settings::values.async_presentation.GetValue()}
{
    SetImageCount();

    auto& dld = device.GetLogical();
    cmdpool = dld.CreateCommandPool({
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags =
            VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = device.GetGraphicsFamily(),
    });
    auto cmdbuffers = cmdpool.Allocate(image_count);

    frames.resize(image_count);
    for (u32 i = 0; i < frames.size(); i++) {
        Frame& frame = frames[i];
        frame.index = i;
        frame.cmdbuf = vk::CommandBuffer{cmdbuffers[i], device.GetDispatchLoader()};
        frame.render_ready = dld.CreateSemaphore({
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
        });
        frame.present_done = dld.CreateFence({
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = nullptr,
            .flags = VK_FENCE_CREATE_SIGNALED_BIT,
        });
        free_queue.push_back(&frame);
    }

#ifdef __OPENORBIS__
    // 0.3.0 (/data/switch-emu/gpu-async-present, opt-in): present from a "VulkanPresent" thread
    // (Eden's async presentation) instead of the GPU thread. Without it the GPU thread waits at
    // every frame for the Vulkan worker to drain (WaitWorker), for the swap image to leave the
    // screen and for the GPU to finish with it, before it can decode the next frame's commands.
    {
        struct stat st;
        const bool async_flag = stat("/data/switch-emu/gpu-async-present", &st) == 0;
        // 1.1.0 (agent BF): smooth-frames (opt-in) presents from the VulkanPresent thread too.
        // 1.1.0 (agent BG): smooth-frames-test (dev/remote tests) - as smooth-frames, but the launcher
        // never writes or deletes it (smooth-frames follows the Settings row at every launch).
        const bool smooth_test = stat("/data/switch-emu/smooth-frames-test", &st) == 0;
        const bool smooth = smooth_test || stat("/data/switch-emu/smooth-frames", &st) == 0;
        const char* const smooth_file =
            smooth_test ? "/data/switch-emu/smooth-frames-test" : "/data/switch-emu/smooth-frames";
        if (smooth) {
            fg = std::make_unique<PS4FrameGenState>();
            fg->blend_forced = stat("/data/switch-emu/smooth-frames-blend", &st) == 0;
            fg->dump = stat("/data/switch-emu/smooth-frames-dump", &st) == 0;
            // 1.1.0 (agent BG) phase C: the optical flow draws into the (linear) swap images; without
            // that format feature, or with smooth-frames-blend, the plain blend stays.
            const char* mode = "optical flow (default)";
            if (fg->blend_forced) {
                mode = "50/50 blend (smooth-frames-blend)";
            } else if (!PS4FrameGen::Flow::SwapImagesDrawable(device, swapchain.GetImageFormat())) {
                mode = "50/50 blend (the swap images can't be drawn to: no optical flow)";
            } else {
                fg->flow = std::make_unique<PS4FrameGen::Flow>(device);
            }
            // Optional tuning in the flag file: "<min fps> <max fps> <steadiness p90/p10> <budget ms>".
            PS4FrameGen::GateConfig cfg;
            double budget_ms = fg->flow ? 3.0 : 2.0; // the flow's passes take longer than the blend
            if (std::FILE* f = std::fopen(smooth_file, "r")) { // (the test flag's numbers when it's there)
                double v[4] = {};
                const int n = std::fscanf(f, "%lf %lf %lf %lf", &v[0], &v[1], &v[2], &v[3]);
                std::fclose(f);
                if (n >= 1 && v[0] >= 5.0 && v[0] <= 60.0)
                    cfg.min_fps = v[0], cfg.disarm_min_fps = v[0] - 2.0;
                if (n >= 2 && v[1] > cfg.min_fps && v[1] <= 60.0)
                    cfg.max_fps = v[1], cfg.disarm_max_fps = v[1] + 1.0;
                if (n >= 3 && v[2] >= 1.05 && v[2] <= 4.0)
                    cfg.steady_ratio = v[2], cfg.disarm_ratio = std::max(v[2], 2.0);
                if (n >= 4 && v[3] >= 0.0 && v[3] <= 12.0)
                    budget_ms = v[3];
            }
            // 1.1.0 (agent BG): vsync cadences (Dread's 36 fps 2-2-1) count as steady; off switch.
            cfg.cadence_rule = stat("/data/switch-emu/smooth-frames-cadence-off", &st) != 0;
            fg->gate = PS4FrameGen::Gate(cfg);
            // Only alloc-guard runs from now on count as pressure (not the boot's).
            fg->seen_alloc_triggers = VideoCommon::PS4Mem::alloc_pressure.triggers.load(std::memory_order_relaxed);
            fg->gen_budget_us = int64_t(budget_ms * 1000.0);
            auto& dld = device.GetLogical();
            fg->cmd_pool = dld.CreateCommandPool({
                .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                .pNext = nullptr,
                .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                .queueFamilyIndex = device.GetGraphicsFamily(),
            });
            fg->cmdbufs = fg->cmd_pool.Allocate(1);
            fg->fence = dld.CreateFence({
                .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                .pNext = nullptr,
                .flags = VK_FENCE_CREATE_SIGNALED_BIT,
            });
            char line[520];
            std::snprintf(line, sizeof(line),
                          "present: 1.1.0 smooth-frames on (%s): mbox2 pacing on the "
                          "VulkanPresent thread, generated frame = %s, gate %.0f-%.0f fps steady for 2 s "
                          "(p90/p10 <= %.2f or a steady vsync cadence: %s), generation budget %.1f ms before the "
                          "vblank, history image (+ flow images) only while armed (freed on memory pressure)%s",
                          smooth_test ? "test flag smooth-frames-test" : "flag file smooth-frames", mode, cfg.min_fps, cfg.max_fps, cfg.steady_ratio, cfg.cadence_rule ? "on" : "off",
                          budget_ms, fg->dump ? ", smooth-frames-dump: up to 4 flow dumps in logs/" : "");
            if (ps4_boot_trace)
                ps4_boot_trace(line);
        } else if (ps4_boot_trace) {
            ps4_boot_trace("present: 1.1.0 smooth-frames off (opt-in: flag file smooth-frames, or smooth-frames-test)");
        }
        if (!use_present_thread && (async_flag || smooth))
            use_present_thread = true;
        if (use_present_thread) { // the allocator isn't thread-safe: no allocations on that thread
            PrecreatePS4PresentBuffers(memory_allocator);
            swapchain.SetPresentThreadPS4(true); // 1.1.0: no scheduler Flush from the present thread
        }
        if (ps4_boot_trace)
            ps4_boot_trace(use_present_thread
                               ? (smooth ? "gpu: async present ON (VulkanPresent thread, smooth-frames)"
                                         : "gpu: async present ON (VulkanPresent thread, gpu-async-present)")
                               : "gpu: async present off");
    }
#endif
    if (use_present_thread) {
        present_thread = std::jthread([this](std::stop_token token) { PresentThread(token); });
    }
}

PresentManager::~PresentManager() {
#ifdef __OPENORBIS__
    // 1.1.0 (agent BF): the present thread is stopped before the members it uses go away (it is
    // declared before fg and the queue counter), and its last submissions are waited for.
    if (present_thread.joinable()) {
        present_thread.request_stop();
        present_thread.join();
        std::scoped_lock lock{scheduler.submit_mutex};
        void(device.GetLogical().WaitIdle());
    }
#endif
}

Frame* PresentManager::GetRenderFrame() {

    // Wait for free presentation frames
    std::unique_lock lock{free_mutex};
    // 0.8.3 vk-freeze-guard: 5 ms re-checks (off: upstream untimed wait).
    VideoCommon::PS4HangDiag::GuardedWait(free_cv, lock, [this] { return !free_queue.empty(); },
                                         "PresentManager::GetRenderFrame (free frames)",
                                         VideoCommon::PS4HangDiag::vk_present_event_us);

    // Take the frame from the queue
    Frame* frame = free_queue.front();
    free_queue.pop_front();

    // Wait for the presentation to be finished so all frame resources are free
    frame->present_done.Wait();
    frame->present_done.Reset();

    return frame;
}

void PresentManager::Present(Frame* frame) {
    if (use_present_thread) {
#ifdef __OPENORBIS__
        if (fg)
            PS4FrameGenOnPresent(frame);
#endif
        scheduler.Record([this, frame](vk::CommandBuffer) {
            std::unique_lock lock{queue_mutex};
            present_queue.push_back(frame);
#ifdef __OPENORBIS__
            present_queue_size.fetch_add(1, std::memory_order_relaxed);
#endif
            VideoCommon::PS4HangDiag::StampGuardEvent(VideoCommon::PS4HangDiag::vk_present_event_us);
            frame_cv.notify_one();
        });
#ifdef __OPENORBIS__
        // Hand the frame to the present thread now, not when the next chunk fills up.
        scheduler.DispatchWork();
#endif
    } else {
        scheduler.WaitWorker();
        CopyToSwapchain(frame);
        free_queue.push_back(frame);
    }
}

size_t PresentManager::MaxExtraFrames() const {
    return image_count - 1;
}

void PresentManager::RecreateFrame(Frame* frame, u32 width, u32 height, VkFormat image_view_format,
                                   VkRenderPass rd) {
    auto& dld = device.GetLogical();

    frame->width = width;
    frame->height = height;

    const VkImageUsageFlags storage_usage =
        storage_supported ? static_cast<VkImageUsageFlags>(VK_IMAGE_USAGE_STORAGE_BIT) : 0;

    frame->image = memory_allocator.CreateImage({
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = swapchain.GetImageFormat(),
        .extent =
            {
                .width = width,
                .height = height,
                .depth = 1,
            },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | storage_usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    });

    frame->image_view = dld.CreateImageView({
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .image = *frame->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = image_view_format,
        .components =
            {
                .r = VK_COMPONENT_SWIZZLE_IDENTITY,
                .g = VK_COMPONENT_SWIZZLE_IDENTITY,
                .b = VK_COMPONENT_SWIZZLE_IDENTITY,
                .a = VK_COMPONENT_SWIZZLE_IDENTITY,
            },
        .subresourceRange =
            {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
    });

    frame->storage_view = vk::ImageView{};
    if (storage_supported) {
        frame->storage_view = dld.CreateImageView({
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .image = *frame->image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = swapchain.GetImageFormat(),
            .components =
                {
                    .r = VK_COMPONENT_SWIZZLE_IDENTITY,
                    .g = VK_COMPONENT_SWIZZLE_IDENTITY,
                    .b = VK_COMPONENT_SWIZZLE_IDENTITY,
                    .a = VK_COMPONENT_SWIZZLE_IDENTITY,
                },
            .subresourceRange =
                {
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
        });
    }

    const VkImageView image_view{*frame->image_view};
    frame->framebuffer = dld.CreateFramebuffer({
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .renderPass = rd,
        .attachmentCount = 1,
        .pAttachments = &image_view,
        .width = width,
        .height = height,
        .layers = 1,
    });
}

void PresentManager::WaitPresent() {
    if (!use_present_thread) {
        return;
    }
#ifdef __OPENORBIS__
    // 1.1.0 (agent BF): the hand-over to the present queue is itself a command on the Vulkan worker
    // (Present above). Drain the worker first, or a frame still on its way would be missed here and
    // presented while the caller (BlitScreen::WaitIdle, smooth-frames' release) thinks all is idle.
    scheduler.WaitWorker();
#endif

    // Wait for the present queue to be empty
    {
        std::unique_lock queue_lock{queue_mutex};
        VideoCommon::PS4HangDiag::GuardedWait(frame_cv, queue_lock, [this] { return present_queue.empty(); },
                                             "PresentManager::WaitPresent (present queue)",
                                             VideoCommon::PS4HangDiag::vk_present_event_us);
    }

    // The above condition will be satisfied when the last frame is taken from the queue.
    // To ensure that frame has been presented as well take hold of the swapchain
    // mutex.
    std::scoped_lock swapchain_lock{swapchain_mutex};
}

void PresentManager::PresentThread(std::stop_token token) {
    Common::SetCurrentThreadName("VulkanPresent");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
    Common::SetCurrentThreadToPerformanceCores();
    while (!token.stop_requested()) {
        std::unique_lock lock{queue_mutex};
        // Wait for presentation frames
        VideoCommon::PS4HangDiag::GuardedWaitStop(frame_cv, lock, token, [this] { return !present_queue.empty(); },
                                                 "the VulkanPresent thread (present queue)",
                                                 VideoCommon::PS4HangDiag::vk_present_event_us);
        if (!token.stop_requested()) {
            // Take the frame and notify anyone waiting
            Frame* frame = present_queue.front();
            present_queue.pop_front();
#ifdef __OPENORBIS__
            present_queue_size.fetch_sub(1, std::memory_order_relaxed);
#endif
            VideoCommon::PS4HangDiag::StampGuardEvent(VideoCommon::PS4HangDiag::vk_present_event_us);
            frame_cv.notify_one();

            // By exchanging the lock ownership we take the swapchain lock
            // before the queue lock goes out of scope. This way the swapchain
            // lock in WaitPresent is guaranteed to occur after here.
            void(std::exchange(lock, std::unique_lock{swapchain_mutex}));
#ifdef __OPENORBIS__
            if (fg)
                PS4PresentFrame(frame);
            else
#endif
            CopyToSwapchain(frame);

            // Free the frame for reuse
            std::scoped_lock fl{free_mutex};
            free_queue.push_back(frame);
            VideoCommon::PS4HangDiag::StampGuardEvent(VideoCommon::PS4HangDiag::vk_present_event_us);
            free_cv.notify_one();
        }
    }
}

void PresentManager::RecreateSwapchain(Frame* frame) {
    swapchain.Create(*surface, frame->width, frame->height); // Pass raw pointer
    SetImageCount();
}

void PresentManager::SetImageCount() {
    // We cannot have more than 7 images in flight at any given time.
    // FRAMES_IN_FLIGHT is 8, and the cache TICKS_TO_DESTROY is 8.
    // Mali drivers will give us 6.
#ifdef HAS_LSFG
    const size_t generations = Settings::FrameGenMaxGenerations();
    const size_t queued_composites = Settings::values.frame_gen_queue_target.GetValue() + 1;
    image_count =
        std::clamp<size_t>((generations + 1) * queued_composites, swapchain.GetImageCount(),
                           MAX_FRAMES_IN_FLIGHT);
#else
    image_count = std::min<size_t>(swapchain.GetImageCount(), MAX_FRAMES_IN_FLIGHT);
#endif
}

void PresentManager::CopyToSwapchain(Frame* frame) {
    bool requires_recreation = false;

    while (true) {
        try {
            // Recreate surface and swapchain if needed.
            if (requires_recreation) {
#ifdef __ANDROID__
                surface = CreateSurface(instance, render_window.GetWindowInfo());
#endif
                RecreateSwapchain(frame);
            }

            // Draw to swapchain.
            return CopyToSwapchainImpl(frame);
        } catch (const vk::Exception& except) {
            if (except.GetResult() != VK_ERROR_SURFACE_LOST_KHR) {
                throw;
            }

            requires_recreation = true;
        }
    }
}

void PresentManager::CopyToSwapchainImpl(Frame* frame) {

    // If the size of the incoming frames has changed, recreate the swapchain
    // to account for that.
    const bool is_suboptimal = swapchain.NeedsRecreation();
    const bool size_changed =
        swapchain.GetWidth() != frame->width || swapchain.GetHeight() != frame->height;
#ifdef __OPENORBIS__
    if (use_present_thread) {
        // 1.1.0 (agent BF): the PS4 swap chain is always 1920x1080 (CreatePS4 ignores the size), so a
        // recreation can't change anything; and on the present thread it would destroy the VideoOut
        // buffers while the GPU thread's worker may submit. The copy below scales instead.
        static bool reported = false;
        if ((is_suboptimal || size_changed) && !reported) {
            reported = true;
            if (ps4_boot_trace) {
                char line[160];
                std::snprintf(line, sizeof(line),
                              "present: frame %ux%u vs swap chain %ux%u: scaled, not recreated (present thread)",
                              frame->width, frame->height, swapchain.GetWidth(), swapchain.GetHeight());
                ps4_boot_trace(line);
            }
        }
    } else
#endif
    if (is_suboptimal || size_changed) {
        RecreateSwapchain(frame);
    }

    while (swapchain.AcquireNextImage()) {
        RecreateSwapchain(frame);
    }

    const vk::CommandBuffer cmdbuf{frame->cmdbuf};
    cmdbuf.Begin({
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    });

    const VkImage image{swapchain.CurrentImage()};
    const VkExtent2D extent = swapchain.GetExtent();
    const std::array pre_barriers{
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        },
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = *frame->image,
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        },
    };
    const std::array post_barriers{
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        },
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = *frame->image,
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        },
    };

    cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, VK_PIPELINE_STAGE_TRANSFER_BIT, {},
                           {}, {}, pre_barriers);

    if (blit_supported) {
        cmdbuf.BlitImage(*frame->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         MakeImageBlit(frame->width, frame->height, extent.width, extent.height),
                         VK_FILTER_LINEAR);
    } else {
        cmdbuf.CopyImage(*frame->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         MakeImageCopy(frame->width, frame->height, extent.width, extent.height));
    }
#ifdef __OPENORBIS__
    if (fg_copy_history)
        PS4RecordHistoryCopy(cmdbuf, frame); // smooth-frames: real frame k -> history (frame is TRANSFER_SRC)
    RecordPS4Overlay(memory_allocator, cmdbuf, image, extent, swapchain.GetImageIndex());
    RecordPS4Notice(memory_allocator, cmdbuf, image, extent, swapchain.GetImageIndex());
#endif

    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, {},
                           {}, {}, post_barriers);

    cmdbuf.End();

    const VkSemaphore present_semaphore = swapchain.CurrentPresentSemaphore();
    const VkSemaphore render_semaphore = swapchain.CurrentRenderSemaphore();
    const std::array wait_semaphores = {present_semaphore, *frame->render_ready};

    static constexpr std::array<VkPipelineStageFlags, 2> wait_stage_masks{
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
    };

#ifdef __OPENORBIS__
    // The PS4 swap chain has no acquire to wait for, and the flip is queued behind this
    // submission on the same queue, so there is nothing to wait for or signal.
    constexpr u32 num_semaphores = 0;
#else
    constexpr u32 num_semaphores = 1;
#endif
    const VkSubmitInfo submit_info{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 2U * num_semaphores,
        .pWaitSemaphores = wait_semaphores.data(),
        .pWaitDstStageMask = wait_stage_masks.data(),
        .commandBufferCount = 1,
        .pCommandBuffers = cmdbuf.address(),
        .signalSemaphoreCount = num_semaphores,
        .pSignalSemaphores = &render_semaphore,
    };

    // Submit the image copy/blit to the swapchain
    {
        std::scoped_lock submit_lock{scheduler.submit_mutex};
        switch (const VkResult result =
                    device.GetGraphicsQueue().Submit(submit_info, *frame->present_done)) {
        case VK_SUCCESS:
            break;
        case VK_ERROR_DEVICE_LOST:
            device.ReportLoss();
            [[fallthrough]];
        default:
            vk::Check(result);
            break;
        }
    }

    // Present
    swapchain.Present(num_semaphores ? render_semaphore : VK_NULL_HANDLE);
}

#ifdef __OPENORBIS__
// ---- 1.1.0 (agent BF) smooth-frames: GPU thread side --------------------------------------------

void PresentManager::PS4FrameGenOnPresent(Frame* frame) {
    PS4FrameGenState& s = *fg;
    if (s.failed.load(std::memory_order_relaxed)) {
        if (s.allocated)
            PS4FrameGenRelease("Vulkan error");
        return;
    }
    using namespace std::chrono;
    const int64_t now_us = duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
    const char* pressure_why = "";
    const bool pressure = PS4FrameGenPressure(s, &pressure_why);
    if (pressure && (s.gate.Armed() || s.gate.ResourcesWanted() || s.allocated))
        s.pressure_events.fetch_add(1, std::memory_order_relaxed);
    const bool was_armed = s.gate.Armed();
    PS4FrameGen::GateEvent ev = s.gate.OnFrame(now_us, pressure);

    // The history image must match the frame (1920x1080 on the PS4; anything else: make it again).
    if (s.allocated && (s.width != frame->width || s.height != frame->height))
        PS4FrameGenRelease("frame size changed");
    if (!ev.armed)
        s.armed.store(false, std::memory_order_release);
    if (ev.armed && !s.allocated && !PS4FrameGenCreate(frame)) {
        s.gate.AllocationFailed(now_us);
        ev.armed = false;
        ev.reason = PS4FrameGen::Reason::NoMemory;
    }
    if (!s.gate.ResourcesWanted() && s.allocated)
        PS4FrameGenRelease(pressure ? pressure_why : "disarmed for 10 s");
    if (ev.armed && s.allocated && !s.armed.load(std::memory_order_relaxed)) {
        s.epoch.fetch_add(1, std::memory_order_relaxed);
        s.flow_usable.store(s.flow_allocated, std::memory_order_relaxed);
        s.armed.store(true, std::memory_order_release);
    }

    const PS4FrameGen::WindowStats w = s.gate.Window(now_us, s.gate.Config().arm_window_us);
    s.reason.store(int(ev.reason), std::memory_order_relaxed);
    s.gate_fps_x10.store(u32(w.fps * 10.0), std::memory_order_relaxed);
    s.gate_ratio_x100.store(u32(std::min(w.Ratio(), 99.0) * 100.0), std::memory_order_relaxed);
    if (ev.armed != was_armed && (s.transitions++ < 40 || s.transitions % 50 == 0)) {
        char cadence[64] = "";
        if (w.cadence) // 1.1.0 (agent BG): the vsync cadence (e.g. Dread's 2-2-1 = "1/2 vblanks, 67% long")
            std::snprintf(cadence, sizeof(cadence), ", cadence %d/%d vblanks (%.0f%% long)", w.cadence_lo,
                          w.cadence_lo + 1, w.long_share * 100.0);
        char line[320];
        std::snprintf(line, sizeof(line),
                      "present: smooth-frames %s (%s%s%s; %.1f fps over 2 s, p90/p10 %.2f%s, longest frame %lld ms)%s",
                      ev.armed ? "ARMED" : "disarmed", PS4FrameGen::ReasonText(ev.reason),
                      pressure ? ": " : "", pressure ? pressure_why : "", w.fps, w.Ratio(), cadence,
                      (long long)(w.max_us / 1000), s.transitions == 40 ? " (from now on every 50th change)" : "");
        PS4AsyncTrace(line);
    }
}

bool PresentManager::PS4FrameGenCreate(Frame* frame) {
    PS4FrameGenState& s = *fg;
    const VkDeviceSize bytes = VkDeviceSize(frame->width) * frame->height * 4;
    if (frame->width == 0 || frame->height == 0 || bytes > (8ull << 20)) {
        char line[160];
        std::snprintf(line, sizeof(line), "present: smooth-frames: frame %ux%u needs %llu KiB > 8 MiB: not armed",
                      frame->width, frame->height, (unsigned long long)(bytes >> 10));
        PS4AsyncTrace(line);
        return false;
    }
    try {
        if (!s.pipeline_ready) {
            s.vert = BuildShader(device, FULL_SCREEN_TRIANGLE_VERT_SPV);
            s.frag = BuildShader(device, BLIT_COLOR_FLOAT_FRAG_SPV);
            s.sampler = CreateNearestNeighborSampler(device); // same size: one texel per pixel
            s.set_layout = CreateWrappedDescriptorSetLayout(device, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER},
                                                            VK_SHADER_STAGE_FRAGMENT_BIT);
            s.desc_pool = CreateWrappedDescriptorPool(device, 1, 1);
            const std::array layouts{*s.set_layout};
            s.sets = CreateWrappedDescriptorSets(s.desc_pool, layouts);
            const VkPushConstantRange push{
                .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
                .offset = 0,
                .size = sizeof(float) * 4, // full_screen_triangle.vert: tex_scale, tex_offset
            };
            s.layout = device.GetLogical().CreatePipelineLayout(VkPipelineLayoutCreateInfo{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .setLayoutCount = 1,
                .pSetLayouts = s.set_layout.address(),
                .pushConstantRangeCount = 1,
                .pPushConstantRanges = &push,
            });
            // The history image is drawn into in place: it keeps its contents (LOAD) and the blend
            // happens in the blender, so it is never sampled while it is the target.
            const VkAttachmentDescription attachment{
                .flags = 0,
                .format = swapchain.GetImageFormat(),
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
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
            s.render_pass = device.GetLogical().CreateRenderPass(VkRenderPassCreateInfo{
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
                {
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = 0,
                    .stage = VK_SHADER_STAGE_VERTEX_BIT,
                    .module = *s.vert,
                    .pName = "main",
                    .pSpecializationInfo = nullptr,
                },
                {
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = 0,
                    .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                    .module = *s.frag,
                    .pName = "main",
                    .pSpecializationInfo = nullptr,
                },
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
            // 50/50: new = 0.5 * frame k (drawn) + 0.5 * history (frame k-1); alpha kept.
            constexpr VkPipelineColorBlendAttachmentState blend{
                .blendEnable = VK_TRUE,
                .srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_COLOR,
                .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
                .colorBlendOp = VK_BLEND_OP_ADD,
                .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
                .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
                .alphaBlendOp = VK_BLEND_OP_ADD,
                .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                  VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
            };
            const VkPipelineColorBlendStateCreateInfo color_blend{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .logicOpEnable = VK_FALSE,
                .logicOp = VK_LOGIC_OP_COPY,
                .attachmentCount = 1,
                .pAttachments = &blend,
                .blendConstants = {0.5f, 0.5f, 0.5f, 0.5f},
            };
            constexpr std::array dynamic_states{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            const VkPipelineDynamicStateCreateInfo dynamic{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .dynamicStateCount = u32(dynamic_states.size()),
                .pDynamicStates = dynamic_states.data(),
            };
            s.pipeline = device.GetLogical().CreateGraphicsPipeline(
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
                    .layout = *s.layout,
                    .renderPass = *s.render_pass,
                    .subpass = 0,
                    .basePipelineHandle = VK_NULL_HANDLE,
                    .basePipelineIndex = 0,
                },
                device.StaticPipelineCache());
            s.pipeline_ready = true;
        }
        s.history = memory_allocator.CreateImage(VkImageCreateInfo{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = swapchain.GetImageFormat(),
            .extent = {frame->width, frame->height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        });
        s.history_view = CreateWrappedImageView(device, s.history, swapchain.GetImageFormat());
        s.framebuffer = CreateWrappedFramebuffer(device, s.render_pass, s.history_view,
                                                 VkExtent2D{frame->width, frame->height});
    } catch (const vk::Exception& e) {
        s.framebuffer = vk::Framebuffer{};
        s.history_view = vk::ImageView{};
        s.history = vk::Image{};
        char line[200];
        std::snprintf(line, sizeof(line), "present: smooth-frames: history image / pipeline failed (%s): not armed, "
                      "next try in 30 s", e.what());
        PS4AsyncTrace(line);
        return false;
    }
    // 1.1.0 (agent BG) phase C: the optical-flow images (1.2 MiB at 1080p) with the history image.
    u64 flow_bytes = 0;
    if (s.flow && !s.flow->PipelinesFailed()) {
        std::vector<VkImage> swap_images;
        for (size_t i = 0; i < swapchain.GetImageCount(); i++)
            swap_images.push_back(swapchain.GetImageIndex(i));
        std::string why;
        if (s.flow->Create(memory_allocator, swapchain.GetImageFormat(), swap_images,
                           VkExtent2D{frame->width, frame->height}, s.dump, why)) {
            s.flow_allocated = true;
            flow_bytes = s.flow->MemoryBytes();
        } else {
            char line[260];
            const bool final_failure = s.flow->PipelinesFailed();
            std::snprintf(line, sizeof(line), "present: smooth-frames: optical flow failed (%s): %s", why.c_str(),
                          final_failure ? "plain blend for the rest of the session" : "not armed, next try in 30 s");
            PS4AsyncTrace(line);
            if (!final_failure) { // out of memory: give the history image back too (not used yet)
                s.framebuffer = vk::Framebuffer{};
                s.history_view = vk::ImageView{};
                s.history = vk::Image{};
                return false;
            }
        }
    }
    s.width = frame->width;
    s.height = frame->height;
    s.allocated = true;
    const u32 n = s.allocs.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 20) {
        char line[200];
        std::snprintf(line, sizeof(line),
                      "present: smooth-frames: history image %ux%u (%llu KiB)%s created (#%u), flow images %llu KiB",
                      s.width, s.height, (unsigned long long)(bytes >> 10), s.flow_allocated ? " + flow" : "", n,
                      (unsigned long long)(flow_bytes >> 10));
        PS4AsyncTrace(line);
    }
    return true;
}

void PresentManager::PS4FrameGenRelease(const char* why) {
    PS4FrameGenState& s = *fg;
    s.armed.store(false, std::memory_order_release);
    // The present thread finishes what it has (and sees armed == false from then on); then the GPU
    // work that used the history image: the generated frame's fence and every presented Frame's
    // fence (the history copy is in their command buffers). The Frame being drawn now has no
    // submission yet (its fence was reset by GetRenderFrame), so it is skipped.
    WaitPresent();
    if (s.gen_submitted)
        void(s.fence.Wait());
    {
        std::scoped_lock fl{free_mutex};
        for (Frame* f : free_queue)
            void(f->present_done.Wait());
    }
    s.framebuffer = vk::Framebuffer{};
    s.history_view = vk::ImageView{};
    s.history = vk::Image{};
    s.allocated = false;
    s.flow_usable.store(false, std::memory_order_relaxed);
    if (s.flow_allocated) { // 1.1.0 (agent BG): the flow images go with it
        s.flow->Release();
        s.flow_allocated = false;
    }
    const u32 n = s.frees.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 20) {
        char line[160];
        std::snprintf(line, sizeof(line), "present: smooth-frames: history image freed (%s, #%u)", why, n);
        PS4AsyncTrace(line);
    }
}

// ---- smooth-frames: present thread side ----------------------------------------------------------

void PresentManager::PS4PresentFrame(Frame* frame) {
    PS4FrameGenState& s = *fg;
    PS4FrameGenReport();
    s.real++;
    const bool armed = !s.failed.load(std::memory_order_relaxed) && s.armed.load(std::memory_order_acquire);
    const bool usable = armed && s.width == frame->width && s.height == frame->height;
    if (usable) {
        const u32 e = s.epoch.load(std::memory_order_relaxed);
        if (e != s.epoch_seen) { // newly armed (maybe a new image): start with a fresh copy
            s.epoch_seen = e;
            s.history_valid = false;
            s.history_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        }
    } else {
        s.history_valid = false; // not refreshed while disarmed
    }
    PS4FrameGen::DecideInput in;
    in.armed = usable;
    in.history_valid = s.history_valid;
    in.next_waiting = present_queue_size.load(std::memory_order_relaxed) > 0;
    in.gen_budget_us = s.gen_budget_us;
    if (usable && s.history_valid) {
        const Swapchain::FlipTimingPS4 t = swapchain.FlipTimingNowPS4();
        in.pending_flips = t.pending;
        in.us_to_vblank = t.us_to_vblank;
        s.phase_asked++;
        if (t.us_to_vblank >= 0)
            s.phase_known++;
    }
    const PS4FrameGen::Drop d = PS4FrameGen::Decide(in);
    s.drops[size_t(d)]++;
    if (d == PS4FrameGen::Drop::Show) {
        try {
            PS4CopyGenerated(frame);
            s.gens++;
        } catch (const vk::Exception& e) {
            s.failed.store(true, std::memory_order_relaxed);
            char line[200];
            std::snprintf(line, sizeof(line), "present: smooth-frames: generated frame failed (%s): off for this "
                          "session", e.what());
            PS4AsyncTrace(line);
        }
    }
    fg_copy_history = usable && !s.failed.load(std::memory_order_relaxed);
    CopyToSwapchain(frame);
    if (fg_copy_history)
        s.history_valid = true;
    fg_copy_history = false;
}

void PresentManager::PS4RecordHistoryCopy(const vk::CommandBuffer& cmdbuf, Frame* frame) {
    PS4FrameGenState& s = *fg;
    const VkImageMemoryBarrier to_dst{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = s.history_layout,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = *s.history,
        .subresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, to_dst);
    cmdbuf.CopyImage(*frame->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, *s.history,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     MakeImageCopy(frame->width, frame->height, s.width, s.height));
    s.history_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
}

void PresentManager::PS4CopyGenerated(Frame* frame) {
    PS4FrameGenState& s = *fg;
    // The previous generated frame's commands are long done (>= one vblank ago); its descriptor set
    // and command buffer are reused.
    if (s.gen_submitted)
        void(s.fence.Wait());
    s.fence.Reset();
    s.gen_submitted = false;
    const VkDescriptorImageInfo image_info{
        .sampler = *s.sampler,
        .imageView = *frame->image_view,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const VkWriteDescriptorSet write{
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .pNext = nullptr,
        .dstSet = s.sets[0],
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &image_info,
        .pBufferInfo = nullptr,
        .pTexelBufferView = nullptr,
    };
    device.GetLogical().UpdateDescriptorSets(write, {});

    // Pending flips were 0 (Decide): the next image is off screen, no wait here.
    void(swapchain.AcquireNextImage()); // never asks for a recreation on the PS4
    vk::CommandBuffer cmdbuf{s.cmdbufs[0], device.GetDispatchLoader()};
    cmdbuf.Begin({
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    });
    const VkImage image{swapchain.CurrentImage()};
    const VkExtent2D extent = swapchain.GetExtent();
    constexpr VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    // 1.1.0 (agent BG) phase C: the optical flow draws the generated frame straight into the swap
    // image (ps4_frame_gen_flow.cpp); otherwise (smooth-frames-blend, no flow) the blend below.
    const bool use_flow = s.flow_usable.load(std::memory_order_relaxed) && s.flow && s.flow->Ready() &&
                          s.flow->Extent().width == extent.width && s.flow->Extent().height == extent.height &&
                          s.width == extent.width && s.height == extent.height;
    static constexpr u64 kDumpAt[] = {60, 600, 1800, 3600}; // flow frames: spread over a session
    const bool dump_now = use_flow && s.dump && s.dumps_written < std::size(kDumpAt) &&
                          s.flow_total + 1 == kDumpAt[s.dumps_written];
    if (use_flow) {
        s.flow->Record(cmdbuf, *s.history, *s.history_view, s.history_layout, *frame->image, *frame->image_view,
                       swapchain.GetImageIndex(), image, dump_now);
        s.flow_total++;
        s.report_flow++;
    } else {
    s.report_blend++;
    // Frame k (drawn by the GPU thread, GENERAL) is sampled; the history (frame k-1, last written by
    // a copy) becomes the render target.
    const std::array pre{
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = *frame->image,
            .subresourceRange = range,
        },
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .oldLayout = s.history_layout,
            .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = *s.history,
            .subresourceRange = range,
        },
    };
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
                           {}, {}, pre);
    BeginRenderPass(cmdbuf, *s.render_pass, *s.framebuffer, VkExtent2D{s.width, s.height});
    cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, *s.pipeline);
    const VkDescriptorSet set = s.sets[0];
    cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, *s.layout, 0, set, {});
    const std::array<float, 4> scale_offset{1.0f, 1.0f, 0.0f, 0.0f};
    cmdbuf.PushConstants(*s.layout, VK_SHADER_STAGE_VERTEX_BIT, scale_offset);
    cmdbuf.Draw(3, 1, 0, 0);
    cmdbuf.EndRenderPass();
    const std::array mid{
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = *s.history,
            .subresourceRange = range,
        },
        VkImageMemoryBarrier{ // as the real frame's copy (CopyToSwapchainImpl)
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = range,
        },
    };
    cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, {}, {},
                           mid);
    if (blit_supported) {
        cmdbuf.BlitImage(*s.history, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         MakeImageBlit(s32(s.width), s32(s.height), s32(extent.width), s32(extent.height)),
                         VK_FILTER_LINEAR);
    } else {
        cmdbuf.CopyImage(*s.history, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         MakeImageCopy(s.width, s.height, extent.width, extent.height));
    }
    } // blend
    // The overlay and notice go on top, as on real frames (not counted as a frame).
    RecordPS4Overlay(memory_allocator, cmdbuf, image, extent, swapchain.GetImageIndex(), false);
    RecordPS4Notice(memory_allocator, cmdbuf, image, extent, swapchain.GetImageIndex());
    const VkImageMemoryBarrier post{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = range,
    };
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, 0, post);
    cmdbuf.End();
    s.history_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

    const VkSubmitInfo submit_info{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 1,
        .pCommandBuffers = cmdbuf.address(),
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    {
        std::scoped_lock submit_lock{scheduler.submit_mutex};
        switch (const VkResult result = device.GetGraphicsQueue().Submit(submit_info, *s.fence)) {
        case VK_SUCCESS:
            break;
        case VK_ERROR_DEVICE_LOST:
            device.ReportLoss();
            [[fallthrough]];
        default:
            vk::Check(result);
            break;
        }
    }
    s.gen_submitted = true;
    swapchain.Present(VK_NULL_HANDLE); // flip queued behind the commands above (one graphics queue)
    if (dump_now) {
        // smooth-frames-dump (debug flag, 4 times a session): wait for this frame's GPU work (after
        // its flip was queued: the frame still shows on time) and write the flow images to logs/ from
        // a short-lived thread. src/tools/frame-gen-test/flow_ref.py compares them with the reference.
        void(s.fence.Wait());
        s.dumps_written++;
        std::vector<u8> bytes = s.flow->TakeDump(u32(s.flow_total));
        if (!bytes.empty()) {
            try {
                std::thread([b = std::move(bytes), n = s.dumps_written] {
                    char path[96];
                    std::snprintf(path, sizeof(path), "/data/switch-emu/logs/smooth-dump-%u.bin", n);
                    bool ok = false;
                    if (std::FILE* f = std::fopen(path, "wb")) {
                        ok = std::fwrite(b.data(), 1, b.size(), f) == b.size();
                        ok = std::fclose(f) == 0 && ok;
                    }
                    char line[160];
                    std::snprintf(line, sizeof(line), "present: smooth-frames-dump: %s %s (%zu KiB)",
                                  ok ? "wrote" : "could not write", path, b.size() >> 10);
                    if (ps4_boot_trace)
                        ps4_boot_trace(line);
                }).detach();
            } catch (...) {
            }
        }
    }
}

// Every 5 s while smooth-frames is on (from the first frame): the gate's state, what was shown and
// dropped, real frames and flips per second.
void PresentManager::PS4FrameGenReport() {
    PS4FrameGenState& s = *fg;
    const auto now = std::chrono::steady_clock::now();
    if (s.report_start.time_since_epoch().count() == 0) {
        s.report_start = now;
        s.report_flips = swapchain.FlipsPS4();
        return;
    }
    const double secs = std::chrono::duration<double>(now - s.report_start).count();
    if (secs < 5.0)
        return;
    using PS4FrameGen::Drop;
    const u64 flips = swapchain.FlipsPS4();
    u64 dropped = 0;
    for (size_t i = size_t(Drop::NoHistory); i < size_t(Drop::Count); i++)
        dropped += s.drops[i];
    const auto per_s = [secs](u64 v) { return double(v) / secs; };
    const auto reason = PS4FrameGen::Reason(s.reason.load(std::memory_order_relaxed));
    char line[700];
    std::snprintf(
        line, sizeof(line),
        "present: smooth-frames %s (%s; gate %.1f fps, p90/p10 %.2f), real %.1f fps, flips %.1f/s, generated shown "
        "%.1f/s (optical flow %llu, blend %llu), dropped %.1f/s (flip pending %llu, too close to the vblank %llu, next frame waiting %llu, no history "
        "%llu, flip status unknown %llu), vblank phase known %llu/%llu, history image %s (created %u, freed %u), "
        "memory pressure %u%s",
        s.failed.load() ? "FAILED" : (s.armed.load() ? "armed" : "disarmed"), PS4FrameGen::ReasonText(reason),
        s.gate_fps_x10.load() / 10.0, s.gate_ratio_x100.load() / 100.0, per_s(s.real), per_s(flips - s.report_flips),
        per_s(s.gens), (unsigned long long)s.report_flow, (unsigned long long)s.report_blend, per_s(dropped),
        (unsigned long long)s.drops[size_t(Drop::FlipPending)],
        (unsigned long long)s.drops[size_t(Drop::TooLate)], (unsigned long long)s.drops[size_t(Drop::NextWaiting)],
        (unsigned long long)s.drops[size_t(Drop::NoHistory)], (unsigned long long)s.drops[size_t(Drop::StatusUnknown)],
        (unsigned long long)s.phase_known, (unsigned long long)s.phase_asked,
        s.allocs.load() > s.frees.load() ? "kept" : "none", s.allocs.load(), s.frees.load(), s.pressure_events.load(), s.blend_forced ? ", blend forced" : "");
    PS4AsyncTrace(line);
    s.report_start = now;
    s.report_flips = flips;
    s.real = s.gens = s.phase_known = s.phase_asked = 0;
    s.report_flow = s.report_blend = 0;
    for (u64& d : s.drops)
        d = 0;
}
#endif

} // namespace Vulkan

#ifdef __OPENORBIS__
// Launcher settings / the Home menu: overlay mode (Ps4OverlayMode) and corner (Ps4OverlayCorner).
extern "C" void ps4_overlay_configure(int mode, int corner) {
    Vulkan::g_overlay_mode = mode;
    Vulkan::g_overlay_corner = corner;
}
extern "C" int ps4_overlay_mode() {
    return Vulkan::g_overlay_mode.load();
}
#endif
