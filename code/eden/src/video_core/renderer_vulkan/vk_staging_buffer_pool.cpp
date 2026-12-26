// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <utility>
#include <vector>

#include <fmt/ranges.h>

#include "common/alignment.h"
#include "common/assert.h"
#include "common/bit_util.h"
#include "common/common_types.h"
#include "common/literals.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/texture_cache/ps4_memory.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"
#include "video_core/vulkan_common/vma.h"

namespace Vulkan {
namespace {

using namespace Common::Literals;

/// 0.8.2 vma-trim (texture_cache/ps4_memory.h): free VMA's empty blocks, using its public API only.
/// VMA keeps at most one empty block per memory type as a spare and deletes it on a later free only
/// if it is the last block of the type (they are kept sorted by free space, a step per alloc/free).
/// So: per memory type with slack, allocate 256 bytes with NEVER_ALLOCATE (lands in an existing,
/// used block: VMA tries the fullest first, and the mapped ones first for host-visible types) and
/// free it; repeat until the type lost a block or a few rounds per block have passed. No new
/// device memory, no live allocation moves; the block's direct memory is given back by RADV once
/// the GPU is past it. GPU thread only (the allocator is externally synchronised).
void PS4TrimEmptyVmaBlocks(VmaAllocator allocator, VideoCommon::PS4Mem::VmaTrimResult* out) {
    const VkPhysicalDeviceMemoryProperties* props = nullptr;
    vmaGetMemoryProperties(allocator, &props);
    if (!props) {
        return;
    }
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
    const auto totals = [&](u64& blocks, u64& bytes) {
        vmaGetHeapBudgets(allocator, budgets);
        blocks = bytes = 0;
        for (u32 h = 0; h < props->memoryHeapCount; ++h) {
            blocks += budgets[h].statistics.blockCount;
            bytes += budgets[h].statistics.blockBytes;
        }
    };
    totals(out->blocks_before, out->bytes_before);
    VmaTotalStatistics stats{};
    vmaCalculateStatistics(allocator, &stats);
    for (u32 t = 0; t < props->memoryTypeCount; ++t) {
        const VmaStatistics& st = stats.memoryType[t].statistics;
        if (st.blockCount == 0 || st.blockBytes < st.allocationBytes + 2_MiB) {
            continue; // no block of this type could be empty (VMA's smallest: 1/8 of the block size)
        }
        ++out->types_tried;
        const u32 heap = props->memoryTypes[t].heapIndex;
        vmaGetHeapBudgets(allocator, budgets);
        const u32 start = budgets[heap].statistics.blockCount;
        const u32 rounds = (std::min)(2 * st.blockCount + 4, 64u);
        for (u32 i = 0; i < rounds; ++i) {
            VmaAllocationCreateInfo ci{};
            ci.flags = VMA_ALLOCATION_CREATE_NEVER_ALLOCATE_BIT;
            ci.usage = VMA_MEMORY_USAGE_UNKNOWN;
            ci.memoryTypeBits = 1u << t;
            VkMemoryRequirements req{};
            req.size = 256;
            req.alignment = 256;
            req.memoryTypeBits = 1u << t;
            VmaAllocation probe{};
            if (vmaAllocateMemory(allocator, &req, &ci, &probe, nullptr) != VK_SUCCESS) {
                break; // no room in any existing block of this type
            }
            vmaFreeMemory(allocator, probe);
            vmaGetHeapBudgets(allocator, budgets);
            if (budgets[heap].statistics.blockCount < start) {
                break; // the spare went (VMA keeps at most one per type)
            }
        }
    }
    u64 blocks_after = 0, bytes_after = 0;
    totals(blocks_after, bytes_after);
    out->blocks_freed = out->blocks_before > blocks_after ? out->blocks_before - blocks_after : 0;
    out->bytes_freed = out->bytes_before > bytes_after ? out->bytes_before - bytes_after : 0;
}

/// 0.8.2: VMA's numbers by memory type for the 30 s memory report (texture_cache.h).
void PS4VmaTypeReport(VmaAllocator allocator, char* out, size_t size) {
    if (size == 0) {
        return;
    }
    out[0] = '\0';
    const VkPhysicalDeviceMemoryProperties* props = nullptr;
    vmaGetMemoryProperties(allocator, &props);
    if (!props) {
        return;
    }
    VmaTotalStatistics stats{};
    vmaCalculateStatistics(allocator, &stats);
    size_t used = 0;
    const auto add = [&](int n) {
        if (n > 0) {
            used = (std::min)(used + size_t(n), size - 1);
        }
    };
    for (u32 t = 0; t < props->memoryTypeCount && used + 1 < size; ++t) {
        const VmaDetailedStatistics& d = stats.memoryType[t];
        if (d.statistics.blockCount == 0) {
            continue;
        }
        const VkMemoryPropertyFlags f = props->memoryTypes[t].propertyFlags;
        add(std::snprintf(out + used, size - used, "%st%u h%u %s%s%s: %u blocks %llu MiB, used %llu by %u, free max %llu",
                          used ? "; " : "", t, props->memoryTypes[t].heapIndex,
                          (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? "DL" : "",
                          (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ? "HV" : "",
                          (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? "HC" : "", d.statistics.blockCount,
                          (unsigned long long)(d.statistics.blockBytes >> 20),
                          (unsigned long long)(d.statistics.allocationBytes >> 20), d.statistics.allocationCount,
                          (unsigned long long)(d.unusedRangeSizeMax >> 20)));
    }
    for (u32 h = 0; h < props->memoryHeapCount && used + 1 < size; ++h) {
        add(std::snprintf(out + used, size - used, "%s%llu", h == 0 ? " (heaps MiB: " : "/",
                          (unsigned long long)(props->memoryHeaps[h].size >> 20)));
    }
    if (props->memoryHeapCount != 0 && used + 1 < size) {
        add(std::snprintf(out + used, size - used, ")"));
    }
}

/// PS4 memory report index of a staging buffer kind (see texture_cache/ps4_memory.h).
size_t PS4Kind(MemoryUsage usage) {
    switch (usage) {
    case MemoryUsage::DeviceLocal:
        return 0;
    case MemoryUsage::Upload:
        return 1;
    case MemoryUsage::Download:
        return 2;
    default:
        return 3;
    }
}

/// PS4 1.1.0 staging-burst: size and most of the pooled buffers small uploads share while the
/// stream buffer is busy (half a 16 MiB VMA block: never a dedicated allocation).
constexpr size_t PS4_BURST_BYTES = 8_MiB;
constexpr size_t PS4_MAX_BURST_BUFFERS = 8;

/// PS4 staging-exact: buffers above this are sized to 1 MiB granularity, not a power of two.
constexpr size_t PS4_EXACT_THRESHOLD = 16_MiB;

// Maximum potential alignment of a Vulkan buffer
constexpr VkDeviceSize MAX_ALIGNMENT = 256;

// Stream buffer size in bytes
// *NIX drivers are more sensitive to increased buffers for streaming.
// Windows ones however, can intake bigger buffers and generally do not OOM.
// - GTX 960 on Windows will not OOM with 256mib
// - GT 1030 on ^NIX will OOM with 256mib
// With Orbis we need to be insanely chary with our allocations
// anything over 64MB is prone to crash the GPU, I'm sorry.
#if defined(__OPENORBIS__)
constexpr VkDeviceSize MAX_STREAM_BUFFER_SIZE = 32_MiB;
#elif defined(__FreeBSD__)
constexpr VkDeviceSize MAX_STREAM_BUFFER_SIZE = 128_MiB;
#else
constexpr VkDeviceSize MAX_STREAM_BUFFER_SIZE = 256_MiB;
#endif

size_t GetStreamBufferSize(const Device& device) {
    if (!device.HasDebuggingToolAttached()) {
        return MAX_STREAM_BUFFER_SIZE;
    }

    VkDeviceSize size{0};
    bool has_device_local_host_visible_heap{};
    ForEachDeviceLocalHostVisibleHeap(device, [&size, &has_device_local_host_visible_heap](
                                                  size_t index, VkMemoryHeap& heap) {
        has_device_local_host_visible_heap = true;
        size = (std::max)(size, heap.size);
    });
    if (has_device_local_host_visible_heap) {
        // If rebar is not supported, cut the max heap size to 40%. This will allow 2 captures to be
        // loaded at the same time in RenderDoc. If rebar is supported, this shouldn't be an issue
        // as the heap will be much larger.
        if (size <= MAX_STREAM_BUFFER_SIZE) {
            size = size * 40 / 100;
        }
    } else {
        size = MAX_STREAM_BUFFER_SIZE;
    }
    return (std::min)(Common::AlignUp(size, MAX_ALIGNMENT), MAX_STREAM_BUFFER_SIZE);
}
} // Anonymous namespace

StagingBufferPool::StagingBufferPool(const Device& device_, MemoryAllocator& memory_allocator_,
                                     Scheduler& scheduler_)
    : device{device_}, memory_allocator{memory_allocator_}, scheduler{scheduler_},
      stream_buffer_size{GetStreamBufferSize(device)}, region_size{stream_buffer_size /
                                                                   StagingBufferPool::NUM_SYNCS} {
    VkBufferCreateInfo stream_ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = stream_buffer_size,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    if (device.IsExtTransformFeedbackSupported()) {
        stream_ci.usage |= VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT;
    }
    if (device.IsBufferDeviceAddressSupported()) {
        stream_ci.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    }
    stream_buffer = memory_allocator.CreateBuffer(stream_ci, MemoryUsage::Stream);
    if (device.HasDebuggingToolAttached()) {
        stream_buffer.SetObjectNameEXT("Stream Buffer");
    }
    if (device.IsBufferDeviceAddressSupported()) {
        stream_buffer_address = device.GetLogical().GetBufferDeviceAddress(*stream_buffer);
    }
    stream_pointer = stream_buffer.Mapped();
    ASSERT_MSG(!stream_pointer.empty(), "Stream buffer must be host visible!");
    VideoCommon::PS4Mem::counters.stream_bytes = stream_buffer_size;
    VideoCommon::PS4Mem::release_free_staging_pool = this;
    VideoCommon::PS4Mem::release_free_staging = [](void* pool) {
        static_cast<StagingBufferPool*>(pool)->ReleaseAllFree();
    };
    // 0.4.0: VMA's block and allocation bytes for the memory report and mem-guard2.
    VideoCommon::PS4Mem::vma_allocator = device.GetAllocator();
    VideoCommon::PS4Mem::vma_stats = [](void* allocator, VideoCommon::PS4Mem::VmaInfo* out) {
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
        vmaGetHeapBudgets(static_cast<VmaAllocator>(allocator), budgets);
        for (const VmaBudget& budget : budgets) {
            out->block_bytes += budget.statistics.blockBytes;
            out->allocation_bytes += budget.statistics.allocationBytes;
            out->block_count += budget.statistics.blockCount;
            out->allocation_count += budget.statistics.allocationCount;
        }
        out->valid = true;
    };
    // 0.8.2 vma-trim and the by-memory-type report line.
    VideoCommon::PS4Mem::vma_trim = [](void* allocator, VideoCommon::PS4Mem::VmaTrimResult* out) {
        PS4TrimEmptyVmaBlocks(static_cast<VmaAllocator>(allocator), out);
    };
    VideoCommon::PS4Mem::vma_type_report = [](void* allocator, char* out, size_t size) {
        PS4VmaTypeReport(static_cast<VmaAllocator>(allocator), out, size);
    };
    VideoCommon::PS4Mem::scheduler_tick = [](void* pool) -> u64 {
        return static_cast<StagingBufferPool*>(pool)->scheduler.CurrentTick();
    };
    VideoCommon::PS4Mem::staging_restamp = [](void* pool, u64 old_tick) {
        static_cast<StagingBufferPool*>(pool)->PS4RestampAfterFinish(old_tick);
    };
}

StagingBufferPool::~StagingBufferPool() {
    if (VideoCommon::PS4Mem::release_free_staging_pool == this) {
        VideoCommon::PS4Mem::release_free_staging = nullptr;
        VideoCommon::PS4Mem::release_free_staging_pool = nullptr;
        VideoCommon::PS4Mem::vma_stats = nullptr;
        VideoCommon::PS4Mem::vma_trim = nullptr;
        VideoCommon::PS4Mem::vma_type_report = nullptr;
        VideoCommon::PS4Mem::scheduler_tick = nullptr;
        VideoCommon::PS4Mem::staging_restamp = nullptr;
        VideoCommon::PS4Mem::vma_allocator = nullptr;
    }
    for (auto* cache : {&device_local_cache, &upload_cache, &download_cache}) {
        for (const StagingBuffers& level : *cache) {
            for (const StagingBuffer& entry : level.entries) {
                VideoCommon::PS4Mem::counters.staging_bytes[PS4Kind(entry.usage)] -= entry.alloc_size;
                VideoCommon::PS4Mem::counters.staging_count[PS4Kind(entry.usage)] -= 1;
            }
        }
    }
    VideoCommon::PS4Mem::counters.staging_bytes[1] -= burst_buffers.size() * PS4_BURST_BYTES;
    VideoCommon::PS4Mem::counters.staging_count[1] -= burst_buffers.size();
    VideoCommon::PS4Mem::staging_split.burst_live -= burst_buffers.size();
}

StagingBufferRef StagingBufferPool::GetBurstBuffer(size_t size) {
    if (!VideoCommon::PS4Mem::GetFlags().staging_burst || size > PS4_BURST_BYTES) {
        return GetStagingBuffer(size, MemoryUsage::Upload);
    }
    auto& stats = VideoCommon::PS4Mem::staging_split;
    const u64 tick = scheduler.CurrentTick();
    const auto hand_out = [&](BurstBuffer& burst, size_t offset) {
        burst.used = offset + size;
        burst.tick = tick;
        burst.last_frame = frame_count;
        stats.burst_served.fetch_add(1, std::memory_order_relaxed);
        stats.burst_bytes.fetch_add(size, std::memory_order_relaxed);
        return StagingBufferRef{
            .buffer = *burst.buffer,
            .device_address = burst.device_address,
            .offset = static_cast<VkDeviceSize>(offset),
            .mapped_span = burst.mapped_span.subspan(offset, size),
            .usage{},
            .log2_level{},
            .index{},
        };
    };
    if (burst_current < burst_buffers.size()) {
        BurstBuffer& burst = burst_buffers[burst_current];
        const size_t offset = Common::AlignUp(burst.used, MAX_ALIGNMENT);
        if (offset + size <= PS4_BURST_BYTES) {
            return hand_out(burst, offset);
        }
    }
    // Another one the GPU is done with (every region of it is older than its tick).
    for (size_t i = 0; i < burst_buffers.size(); ++i) {
        if (i != burst_current && scheduler.IsFree(burst_buffers[i].tick)) {
            burst_current = i;
            return hand_out(burst_buffers[i], 0);
        }
    }
    if (burst_buffers.size() >= PS4_MAX_BURST_BUFFERS) {
        stats.burst_full.fetch_add(1, std::memory_order_relaxed);
        return GetStagingBuffer(size, MemoryUsage::Upload);
    }
    VkBufferCreateInfo buffer_ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = PS4_BURST_BYTES,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    if (device.IsExtTransformFeedbackSupported()) {
        buffer_ci.usage |= VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT;
    }
    if (device.IsBufferDeviceAddressSupported()) {
        buffer_ci.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    }
    vk::Buffer buffer;
    try {
        buffer = memory_allocator.CreateBuffer(buffer_ci, MemoryUsage::Upload);
    } catch (const vk::Exception& exception) {
        const VkResult r = exception.GetResult();
        if (r != VK_ERROR_OUT_OF_DEVICE_MEMORY && r != VK_ERROR_OUT_OF_HOST_MEMORY) {
            throw;
        }
        // No 8 MiB: a small buffer of its own, as before (it may still fit somewhere).
        stats.burst_full.fetch_add(1, std::memory_order_relaxed);
        return GetStagingBuffer(size, MemoryUsage::Upload);
    }
    BurstBuffer& burst = burst_buffers.emplace_back();
    burst.mapped_span = buffer.Mapped();
    burst.device_address = device.IsBufferDeviceAddressSupported()
                               ? device.GetLogical().GetBufferDeviceAddress(*buffer)
                               : VkDeviceAddress{};
    burst.buffer = std::move(buffer);
    burst_current = burst_buffers.size() - 1;
    VideoCommon::PS4Mem::counters.staging_bytes[1] += PS4_BURST_BYTES;
    VideoCommon::PS4Mem::counters.staging_count[1] += 1;
    stats.burst_created.fetch_add(1, std::memory_order_relaxed);
    stats.burst_live.fetch_add(1, std::memory_order_relaxed);
    return hand_out(burst, 0);
}

void StagingBufferPool::ReleaseFreeBurstBuffers(u64 idle_frames) {
    const size_t before = burst_buffers.size();
    std::erase_if(burst_buffers, [&](const BurstBuffer& burst) {
        return frame_count - burst.last_frame >= idle_frames && scheduler.IsFree(burst.tick);
    });
    const size_t freed = before - burst_buffers.size();
    if (freed != 0) {
        burst_current = burst_buffers.size(); // start a new one (or a free one) on the next burst
        VideoCommon::PS4Mem::counters.staging_bytes[1] -= freed * PS4_BURST_BYTES;
        VideoCommon::PS4Mem::counters.staging_count[1] -= freed;
        VideoCommon::PS4Mem::staging_split.burst_live -= freed;
    }
}

StagingBufferRef StagingBufferPool::Request(size_t size, MemoryUsage usage, bool deferred) {
    VideoCommon::PS4Mem::staging_split.NoteRequest(size); // 1.1.0: largest request, 5 s report
    if (!deferred && usage == MemoryUsage::Upload && size <= region_size) {
        return GetStreamBuffer(size);
    }
    return GetStagingBuffer(size, usage, deferred);
}

void StagingBufferPool::FreeDeferred(StagingBufferRef& ref) {
    auto& entries = GetCache(ref.usage)[ref.log2_level].entries;
    const auto is_this_one = [&ref](const StagingBuffer& entry) {
        return entry.index == ref.index;
    };
    auto it = std::find_if(entries.begin(), entries.end(), is_this_one);
    ASSERT(it != entries.end());
    ASSERT(it->deferred);
    it->tick = scheduler.CurrentTick();
    it->deferred = false;
}

void StagingBufferPool::TickFrame() {
    current_delete_level = (current_delete_level + 1) % NUM_LEVELS;
    ++frame_count;
    if ((frame_count & 63) == 0) {
        ReleaseFreeBurstBuffers(300); // 1.1.0 staging-burst: unused for ~10 s at 30 fps
    }

    ReleaseCache(MemoryUsage::DeviceLocal);
    ReleaseCache(MemoryUsage::Upload);
    ReleaseCache(MemoryUsage::Download);
    // PS4 staging-exact: big buffers (a whole texture's upload) go as soon as the GPU is done with
    // them, not when their level's turn comes (every 64th frame: 2 s at 30 fps, far longer on a
    // loading screen that presents every 1-2 s).
    if (VideoCommon::PS4Mem::GetFlags().staging_exact) {
        for (size_t level = Common::Log2Ceil<u64>(PS4_EXACT_THRESHOLD) + 1; level < NUM_LEVELS; ++level) {
            if (level == current_delete_level) {
                continue;
            }
            ReleaseLevel(device_local_cache, level);
            ReleaseLevel(upload_cache, level);
            ReleaseLevel(download_cache, level);
        }
    }
}

void StagingBufferPool::ReleaseAllFree() {
    ReleaseFreeBurstBuffers(0);
    for (size_t level = 0; level < NUM_LEVELS; ++level) {
        for (auto* cache : {&device_local_cache, &upload_cache, &download_cache}) {
            if ((*cache)[level].entries.empty()) {
                continue;
            }
            // ReleaseLevel looks at 16 entries per call from where it left off: enough calls to
            // cover the whole level.
            const size_t calls = (*cache)[level].entries.size() / 16 + 2;
            for (size_t i = 0; i < calls; ++i) {
                ReleaseLevel(*cache, level);
            }
        }
    }
}

void StagingBufferPool::PS4RestampAfterFinish(u64 old_tick) {
    const u64 new_tick = scheduler.CurrentTick();
    for (auto* cache : {&device_local_cache, &upload_cache, &download_cache}) {
        for (StagingBuffers& level : *cache) {
            for (StagingBuffer& entry : level.entries) {
                if (!entry.deferred && entry.tick >= old_tick && entry.tick < new_tick) {
                    entry.tick = new_tick;
                }
            }
        }
    }
    for (u64& tick : sync_ticks) {
        if (tick >= old_tick && tick < new_tick) {
            tick = new_tick;
        }
    }
    for (BurstBuffer& burst : burst_buffers) { // 1.1.0 staging-burst: regions handed out count too
        if (burst.tick >= old_tick && burst.tick < new_tick) {
            burst.tick = new_tick;
        }
    }
}

StagingBufferRef StagingBufferPool::GetStreamBuffer(size_t size) {
    if (AreRegionsActive(Region(free_iterator) + 1,
                         (std::min)(Region(iterator + size) + 1, NUM_SYNCS))) {
        // Avoid waiting for the previous usages to be free
        return GetBurstBuffer(size);
    }
    const u64 current_tick = scheduler.CurrentTick();
    std::fill(sync_ticks.begin() + Region(used_iterator), sync_ticks.begin() + Region(iterator),
              current_tick);
    used_iterator = iterator;
    free_iterator = (std::max)(free_iterator, iterator + size);

    if (iterator + size >= stream_buffer_size) {
        std::fill(sync_ticks.begin() + Region(used_iterator), sync_ticks.begin() + NUM_SYNCS,
                  current_tick);
        used_iterator = 0;
        iterator = 0;
        free_iterator = size;

        if (AreRegionsActive(0, Region(size) + 1)) {
            // Avoid waiting for the previous usages to be free
            return GetBurstBuffer(size);
        }
    }
    const size_t offset = iterator;
    iterator = Common::AlignUp(iterator + size, MAX_ALIGNMENT);
    return StagingBufferRef{
        .buffer = *stream_buffer,
        .device_address = stream_buffer_address,
        .offset = static_cast<VkDeviceSize>(offset),
        .mapped_span = stream_pointer.subspan(offset, size),
        .usage{},
        .log2_level{},
        .index{},
    };
}

bool StagingBufferPool::AreRegionsActive(size_t region_begin, size_t region_end) const {
    const u64 gpu_tick = scheduler.GetMasterSemaphore().KnownGpuTick();
    return std::any_of(sync_ticks.begin() + region_begin, sync_ticks.begin() + region_end,
                       [gpu_tick](u64 sync_tick) { return gpu_tick < sync_tick; });
};

StagingBufferRef StagingBufferPool::GetStagingBuffer(size_t size, MemoryUsage usage,
                                                     bool deferred) {
    if (const std::optional<StagingBufferRef> ref = TryGetReservedBuffer(size, usage, deferred)) {
        return *ref;
    }
    return CreateStagingBuffer(size, usage, deferred);
}

std::optional<StagingBufferRef> StagingBufferPool::TryGetReservedBuffer(size_t size,
                                                                        MemoryUsage usage,
                                                                        bool deferred) {
    StagingBuffers& cache_level = GetCache(usage)[Common::Log2Ceil(size)];

    // alloc_size: with PS4 staging-exact a buffer of this level may be smaller than 1 << level.
    const auto is_free = [this, size](const StagingBuffer& entry) {
        return !entry.deferred && entry.alloc_size >= size && scheduler.IsFree(entry.tick);
    };
    auto& entries = cache_level.entries;
    const auto hint_it = entries.begin() + cache_level.iterate_index;
    auto it = std::find_if(entries.begin() + cache_level.iterate_index, entries.end(), is_free);
    if (it == entries.end()) {
        it = std::find_if(entries.begin(), hint_it, is_free);
        if (it == hint_it) {
            return std::nullopt;
        }
    }
    cache_level.iterate_index = std::distance(entries.begin(), it) + 1;
    it->tick = deferred ? (std::numeric_limits<u64>::max)() : scheduler.CurrentTick();
    ASSERT(!it->deferred);
    it->deferred = deferred;
    return it->Ref();
}

StagingBufferRef StagingBufferPool::CreateStagingBuffer(size_t size, MemoryUsage usage, bool deferred) {
    auto const log2_size = Common::Log2Ceil<u32>(u32(size));
    u64 alloc_size = 1ULL << log2_size;
    if (size > PS4_EXACT_THRESHOLD && VideoCommon::PS4Mem::GetFlags().staging_exact) {
        // PS4: a 645 MiB texture upload took a 1 GiB buffer. Same cache level (found by
        // TryGetReservedBuffer only for requests it's big enough for), 1 MiB granularity.
        const u64 exact = Common::AlignUp<u64>(size, 1_MiB);
        VideoCommon::PS4Mem::counters.staging_exact_saved += alloc_size - exact;
        alloc_size = exact;
    }
    if (alloc_size >= 64_MiB) {
        static int logged = 0;
        if (logged < 24) {
            ++logged;
            VideoCommon::PS4Mem::Trace("gpumem: staging buffer of %llu MiB (request %llu MiB, kind %zu: 0 device "
                                       "local, 1 upload, 2 download)",
                                       (unsigned long long)(alloc_size >> 20), (unsigned long long)(size >> 20),
                                       PS4Kind(usage));
        }
    }
    VkBufferCreateInfo buffer_ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = alloc_size,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    if (device.IsExtTransformFeedbackSupported()) {
        buffer_ci.usage |= VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT;
    }
    if (device.IsBufferDeviceAddressSupported()) {
        buffer_ci.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    }
    vk::Buffer buffer = memory_allocator.CreateBuffer(buffer_ci, usage);
    if (device.HasDebuggingToolAttached()) {
        ++buffer_index;
        buffer.SetObjectNameEXT(fmt::format("Staging Buffer {}", buffer_index).c_str());
    }
    const std::span<u8> mapped_span = buffer.Mapped();
    const VkDeviceAddress buffer_address =
        device.IsBufferDeviceAddressSupported()
            ? device.GetLogical().GetBufferDeviceAddress(*buffer)
            : VkDeviceAddress{};
    StagingBuffer& entry = GetCache(usage)[log2_size].entries.emplace_back(StagingBuffer{
        .buffer = std::move(buffer),
        .device_address = buffer_address,
        .mapped_span = mapped_span,
        .usage = usage,
        .log2_level = log2_size,
        .index = unique_ids++,
        .tick = deferred ? (std::numeric_limits<u64>::max)() : scheduler.CurrentTick(),
        .deferred = deferred,
        .alloc_size = alloc_size,
    });
    {
        auto& c = VideoCommon::PS4Mem::counters;
        c.staging_bytes[PS4Kind(usage)] += alloc_size;
        c.staging_count[PS4Kind(usage)] += 1;
        VideoCommon::PS4Mem::staging_split.created[PS4Kind(usage)].fetch_add(1, std::memory_order_relaxed);
        u64 largest = c.staging_largest.load(std::memory_order_relaxed);
        while (alloc_size > largest && !c.staging_largest.compare_exchange_weak(largest, alloc_size)) {
        }
    }
    return entry.Ref();
}

StagingBufferPool::StagingBuffersCache& StagingBufferPool::GetCache(MemoryUsage usage) {
    switch (usage) {
    case MemoryUsage::DeviceLocal:
        return device_local_cache;
    case MemoryUsage::Upload:
        return upload_cache;
    case MemoryUsage::Download:
        return download_cache;
    default:
        ASSERT_MSG(false, "Invalid memory usage={}", usage);
        return upload_cache;
    }
}

void StagingBufferPool::ReleaseCache(MemoryUsage usage) {
    ReleaseLevel(GetCache(usage), current_delete_level);
}

void StagingBufferPool::ReleaseLevel(StagingBuffersCache& cache, size_t log2) {
    constexpr size_t deletions_per_tick = 16;
    auto& staging = cache[log2];
    auto& entries = staging.entries;
    const size_t old_size = entries.size();

    const auto is_deletable = [this](const StagingBuffer& entry) {
        return !entry.deferred && scheduler.IsFree(entry.tick);
    };
    const size_t begin_offset = (std::min)(staging.delete_index, old_size);
    const size_t end_offset = (std::min)(begin_offset + deletions_per_tick, old_size);
    const auto begin = entries.begin() + begin_offset;
    const auto end = entries.begin() + end_offset;
    for (auto it = begin; it != end; ++it) {
        if (is_deletable(*it)) {
            VideoCommon::PS4Mem::counters.staging_bytes[PS4Kind(it->usage)] -= it->alloc_size;
            VideoCommon::PS4Mem::counters.staging_count[PS4Kind(it->usage)] -= 1;
        }
    }
    entries.erase(std::remove_if(begin, end, is_deletable), end);

    const size_t new_size = entries.size();
    staging.delete_index += deletions_per_tick;
    if (staging.delete_index >= new_size) {
        staging.delete_index = 0;
    }
    if (staging.iterate_index > new_size) {
        staging.iterate_index = 0;
    }
}

} // namespace Vulkan
