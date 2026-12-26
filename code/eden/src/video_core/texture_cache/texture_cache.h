// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <limits>
#include <new>
#include <optional>
#include <bit>
#include <chrono>
#include "common/container/unordered_map.h"
#include <boost/container/small_vector.hpp>

#include "common/alignment.h"
#include "common/settings.h"
#include "common/slot_vector.h"
#include "video_core/control/channel_state.h"
#include "video_core/upload_stats.h"
#include "video_core/dirty_flags.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/guest_memory.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/texture_cache/image_view_base.h"
#include "video_core/texture_cache/samples_helper.h"
#include "video_core/texture_cache/texture_cache_base.h"
#include "video_core/texture_cache/ps4_memory.h"
#include "video_core/texture_cache/util.h"
#include "video_core/textures/decoders.h"
#ifdef __OPENORBIS__
#include <cstdio>
#include <set>
#include <string_view>
#include <fmt/format.h>
#include "video_core/ps4_diag.h"
#include "video_core/texture_cache/formatter.h"
#endif

namespace VideoCommon {

using Tegra::Texture::TICEntry;
using Tegra::Texture::TSCEntry;
using VideoCore::Surface::GetFormatType;
using VideoCore::Surface::PixelFormat;
using VideoCore::Surface::SurfaceType;
using namespace Common::Literals;

template <class P>
TextureCache<P>::TextureCache(Runtime& runtime_, Tegra::MaxwellDeviceMemoryManager& device_memory_)
    : runtime{runtime_}, device_memory{device_memory_} {
    // Configure null sampler
    TSCEntry sampler_descriptor{};
    sampler_descriptor.min_filter.Assign(Tegra::Texture::TextureFilter::Linear);
    sampler_descriptor.mag_filter.Assign(Tegra::Texture::TextureFilter::Linear);
    sampler_descriptor.mipmap_filter.Assign(Tegra::Texture::TextureMipmapFilter::Linear);
    sampler_descriptor.cubemap_anisotropy.Assign(1);

    // These values were chosen based on typical peak swizzle data sizes seen in some titles
    constexpr size_t SWIZZLE_DATA_BUFFER_INITIAL_CAPACITY = 8_MiB;
    constexpr size_t UNSWIZZLE_DATA_BUFFER_INITIAL_CAPACITY = 1_MiB;
    swizzle_data_buffer.resize_destructive(SWIZZLE_DATA_BUFFER_INITIAL_CAPACITY);
    unswizzle_data_buffer.resize_destructive(UNSWIZZLE_DATA_BUFFER_INITIAL_CAPACITY);

    // Make sure the first index is reserved for the null resources
    // This way the null resource becomes a compile time constant
    void(slot_images.insert(NullImageParams{}));
    void(slot_image_views.insert(runtime, NullImageViewParams{}));
    void(slot_samplers.insert(runtime, sampler_descriptor));

    if constexpr (HAS_DEVICE_MEMORY_INFO) {
        const s64 device_local_memory = static_cast<s64>(runtime.GetDeviceLocalMemory());
        const s64 min_spacing_expected = device_local_memory - 1_GiB;
        const s64 min_spacing_critical = device_local_memory - 512_MiB;
        const s64 mem_threshold = (std::min)(device_local_memory, TARGET_THRESHOLD);
        const s64 min_vacancy_expected = (6 * mem_threshold) / 10;
        const s64 min_vacancy_critical = (2 * mem_threshold) / 10;
        expected_memory = static_cast<u64>(
            (std::max)((std::min)(device_local_memory - min_vacancy_expected, min_spacing_expected),
                     DEFAULT_EXPECTED_MEMORY));
        critical_memory = static_cast<u64>(
            (std::max)((std::min)(device_local_memory - min_vacancy_critical, min_spacing_critical),
                     DEFAULT_CRITICAL_MEMORY));
        minimum_memory = static_cast<u64>((device_local_memory - mem_threshold) / 2);
    } else {
        expected_memory = DEFAULT_EXPECTED_MEMORY + 512_MiB;
        critical_memory = DEFAULT_CRITICAL_MEMORY + 1_GiB;
        minimum_memory = 0;
    }

    const bool gpu_unswizzle_enabled = Settings::values.gpu_unswizzle_enabled.GetValue();

    if (gpu_unswizzle_enabled) {
        switch (Settings::values.gpu_unswizzle_texture_size.GetValue()) {
            case Settings::GpuUnswizzleSize::VerySmall:    gpu_unswizzle_maxsize = 16_MiB; break;
            case Settings::GpuUnswizzleSize::Small:        gpu_unswizzle_maxsize = 32_MiB; break;
            case Settings::GpuUnswizzleSize::Normal:       gpu_unswizzle_maxsize = 128_MiB; break;
            case Settings::GpuUnswizzleSize::Large:        gpu_unswizzle_maxsize = 256_MiB; break;
            case Settings::GpuUnswizzleSize::VeryLarge:    gpu_unswizzle_maxsize = 512_MiB; break;
            default:                                       gpu_unswizzle_maxsize = 128_MiB; break;
        }

        switch (Settings::values.gpu_unswizzle_stream_size.GetValue()) {
            case Settings::GpuUnswizzle::VeryLow: swizzle_chunk_size = 4_MiB; break;
            case Settings::GpuUnswizzle::Low:     swizzle_chunk_size = 8_MiB; break;
            case Settings::GpuUnswizzle::Normal:  swizzle_chunk_size = 16_MiB; break;
            case Settings::GpuUnswizzle::Medium:  swizzle_chunk_size = 32_MiB; break;
            case Settings::GpuUnswizzle::High:    swizzle_chunk_size = 64_MiB; break;
            default:                              swizzle_chunk_size = 16_MiB;
        }

        switch (Settings::values.gpu_unswizzle_chunk_size.GetValue()) {
            case Settings::GpuUnswizzleChunk::VeryLow: swizzle_slices_per_batch = 32; break;
            case Settings::GpuUnswizzleChunk::Low:     swizzle_slices_per_batch = 64; break;
            case Settings::GpuUnswizzleChunk::Normal:  swizzle_slices_per_batch = 128; break;
            case Settings::GpuUnswizzleChunk::Medium:  swizzle_slices_per_batch = 256; break;
            case Settings::GpuUnswizzleChunk::High:    swizzle_slices_per_batch = 512; break;
            default:                                   swizzle_slices_per_batch = 128;
        }
    } else {
        gpu_unswizzle_maxsize = 0;
        swizzle_chunk_size = 0;
        swizzle_slices_per_batch = 0;
    }
#ifdef __OPENORBIS__
    // 1.1.0 alloc-guard / oom-drain (texture_cache/ps4_memory.h): the allocation path's last resort
    // asks this cache to wait for the GPU and destroy what is only waiting for it.
    PS4Mem::drain_ctx = this;
    PS4Mem::drain_fn = [](void* ctx) { static_cast<TextureCache<P>*>(ctx)->PS4DrainDeferred(); };
#endif
}

#ifdef __OPENORBIS__
template <class P>
TextureCache<P>::~TextureCache() {
    if (PS4Mem::drain_ctx == this) {
        PS4Mem::drain_fn = nullptr;
        PS4Mem::drain_ctx = nullptr;
    }
}
#endif

template <class P>
void TextureCache<P>::RunGarbageCollector() {
    bool high_priority_mode = false;
    bool aggressive_mode = false;
    u64 ticks_to_destroy = 0;
    size_t num_iterations = 0;
    const auto Configure = [&](bool allow_aggressive) {
        high_priority_mode = total_used_memory >= expected_memory;
        aggressive_mode = allow_aggressive && total_used_memory >= critical_memory;
        ticks_to_destroy = aggressive_mode ? 10ULL : high_priority_mode ? 25ULL : 50ULL;
        num_iterations = aggressive_mode ? 40 : (high_priority_mode ? 20 : 10);
    };
    const auto Cleanup = [this, &num_iterations, &high_priority_mode, &aggressive_mode](ImageId image_id) {
        if (num_iterations == 0) {
            return true;
        }
        --num_iterations;
        auto& image = slot_images[image_id];
        if (True(image.flags & ImageFlagBits::IsDecoding)) {
            return false;
        }
        const bool must_download = IsDownloadable(image) && False(image.flags & ImageFlagBits::BadOverlap);
        if ((!aggressive_mode && True(image.flags & ImageFlagBits::CostlyLoad)) || (!high_priority_mode && must_download)) {
            return false;
        }
        if (must_download) {
#ifdef __OPENORBIS__
            if (!PS4SplitDownload(image)) // 1.1.0 staging-split: over 8 MiB in chunks
#endif
            {
            auto map = runtime.DownloadStagingBuffer(image.unswizzled_size_bytes);
            const auto copies = FixSmallVectorADL(FullDownloadCopies(image.info));
            image.DownloadMemory(map, copies);
            runtime.Finish();
            SwizzleImage(*gpu_memory, image.gpu_addr, image.info, copies, map.mapped_span, swizzle_data_buffer);
            }
        }
        if (True(image.flags & ImageFlagBits::Tracked)) {
            UntrackImage(image, image_id);
        }
#ifdef __OPENORBIS__
        if (PS4Mem::GetFlags().guard2) {
            // 0.4.0 mem-guard2: remember the victim, so a reload of it is counted.
            u64 bytes = (std::max)(image.guest_size_bytes, image.unswizzled_size_bytes);
            if ((IsPixelFormatASTC(image.info.format) && True(image.flags & ImageFlagBits::AcceleratedUpload)) ||
                True(image.flags & ImageFlagBits::Converted)) {
                bytes = TranscodedAstcSize(bytes, image.info.format);
            }
            PS4Mem::guard2.NoteEvicted(image.gpu_addr, bytes, PS4Mem::NowMs(), PS4Mem::guard2.in_guard);
        }
#endif
        UnregisterImage(image_id);
        DeleteImage(image_id, image.scale_tick > frame_tick + 5);
        if (aggressive_mode && total_used_memory < critical_memory) {
            num_iterations >>= 2;
            aggressive_mode = false;
        } else if (high_priority_mode && total_used_memory < expected_memory) {
            num_iterations >>= 1;
            high_priority_mode = false;
        }
        return false;
    };
    // The newest LRU tick a collection may take. 0.4.0 mem-guard2: never textures used in the last
    // N frames / T ms, whatever the mode (TotK's aggressive mode took everything older than 10
    // frames, ~1.5 s at 7 fps, every frame, and the textures came straight back).
    const auto Below = [&]() -> u64 {
        u64 below = frame_tick - ticks_to_destroy;
#ifdef __OPENORBIS__
        const PS4Mem::Flags& ps4_flags = PS4Mem::GetFlags();
        if (ps4_flags.guard2) {
            const u64 scale = PS4Mem::guard2.protect_scale;
            const s64 evictable = PS4EvictableTick(ps4_flags.guard2_min_frames * scale, ps4_flags.guard2_min_ms * scale);
            if (evictable < 0) {
                return static_cast<u64>(-(s64{1} << 62)); // nothing: ForEachItemBelow compares ticks as s64
            }
            if (frame_tick < ticks_to_destroy || u64(evictable) < below) {
                below = u64(evictable);
            }
        }
#endif
        return below;
    };
    Configure(false);
    lru_cache.ForEachItemBelow(Below(), Cleanup);
    if (total_used_memory >= critical_memory) {
        Configure(true);
        lru_cache.ForEachItemBelow(Below(), Cleanup);
    }
}

#ifdef __OPENORBIS__
extern "C" __attribute__((weak)) unsigned long long ps4_direct_memory_free(); // externals/ps4sup/stub.cpp
#endif

#ifdef __OPENORBIS__
/// 0.3.0 low-memory guard (flag mem-guard, texture_cache/ps4_memory.h): between draws, at most
/// every ~50 ms, check free direct memory; below the critical-free threshold collect now (as
/// TickFrame would when critically short) and drop free staging buffers, rather than wait for a
/// frame that may come seconds later.
template <class P>
void TextureCache<P>::PS4LowMemoryGuard() {
    const PS4Mem::Flags& flags = PS4Mem::GetFlags();
    if ((!flags.guard && !flags.guard2) || !ps4_direct_memory_free) {
        return;
    }
    static u32 calls = 0;
    if ((++calls & 63) != 0) {
        return;
    }
    static u64 last_check = 0;
    const u64 now = u64(std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count());
    if (now - last_check < 50) {
        return;
    }
    last_check = now;
    PS4Mem::MaybeTrimVma(now); // 0.8.2 vma-trim (opt-in: vma-trim) + heap-trim (periodic): memory back to the kernel
    if (flags.guard2) {
        PS4Guard2(now); // 0.4.0: replaces the 0.3.0 guard below
        return;
    }
    const u64 free = ps4_direct_memory_free(); // cached by ps4sup for up to 500 ms
    if (free >= flags.guard_free) {
        return;
    }
    // Backoff (0.3.0-dev2: at a steady 425 MiB free the guard ran ~900 times in 4 min and freed
    // nothing): after a run that freed little, run again only once free memory has fallen another
    // 64 MiB or the backoff (0.5 s doubling to 8 s) has passed.
    static u64 next_allowed = 0;
    static u64 backoff_ms = 500;
    static u64 last_run_free = ~u64{0};
    const bool fell = free + 64_MiB <= last_run_free;
    if (now < next_allowed && !fell) {
        return;
    }
    if (runtime.CanReportMemoryUsage()) {
        total_used_memory = runtime.GetDeviceMemoryUsage();
    }
    const auto staging_total = [] {
        const auto& c = PS4Mem::counters;
        return u64(c.staging_bytes[0] + c.staging_bytes[1] + c.staging_bytes[2] + c.staging_bytes[3]);
    };
    const u64 tex_before = PS4Mem::counters.tex_bytes.load();
    const u64 staging_before = staging_total();
    const u64 saved_expected = expected_memory, saved_critical = critical_memory;
    expected_memory = (std::min)(expected_memory, total_used_memory);
    critical_memory = (std::min)(critical_memory, total_used_memory);
    RunGarbageCollector();
    expected_memory = saved_expected;
    critical_memory = saved_critical;
    if (PS4Mem::release_free_staging) {
        PS4Mem::release_free_staging(PS4Mem::release_free_staging_pool);
    }
    const u64 tex_after = PS4Mem::counters.tex_bytes.load();
    const u64 staging_after = staging_total();
    const u64 freed = (tex_before > tex_after ? tex_before - tex_after : 0) +
                      (staging_before > staging_after ? staging_before - staging_after : 0);
    if (freed >= 16_MiB) {
        backoff_ms = 500;
        next_allowed = now + 250;
    } else {
        next_allowed = now + backoff_ms;
        backoff_ms = (std::min<u64>)(backoff_ms * 2, 8000);
    }
    last_run_free = free;
    PS4Mem::counters.guard_runs += 1;
    PS4Mem::counters.guard_freed += freed;
    // One line at most every 10 s, summing the runs since the last.
    static u64 last_log = 0, runs_since_log = 0, freed_since_log = 0;
    ++runs_since_log;
    freed_since_log += freed;
    if (last_log == 0 || now - last_log >= 10000) {
        last_log = now;
        PS4Mem::Trace("memory guard: %llu MiB direct memory free (trigger %llu): %llu runs since the last line "
                      "collected ~%llu MiB (textures, deleted once the GPU is done, and free staging buffers); "
                      "next backoff %llu ms; %llu runs so far",
                      (unsigned long long)(free >> 20), (unsigned long long)(flags.guard_free >> 20),
                      (unsigned long long)runs_since_log, (unsigned long long)(freed_since_log >> 20),
                      (unsigned long long)backoff_ms, (unsigned long long)PS4Mem::counters.guard_runs.load());
        runs_since_log = 0;
        freed_since_log = 0;
    }
}
/// 0.4.0 mem-guard2: the newest LRU tick that may be evicted so that textures used in the last
/// min_frames frames and in the last min_ms ms are kept; -1 when nothing may be.
template <class P>
s64 TextureCache<P>::PS4EvictableTick(u64 min_frames, u64 min_ms) const {
    if (frame_tick <= min_frames) {
        return -1;
    }
    const u64 now = PS4Mem::NowMs();
    const auto& frame_ms = PS4Mem::guard2.frame_ms;
    u64 tick = frame_tick - min_frames; // used at this tick or later: kept
    // Further back while those frames are younger than min_ms (the ring keeps 1023 ticks).
    while (tick > 0 && frame_tick - tick < 1023 && frame_ms[(tick - 1) & 1023] != 0 &&
           now - frame_ms[(tick - 1) & 1023] < min_ms) {
        --tick;
    }
    if (tick == 0) {
        return -1;
    }
    return s64(tick - 1);
}

/// 1.1.0 dram-guard: bytes of the image's own VkDeviceMemory (Vulkan: VMA dedicated allocations;
/// freeing the image gives them back to direct memory), 0 for backends that don't say.
template <class ImageT>
u64 PS4ImageDedicatedBytes(const ImageT& image) {
    if constexpr (requires { image.PS4DedicatedBytes(); }) {
        return u64(image.PS4DedicatedBytes());
    } else {
        (void)image;
        return 0;
    }
}

/// 0.4.0 mem-guard2 (texture_cache/ps4_memory.h): between draws (every >= 50 ms, like the 0.3.0
/// guard). "Available" is what new textures can still get: the largest free block of direct
/// memory plus the slack inside VMA's blocks. An eviction raises the slack, so after one run the
/// guard sees its own result and stops - it can't keep evicting into a figure that never moves
/// (0.3.0: 239 MiB free for minutes, ~100 MiB of textures evicted every few seconds, reloaded).
///  - fires below the trigger, evicts up to the target (hysteresis), oldest first, cheap-to-reload
///    textures first; never one used in the last N frames / T ms, never one that needs a download
///    (that stalls on the GPU), at most once per 2 s and only after 8 frames (deletions are
///    delayed by the destruction ring) or 5 s;
///  - counts victims that come back within 30 s; when more than half of the evicted bytes came
///    back, the protection age doubles (up to 8x), below a tenth it halves again;
///  - emergency (largest free block under 64 MiB): textures older than 10 frames may go too.
///  - 1.1.0 dram-guard (ps4_memory.h; off: dram-guard-off): DRAM pressure (largest free block under
///    kDramGuardTrigger, or a DRAM commit failed in the last 5 s, which is also an emergency):
///    "available" is the largest free block alone - emulated DRAM commits 2 MiB chunks of direct
///    memory and can't use VMA slack (TotK's movie: 741 MiB slack, want 0, out of memory). Images
///    with their own VkDeviceMemory go first, then the usual order; the next run frees VMA's empty
///    blocks. Runs >= 2 s apart outside emergencies, backing off to 16 s while they don't help.
template <class P>
void TextureCache<P>::PS4Guard2(u64 now) {
    const PS4Mem::Flags& flags = PS4Mem::GetFlags();
    auto& g = PS4Mem::guard2;
    static u64 last_run = 0, last_run_tick = 0, last_log = 0;
    const u64 largest = ps4_direct_memory_free(); // cached for up to 500 ms
    const PS4Mem::VmaInfo vma = PS4Mem::GetVmaInfo();
    const u64 available = largest + vma.Slack();
    // 1.1.0 dram-guard: DRAM pressure; a failed DRAM commit (a thread may be waiting for us in
    // dram-commit-wait) is an emergency.
    const bool commit_failing = flags.dram_guard && PS4Mem::DramCommitFailing(now);
    const bool dram = flags.dram_guard && (largest < PS4Mem::kDramGuardTrigger || commit_failing);
    // 0.8.2 gpu-oom-relief: also for 5 s after a GPU allocation failed (PS4Mem::RelieveGpuMemoryPressure).
    const bool emergency = largest < 64_MiB || PS4Mem::OomEmergency(now) || commit_failing;
    static u64 dram_interval = 2000;     // ms between DRAM-pressure runs outside emergencies (2 -> 16 s)
    static u64 dram_last_largest = 0;    // largest free block at the last DRAM-pressure run (0 = none)
    static bool dram_trim_pending = false; // the last run evicted: free empty VMA blocks at the next
    static u64 dram_trim_tick = 0, dram_trim_ms = 0, dram_last_trim = 0;
    static u64 dram_log_last = 0, dram_runs = 0, dram_ded_count = 0, dram_ded_bytes = 0, dram_other_count = 0,
               dram_other_bytes = 0;
    if (!dram) {
        dram_trim_pending = false;
        dram_last_largest = 0;
        dram_interval = 2000;
    } else if ((dram_trim_pending && (frame_tick >= dram_trim_tick + 8 || now - dram_trim_ms >= 5000)) ||
               (commit_failing && now - dram_last_trim >= 1000)) {
        // Deleted images reach VMA a few frames after the eviction (the destruction ring); VMA
        // frees an emptied block itself except one spare per memory type. This frees the spares,
        // the way gpu-oom-relief does (vk_staging_buffer_pool.cpp PS4TrimEmptyVmaBlocks), and only
        // under DRAM pressure (vma-trim, which does it routinely, stays opt-in).
        dram_trim_pending = false;
        dram_last_trim = now;
        if (PS4Mem::vma_trim && PS4Mem::vma_allocator) {
            const PS4Mem::DirectMemoryFreeInfo before = PS4Mem::DirectMemoryFreeWalk();
            PS4Mem::VmaTrimResult vr;
            PS4Mem::vma_trim(PS4Mem::vma_allocator, &vr);
            if (PS4Mem::release_free_staging) {
                PS4Mem::release_free_staging(PS4Mem::release_free_staging_pool);
            }
            if (vr.blocks_freed != 0) {
                const PS4Mem::DirectMemoryFreeInfo after = PS4Mem::DirectMemoryFreeWalk();
                PS4Mem::Trace("memory guard2: 1.1.0 dram-guard: freed %llu empty VMA blocks, %llu MiB (given back "
                              "once the GPU is done); direct memory free %llu -> %llu MiB, largest free block "
                              "%llu -> %llu MiB",
                              (unsigned long long)vr.blocks_freed, (unsigned long long)(vr.bytes_freed >> 20),
                              (unsigned long long)(before.total >> 20), (unsigned long long)(after.total >> 20),
                              (unsigned long long)(before.largest >> 20), (unsigned long long)(after.largest >> 20));
            }
        }
    }
    const auto log_line = [&](const char* what) {
        PS4Mem::Trace("memory guard2: %s; available %llu MiB (largest free block %llu + VMA slack %llu; trigger %llu, "
                      "target %llu): %llu runs evicted %llu textures ~%llu MiB (largest %llu MiB format %llu; only "
                      "textures last used >= %llu-%llu ms ago could go), %llu skipped as needing a download, %llu "
                      "runs found nothing (all in use); "
                      "victims back within 30 s: %llu (~%llu MiB); protection x%llu (%llu frames / %llu ms)",
                      what, (unsigned long long)(available >> 20), (unsigned long long)(largest >> 20),
                      (unsigned long long)(vma.Slack() >> 20), (unsigned long long)(flags.guard2_trigger >> 20),
                      (unsigned long long)(flags.guard2_target >> 20), (unsigned long long)g.guard_runs,
                      (unsigned long long)g.guard_evicted, (unsigned long long)(g.guard_evicted_bytes >> 20),
                      (unsigned long long)(g.guard_largest_bytes >> 20), (unsigned long long)g.guard_largest_format,
                      (unsigned long long)(g.guard_youngest_ms == ~u64{0} ? 0 : g.guard_youngest_ms),
                      (unsigned long long)g.guard_oldest_ms, (unsigned long long)g.guard_skipped_download, (unsigned long long)g.guard_nothing,
                      (unsigned long long)g.guard_reloads, (unsigned long long)(g.guard_reload_bytes >> 20),
                      (unsigned long long)g.protect_scale,
                      (unsigned long long)(flags.guard2_min_frames * g.protect_scale),
                      (unsigned long long)(flags.guard2_min_ms * g.protect_scale));
        last_log = now;
        g.guard_runs = g.guard_evicted = g.guard_evicted_bytes = 0;
        g.guard_skipped_download = g.guard_nothing = g.guard_largest_bytes = g.guard_largest_format = 0;
        g.guard_oldest_ms = 0;
        g.guard_youngest_ms = ~u64{0};
        g.guard_reloads = g.guard_reload_bytes = 0;
    };
    if (available >= flags.guard2_trigger && !emergency && !dram) {
        // Idle. Report what happened since the last line (reloads keep being counted for 30 s).
        if (g.guard_runs != 0 && now - last_log >= 10000) {
            log_line("idle");
        }
        return;
    }
    const bool frames_passed = frame_tick >= last_run_tick + 8;
    const u64 min_gap = emergency ? 500 : (dram ? dram_interval : 2000);
    if (last_run != 0 && (now - last_run < min_gap || (!frames_passed && now - last_run < 5000))) {
        return;
    }
    if (dram) {
        // 1.1.0 dram-guard back-off: keep 2 s while the runs help (largest free block up 16 MiB)
        // or memory keeps falling (another 32 MiB down); otherwise double, up to 16 s.
        if (emergency || dram_last_largest == 0 || largest + 32_MiB <= dram_last_largest ||
            largest >= dram_last_largest + 16_MiB) {
            dram_interval = 2000;
        } else {
            dram_interval = (std::min<u64>)(dram_interval * 2, 16000);
        }
        dram_last_largest = largest;
    }
    // The reload ratio of the guard's own victims sets how long textures are protected.
    if (g.ratio_evicted_bytes >= 32_MiB) {
        if (g.ratio_reload_bytes * 2 > g.ratio_evicted_bytes) {
            g.protect_scale = (std::min<u64>)(g.protect_scale * 2, 8);
        } else if (g.ratio_reload_bytes * 10 < g.ratio_evicted_bytes) {
            g.protect_scale = (std::max<u64>)(g.protect_scale / 2, 1);
        }
        g.ratio_evicted_bytes = g.ratio_reload_bytes = 0;
    }
    last_run = now;
    last_run_tick = frame_tick;
    g.guard_runs += 1;
    PS4Mem::counters.guard_runs += 1;

    // 1.1.0 dram-guard: under DRAM pressure only the largest free block counts (see above).
    const u64 basis = dram ? largest : available;
    const u64 want = flags.guard2_target > basis ? flags.guard2_target - basis : 0;
    const u64 min_frames = emergency ? 10 : flags.guard2_min_frames * g.protect_scale;
    const u64 min_ms = emergency ? 0 : flags.guard2_min_ms * g.protect_scale;
    const s64 evictable = PS4EvictableTick(min_frames, min_ms);
    u64 freed = 0;
    if (evictable >= 0) {
        // How old the youngest evictable texture's last use is at least (for the log).
        const u64 cut_ms = PS4Mem::guard2.frame_ms[u64(evictable) & 1023];
        const u64 cut_age = cut_ms != 0 && now > cut_ms ? now - cut_ms : 0;
        g.guard_youngest_ms = (std::min)(g.guard_youngest_ms, cut_age);
        g.guard_oldest_ms = (std::max)(g.guard_oldest_ms, cut_age);
        g.in_guard = true;
        u64 ded_count = 0, ded_bytes = 0, other_count = 0, other_bytes = 0;
        // dedicated_pass (1.1.0 dram-guard, DRAM pressure only): images with their own VkDeviceMemory,
        // whatever their reload cost; then the two usual passes (cheap to reload first).
        const auto evict_pass = [&](bool costly_pass, bool dedicated_pass) {
            lru_cache.ForEachItemBelow(u64(evictable), [&](ImageId image_id) {
                if (freed >= want) {
                    return true;
                }
                auto& image = slot_images[image_id];
                if (True(image.flags & ImageFlagBits::IsDecoding)) {
                    return false;
                }
                const u64 dedicated = dedicated_pass ? PS4ImageDedicatedBytes(image) : 0;
                if (dedicated_pass ? dedicated == 0 : True(image.flags & ImageFlagBits::CostlyLoad) != costly_pass) {
                    return false;
                }
                if (IsDownloadable(image) && False(image.flags & ImageFlagBits::BadOverlap)) {
                    if (!costly_pass && !dedicated_pass) {
                        g.guard_skipped_download += 1;
                    }
                    return false;
                }
                u64 bytes = (std::max)(image.guest_size_bytes, image.unswizzled_size_bytes);
                if ((IsPixelFormatASTC(image.info.format) && True(image.flags & ImageFlagBits::AcceleratedUpload)) ||
                    True(image.flags & ImageFlagBits::Converted)) {
                    bytes = TranscodedAstcSize(bytes, image.info.format);
                }
                if (dedicated_pass) {
                    bytes = dedicated; // what really goes back to direct memory
                    ++ded_count;
                    ded_bytes += bytes;
                } else {
                    ++other_count;
                    other_bytes += bytes;
                }
                if (bytes > g.guard_largest_bytes) {
                    g.guard_largest_bytes = bytes;
                    g.guard_largest_format = u64(image.info.format);
                }
                g.NoteEvicted(image.gpu_addr, bytes, now, true);
                if (True(image.flags & ImageFlagBits::Tracked)) {
                    UntrackImage(image, image_id);
                }
                UnregisterImage(image_id);
                DeleteImage(image_id, image.scale_tick > frame_tick + 5);
                freed += bytes;
                return false;
            });
        };
        if (dram && want > 0) {
            evict_pass(false, true);
        }
        for (const bool costly_pass : {false, true}) {
            if (freed >= want) {
                break;
            }
            evict_pass(costly_pass, false);
        }
        if (dram) {
            dram_ded_count += ded_count;
            dram_ded_bytes += ded_bytes;
            dram_other_count += other_count;
            dram_other_bytes += other_bytes;
            if (ded_count + other_count != 0) {
                dram_trim_pending = true;
                dram_trim_tick = frame_tick;
                dram_trim_ms = now;
            }
        }
        g.in_guard = false;
    }
    // Whole buffer objects: the only thing here that gives direct memory back at once.
    if (PS4Mem::release_free_staging) {
        PS4Mem::release_free_staging(PS4Mem::release_free_staging_pool);
    }
    PS4Mem::counters.guard_freed += freed;
    if (freed == 0) {
        g.guard_nothing += 1;
    }
    if (dram) {
        // 1.1.0 dram-guard: one line at most every 2 s (a boot-trace line costs ~25 ms here).
        ++dram_runs;
        if ((dram_ded_count + dram_other_count != 0 || commit_failing) &&
            (dram_log_last == 0 || now - dram_log_last >= 2000)) {
            PS4Mem::Trace("memory guard2: 1.1.0 dram-guard %s: largest free block %llu MiB (trigger %llu, target "
                          "%llu; VMA slack %llu MiB not counted), wanted %llu MiB; %llu runs since the last line "
                          "evicted %llu dedicated images %llu MiB (direct memory back once the GPU is done) and "
                          "%llu other textures ~%llu MiB (VMA slack until a block empties); next run in >= %llu ms",
                          commit_failing ? "(a DRAM commit failed)" : (largest < 64_MiB ? "EMERGENCY" : "low"),
                          (unsigned long long)(largest >> 20), (unsigned long long)(PS4Mem::kDramGuardTrigger >> 20),
                          (unsigned long long)(flags.guard2_target >> 20), (unsigned long long)(vma.Slack() >> 20),
                          (unsigned long long)(want >> 20), (unsigned long long)dram_runs,
                          (unsigned long long)dram_ded_count, (unsigned long long)(dram_ded_bytes >> 20),
                          (unsigned long long)dram_other_count, (unsigned long long)(dram_other_bytes >> 20),
                          (unsigned long long)(emergency ? 500 : dram_interval));
            dram_log_last = now;
            dram_runs = dram_ded_count = dram_ded_bytes = dram_other_count = dram_other_bytes = 0;
        }
    }
    if (last_log == 0 || now - last_log >= 10000) {
        log_line(emergency ? "EMERGENCY (largest free block < 64 MiB, a GPU allocation or a DRAM commit failed)"
                           : (dram ? "DRAM pressure" : "fired"));
    }
}

/// 1.1.0 alloc-guard (texture_cache/ps4_memory.h): the GPU's own allocations flagged memory pressure
/// (PS4Mem::NoteGpuAlloc). Called at the start of a draw / dispatch, before views are gathered.
template <class P>
void TextureCache<P>::PS4AllocPressurePoint() {
    if (PS4Mem::alloc_pressure.pending.load(std::memory_order_relaxed) != 0) {
        PS4AllocGuardRun();
    }
}

/// 1.1.0 alloc-guard / oom-drain: wait for the GPU, then destroy what the destruction rings hold (all
/// of it is out of every cache already, and after Finish no submitted command uses it), and free idle
/// staging buffers and VMA's spare empty blocks. GPU thread only. Safe inside an operation: staging
/// buffers handed out in the context Finish submitted are re-stamped to the new one first, so they are
/// neither freed nor handed out twice before their copies run.
template <class P>
void TextureCache<P>::PS4DrainDeferred() {
    if (PS4Mem::oom_drain_busy) {
        return; // called from inside a drain (its Finish allocated and failed)
    }
    const PS4Mem::DrainBusyScope busy;
    void* const pool = PS4Mem::release_free_staging_pool;
    const u64 old_tick = (PS4Mem::scheduler_tick && pool) ? PS4Mem::scheduler_tick(pool) : 0;
    runtime.Finish();
    if (PS4Mem::staging_restamp && pool) {
        PS4Mem::staging_restamp(pool, old_tick);
    }
    for (size_t i = 0; i < TICKS_TO_DESTROY; ++i) {
        sentenced_framebuffers.Tick();
        sentenced_image_view.Tick();
        sentenced_images.Tick();
    }
    if (PS4Mem::release_free_staging && pool) {
        PS4Mem::release_free_staging(pool);
    }
    if (PS4Mem::vma_trim && PS4Mem::vma_allocator) {
        PS4Mem::VmaTrimResult vr;
        PS4Mem::vma_trim(PS4Mem::vma_allocator, &vr);
    }
}

/// 1.1.0 alloc-guard run: evict old textures toward trigger + 192 MiB (at most 128 MiB a run; the
/// largest free block plus VMA slack counts, as both hold new GPU allocations), with mem-guard2's
/// protection (never textures used in the last N frames / T ms; emergency: N/2 frames, T/4 ms),
/// images with their own VkDeviceMemory first, never one needing a download. Then, if anything is
/// pending (evictions, idle staging), drain at once instead of waiting 8 frames.
template <class P>
void TextureCache<P>::PS4AllocGuardRun() {
    auto& a = PS4Mem::alloc_pressure;
    const int level = a.pending.exchange(0, std::memory_order_relaxed);
    const PS4Mem::Flags& flags = PS4Mem::GetFlags();
    if (level == 0 || !flags.alloc_guard) {
        return;
    }
    auto& g = PS4Mem::guard2;
    const u64 now = PS4Mem::NowMs();
    const u64 largest = PS4Mem::DirectMemoryFreeNow();
    const u64 trigger = PS4Mem::AllocGuardTrigger(now);
    const bool emergency = largest < 64_MiB || PS4Mem::OomEmergency(now);
    if (largest >= trigger && !emergency) {
        return; // recovered since the allocation path flagged it
    }
    const PS4Mem::VmaInfo vma = PS4Mem::GetVmaInfo();
    const u64 target = trigger + 192_MiB;
    const u64 basis = largest + vma.Slack();
    const u64 want = (std::min<u64>)(target > basis ? target - basis : 0, 128_MiB);
    // Emergency: half of mem-guard2's protection, at least 10 frames and 1 s (gentler than the
    // guard's own emergency, 10 frames / 0 ms: this runs far more often, per MiB allocated).
    const u64 normal_frames = flags.guard2_min_frames * g.protect_scale;
    const u64 normal_ms = flags.guard2_min_ms * g.protect_scale;
    const u64 min_frames = emergency ? (std::max<u64>)(normal_frames / 2, 10) : normal_frames;
    const u64 min_ms = emergency ? (std::max<u64>)(normal_ms / 4, 1000) : normal_ms;
    const s64 evictable = want > 0 ? PS4EvictableTick(min_frames, min_ms) : -1;
    u64 freed = 0, count = 0, dedicated_bytes = 0, skipped_download = 0;
    if (evictable >= 0) {
        g.in_guard = true;
        const auto evict_pass = [&](int pass) { // 0 dedicated, 1 cheap to reload, 2 costly
            lru_cache.ForEachItemBelow(u64(evictable), [&](ImageId image_id) {
                if (freed >= want) {
                    return true;
                }
                auto& image = slot_images[image_id];
                if (True(image.flags & ImageFlagBits::IsDecoding)) {
                    return false;
                }
                const u64 dedicated = pass == 0 ? PS4ImageDedicatedBytes(image) : 0;
                if (pass == 0 ? dedicated == 0 : True(image.flags & ImageFlagBits::CostlyLoad) != (pass == 2)) {
                    return false;
                }
                if (IsDownloadable(image) && False(image.flags & ImageFlagBits::BadOverlap)) {
                    if (pass == 1) {
                        ++skipped_download;
                    }
                    return false;
                }
                u64 bytes = (std::max)(image.guest_size_bytes, image.unswizzled_size_bytes);
                if ((IsPixelFormatASTC(image.info.format) && True(image.flags & ImageFlagBits::AcceleratedUpload)) ||
                    True(image.flags & ImageFlagBits::Converted)) {
                    bytes = TranscodedAstcSize(bytes, image.info.format);
                }
                if (pass == 0) {
                    bytes = dedicated;
                    dedicated_bytes += bytes;
                }
                g.NoteEvicted(image.gpu_addr, bytes, now, true);
                if (True(image.flags & ImageFlagBits::Tracked)) {
                    UntrackImage(image, image_id);
                }
                UnregisterImage(image_id);
                DeleteImage(image_id, image.scale_tick > frame_tick + 5);
                freed += bytes;
                ++count;
                return false;
            });
        };
        for (int pass = 0; pass < 3 && freed < want; ++pass) {
            evict_pass(pass);
        }
        g.in_guard = false;
    }
    const auto& c = PS4Mem::counters;
    const u64 staging = c.staging_bytes[0] + c.staging_bytes[1] + c.staging_bytes[2] + c.staging_bytes[3];
    // Drain when it can give something back: evictions, idle staging buffers, or an emergency (the
    // rings may hold earlier evictions). Each drain waits for the GPU once (~ms on a loading screen).
    const bool drain = count != 0 || staging >= 8_MiB || emergency;
    if (drain) {
        PS4DrainDeferred();
    }
    if (emergency && ps4_heap_trim) {
        ps4_heap_trim(1);
    }
    const u64 after = PS4Mem::DirectMemoryFreeNow();
    // MiB rate limit for the next run: another 32 MiB allocated, doubling to 256 MiB while runs give
    // nothing back (largest free block not up by 8 MiB and nothing evicted).
    const bool helped = count != 0 || after >= largest + 8_MiB;
    const u64 step = a.run_step.load(std::memory_order_relaxed);
    a.run_step.store(helped ? PS4Mem::kAllocRunStep : (std::min<u64>)(step * 2, 256_MiB), std::memory_order_relaxed);
    a.since_run.store(0, std::memory_order_relaxed);
    a.last_run_largest.store((std::max<u64>)(after, 1), std::memory_order_relaxed);
    PS4Mem::counters.guard_runs += 1;
    PS4Mem::counters.guard_freed += freed;
    // One line at most every 2 s (a boot-trace line costs ~25 ms here), summing the runs since.
    static u64 log_last = 0, runs = 0, drains = 0, ev_count = 0, ev_bytes = 0, ev_ded = 0, skipped = 0, nothing = 0;
    ++runs;
    drains += drain ? 1 : 0;
    ev_count += count;
    ev_bytes += freed;
    ev_ded += dedicated_bytes;
    skipped += skipped_download;
    nothing += count == 0 ? 1 : 0;
    if (log_last == 0 || now - log_last >= 2000) {
        u64 kc[PS4Mem::kAllocKinds], kb[PS4Mem::kAllocKinds];
        for (int k = 0; k < PS4Mem::kAllocKinds; ++k) {
            kc[k] = a.kind_count[k].exchange(0, std::memory_order_relaxed);
            kb[k] = a.kind_bytes[k].exchange(0, std::memory_order_relaxed) >> 20;
        }
        PS4Mem::Trace("memory: 1.1.0 alloc-guard%s: largest free block %llu -> %llu MiB (trigger %llu, %llu MiB "
                      "allocated in the last 2-4 s; VMA slack %llu); %llu runs evicted %llu textures ~%llu MiB "
                      "(%llu MiB dedicated), %llu skipped as needing a download, %llu found nothing, %llu drains; "
                      "next run after %llu MiB; allocated since the last line: images %llu (%llu MiB), device "
                      "buffers %llu (%llu MiB), upload %llu (%llu MiB), other buffers %llu (%llu MiB), memory %llu "
                      "(%llu MiB)",
                      emergency ? " EMERGENCY" : "", (unsigned long long)(largest >> 20),
                      (unsigned long long)(after >> 20), (unsigned long long)(trigger >> 20),
                      (unsigned long long)(PS4Mem::RecentAllocBytes(now) >> 20), (unsigned long long)(vma.Slack() >> 20),
                      (unsigned long long)runs, (unsigned long long)ev_count, (unsigned long long)(ev_bytes >> 20),
                      (unsigned long long)(ev_ded >> 20), (unsigned long long)skipped, (unsigned long long)nothing,
                      (unsigned long long)drains,
                      (unsigned long long)(a.run_step.load(std::memory_order_relaxed) >> 20),
                      (unsigned long long)kc[0], (unsigned long long)kb[0], (unsigned long long)kc[1],
                      (unsigned long long)kb[1], (unsigned long long)kc[2], (unsigned long long)kb[2],
                      (unsigned long long)kc[3], (unsigned long long)kb[3], (unsigned long long)kc[4],
                      (unsigned long long)kb[4]);
        log_last = now;
        runs = drains = ev_count = ev_bytes = ev_ded = skipped = nothing = 0;
    }
}

/// 0.3.0 memory breakdown, every ~5 s (flag mem-log-off turns it off): what holds the PS4's
/// direct memory, so a run that runs out says by whom.
template <class P>
void TextureCache<P>::PS4MemoryReport() {
    if (!PS4Mem::GetFlags().log) {
        return;
    }
    static u64 last = 0;
    const u64 now = u64(std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count());
    if (now - last < 5000) {
        return;
    }
    last = now;
    const auto& c = PS4Mem::counters;
    uint64_t submitted = 0, completed = 0, bo_bytes = 0, bo_count = 0;
    if (ac_ps4_get_stats) {
        ac_ps4_get_stats(&submitted, &completed, &bo_bytes, &bo_count);
    }
    size_t dram = 0, dram_jit = 0, dram_map = 0, dram_host = 0;
    if (ps4_dram_commit_stats) {
        ps4_dram_commit_stats(&dram, &dram_jit, &dram_map, &dram_host);
    }
    unsigned long long main_used = 0, main_size = 0, overflow_used = 0, overflow_size = 0;
    if (ps4_heap_usage) {
        ps4_heap_usage(&main_used, &main_size, &overflow_used, &overflow_size);
    }
    const u64 vk_usage = runtime.CanReportMemoryUsage() ? runtime.GetDeviceMemoryUsage() : 0;
    const u64 staging = c.staging_bytes[0] + c.staging_bytes[1] + c.staging_bytes[2] + c.staging_bytes[3];
    const u64 known = c.tex_bytes + staging + c.stream_bytes;
    PS4Mem::Trace("gpumem: GPU memory %llu MiB in %llu buffer objects (Vulkan usage %llu MiB): textures ~%llu MiB in "
                  "%llu images (largest %llu MiB, async decodes %llu MiB), staging %llu MiB (device local %llu in "
                  "%llu, upload %llu in %llu, download %llu in %llu, largest %llu, exact sizing saved %llu), stream "
                  "%llu MiB, rest (buffer cache, RADV) ~%lld MiB",
                  (unsigned long long)(bo_bytes >> 20), (unsigned long long)bo_count,
                  (unsigned long long)(vk_usage >> 20), (unsigned long long)(c.tex_bytes >> 20),
                  (unsigned long long)c.tex_count, (unsigned long long)(c.tex_largest >> 20),
                  (unsigned long long)(async_decode_bytes >> 20), (unsigned long long)(staging >> 20),
                  (unsigned long long)(c.staging_bytes[0] >> 20), (unsigned long long)c.staging_count[0],
                  (unsigned long long)(c.staging_bytes[1] >> 20), (unsigned long long)c.staging_count[1],
                  (unsigned long long)(c.staging_bytes[2] >> 20), (unsigned long long)c.staging_count[2],
                  (unsigned long long)(c.staging_largest >> 20), (unsigned long long)(c.staging_exact_saved >> 20),
                  (unsigned long long)(c.stream_bytes >> 20),
                  (long long)((static_cast<long long>(bo_bytes) - static_cast<long long>(known)) / (1 << 20)));
    // 1.1.0 staging-split / staging-burst (agent BH): what the staging path did since the last report
    // (only when it did something).
    {
        auto& ss = PS4Mem::staging_split;
        static u64 prev[14]{};
        const u64 cur[14] = {ss.image_uploads.load(),   ss.image_downloads.load(), ss.buffer_uploads.load(),
                             ss.buffer_downloads.load(), ss.chunks.load(),          ss.split_bytes.load(),
                             ss.oversize.load(),         ss.fallback.load(),        ss.created[0].load(),
                             ss.created[1].load(),       ss.created[2].load(),      ss.burst_served.load(),
                             ss.burst_bytes.load(),      ss.burst_created.load()};
        u64 d[14];
        bool any = false;
        for (int k = 0; k < 14; ++k) {
            d[k] = cur[k] - prev[k];
            prev[k] = cur[k];
            any |= d[k] != 0;
        }
        static u64 prev_full = 0;
        const u64 full = ss.burst_full.load();
        const u64 d_full = full - prev_full;
        prev_full = full;
        const u64 largest = ss.largest_request.exchange(0, std::memory_order_relaxed);
        if (any || d_full != 0) {
            PS4Mem::Trace("gpumem: 1.1.0 staging since the last report: largest request %llu KiB; staging-split: texture "
                          "uploads %llu, texture downloads %llu, buffer uploads %llu, buffer downloads %llu -> %llu "
                          "chunks (%llu MiB), pieces still over 8 MiB %llu, over 8 MiB but not split %llu; staging "
                          "buffers created: device local %llu, upload %llu, download %llu; staging-burst: %llu small "
                          "uploads (%llu MiB) shared %llu live 8 MiB buffers (%llu new), %llu fell back to a buffer "
                          "of their own",
                          (unsigned long long)(largest >> 10), (unsigned long long)d[0], (unsigned long long)d[1],
                          (unsigned long long)d[2], (unsigned long long)d[3], (unsigned long long)d[4],
                          (unsigned long long)(d[5] >> 20), (unsigned long long)d[6], (unsigned long long)d[7],
                          (unsigned long long)d[8], (unsigned long long)d[9], (unsigned long long)d[10],
                          (unsigned long long)d[11], (unsigned long long)(d[12] >> 20),
                          (unsigned long long)ss.burst_live.load(), (unsigned long long)d[13],
                          (unsigned long long)d_full);
        }
    }
    PS4Mem::Trace("gpumem: direct memory free %llu MiB; emulated DRAM %llu MiB (guest code %llu, fastmem mapping %llu, "
                  "host code %llu); app heap main %llu/%llu MiB, overflow %llu/%llu MiB; texture GC thresholds "
                  "%llu/%llu MiB, guard runs %llu (~%llu MiB)",
                  (unsigned long long)(PS4Mem::DirectMemoryFree() >> 20), (unsigned long long)(dram >> 20),
                  (unsigned long long)(dram_jit >> 20), (unsigned long long)(dram_map >> 20),
                  (unsigned long long)(dram_host >> 20), main_used >> 20, main_size >> 20, overflow_used >> 20,
                  overflow_size >> 20, (unsigned long long)(expected_memory >> 20),
                  (unsigned long long)(critical_memory >> 20), (unsigned long long)c.guard_runs.load(),
                  (unsigned long long)(c.guard_freed >> 20));
    // 0.4.0: where direct memory really is. The "dmem"/"direct memory free" figure is the largest
    // free block; the walk gives the total (fragmentation shows as a gap), and VMA's own numbers
    // show how much of the GPU memory is in use by allocations (the rest, "slack", is what texture
    // evictions produce: it can't go back to direct memory unless a whole block empties).
    {
        const PS4Mem::DirectMemoryFreeInfo dfree = PS4Mem::DirectMemoryFreeWalk();
        const PS4Mem::VmaInfo vma = PS4Mem::GetVmaInfo();
        const u64 largest = PS4Mem::DirectMemoryFree();
        // 1.1.0 alloc-guard: what the GPU allocated since the last report, by kind (count, MiB), so
        // a burst says what it was (TotK's outdoor load: +3300 allocations in 6 s).
        char kinds[200] = "";
        if (PS4Mem::GetFlags().alloc_guard) {
            static u64 prev_count[PS4Mem::kAllocKinds]{}, prev_bytes[PS4Mem::kAllocKinds]{};
            u64 dc[PS4Mem::kAllocKinds], db[PS4Mem::kAllocKinds];
            for (int k = 0; k < PS4Mem::kAllocKinds; ++k) {
                const u64 tc = PS4Mem::alloc_pressure.total_count[k].load(std::memory_order_relaxed);
                const u64 tb = PS4Mem::alloc_pressure.total_bytes[k].load(std::memory_order_relaxed);
                dc[k] = tc - prev_count[k];
                db[k] = (tb - prev_bytes[k]) >> 20;
                prev_count[k] = tc;
                prev_bytes[k] = tb;
            }
            std::snprintf(kinds, sizeof(kinds),
                          "; allocated since the last report: images %llu (%llu MiB), device buffers %llu (%llu), "
                          "upload %llu (%llu), other buffers %llu (%llu), memory %llu (%llu)",
                          (unsigned long long)dc[0], (unsigned long long)db[0], (unsigned long long)dc[1],
                          (unsigned long long)db[1], (unsigned long long)dc[2], (unsigned long long)db[2],
                          (unsigned long long)dc[3], (unsigned long long)db[3], (unsigned long long)dc[4],
                          (unsigned long long)db[4]);
        }
        PS4Mem::Trace("gpumem: 0.4.0: direct memory free %llu MiB in %u blocks of 2 MiB or more (largest %llu%s); VMA "
                      "%llu MiB in %llu blocks, %llu MiB used by %llu allocations, slack %llu MiB; available to "
                      "textures (largest free + slack) %llu MiB%s",
                      (unsigned long long)(dfree.total >> 20), dfree.blocks, (unsigned long long)(dfree.largest >> 20),
                      dfree.complete ? "" : ", walk cut short", (unsigned long long)(vma.block_bytes >> 20),
                      (unsigned long long)vma.block_count, (unsigned long long)(vma.allocation_bytes >> 20),
                      (unsigned long long)vma.allocation_count, (unsigned long long)(vma.Slack() >> 20),
                      (unsigned long long)((largest + vma.Slack()) >> 20), kinds);
        auto& g = PS4Mem::guard2;
        if (PS4Mem::GetFlags().guard2) {
            PS4Mem::Trace("gpumem: 0.4.0 texture GC (mem-guard2): frames normal %llu / short %llu / critical %llu, "
                          "evicted %llu textures ~%llu MiB, of the GC's victims %llu (~%llu MiB) came back within 30 s",
                          (unsigned long long)g.frames_normal, (unsigned long long)g.frames_high,
                          (unsigned long long)g.frames_aggressive, (unsigned long long)g.gc_evicted,
                          (unsigned long long)(g.gc_evicted_bytes >> 20), (unsigned long long)g.gc_reloads,
                          (unsigned long long)(g.gc_reload_bytes >> 20));
            g.frames_normal = g.frames_high = g.frames_aggressive = 0;
            g.gc_evicted = g.gc_evicted_bytes = g.gc_reloads = g.gc_reload_bytes = 0;
        }
    }
    // DRAM committed by host code, by thread (CPUCore_N here = guest code through the slow path,
    // the page table, rather than fastmem). Every 30 s.
    static int reports = 0;
    const int report = reports++;
    if (ps4_dram_host_commit_threads && report % 6 == 0) {
        char threads[384];
        ps4_dram_host_commit_threads(threads, sizeof(threads));
        PS4Mem::Trace("gpumem: emulated DRAM committed by host code, by thread: %s", threads[0] ? threads : "none");
    }
    // 0.8.2: VMA by memory type (where the slack sits, and the largest free range in it). Every 30 s,
    // 15 s after the line above.
    if (PS4Mem::vma_type_report && PS4Mem::vma_allocator && report % 6 == 3) {
        char types[400];
        types[0] = '\0';
        PS4Mem::vma_type_report(PS4Mem::vma_allocator, types, sizeof(types));
        PS4Mem::Trace("gpumem: 0.8.2 VMA by memory type: %s", types[0] ? types : "none");
    }
}
#else
template <class P>
void TextureCache<P>::PS4LowMemoryGuard() {}
template <class P>
void TextureCache<P>::PS4MemoryReport() {}
template <class P>
void TextureCache<P>::PS4AllocPressurePoint() {}
#endif

template <class P>
void TextureCache<P>::TickFrame() {
    // If we can obtain the memory info, use it instead of the estimate.
    if (runtime.CanReportMemoryUsage()) {
        total_used_memory = runtime.GetDeviceMemoryUsage();
    }
#ifdef __OPENORBIS__
    // The PS4's GPU memory and the emulated DRAM share one pool, and the DRAM grows as the game
    // touches more of it: what decides is what's free in that pool, not the GPU's nominal size.
    // Little left: collect as if over budget (below 768 MiB) or critically so (below 384 MiB).
    // (512/256 was too late: a new area grew GPU memory by ~400 MiB in a few seconds and free
    // memory fell to 54 MiB, with the game's own memory still able to grow by ~860 MiB.)
    //
    // 0.3.0 tc-budget (texture_cache/ps4_memory.h): tighter usage thresholds and higher free
    // memory thresholds, configurable in the flag file. Logged once with the device's values.
    const PS4Mem::Flags& ps4_flags = PS4Mem::GetFlags();
    static const u64 base_expected =
        ps4_flags.tc_budget ? (std::min<u64>)(expected_memory, ps4_flags.expected) : expected_memory;
    static const u64 base_critical =
        ps4_flags.tc_budget ? (std::min<u64>)(critical_memory, ps4_flags.critical) : critical_memory;
    static const u64 low_free = ps4_flags.tc_budget ? ps4_flags.low_free : 768_MiB;
    static const u64 critical_free = ps4_flags.tc_budget ? ps4_flags.critical_free : 384_MiB;
    static const bool budget_logged = [&] {
        PS4Mem::Trace("texture cache: budget: GC from %llu MiB used, high priority from %llu MiB, aggressive from "
                      "%llu MiB (device: %llu / %llu); as if over budget below %llu MiB free, aggressive below "
                      "%llu MiB; device memory %llu MiB, usage %s",
                      (unsigned long long)(minimum_memory >> 20), (unsigned long long)(base_expected >> 20),
                      (unsigned long long)(base_critical >> 20), (unsigned long long)(expected_memory >> 20),
                      (unsigned long long)(critical_memory >> 20), (unsigned long long)(low_free >> 20),
                      (unsigned long long)(critical_free >> 20),
                      (unsigned long long)(runtime.GetDeviceLocalMemory() >> 20),
                      runtime.CanReportMemoryUsage() ? "reported by the driver" : "estimated");
        return true;
    }();
    (void)budget_logged;
    bool short_of_memory = false;
    auto& g2 = PS4Mem::guard2;
    if (ps4_flags.guard2 && ps4_direct_memory_free) {
        // 0.4.0 mem-guard2: judge by what is available to new textures (largest free block + VMA
        // slack), which collecting changes, with hysteresis; and only by that: the Vulkan usage
        // (RADV's blocks, ~1.26 GiB in TotK whatever is evicted) no longer keeps the GC in high
        // priority mode. Short: below target + 256 MiB (left at + 384); critically short: below
        // the target (left at + 128). Textures used in the last N frames / T ms are never taken.
        const u64 available = ps4_direct_memory_free() + PS4Mem::GetVmaInfo().Slack();
        const u64 short_at = ps4_flags.guard2_target + 256_MiB;
        const u64 critical_at = ps4_flags.guard2_target;
        g2.short_state = g2.short_state ? available < short_at + 128_MiB : available < short_at;
        g2.critical_state = g2.critical_state ? available < critical_at + 128_MiB : available < critical_at;
        short_of_memory = g2.short_state;
        const u64 never = (std::max)(total_used_memory, u64{1}) * 2 + 1_GiB;
        expected_memory = g2.short_state ? (std::min)(base_expected, total_used_memory) : never;
        critical_memory = g2.critical_state ? (std::min)(base_critical, total_used_memory) : never;
        if (g2.critical_state) {
            ++g2.frames_aggressive;
        } else if (g2.short_state) {
            ++g2.frames_high;
        } else {
            ++g2.frames_normal;
        }
    } else if (ps4_direct_memory_free) {
        const u64 free = ps4_direct_memory_free();
        short_of_memory = free < low_free;
        expected_memory = short_of_memory ? (std::min)(base_expected, total_used_memory) : base_expected;
        critical_memory = free < critical_free ? (std::min)(base_critical, total_used_memory) : base_critical;
    }
    if (total_used_memory > minimum_memory || short_of_memory) {
        RunGarbageCollector();
    }
    if (ps4_flags.guard2) {
        g2.frame_ms[frame_tick & 1023] = PS4Mem::NowMs(); // end of this tick: the age of its textures
    }
    PS4Mem::MaybeTrimVma(PS4Mem::NowMs()); // 0.8.2 vma-trim (rate-limited inside)
    PS4MemoryReport();
#else
    if (total_used_memory > minimum_memory) {
        RunGarbageCollector();
    }
#endif
    sentenced_images.Tick();
    sentenced_framebuffers.Tick();
    sentenced_image_view.Tick();
    TickAsyncDecode();
    TickAsyncUnswizzle();

    runtime.TickFrame();
    ++frame_tick;

    if constexpr (IMPLEMENTS_ASYNC_DOWNLOADS) {
        for (auto& buffer : async_buffers_death_ring) {
            runtime.FreeDeferredStagingBuffer(buffer);
        }
        async_buffers_death_ring.clear();
    }
}

template <class P>
const typename P::ImageView& TextureCache<P>::GetImageView(ImageViewId id) const noexcept {
    return slot_image_views[id];
}

template <class P>
typename P::ImageView& TextureCache<P>::GetImageView(ImageViewId id) noexcept {
    return slot_image_views[id];
}

template <class P>
typename P::ImageView& TextureCache<P>::GetImageView(u32 index) noexcept {
    // Not compute!
    const auto image_view_id = VisitImageView(index, false);
    return slot_image_views[image_view_id];
}

template <class P>
void TextureCache<P>::MarkModification(ImageId id) noexcept {
    MarkModification(slot_images[id]);
}

template <class P>
void TextureCache<P>::FillImageViews(std::span<ImageViewInOut> views, bool compute, bool blacklist) {
    bool has_blacklisted = false;
    do {
        has_deleted_images = false;
        if (blacklist) {
            has_blacklisted = false;
        }
        for (ImageViewInOut& view : views) {
            view.id = VisitImageView(view.index, compute);
            if (blacklist) {
                if (view.blacklist && view.id != NULL_IMAGE_VIEW_ID) {
                    const ImageViewBase& image_view = slot_image_views[view.id];
                    auto& image = slot_images[image_view.image_id];
                    has_blacklisted |= ScaleDown(image);
                    image.scale_rating = 0;
                }
            }
        }
    } while (has_deleted_images || (blacklist && has_blacklisted));
#ifdef __OPENORBIS__
    // Diagnostics (Odyssey's eyes), both re-read about every second, so they can be created or
    // edited over FTP while the game runs:
    //  /data/switch-emu/tex-null: words naming textures to replace with the null view (samples
    //    as zero): a PixelFormat name (e.g. BC4_UNORM) or number, or a GPU address in hex
    //    (0x...) of an image or view as diag.log prints them. Shows which textures feed what.
    //  /data/switch-emu/tex-dump: GPU addresses (hex) of images whose guest bytes (as the game
    //    wrote them, before any unswizzle/decode) are saved once to logs/tex-<addr>.bin, with a
    //    line in diag.log, for decoding on a PC.
    if (!compute) {
        static PS4Diag::LiveFlag null_flag{"/data/switch-emu/tex-null"};
        static PS4Diag::LiveFlag dump_flag{"/data/switch-emu/tex-dump"};
        static std::set<u32> null_formats;
        static std::set<u64> null_addrs;
        static std::set<u64> dump_addrs;
        static std::set<u64> dumped;
        const auto parse_addr = [](std::string_view word, u64& out) {
            if (word.size() < 3 || word[0] != '0' || (word[1] != 'x' && word[1] != 'X')) {
                return false;
            }
            out = 0;
            for (const char c : word.substr(2)) {
                const int digit = c >= '0' && c <= '9'   ? c - '0'
                                  : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                  : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                                         : -1;
                if (digit < 0) {
                    return false;
                }
                out = out * 16 + u64(digit);
            }
            return true;
        };
        const bool null_on = null_flag.Poll();
        if (null_flag.Changed()) {
            null_formats.clear();
            null_addrs.clear();
            PS4Diag::ForEachWord(null_flag.Text(), [&](std::string_view word) {
                u64 addr;
                if (parse_addr(word, addr)) {
                    null_addrs.insert(addr);
                    return;
                }
                if (!word.empty() && word.find_first_not_of("0123456789") == std::string_view::npos) {
                    null_formats.insert(u32(std::stoul(std::string(word))));
                    return;
                }
                for (u32 i = 0; i < u32(VideoCore::Surface::MaxPixelFormat); ++i) {
                    if (fmt::format("{}", VideoCore::Surface::PixelFormat(i)) == word) {
                        null_formats.insert(i);
                    }
                }
            });
            std::string line = fmt::format("tex-null now: {} formats [", null_on ? "on" : "off");
            for (const u32 f : null_formats) {
                line += fmt::format(" {}({})", VideoCore::Surface::PixelFormat(f), f);
            }
            line += " ] addresses [";
            for (const u64 a : null_addrs) {
                line += fmt::format(" {:#x}", a);
            }
            line += " ]\n";
            PS4Diag::Write(line);
        }
        const bool dump_on = dump_flag.Poll();
        if (dump_flag.Changed()) {
            dump_addrs.clear();
            PS4Diag::ForEachWord(dump_flag.Text(), [&](std::string_view word) {
                u64 addr;
                if (parse_addr(word, addr)) {
                    dump_addrs.insert(addr);
                }
            });
        }
        if ((null_on && (!null_formats.empty() || !null_addrs.empty())) ||
            (dump_on && !dump_addrs.empty())) {
            for (ImageViewInOut& view : views) {
                if (view.id == NULL_IMAGE_VIEW_ID || view.id == ImageViewId{}) {
                    continue;
                }
                const ImageViewBase& image_view = slot_image_views[view.id];
                if (image_view.IsBuffer() || !image_view.image_id) {
                    continue;
                }
                const ImageBase& image = slot_images[image_view.image_id];
                if (dump_on && (dump_addrs.contains(image.gpu_addr) ||
                                dump_addrs.contains(image_view.gpu_addr)) &&
                    !dumped.contains(image.gpu_addr)) {
                    dumped.insert(image.gpu_addr);
                    const u32 size = (std::min)(image.guest_size_bytes, u32(32u << 20));
                    std::vector<u8> bytes(size);
                    gpu_memory->ReadBlockUnsafe(image.gpu_addr, bytes.data(), size);
                    const std::string path =
                        fmt::format("/data/switch-emu/logs/tex-{:x}.bin", image.gpu_addr);
                    bool ok = false;
                    if (std::FILE* const f = std::fopen(path.c_str(), "wb")) {
                        ok = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
                        std::fclose(f);
                    }
                    PS4Diag::Write(fmt::format(
                        "tex-dump {:#x}: {} {} bytes -> {} | {}\n", image.gpu_addr, ok ? "saved" : "FAILED",
                        size, path, PS4DescribeTexture(view.index, ~0u)));
                }
                if (null_on && (null_formats.contains(u32(image_view.format)) ||
                                null_formats.contains(u32(image.info.format)) ||
                                null_addrs.contains(image.gpu_addr) ||
                                null_addrs.contains(image_view.gpu_addr))) {
                    view.id = NULL_IMAGE_VIEW_ID;
                }
            }
        }
    }
#endif
}

#ifdef __OPENORBIS__
template <class P>
std::string TextureCache<P>::PS4DescribeTexture(u32 tic, u32 tsc) {
    auto& image_table = channel_state->graphics_image_table;
    if (tic > image_table.current_limit || tic >= image_table.descriptors.size()) {
        return fmt::format("tic {} out of range (limit {})", tic, image_table.current_limit);
    }
    const TICEntry& entry = image_table.descriptors[tic];
    std::array<u32, 8> tic_raw;
    std::memcpy(tic_raw.data(), &entry, sizeof(tic_raw));
    std::string out = fmt::format("tic {} [{:08x}]", tic, fmt::join(tic_raw, " "));
    out += fmt::format(" fmt {} types {}/{}/{}/{} swz {}{}{}{} srgb {} ttype {} {}x{}x{} maxmip {} "
                       "blk {}/{}/{} addr {:#x}",
                       u32(entry.format.Value()), u32(entry.r_type.Value()), u32(entry.g_type.Value()),
                       u32(entry.b_type.Value()), u32(entry.a_type.Value()),
                       u32(entry.x_source.Value()), u32(entry.y_source.Value()),
                       u32(entry.z_source.Value()), u32(entry.w_source.Value()),
                       u32(entry.srgb_conversion.Value()), u32(entry.texture_type.Value()),
                       entry.Width(), entry.Height(), u32(entry.depth_minus_1.Value()) + 1,
                       u32(entry.max_mip_level.Value()), u32(entry.block_width.Value()),
                       u32(entry.block_height.Value()), u32(entry.block_depth.Value()),
                       entry.Address());
    const auto it = channel_state->image_view_ids.find(tic);
    const ImageViewId view_id = it != channel_state->image_view_ids.end() ? it->second : ImageViewId{};
    if (view_id == NULL_IMAGE_VIEW_ID || view_id == ImageViewId{}) {
        out += " | null view";
    } else {
        const ImageViewBase& view = slot_image_views[view_id];
        out += fmt::format(" | view {} {} type {} lv {}+{} ly {}+{} {}x{}x{} addr {:#x}", view_id.index,
                           view.format, u32(view.type), view.range.base.level,
                           view.range.extent.levels, view.range.base.layer,
                           view.range.extent.layers, view.size.width, view.size.height,
                           view.size.depth, view.gpu_addr);
        if (view.image_id) {
            const ImageBase& image = slot_images[view.image_id];
            out += fmt::format(" | image {:#x} {} {} {}x{}x{} lv {} ly {} samples {} blk {}/{}/{} "
                               "layer_stride {:#x} guest {:#x} flags {:#x} modtick {}",
                               image.gpu_addr, image.info.format, image.info.type,
                               image.info.size.width, image.info.size.height, image.info.size.depth,
                               image.info.resources.levels, image.info.resources.layers,
                               image.info.num_samples, image.info.block.width,
                               image.info.block.height, image.info.block.depth,
                               image.info.layer_stride, image.guest_size_bytes, u32(image.flags),
                               image.modification_tick);
        }
    }
    auto& sampler_table = channel_state->graphics_sampler_table;
    if (tsc != ~0u) {
        if (tsc <= sampler_table.current_limit && tsc < sampler_table.descriptors.size()) {
            std::array<u32, 8> tsc_raw;
            std::memcpy(tsc_raw.data(), &sampler_table.descriptors[tsc], sizeof(tsc_raw));
            out += fmt::format(" | tsc {} [{:08x}]", tsc, fmt::join(tsc_raw, " "));
        } else {
            out += fmt::format(" | tsc {} out of range", tsc);
        }
    }
    return out;
}
#endif

template <class P>
void TextureCache<P>::CheckFeedbackLoop(std::span<const ImageViewInOut> views) {
    if (!Settings::values.barrier_feedback_loops.GetValue()) {
        return;
    }

    if (render_targets_serial == last_feedback_loop_serial &&
        texture_bindings_serial == last_feedback_texture_serial) {
        if (last_feedback_loop_result) {
            runtime.BarrierFeedbackLoop();
        }
        return;
    }

    if (rt_active_mask == 0) {
        last_feedback_loop_serial = render_targets_serial;
        last_feedback_texture_serial = texture_bindings_serial;
        last_feedback_loop_result = false;
        return;
    }
    const u32 depth_bit = 1u << NUM_RT;
    const bool depth_active = (rt_active_mask & depth_bit) != 0;

    const bool requires_barrier = [&] {
        for (const auto& view : views) {
            if (!view.id) {
                continue;
            }

            {
                bool is_continue = false;
                for (size_t i = 0; i < 8; ++i)
                    is_continue |= (rt_active_mask & (1u << i)) && view.id == render_targets.color_buffer_ids[i];
                if (is_continue)
                    continue;
            }

            if (depth_active && view.id == render_targets.depth_buffer_id)
                continue;

            const ImageId view_image_id = slot_image_views[view.id].image_id;
            {
                bool is_continue = false;
                for (size_t i = 0; i < 8; ++i)
                    is_continue |= (rt_active_mask & (1u << i)) && view_image_id == rt_image_id[i];
                if (is_continue)
                    continue;
            }
            if (depth_active && view_image_id == rt_depth_image_id) {
                return true;
            }
        }

        return false;
    }();

    last_feedback_loop_serial = render_targets_serial;
    last_feedback_texture_serial = texture_bindings_serial;
    last_feedback_loop_result = requires_barrier;
    if (requires_barrier) {
        runtime.BarrierFeedbackLoop();
    }
}

template <class P>
typename P::Sampler* TextureCache<P>::GetSampler(u32 index, bool compute) {
    return &slot_samplers[GetSamplerId(index, compute)];
}

template <class P>
SamplerId TextureCache<P>::GetSamplerId(u32 index, bool compute) {
    auto& table = compute ? channel_state->compute_sampler_table : channel_state->graphics_sampler_table;
    if (index > table.current_limit) {
        LOG_DEBUG(HW_GPU, "Invalid sampler index={}", index);
        return NULL_SAMPLER_ID;
    }
    auto const map_index = index | (compute ? Common::SlotId::TAGGED_VALUE : 0);
    auto const [descriptor, is_new] = table.Read(*gpu_memory, index);
    if (is_new) {
        auto const id = FindSampler(descriptor, compute);
        channel_state->sampler_ids.insert_or_assign(map_index, id);
        return id;
    }
    return channel_state->sampler_ids.find(map_index)->second;
}

template <class P>
const typename P::Sampler& TextureCache<P>::GetSampler(SamplerId id) const noexcept {
    return slot_samplers[id];
}

template <class P>
typename P::Sampler& TextureCache<P>::GetSampler(SamplerId id) noexcept {
    return slot_samplers[id];
}

template <class P>
void TextureCache<P>::SynchronizeDescriptors(bool compute) {
    if (compute) {
        const bool linked_tsc = kepler_compute->launch_description.linked_tsc;
        const u32 tic_limit = kepler_compute->regs.tic.limit;
        const u32 tsc_limit = linked_tsc ? tic_limit : kepler_compute->regs.tsc.limit;
        bool bindings_changed = false;
        if (channel_state->compute_sampler_table.Synchronize(kepler_compute->regs.tsc.Address(), tsc_limit))
            bindings_changed = true;
        if (channel_state->compute_image_table.Synchronize(kepler_compute->regs.tic.Address(), tic_limit))
            bindings_changed = true;
        if (bindings_changed) {
            ++texture_bindings_serial;
        }
    } else {
        const bool linked_tsc = maxwell3d->regs.sampler_binding == Tegra::Engines::Maxwell3D::Regs::SamplerBinding::ViaHeaderBinding;
        const u32 tic_limit = maxwell3d->regs.tex_header.limit;
        const u32 tsc_limit = linked_tsc ? tic_limit : maxwell3d->regs.tex_sampler.limit;
        bool bindings_changed = false;
        if (channel_state->graphics_sampler_table.Synchronize(maxwell3d->regs.tex_sampler.Address(), tsc_limit))
            bindings_changed = true;
        if (channel_state->graphics_image_table.Synchronize(maxwell3d->regs.tex_header.Address(), tic_limit))
            bindings_changed = true;
        if (bindings_changed) {
            ++texture_bindings_serial;
        }
    }
}

template <class P>
bool TextureCache<P>::RescaleRenderTargets() {
    auto& flags = maxwell3d->dirty.flags;
    u32 scale_rating = 0;
    bool rescaled = false;
    std::array<ImageId, NUM_RT> tmp_color_images{};
    ImageId tmp_depth_image{};
    do {
        flags[Dirty::RenderTargets] = false;

        has_deleted_images = false;
        // Render target control is used on all render targets, so force look ups when this one is
        // up
        const bool force = flags[Dirty::RenderTargetControl];
        flags[Dirty::RenderTargetControl] = false;

        scale_rating = 0;
        bool any_rescaled = false;
        bool can_rescale = true;
        const auto check_rescale = [&](ImageViewId view_id, ImageId& id_save) {
            if (view_id != NULL_IMAGE_VIEW_ID && view_id != ImageViewId{}) {
                const auto& view = slot_image_views[view_id];
                const auto image_id = view.image_id;
                id_save = image_id;
                auto& image = slot_images[image_id];
                can_rescale &= ImageCanRescale(image);
                any_rescaled |= True(image.flags & ImageFlagBits::Rescaled) ||
                                GetFormatType(image.info.format) != SurfaceType::ColorTexture;
                scale_rating = std::max<u32>(scale_rating, image.scale_tick <= frame_tick
                                                               ? image.scale_rating + 1U
                                                               : image.scale_rating);
            } else {
                id_save = CORRUPT_ID;
            }
        };
        for (size_t index = 0; index < NUM_RT; ++index) {
            ImageViewId& color_buffer_id = render_targets.color_buffer_ids[index];
            if (flags[Dirty::ColorBuffer0 + index] || force) {
                flags[Dirty::ColorBuffer0 + index] = false;
                BindRenderTarget(&color_buffer_id, FindColorBuffer(index));
            }
            check_rescale(color_buffer_id, tmp_color_images[index]);
        }
        if (flags[Dirty::ZetaBuffer] || force) {
            flags[Dirty::ZetaBuffer] = false;
            BindRenderTarget(&render_targets.depth_buffer_id, FindDepthBuffer());
        }
        check_rescale(render_targets.depth_buffer_id, tmp_depth_image);

        if (can_rescale) {
            rescaled = any_rescaled || scale_rating >= 2;
            const auto scale_up = [this](ImageId image_id) {
                if (image_id != CORRUPT_ID) {
                    Image& image = slot_images[image_id];
                    ScaleUp(image);
                }
            };
            if (rescaled) {
                for (size_t index = 0; index < NUM_RT; ++index) {
                    scale_up(tmp_color_images[index]);
                }
                scale_up(tmp_depth_image);
                scale_rating = 2;
            }
        } else {
            rescaled = false;
            const auto scale_down = [this](ImageId image_id) {
                if (image_id != CORRUPT_ID) {
                    Image& image = slot_images[image_id];
                    ScaleDown(image);
                }
            };
            for (size_t index = 0; index < NUM_RT; ++index) {
                scale_down(tmp_color_images[index]);
            }
            scale_down(tmp_depth_image);
            scale_rating = 1;
        }
    } while (has_deleted_images);
    const auto set_rating = [this, scale_rating](ImageId image_id) {
        if (image_id != CORRUPT_ID) {
            Image& image = slot_images[image_id];
            image.scale_rating = scale_rating;
            if (image.scale_tick <= frame_tick) {
                image.scale_tick = frame_tick + 1;
            }
        }
    };
    for (size_t index = 0; index < NUM_RT; ++index) {
        set_rating(tmp_color_images[index]);
    }
    set_rating(tmp_depth_image);

    return rescaled;
}

template <class P>
void TextureCache<P>::UpdateRenderTargets(bool is_clear) {
    PS4LowMemoryGuard(); // 0.3.0 (off: no-mem-guard); before this draw's views are gathered
    using namespace VideoCommon::Dirty;
    auto& flags = maxwell3d->dirty.flags;
    if (!flags[Dirty::RenderTargets]) {
        for (size_t index = 0; index < NUM_RT; ++index) {
            ImageViewId& color_buffer_id = render_targets.color_buffer_ids[index];
            PrepareImageView(color_buffer_id, true, is_clear && IsFullClear(color_buffer_id));
        }
        const ImageViewId depth_buffer_id = render_targets.depth_buffer_id;
        PrepareImageView(depth_buffer_id, true, is_clear && IsFullClear(depth_buffer_id));
        return;
    }

    const VideoCommon::RenderTargets previous_render_targets = render_targets;
    const bool rescaled = RescaleRenderTargets();
    if (is_rescaling != rescaled) {
        flags[Dirty::RescaleViewports] = true;
        flags[Dirty::RescaleScissors] = true;
        is_rescaling = rescaled;
    }

    for (size_t index = 0; index < NUM_RT; ++index) {
        ImageViewId& color_buffer_id = render_targets.color_buffer_ids[index];
        PrepareImageView(color_buffer_id, true, is_clear && IsFullClear(color_buffer_id));
    }
    const ImageViewId depth_buffer_id = render_targets.depth_buffer_id;

    PrepareImageView(depth_buffer_id, true, is_clear && IsFullClear(depth_buffer_id));

    rt_active_mask = 0;
    rt_image_id = {};
    for (size_t i = 0; i < rt_image_id.size(); ++i) {
        if (ImageViewId const view = render_targets.color_buffer_ids[i]; view) {
            rt_active_mask |= 1u << i;
            rt_image_id[i] = slot_image_views[view].image_id;
        }
    }
    if (depth_buffer_id) {
        rt_active_mask |= (1u << NUM_RT);
        rt_depth_image_id = slot_image_views[depth_buffer_id].image_id;
    } else {
        rt_depth_image_id = ImageId{};
    }

    for (size_t index = 0; index < NUM_RT; ++index) {
        render_targets.draw_buffers[index] = static_cast<u8>(maxwell3d->regs.rt_control.Map(index));
    }
    u32 up_scale = 1;
    u32 down_shift = 0;
    if (is_rescaling) {
        up_scale = Settings::values.resolution_info.up_scale;
        down_shift = Settings::values.resolution_info.down_shift;
    }
    render_targets.size = Extent2D{
        (maxwell3d->regs.surface_clip.width * up_scale) >> down_shift,
        (maxwell3d->regs.surface_clip.height * up_scale) >> down_shift,
    };
    render_targets.is_rescaled = is_rescaling;

    if (render_targets != previous_render_targets) {
        ++render_targets_serial;
    }

    flags[Dirty::DepthBiasGlobal] = true;
}

template <class P>
typename P::Framebuffer* TextureCache<P>::GetFramebuffer() {
    if (last_framebuffer_id && last_framebuffer_serial == render_targets_serial) {
        return &slot_framebuffers[last_framebuffer_id];
    }
    const FramebufferId framebuffer_id = GetFramebufferId(render_targets);
    last_framebuffer_id = framebuffer_id;
    last_framebuffer_serial = render_targets_serial;
    return &slot_framebuffers[framebuffer_id];
}

template <class P>
ImageViewId TextureCache<P>::VisitImageView(u32 index, bool compute) {
    auto& table = compute ? channel_state->compute_image_table : channel_state->graphics_image_table;
    if (index > table.current_limit) {
        LOG_DEBUG(HW_GPU, "Invalid image view index={}", index);
        return NULL_IMAGE_VIEW_ID;
    }
    auto const map_index = index | (compute ? Common::SlotId::TAGGED_VALUE : 0);
    // Is new (on the tegra engine side)?
    auto const [descriptor, is_new] = table.Read(*gpu_memory, index);
    if (is_new) {
        if (IsValidEntry(*gpu_memory, descriptor)) {
            // Is new (registered view) on the texture cache side?
            const auto [pair, is_new_tc] = channel_state->image_views.try_emplace(descriptor);
            if (is_new_tc) {
#ifdef __OPENORBIS__
                PS4Mem::tex_oom_skip.skipped = false;
#endif
                pair->second = CreateImageView(descriptor);
#ifdef __OPENORBIS__
                // 1.1.0 tex-oom-skip: not cached, so a later table refresh tries again (JoinImages backs off).
                if (PS4Mem::tex_oom_skip.skipped) {
                    PS4Mem::tex_oom_skip.skipped = false;
                    channel_state->image_views.erase(pair);
                    channel_state->image_view_ids.insert_or_assign(map_index, NULL_IMAGE_VIEW_ID);
                    return NULL_IMAGE_VIEW_ID;
                }
#endif
            }
            PrepareImageView(pair->second, false, false);
            channel_state->image_view_ids.insert_or_assign(map_index, pair->second);
            return pair->second;
        }
        channel_state->image_view_ids.insert_or_assign(map_index, NULL_IMAGE_VIEW_ID);
        return NULL_IMAGE_VIEW_ID;
    }
    auto const it = channel_state->image_view_ids.find(map_index);
    if (it->second != NULL_IMAGE_VIEW_ID)
        PrepareImageView(it->second, false, false);
    return it->second;
}

template <class P>
FramebufferId TextureCache<P>::GetFramebufferId(const RenderTargets& key) {
    const auto [pair, is_new] = framebuffers.try_emplace(key);
    FramebufferId& framebuffer_id = pair->second;
    if (!is_new) {
        return framebuffer_id;
    }
    std::array<ImageView*, NUM_RT> color_buffers;
    std::ranges::transform(key.color_buffer_ids, color_buffers.begin(), [this](ImageViewId id) {
        return id ? &slot_image_views[id] : nullptr;
    });
    ImageView* const depth_buffer = key.depth_buffer_id ? &slot_image_views[key.depth_buffer_id] : nullptr;
    runtime.FlushDeferredClear();
    framebuffer_id = slot_framebuffers.insert(runtime, color_buffers, depth_buffer, key);
    return framebuffer_id;
}

template <class P>
void TextureCache<P>::WriteMemory(DAddr cpu_addr, size_t size) {
    ForEachImageInRegion(cpu_addr, size, [this](ImageId image_id, Image& image) {
        if (True(image.flags & ImageFlagBits::CpuModified)) {
            return;
        }
        image.flags |= ImageFlagBits::CpuModified;
        if (True(image.flags & ImageFlagBits::Tracked)) {
            UntrackImage(image, image_id);
        }
    });
}

template <class P>
bool TextureCache<P>::IsDownloadable(const ImageBase& image) const noexcept {
    if (!image.IsSafeGpuCopy()) {
        return false;
    }
    if (image.info.num_samples == 1) {
        return true;
    }
    if constexpr (P::HAS_MSAA_DOWNLOADS) {
        return runtime.CanDownloadMsaa(image.info);
    } else {
        return false;
    }
}

template <class P>
void TextureCache<P>::DownloadMemory(DAddr cpu_addr, size_t size) {
    boost::container::small_vector<ImageId, 16> images;
    ForEachImageInRegion(cpu_addr, size, [this, &images](ImageId image_id, ImageBase& image) {
        if (!IsDownloadable(image)) {
            return;
        }
        image.flags &= ~ImageFlagBits::GpuModified;
        images.push_back(image_id);
    });
    if (images.empty()) {
        return;
    }
    std::ranges::sort(images, [this](ImageId lhs, ImageId rhs) {
        return slot_images[lhs].modification_tick < slot_images[rhs].modification_tick;
    });
    for (const ImageId image_id : images) {
        Image& image = slot_images[image_id];
#ifdef __OPENORBIS__
        if (PS4SplitDownload(image)) { // 1.1.0 staging-split: over 8 MiB in chunks
            continue;
        }
#endif
        auto map = runtime.DownloadStagingBuffer(image.unswizzled_size_bytes);
        const auto copies = FixSmallVectorADL(FullDownloadCopies(image.info));
        image.DownloadMemory(map, copies);
        runtime.Finish();
        SwizzleImage(*gpu_memory, image.gpu_addr, image.info, copies, map.mapped_span,
                     swizzle_data_buffer);
    }
}

template <class P>
std::optional<VideoCore::RasterizerDownloadArea> TextureCache<P>::GetFlushArea(DAddr cpu_addr,
                                                                               u64 size) {
    std::optional<VideoCore::RasterizerDownloadArea> area{};
    ForEachImageInRegion(cpu_addr, size, [&](ImageId, ImageBase& image) {
        if (False(image.flags & ImageFlagBits::GpuModified)) {
            return;
        }
        if (!area) {
            area.emplace();
            area->start_address = cpu_addr;
            area->end_address = cpu_addr + size;
            area->preemtive = true;
        }
        area->start_address = (std::min)(area->start_address, image.cpu_addr);
        area->end_address = (std::max)(area->end_address, image.cpu_addr_end);
        for (auto image_view_id : image.image_view_ids) {
            auto& image_view = slot_image_views[image_view_id];
            image_view.flags |= ImageViewFlagBits::PreemtiveDownload;
        }
        area->preemtive &= image.info.forced_flushed;
        image.info.forced_flushed = true;
    });
    return area;
}

template <class P>
void TextureCache<P>::UnmapMemory(DAddr cpu_addr, size_t size) {
    boost::container::small_vector<ImageId, 16> deleted_images;
    ForEachImageInRegion(cpu_addr, size, [&](ImageId id, Image&) { deleted_images.push_back(id); });
    for (const ImageId id : deleted_images) {
        Image& image = slot_images[id];
        if (True(image.flags & ImageFlagBits::Tracked)) {
            UntrackImage(image, id);
        }
        UnregisterImage(id);
        DeleteImage(id);
    }
}

template <class P>
void TextureCache<P>::UnmapGPUMemory(size_t as_id, GPUVAddr gpu_addr, size_t size) {
    boost::container::small_vector<ImageId, 16> deleted_images;
    ForEachImageInRegionGPU(as_id, gpu_addr, size,
                            [&](ImageId id, Image&) { deleted_images.push_back(id); });
    for (const ImageId id : deleted_images) {
        Image& image = slot_images[id];
        if (False(image.flags & ImageFlagBits::CpuModified)) {
            image.flags |= ImageFlagBits::CpuModified;
            if (True(image.flags & ImageFlagBits::Tracked)) {
                UntrackImage(image, id);
            }
        }
        if (True(image.flags & ImageFlagBits::Remapped)) {
            continue;
        }
        image.flags |= ImageFlagBits::Remapped;
    }
}

template <class P>
bool TextureCache<P>::BlitImage(const Tegra::Engines::Fermi2D::Surface& dst,
                                const Tegra::Engines::Fermi2D::Surface& src,
                                const Tegra::Engines::Fermi2D::Config& copy) {
    const auto result = GetBlitImages(dst, src, copy);
    if (!result) {
        return false;
    }
    const BlitImages images = *result;
    const ImageId dst_id = images.dst_id;
    const ImageId src_id = images.src_id;

    PrepareImage(src_id, false, false);
    PrepareImage(dst_id, true, false);

    Image& dst_image = slot_images[dst_id];
    Image& src_image = slot_images[src_id];
    bool is_src_rescaled = True(src_image.flags & ImageFlagBits::Rescaled);
    bool is_dst_rescaled = True(dst_image.flags & ImageFlagBits::Rescaled);

    const bool is_resolve = src_image.info.num_samples != 1 && dst_image.info.num_samples == 1;
    if (is_src_rescaled != is_dst_rescaled) {
        if (ImageCanRescale(src_image)) {
            ScaleUp(src_image);
            is_src_rescaled = True(src_image.flags & ImageFlagBits::Rescaled);
            if (is_resolve) {
                dst_image.info.rescaleable = true;
                for (const auto& alias : dst_image.aliased_images) {
                    Image& other_image = slot_images[alias.id];
                    other_image.info.rescaleable = true;
                }
            }
        }
        if (ImageCanRescale(dst_image)) {
            ScaleUp(dst_image);
            is_dst_rescaled = True(dst_image.flags & ImageFlagBits::Rescaled);
        }
    }
    if (is_resolve && (is_src_rescaled != is_dst_rescaled)) {
        // A resolve requires both images to be the same dimensions. Resize down if needed.
        ScaleDown(src_image);
        ScaleDown(dst_image);
        is_src_rescaled = True(src_image.flags & ImageFlagBits::Rescaled);
        is_dst_rescaled = True(dst_image.flags & ImageFlagBits::Rescaled);
    }
    const auto& resolution = Settings::values.resolution_info;
    const auto scale_region = [&](Region2D& region) {
        region.start.x = resolution.ScaleUp(region.start.x);
        region.start.y = resolution.ScaleUp(region.start.y);
        region.end.x = resolution.ScaleUp(region.end.x);
        region.end.y = resolution.ScaleUp(region.end.y);
    };

    // TODO: Deduplicate
    const std::optional src_base = src_image.TryFindBase(src.Address());
    const SubresourceRange src_range{.base = src_base.value(), .extent = {1, 1}};
    const ImageViewInfo src_view_info(ImageViewType::e2D, images.src_format, src_range);
    const auto [src_framebuffer_id, src_view_id] = RenderTargetFromImage(src_id, src_view_info);
    const auto [src_samples_x, src_samples_y] = SamplesLog2(src_image.info.num_samples);
    Region2D src_region{
        Offset2D{.x = copy.src_x0 >> src_samples_x, .y = copy.src_y0 >> src_samples_y},
        Offset2D{.x = copy.src_x1 >> src_samples_x, .y = copy.src_y1 >> src_samples_y},
    };
    if (is_src_rescaled) {
        scale_region(src_region);
    }

    const std::optional dst_base = dst_image.TryFindBase(dst.Address());
    const SubresourceRange dst_range{.base = dst_base.value(), .extent = {1, 1}};
    const ImageViewInfo dst_view_info(ImageViewType::e2D, images.dst_format, dst_range);
    const auto [dst_framebuffer_id, dst_view_id] = RenderTargetFromImage(dst_id, dst_view_info);
    const auto [dst_samples_x, dst_samples_y] = SamplesLog2(dst_image.info.num_samples);
    Region2D dst_region{
        Offset2D{.x = copy.dst_x0 >> dst_samples_x, .y = copy.dst_y0 >> dst_samples_y},
        Offset2D{.x = copy.dst_x1 >> dst_samples_x, .y = copy.dst_y1 >> dst_samples_y},
    };
    if (is_dst_rescaled) {
        scale_region(dst_region);
    }

    // Always call this after src_framebuffer_id was queried, as the address might be invalidated.
    Framebuffer* const dst_framebuffer = &slot_framebuffers[dst_framebuffer_id];
    if constexpr (FRAMEBUFFER_BLITS) {
        // OpenGL blits from framebuffers, not images
        Framebuffer* const src_framebuffer = &slot_framebuffers[src_framebuffer_id];
        runtime.BlitFramebuffer(dst_framebuffer, src_framebuffer, dst_region, src_region,
                                copy.filter, copy.operation);
    } else {
        // Vulkan can blit images, but it lacks format reinterpretations
        // Provide a framebuffer in case it's necessary
        ImageView& dst_view = slot_image_views[dst_view_id];
        ImageView& src_view = slot_image_views[src_view_id];
        runtime.BlitImage(dst_framebuffer, dst_view, src_view, dst_region, src_region, copy.filter,
                          copy.operation);
    }
    return true;
}

template <class P>
std::pair<typename P::ImageView*, bool> TextureCache<P>::TryFindFramebufferImageView(
    const Tegra::FramebufferConfig& config, DAddr cpu_addr) {
    // TODO: Properly implement this
    const auto it = page_table.find(cpu_addr >> YUZU_PAGEBITS);
    if (it == page_table.end()) {
        return {};
    }
    const auto& image_map_ids = it->second;
    boost::container::small_vector<ImageId, 4> valid_image_ids;
    for (const ImageMapId map_id : image_map_ids) {
        const ImageMapView& map = slot_map_views[map_id];
        const ImageBase& image = slot_images[map.image_id];
        if (image.cpu_addr != cpu_addr) {
            continue;
        }
        if (image.image_view_ids.empty()) {
            continue;
        }
        valid_image_ids.push_back(map.image_id);
    }

    const auto view_format = [&]() {
        switch (config.pixel_format) {
        case Service::android::PixelFormat::Rgb565:
            return PixelFormat::R5G6B5_UNORM;
        case Service::android::PixelFormat::Bgra8888:
            return PixelFormat::B8G8R8A8_UNORM;
        default:
            return PixelFormat::A8B8G8R8_UNORM;
        }
    }();

    const auto GetImageViewForFramebuffer = [&](ImageId image_id) {
        ImageViewInfo info{ImageViewType::e2D, view_format};
        if (config.blending == Tegra::BlendMode::Opaque) {
            info.x_source = static_cast<u8>(SwizzleSource::R);
            info.y_source = static_cast<u8>(SwizzleSource::G);
            info.z_source = static_cast<u8>(SwizzleSource::B);
            info.w_source = static_cast<u8>(SwizzleSource::OneFloat);
        }
        return std::make_pair(&slot_image_views[FindOrEmplaceImageView(image_id, info)],
                              slot_images[image_id].IsRescaled());
    };

    if (valid_image_ids.size() == 1) [[likely]] {
        return GetImageViewForFramebuffer(valid_image_ids.front());
    }

    if (valid_image_ids.size() > 0) [[unlikely]] {
        auto most_recent = std::ranges::max_element(valid_image_ids, [&](auto a, auto b) {
            return slot_images[a].modification_tick < slot_images[b].modification_tick;
        });
        return GetImageViewForFramebuffer(*most_recent);
    }

    return {};
}

template <class P>
bool TextureCache<P>::HasUncommittedFlushes() const noexcept {
    return !uncommitted_downloads.empty();
}

template <class P>
bool TextureCache<P>::ShouldWaitAsyncFlushes() const noexcept {
    return !committed_downloads.empty() && !committed_downloads.front().empty();
}

template <class P>
void TextureCache<P>::CommitAsyncFlushes() {
    // This is intentionally passing the value by copy
    if constexpr (IMPLEMENTS_ASYNC_DOWNLOADS) {
        auto& download_ids = uncommitted_downloads;
        if (download_ids.empty()) {
            committed_downloads.emplace_back(std::move(uncommitted_downloads));
            uncommitted_downloads.clear();
            async_buffers.emplace_back(std::move(uncommitted_async_buffers));
            uncommitted_async_buffers.clear();
            return;
        }
        size_t total_size_bytes = 0;
        size_t last_async_buffer_id = uncommitted_async_buffers.size();
        bool any_none_dma = false;
        for (PendingDownload& download_info : download_ids) {
            if (download_info.is_swizzle) {
                total_size_bytes +=
                    Common::AlignUp(slot_images[download_info.object_id].unswizzled_size_bytes, 64);
                any_none_dma = true;
                download_info.async_buffer_id = last_async_buffer_id;
            }
        }

#ifdef __OPENORBIS__
        // 1.1.0 staging-split: past 8 MiB in total, one deferred buffer per image (each its own
        // async_buffer_id) instead of one buffer of the sum; PopAsyncFlushes reads them the same way.
        if (any_none_dma && PS4Mem::GetFlags().staging_split && total_size_bytes > PS4Split::kChunkBytes) {
            for (PendingDownload& download_info : download_ids) {
                if (!download_info.is_swizzle) {
                    continue;
                }
                Image& image = slot_images[download_info.object_id];
                const size_t bytes = Common::AlignUp(image.unswizzled_size_bytes, 64);
                auto download_map = runtime.DownloadStagingBuffer(bytes, true);
                const auto copies = FixSmallVectorADL(FullDownloadCopies(image.info));
                image.DownloadMemory(download_map, copies);
                download_map.offset += bytes;
                download_info.async_buffer_id = uncommitted_async_buffers.size();
                uncommitted_async_buffers.emplace_back(download_map);
            }
            PS4Mem::staging_split.image_downloads.fetch_add(1, std::memory_order_relaxed);
            any_none_dma = false;
        }
#endif
        if (any_none_dma) {
            auto download_map = runtime.DownloadStagingBuffer(total_size_bytes, true);
            for (const PendingDownload& download_info : download_ids) {
                if (download_info.is_swizzle) {
                    Image& image = slot_images[download_info.object_id];
                    const auto copies = FixSmallVectorADL(FullDownloadCopies(image.info));
                    image.DownloadMemory(download_map, copies);
                    download_map.offset += Common::AlignUp(image.unswizzled_size_bytes, 64);
                }
            }
            uncommitted_async_buffers.emplace_back(download_map);
        }

        async_buffers.emplace_back(std::move(uncommitted_async_buffers));
        uncommitted_async_buffers.clear();
    }
    committed_downloads.emplace_back(std::move(uncommitted_downloads));
    uncommitted_downloads.clear();
}

template <class P>
void TextureCache<P>::PopAsyncFlushes() {
    if (committed_downloads.empty()) {
        return;
    }
    if constexpr (IMPLEMENTS_ASYNC_DOWNLOADS) {
        const auto& download_ids = committed_downloads.front();
        if (download_ids.empty()) {
            committed_downloads.pop_front();
            async_buffers.pop_front();
            return;
        }
        auto download_map = std::move(async_buffers.front());
        for (size_t i = download_ids.size(); i > 0; i--) {
            auto& download_info = download_ids[i - 1];
            auto& download_buffer = download_map[download_info.async_buffer_id];
            if (download_info.is_swizzle) {
                const ImageBase& image = slot_images[download_info.object_id];
                const auto copies = FixSmallVectorADL(FullDownloadCopies(image.info));
                download_buffer.offset -= Common::AlignUp(image.unswizzled_size_bytes, 64);
                std::span<u8> download_span =
                    download_buffer.mapped_span.subspan(download_buffer.offset);
                SwizzleImage(*gpu_memory, image.gpu_addr, image.info, copies, download_span, swizzle_data_buffer);
            } else {
                const BufferDownload& buffer_info = slot_buffer_downloads[download_info.object_id];
                std::span<u8> download_span =
                    download_buffer.mapped_span.subspan(download_buffer.offset);
                gpu_memory->WriteBlockUnsafe(buffer_info.address, download_span.data(),
                                             buffer_info.size);
                slot_buffer_downloads.erase(download_info.object_id);
            }
        }
        for (auto& download_buffer : download_map) {
            async_buffers_death_ring.emplace_back(download_buffer);
        }
        committed_downloads.pop_front();
        async_buffers.pop_front();
    } else {
        const auto& download_ids = committed_downloads.front();
        if (download_ids.empty()) {
            committed_downloads.pop_front();
            return;
        }
        size_t total_size_bytes = 0;
        for (const PendingDownload& download_info : download_ids) {
            if (download_info.is_swizzle) {
                total_size_bytes += slot_images[download_info.object_id].unswizzled_size_bytes;
            }
        }
        auto download_map = runtime.DownloadStagingBuffer(total_size_bytes);
        const size_t original_offset = download_map.offset;
        for (const PendingDownload& download_info : download_ids) {
            if (!download_info.is_swizzle) {
                continue;
            }
            Image& image = slot_images[download_info.object_id];
            const auto copies = FixSmallVectorADL(FullDownloadCopies(image.info));
            image.DownloadMemory(download_map, copies);
            download_map.offset += image.unswizzled_size_bytes;
        }
        // Wait for downloads to finish
        runtime.Finish();
        download_map.offset = original_offset;
        std::span<u8> download_span = download_map.mapped_span;
        for (const PendingDownload& download_info : download_ids) {
            if (!download_info.is_swizzle) {
                continue;
            }
            const ImageBase& image = slot_images[download_info.object_id];
            const auto copies = FixSmallVectorADL(FullDownloadCopies(image.info));
            SwizzleImage(*gpu_memory, image.gpu_addr, image.info, copies, download_span, swizzle_data_buffer);
            download_map.offset += image.unswizzled_size_bytes;
            download_span = download_span.subspan(image.unswizzled_size_bytes);
        }
        committed_downloads.pop_front();
    }
}

template <class P>
ImageId TextureCache<P>::DmaImageId(const Tegra::DMA::ImageOperand& operand, bool is_upload) {
    const ImageInfo dst_info(operand);
    const ImageId dst_id = FindDMAImage(dst_info, operand.address);
    if (!dst_id) {
        return NULL_IMAGE_ID;
    }
    auto& image = slot_images[dst_id];
    if (False(image.flags & ImageFlagBits::GpuModified)) {
        // No need to waste time on an image that's synced with guest
        return NULL_IMAGE_ID;
    }
    if (image.info.type == ImageType::e3D) {
        // Don't accelerate 3D images.
        return NULL_IMAGE_ID;
    }
    if (!is_upload && !image.info.dma_downloaded) {
        // Force a full sync.
        image.info.dma_downloaded = true;
        return NULL_IMAGE_ID;
    }
    const auto base = image.TryFindBase(operand.address);
    if (!base) {
        return NULL_IMAGE_ID;
    }
    return dst_id;
}

template <class P>
bool TextureCache<P>::IsRescaling() const noexcept {
    return is_rescaling;
}

template <class P>
bool TextureCache<P>::IsRescaling(const ImageViewBase& image_view) const noexcept {
    if (image_view.type == ImageViewType::Buffer) {
        return false;
    }
    const ImageBase& image = slot_images[image_view.image_id];
    return True(image.flags & ImageFlagBits::Rescaled);
}

template <class P>
bool TextureCache<P>::IsRegionGpuModified(DAddr addr, size_t size) {
    bool is_modified = false;
    ForEachImageInRegion(addr, size, [&is_modified](ImageId, ImageBase& image) {
        if (False(image.flags & ImageFlagBits::GpuModified)) {
            return false;
        }
        is_modified = true;
        return true;
    });
    return is_modified;
}

template <class P>
std::pair<typename TextureCache<P>::Image*, BufferImageCopy> TextureCache<P>::DmaBufferImageCopy(
    const Tegra::DMA::ImageCopy& copy_info, const Tegra::DMA::BufferOperand& buffer_operand,
    const Tegra::DMA::ImageOperand& image_operand, ImageId image_id, bool modifies_image) {
    const auto [level, base] = PrepareDmaImage(image_id, image_operand.address, modifies_image);
    auto* image = &slot_images[image_id];
    const u32 buffer_size = static_cast<u32>(buffer_operand.pitch * buffer_operand.height);
    const u32 bpp = VideoCore::Surface::BytesPerBlock(image->info.format);
    const auto convert = [old_bpp = image_operand.bytes_per_pixel, bpp](u32 value) {
        return (old_bpp * value) / bpp;
    };
    const u32 base_x = convert(image_operand.params.origin.x.Value());
    const u32 base_y = image_operand.params.origin.y.Value();
    const u32 length_x = convert(copy_info.length_x);
    const u32 length_y = copy_info.length_y;

    const BufferImageCopy copy{
        .buffer_offset = 0,
        .buffer_size = buffer_size,
        .buffer_row_length = convert(buffer_operand.pitch),
        .buffer_image_height = buffer_operand.height,
        .image_subresource =
            {
                .base_level = static_cast<s32>(level),
                .base_layer = static_cast<s32>(base),
                .num_layers = 1,
            },
        .image_offset =
            {
                .x = static_cast<s32>(base_x),
                .y = static_cast<s32>(base_y),
                .z = 0,
            },
        .image_extent =
            {
                .width = length_x,
                .height = length_y,
                .depth = 1,
            },
    };
    return {image, copy};
}

template <class P>
void TextureCache<P>::DownloadImageIntoBuffer(typename TextureCache<P>::Image* image,
                                              typename TextureCache<P>::BufferType buffer,
                                              size_t buffer_offset,
                                              std::span<const VideoCommon::BufferImageCopy> copies,
                                              GPUVAddr address, size_t size) {
    if constexpr (IMPLEMENTS_ASYNC_DOWNLOADS) {
        const BufferDownload new_buffer_download{address, size};
        auto slot = slot_buffer_downloads.insert(new_buffer_download);
        const PendingDownload new_download{false, uncommitted_async_buffers.size(), slot};
        uncommitted_downloads.emplace_back(new_download);
        auto download_map = runtime.DownloadStagingBuffer(size, true);
        uncommitted_async_buffers.emplace_back(download_map);
        std::array buffers{
            buffer,
            download_map.buffer,
        };
        std::array<size_t, 2> buffer_offsets{
            buffer_offset,
            download_map.offset,
        };
        image->DownloadMemory(buffers, buffer_offsets, copies);
    } else {
        image->DownloadMemory(buffer, buffer_offset, copies);
    }
}

template <class P>
void TextureCache<P>::RefreshContents(Image& image, ImageId image_id) {
    if (False(image.flags & ImageFlagBits::CpuModified)) {
        // Only upload modified images
        return;
    }

    image.flags &= ~ImageFlagBits::CpuModified;

#ifdef __OPENORBIS__
    // 1.1.0 upload-oom-skip (below): while uploads of this size are in their backoff, an image that
    // surely takes the staging path is skipped before TrackImage, so a skipped image used by every
    // draw doesn't protect and unprotect its pages each time. (Conservative: anything that might
    // take another path - MSAA, async decode, GPU unswizzle of 3D - goes on as usual.)
    if constexpr (requires(Runtime& r, size_t n, decltype(r.UploadStagingBuffer(n))& out) {
                      { r.PS4TryUploadStagingBuffer(n, out) } -> std::convertible_to<bool>;
                  }) {
        if (PS4Mem::GetFlags().upload_oom_skip &&
            PS4Mem::upload_oom_skip.Waiting(PS4UploadRequestBytes(image), PS4Mem::NowMs()) &&
            (image.info.num_samples <= 1 || runtime.CanUploadMSAA()) &&
            False(image.flags & ImageFlagBits::AsynchronousDecode) &&
            !(Settings::values.gpu_unswizzle_enabled.GetValue() && image.info.type == ImageType::e3D)) {
            PS4Mem::upload_oom_skip.skips += 1;
            image.flags |= ImageFlagBits::CpuModified; // still to upload; not tracked
            runtime.TransitionImageLayout(image);
            return;
        }
    }
#endif

    TrackImage(image, image_id);

    if (image.info.num_samples > 1 && !runtime.CanUploadMSAA()) {
        LOG_WARNING(HW_GPU, "MSAA image uploads are not implemented");
        runtime.TransitionImageLayout(image);
        return;
    }
    if (True(image.flags & ImageFlagBits::AsynchronousDecode)) {
        // Bounded: past this much host memory in queued decodes (a level loading hundreds of
        // textures at once), decode synchronously like AstcDecodeMode::Cpu instead. Not while an
        // earlier decode of this image is in flight: it would land after, with older contents.
        static constexpr size_t MAX_ASYNC_DECODE_BYTES = 48_MiB;
        if (async_decode_bytes < MAX_ASYNC_DECODE_BYTES ||
            True(image.flags & ImageFlagBits::IsDecoding)) {
            QueueAsyncDecode(image, image_id);
            return;
        }
    }

    const bool gpu_unswizzle_enabled = Settings::values.gpu_unswizzle_enabled.GetValue();

    if (gpu_unswizzle_enabled &&
        IsPixelFormatBCn(image.info.format) &&
        image.info.type == ImageType::e3D &&
        image.info.resources.levels == 1 &&
        image.info.resources.layers == 1 &&
        MapSizeBytes(image) >= gpu_unswizzle_maxsize &&
        False(image.flags & ImageFlagBits::GpuModified)) {

        QueueAsyncUnswizzle(image, image_id);
        return;
    }
#ifdef __OPENORBIS__
    // 1.1.0 upload-oom-skip (texture_cache/ps4_memory.h): no staging buffer even after gpu-oom-relief
    // (TotK dev6's last crash: 17 MiB, largest free block 16 MiB). Skip this upload instead of aborting:
    // the image is put back as CPU-modified and untracked (the state a CPU write leaves it in), so its
    // next use uploads it again; meanwhile it keeps its old contents, in a valid layout.
    if constexpr (requires(Runtime& r, size_t n, decltype(r.UploadStagingBuffer(n))& out) {
                      { r.PS4TryUploadStagingBuffer(n, out) } -> std::convertible_to<bool>;
                  }) {
        if (PS4Mem::GetFlags().upload_oom_skip) {
            const size_t bytes = MapSizeBytes(image);
            // 1.1.0 staging-split: over 8 MiB the upload goes in chunks of at most 8 MiB; the
            // backoff then works on the chunk size (failed_bytes: the request that failed).
            const size_t request = PS4UploadRequestBytes(image);
            auto& skip = PS4Mem::upload_oom_skip;
            const u64 now = PS4Mem::NowMs();
            bool waiting = skip.Waiting(request, now);
            size_t failed_bytes = bytes;
            if (!waiting) {
                const int split = PS4SplitUpload(image, true, failed_bytes);
                if (split == 1) {
                    skip.NoteSuccess(request);
                    runtime.InsertUploadMemoryBarrier();
                    return;
                }
                if (split == 0) {
                    failed_bytes = bytes;
                    decltype(runtime.UploadStagingBuffer(bytes)) staging{};
                    if (runtime.PS4TryUploadStagingBuffer(bytes, staging)) {
                        skip.NoteSuccess(bytes);
                        UploadImageContents(image, staging);
                        runtime.InsertUploadMemoryBarrier();
                        return;
                    }
                }
            }
            if (!waiting) {
                skip.NoteFailure(failed_bytes, now);
                if (skip.lines < 24) {
                    ++skip.lines;
                    const PS4Mem::DirectMemoryFreeInfo dfree = PS4Mem::DirectMemoryFreeWalk();
                    PS4Mem::Trace("gpumem: 1.1.0 upload-oom-skip: no GPU memory for a %zu KiB staging buffer (texture "
                                  "at gpu 0x%llx, format %u, %ux%ux%u, %d layers, %d levels); direct memory free %llu "
                                  "MiB (largest %llu); upload skipped, done at a later use (%llu skipped so far); no "
                                  "try of uploads of %llu KiB or more for %llu ms",
                                  failed_bytes >> 10, (unsigned long long)image.gpu_addr, unsigned(image.info.format),
                                  image.info.size.width, image.info.size.height, image.info.size.depth,
                                  int(image.info.resources.layers), int(image.info.resources.levels),
                                  (unsigned long long)(dfree.total >> 20), (unsigned long long)(dfree.largest >> 20),
                                  (unsigned long long)skip.skips, (unsigned long long)(skip.min_failed >> 10),
                                  (unsigned long long)skip.backoff_ms);
                }
            }
            skip.skips += 1;
            UntrackImage(image, image_id);
            image.flags |= ImageFlagBits::CpuModified;
            runtime.TransitionImageLayout(image);
            return;
        }
    }
#endif
#ifdef __OPENORBIS__
    {
        size_t failed_bytes = 0;
        if (PS4SplitUpload(image, false, failed_bytes) == 1) { // 1.1.0 staging-split
            runtime.InsertUploadMemoryBarrier();
            return;
        }
    }
#endif
    auto staging = runtime.UploadStagingBuffer(MapSizeBytes(image));
    UploadImageContents(image, staging);
    runtime.InsertUploadMemoryBarrier();
}

template <class P>
template <typename StagingBuffer>
void TextureCache<P>::UploadImageContents(Image& image, StagingBuffer& staging) {
    const std::span<u8> mapped_span = staging.mapped_span;
    const GPUVAddr gpu_addr = image.gpu_addr;

    upload_stats.texture_count.fetch_add(1, std::memory_order_relaxed);
    if (True(image.flags & ImageFlagBits::AcceleratedUpload)) {
        upload_stats.texture_gpu_bytes.fetch_add(mapped_span.size_bytes(), std::memory_order_relaxed);
        gpu_memory->ReadBlock(gpu_addr, mapped_span.data(), mapped_span.size_bytes(),
                              VideoCommon::CacheType::NoTextureCache);
        const auto uploads = FullUploadSwizzles(image.info);
        runtime.AccelerateImageUpload(image, staging, FixSmallVectorADL(uploads), 0, 0);
        return;
    }

    Tegra::Memory::GpuGuestMemory<u8, Tegra::Memory::GuestMemoryFlags::UnsafeRead> swizzle_data(
        *gpu_memory, gpu_addr, image.guest_size_bytes, &swizzle_data_buffer);
    upload_stats.texture_cpu_bytes.fetch_add(image.guest_size_bytes, std::memory_order_relaxed);
    if (True(image.flags & ImageFlagBits::Converted)) {
        upload_stats.texture_converted_bytes.fetch_add(image.guest_size_bytes, std::memory_order_relaxed);
        unswizzle_data_buffer.resize_destructive(image.unswizzled_size_bytes);
        auto copies = FixSmallVectorADL(UnswizzleImage(*gpu_memory, gpu_addr, image.info, swizzle_data, unswizzle_data_buffer));
        ConvertImage(unswizzle_data_buffer, image.info, mapped_span, copies);
        image.UploadMemory(staging, copies);
    } else {
        const auto copies = FixSmallVectorADL(UnswizzleImage(*gpu_memory, gpu_addr, image.info, swizzle_data, mapped_span));
        image.UploadMemory(staging, copies);
    }
}

template <class P>
ImageViewId TextureCache<P>::CreateImageView(const TICEntry& config) {
    const ImageInfo info(config);
    if (info.type == ImageType::Buffer) {
        const ImageViewInfo view_info(config, 0);
        return slot_image_views.insert(runtime, info, view_info, config.Address());
    }
    const u32 layer_offset = config.BaseLayer() * info.layer_stride;
    const GPUVAddr image_gpu_addr = config.Address() - layer_offset;
#ifdef __OPENORBIS__
    // 1.1.0 tex-oom-skip: an image created for a sampled texture may be skipped when out of memory.
    struct OomSkipScope {
        bool prev = PS4Mem::tex_oom_skip.scope;
        OomSkipScope() { PS4Mem::tex_oom_skip.scope = true; }
        ~OomSkipScope() { PS4Mem::tex_oom_skip.scope = prev; }
    } oom_skip_scope;
#endif
    const ImageId image_id = FindOrInsertImage(info, image_gpu_addr);
    if (!image_id) {
        return NULL_IMAGE_VIEW_ID;
    }
    ImageBase& image = slot_images[image_id];
    const SubresourceBase base = image.TryFindBase(config.Address()).value();
    ASSERT(base.level == 0);
    const ImageViewInfo view_info(config, base.layer);
    const ImageViewId image_view_id = FindOrEmplaceImageView(image_id, view_info);
    ImageViewBase& image_view = slot_image_views[image_view_id];
    image_view.flags |= ImageViewFlagBits::Strong;
    image.flags |= ImageFlagBits::Strong;
    return image_view_id;
}

template <class P>
ImageId TextureCache<P>::FindOrInsertImage(const ImageInfo& info, GPUVAddr gpu_addr,
                                           RelaxedOptions options) {
    if (const ImageId image_id = FindImage(info, gpu_addr, options); image_id) {
        return image_id;
    }
    return InsertImage(info, gpu_addr, options);
}

template <class P>
ImageId TextureCache<P>::FindImage(const ImageInfo& info, GPUVAddr gpu_addr,
                                   RelaxedOptions options) {
    std::optional<DAddr> cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    if (!cpu_addr) {
        cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr, CalculateGuestSizeInBytes(info));
        if (!cpu_addr) {
            return ImageId{};
        }
    }
    const bool broken_views =
        runtime.HasBrokenTextureViewFormats() || True(options & RelaxedOptions::ForceBrokenViews);
    const bool native_bgr = runtime.HasNativeBgr();
    const bool flexible_formats = True(options & RelaxedOptions::Format);
    ImageId image_id{};
    boost::container::small_vector<ImageId, 8> image_ids;
    const auto lambda = [&](ImageId existing_image_id, ImageBase& existing_image) {
        if (True(existing_image.flags & ImageFlagBits::Remapped)) {
            return false;
        }
        if (info.type == ImageType::Linear || existing_image.info.type == ImageType::Linear)
            [[unlikely]] {
            const bool strict_size = False(options & RelaxedOptions::Size) &&
                                     True(existing_image.flags & ImageFlagBits::Strong);
            const ImageInfo& existing = existing_image.info;
            if (existing_image.gpu_addr == gpu_addr && existing.type == info.type &&
                existing.pitch == info.pitch &&
                IsPitchLinearSameSize(existing, info, strict_size) &&
                IsViewCompatible(existing.format, info.format, broken_views, native_bgr)) {
                image_id = existing_image_id;
                image_ids.push_back(existing_image_id);
                return !flexible_formats && existing.format == info.format;
            }
        } else if (IsSubresource(info, existing_image, gpu_addr, options, broken_views,
                                 native_bgr)) {
            image_id = existing_image_id;
            image_ids.push_back(existing_image_id);
            return !flexible_formats && existing_image.info.format == info.format;
        }
        return false;
    };
    ForEachImageInRegion(*cpu_addr, CalculateGuestSizeInBytes(info), lambda);
    if (image_ids.size() <= 1) [[likely]] {
        return image_id;
    }
    auto image_ids_compare = [this](ImageId a, ImageId b) {
        auto& image_a = slot_images[a];
        auto& image_b = slot_images[b];
        return image_a.modification_tick < image_b.modification_tick;
    };
    return *std::ranges::max_element(image_ids, image_ids_compare);
}

template <class P>
bool TextureCache<P>::ImageCanRescale(ImageBase& image) {
    if (!image.info.rescaleable) {
        return false;
    }
    if (Settings::values.resolution_info.downscale && !image.info.downscaleable) {
        return false;
    }
    if (True(image.flags & (ImageFlagBits::Rescaled | ImageFlagBits::CheckingRescalable))) {
        return true;
    }
    if (True(image.flags & ImageFlagBits::IsRescalable)) {
        return true;
    }
    image.flags |= ImageFlagBits::CheckingRescalable;
    for (const auto& alias : image.aliased_images) {
        Image& other_image = slot_images[alias.id];
        if (!ImageCanRescale(other_image)) {
            image.flags &= ~ImageFlagBits::CheckingRescalable;
            return false;
        }
    }
    image.flags &= ~ImageFlagBits::CheckingRescalable;
    image.flags |= ImageFlagBits::IsRescalable;
    return true;
}

template <class P>
void TextureCache<P>::InvalidateScale(Image& image) {
    if (image.scale_tick <= frame_tick) {
        image.scale_tick = frame_tick + 1;
    }
    const std::span<const ImageViewId> image_view_ids = image.image_view_ids;
    auto& dirty = maxwell3d->dirty.flags;
    dirty[Dirty::RenderTargets] = true;
    dirty[Dirty::ZetaBuffer] = true;
    for (size_t rt = 0; rt < NUM_RT; ++rt) {
        dirty[Dirty::ColorBuffer0 + rt] = true;
    }
    for (const ImageViewId image_view_id : image_view_ids) {
        std::ranges::replace(render_targets.color_buffer_ids, image_view_id, ImageViewId{});
        if (render_targets.depth_buffer_id == image_view_id) {
            render_targets.depth_buffer_id = ImageViewId{};
        }
    }
    RemoveImageViewReferences(image_view_ids);
    RemoveFramebuffers(image_view_ids);
    for (const ImageViewId image_view_id : image_view_ids) {
        sentenced_image_view.Push(std::move(slot_image_views[image_view_id]));
        slot_image_views.erase(image_view_id);
    }
    image.image_view_ids.clear();
    image.image_view_infos.clear();
    for (size_t c : active_channel_ids) {
        auto& channel_info = channel_storage[c];

        if constexpr (ENABLE_VALIDATION)
            for (auto& e : channel_info.image_view_ids)
                e.second = CORRUPT_ID;
        channel_info.graphics_image_table.Invalidate();
        channel_info.compute_image_table.Invalidate();
    }
    has_deleted_images = true;
}

template <class P>
u64 TextureCache<P>::GetScaledImageSizeBytes(const ImageBase& image) {
    const u64 scale_up = static_cast<u64>(Settings::values.resolution_info.up_scale *
                                          Settings::values.resolution_info.up_scale);
    const u64 down_shift = static_cast<u64>(Settings::values.resolution_info.down_shift +
                                            Settings::values.resolution_info.down_shift);
    const u64 image_size_bytes =
        static_cast<u64>((std::max)(image.guest_size_bytes, image.unswizzled_size_bytes));
    const u64 tentative_size = (image_size_bytes * scale_up) >> down_shift;
    const u64 fitted_size = Common::AlignUp(tentative_size, 1024);
    return fitted_size;
}

template <class P>
void TextureCache<P>::QueueAsyncDecode(Image& image, ImageId image_id) {
    UNIMPLEMENTED_IF(False(image.flags & ImageFlagBits::Converted));
    LOG_INFO(HW_GPU, "Queuing async texture decode");

    image.flags |= ImageFlagBits::IsDecoding;
#ifdef __OPENORBIS__
    if (QueueAsyncDecodeChunked(image, image_id)) {
        return;
    }
#endif
    auto decode = std::make_unique<AsyncDecodeContext>();
    auto* decode_ptr = decode.get();
    decode->image_id = image_id;

    std::vector<u8> local_unswizzle_data_buffer(image.unswizzled_size_bytes, 0);
    Tegra::Memory::GpuGuestMemory<u8, Tegra::Memory::GuestMemoryFlags::UnsafeRead> swizzle_data(*gpu_memory, image.gpu_addr, image.guest_size_bytes, &swizzle_data_buffer);
    auto copies = UnswizzleImage(*gpu_memory, image.gpu_addr, image.info, swizzle_data, local_unswizzle_data_buffer);
    const size_t out_size = MapSizeBytes(image);
    decode->queued_bytes = local_unswizzle_data_buffer.size() + out_size;
    async_decode_bytes += decode->queued_bytes;
    async_decodes.push_back(std::move(decode));

    auto func = [out_size, copies, info = image.info,
                 input = std::move(local_unswizzle_data_buffer),
                 async_decode = decode_ptr]() mutable {
        // The context outlives this (TickAsyncDecode frees it only once complete), even when the
        // image is deleted meanwhile. Out of memory must not end the thread (std::terminate).
        bool failed = !async_decode->decoded_data.try_resize_destructive(out_size);
        if (!failed) {
            try {
                std::span copies_span{copies.data(), copies.size()};
                ConvertImage(input, info, async_decode->decoded_data, copies_span);
            } catch (const std::bad_alloc&) {
                failed = true;
            }
        }

        std::unique_lock lock{async_decode->mutex};
        async_decode->copies = std::move(copies);
        async_decode->failed = failed;
        async_decode->complete = true;
    };
    texture_decode_worker.QueueWork(std::move(func));
}

#ifdef __OPENORBIS__
/// 0.5.0 tex-astc-chunked (default on since the 0.5.0 A/B: TotK 11 parts, no 169 MB malloc, same
/// fps, textures correct; off: flag file /data/switch-emu/tex-astc-whole; agent W): an ASTC
/// array texture whose converted size is 32 MiB or more is decoded and uploaded in layer ranges
/// of ~16 MiB converted each, instead of one host buffer (and one staging buffer) of the whole
/// converted size. TotK's 1024x1024 x 121-layer x 11-level ASTC array converts to 165208 KiB of
/// BC3: a 169173488-byte malloc (a direct memory mapping of its own) plus a ~162 MiB staging
/// buffer, every time it is (re)loaded. The unswizzled ASTC input (~41 MiB) stays one buffer,
/// shared by the parts. Same texels: each part converts its layers of every level, as
/// ConvertImage does slice by slice, and uploads them to those layers. The image stays
/// IsDecoding until its last part is uploaded. Returns false to take the whole-image path.
template <class P>
bool TextureCache<P>::QueueAsyncDecodeChunked(Image& image, ImageId image_id) {
    static const bool enabled = [] {
        const bool on = !PS4Mem::Flag("tex-astc-whole"); // the old opt-in file tex-astc-chunked is ignored
        PS4Mem::Trace("texture cache: 0.5.0 tex-astc-chunked %s (ASTC arrays converting to 32 MiB or more are "
                      "decoded and uploaded ~16 MiB of layers at a time)",
                      on ? "on (default; off: tex-astc-whole)" : "off (tex-astc-whole)");
        return on;
    }();
    static constexpr size_t MIN_BYTES = 32_MiB;
    static constexpr size_t PART_BYTES = 16_MiB;
    const u32 layers = static_cast<u32>(image.info.resources.layers);
    const size_t out_size = MapSizeBytes(image);
    if (!enabled || !IsPixelFormatASTC(image.info.format) || image.info.type != ImageType::e2D ||
        layers < 2 || out_size < MIN_BYTES) {
        return false;
    }
    auto input = std::make_shared<std::vector<u8>>(image.unswizzled_size_bytes, 0);
    Tegra::Memory::GpuGuestMemory<u8, Tegra::Memory::GuestMemoryFlags::UnsafeRead> swizzle_data(
        *gpu_memory, image.gpu_addr, image.guest_size_bytes, &swizzle_data_buffer);
    const auto copies = UnswizzleImage(*gpu_memory, image.gpu_addr, image.info, swizzle_data, *input);
    // Converted bytes of one layer of every level, as ConvertImage lays them out.
    const auto recompression = Settings::values.astc_recompression.GetValue();
    const auto converted_layer_bytes = [recompression](const BufferImageCopy& copy) -> size_t {
        const size_t w = copy.image_extent.width, h = copy.image_extent.height, d = copy.image_extent.depth;
        if (recompression == Settings::AstcRecompression::Uncompressed) {
            return w * h * d * 4;
        }
        const size_t aligned = Common::AlignUp(w, 4) * Common::AlignUp(h, 4) * d;
        return recompression == Settings::AstcRecompression::Bc1 ? aligned / 2 : aligned;
    };
    size_t layer_bytes = 0;
    for (const BufferImageCopy& copy : copies) {
        if (copy.image_subresource.base_layer != 0 || static_cast<u32>(copy.image_subresource.num_layers) != layers ||
            copy.image_offset != Offset3D{} || copy.buffer_size % layers != 0) {
            return false; // not the layout this splits; the whole-image path handles it
        }
        layer_bytes += converted_layer_bytes(copy);
    }
    if (layer_bytes == 0) {
        return false;
    }
    const u32 per_part = static_cast<u32>(std::clamp<size_t>(PART_BYTES / layer_bytes, 1, layers));
    const u32 num_parts = (layers + per_part - 1) / per_part;
    auto parts_left = std::make_shared<u32>(num_parts);
    static u32 logged = 0;
    if (logged < 8) {
        ++logged;
        PS4Mem::Trace("texture cache: tex-astc-chunked: ASTC %ux%u x %u layers, %zu levels, %zu MiB converted -> %u "
                      "parts of %u layers (~%zu MiB each)",
                      image.info.size.width, image.info.size.height, layers, copies.size(), out_size >> 20,
                      num_parts, per_part, (layer_bytes * per_part) >> 20);
    }
    for (u32 first = 0; first < layers; first += per_part) {
        const u32 count = (std::min)(per_part, layers - first);
        boost::container::small_vector<BufferImageCopy, 16> part_copies;
        size_t part_out = 0;
        for (const BufferImageCopy& copy : copies) {
            BufferImageCopy part = copy;
            const size_t input_layer = copy.buffer_size / layers;
            part.buffer_offset = copy.buffer_offset + input_layer * first;
            part.buffer_size = input_layer * count;
            part.image_subresource.num_layers = static_cast<s32>(count);
            part_copies.push_back(part);
            part_out += converted_layer_bytes(copy) * count;
        }
        auto decode = std::make_unique<AsyncDecodeContext>();
        auto* const decode_ptr = decode.get();
        decode->image_id = image_id;
        decode->parts_left = parts_left;
        decode->queued_bytes = part_out + (first == 0 ? input->size() : 0);
        async_decode_bytes += decode->queued_bytes;
        async_decodes.push_back(std::move(decode));
        auto func = [part_out, first, info = image.info, input, copies = std::move(part_copies),
                     async_decode = decode_ptr]() mutable {
            bool failed = !async_decode->decoded_data.try_resize_destructive(part_out);
            if (!failed) {
                try {
                    // ConvertImage wants base_layer 0; the input offsets already point at `first`.
                    std::span copies_span{copies.data(), copies.size()};
                    ConvertImage(*input, info, async_decode->decoded_data, copies_span);
                    for (BufferImageCopy& copy : copies) {
                        copy.image_subresource.base_layer = static_cast<s32>(first);
                    }
                } catch (const std::bad_alloc&) {
                    failed = true;
                }
            }
            std::unique_lock lock{async_decode->mutex};
            async_decode->copies = std::move(copies);
            async_decode->failed = failed;
            async_decode->complete = true;
        };
        texture_decode_worker.QueueWork(std::move(func));
    }
    return true;
}
#endif

#ifdef __OPENORBIS__
/// 1.1.0 staging-split (texture_cache/ps4_staging_split.h, agent BH). Vulkan runtime only (the
/// GL runtime has no TransitionImageLayout / PS4TryUploadStagingBuffer; it is not built for PS4).
template <typename R, typename I>
concept PS4SplitRuntime = requires(R& r, I& image, size_t n, decltype(r.UploadStagingBuffer(n))& out) {
    { r.PS4TryUploadStagingBuffer(n, out) } -> std::convertible_to<bool>;
    r.TransitionImageLayout(image);
};

template <class P>
size_t TextureCache<P>::PS4UploadRequestBytes(const Image& image) const {
    const size_t bytes = MapSizeBytes(image);
    if (PS4Mem::GetFlags().staging_split && bytes > PS4Split::kChunkBytes &&
        False(image.flags & ImageFlagBits::AcceleratedUpload) && image.info.num_samples <= 1 &&
        False(image.flags & ImageFlagBits::Rescaled)) {
        return PS4Split::kChunkBytes; // usually: a layout it can't cut falls back to the whole size
    }
    return bytes;
}

template <class P>
int TextureCache<P>::PS4SplitUpload(Image& image, bool try_oom, size_t& failed_bytes) {
    if constexpr (!PS4SplitRuntime<Runtime, Image>) {
        return 0;
    } else {
        auto& stats = PS4Mem::staging_split;
        const size_t total = MapSizeBytes(image);
        if (!PS4Mem::GetFlags().staging_split || total <= PS4Split::kChunkBytes ||
            True(image.flags & ImageFlagBits::AcceleratedUpload) || image.info.num_samples > 1 ||
            True(image.flags & ImageFlagBits::Rescaled)) {
            return 0;
        }
        const bool converted = True(image.flags & ImageFlagBits::Converted);
        const ImageInfo& info = image.info;
        std::vector<PS4Split::Source> unswizzled;
        std::vector<PS4Split::Source> converted_sources;
        boost::container::small_vector<BufferImageCopy, 16> input_copies;
        if (!PS4UnswizzleSources(info, unswizzled) || (converted && info.type == ImageType::Linear)) {
            stats.fallback.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        if (converted) {
            for (const PS4Split::Source& source : unswizzled) {
                input_copies.push_back(source.copy);
            }
            if (!PS4ConvertedSources(info, std::span<const BufferImageCopy>(input_copies.data(), input_copies.size()),
                                     converted_sources)) {
                stats.fallback.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
        }
        const std::vector<PS4Split::Source>& sources = converted ? converted_sources : unswizzled;
        const PS4Split::Plan plan = PS4Split::MakePlan(sources);
        if (!plan.ok || plan.chunks.size() < 2) {
            stats.fallback.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        static int traced = 0;
        if (traced < 8) {
            ++traced;
            PS4Mem::Trace("gpumem: 1.1.0 staging-split: texture upload of %zu KiB (format %u, %ux%ux%u, %d layers, %d "
                          "levels%s) in %zu chunks of at most %zu KiB (%zu pieces, %zu over the limit)",
                          total >> 10, unsigned(info.format), info.size.width, info.size.height, info.size.depth,
                          int(info.resources.layers), int(info.resources.levels), converted ? ", converted" : "",
                          plan.chunks.size(), plan.largest >> 10, plan.pieces.size(), plan.oversize);
        }
        // Same reads as UploadImageContents (guest data, then for converted images the unswizzled
        // copy in host memory), then each chunk is filled and recorded in order.
        upload_stats.texture_count.fetch_add(1, std::memory_order_relaxed);
        upload_stats.texture_cpu_bytes.fetch_add(image.guest_size_bytes, std::memory_order_relaxed);
        std::optional<Tegra::Memory::GpuGuestMemory<u8, Tegra::Memory::GuestMemoryFlags::UnsafeRead>> swizzle_data;
        std::span<const u8> input;
        if (info.type != ImageType::Linear) {
            swizzle_data.emplace(*gpu_memory, image.gpu_addr, image.guest_size_bytes, &swizzle_data_buffer);
            input = std::span<const u8>(swizzle_data->data(), swizzle_data->size());
        }
        if (converted) {
            upload_stats.texture_converted_bytes.fetch_add(image.guest_size_bytes, std::memory_order_relaxed);
            unswizzle_data_buffer.resize_destructive(image.unswizzled_size_bytes);
            (void)UnswizzleImage(*gpu_memory, image.gpu_addr, info, input, unswizzle_data_buffer);
        }
        // Only for a converted level whose single layer is over the limit: that layer converted
        // once into host memory, then copied out by rows.
        std::vector<u8> layer_scratch;
        u32 scratch_source = ~0u;
        s32 scratch_layer = -1;
        // Several chunks touch different subresources: make the whole image's layout valid first,
        // so every chunk's copy starts from GENERAL (not UNDEFINED, which may drop earlier chunks).
        runtime.TransitionImageLayout(image);
        for (const PS4Split::Chunk& chunk : plan.chunks) {
            decltype(runtime.UploadStagingBuffer(chunk.bytes)) staging{};
            if (try_oom) {
                if (!runtime.PS4TryUploadStagingBuffer(chunk.bytes, staging)) {
                    failed_bytes = chunk.bytes;
                    return 2;
                }
            } else {
                staging = runtime.UploadStagingBuffer(chunk.bytes);
            }
            stats.chunks.fetch_add(1, std::memory_order_relaxed);
            stats.split_bytes.fetch_add(chunk.bytes, std::memory_order_relaxed);
            boost::container::small_vector<BufferImageCopy, 16> copies;
            for (size_t i = chunk.first_piece; i < chunk.first_piece + chunk.num_pieces; ++i) {
                const PS4Split::Piece& piece = plan.pieces[i];
                const std::span<u8> out = staging.mapped_span.subspan(piece.chunk_offset, piece.bytes);
                if (!converted) {
                    PS4UnswizzlePiece(*gpu_memory, image.gpu_addr, info, input, sources[piece.source], piece, out);
                } else if (piece.part_count == 0) {
                    PS4ConvertLayers(unswizzle_data_buffer, info,
                                     std::span<const BufferImageCopy>(input_copies.data(), input_copies.size()),
                                     piece.source, piece.layer_first, piece.layer_count, out);
                } else {
                    const PS4Split::Source& source = sources[piece.source];
                    if (scratch_source != piece.source || scratch_layer != piece.layer_first) {
                        try {
                            layer_scratch.resize(source.layer_bytes);
                        } catch (const std::bad_alloc&) {
                            if (!try_oom) {
                                throw;
                            }
                            failed_bytes = source.layer_bytes;
                            return 2;
                        }
                        PS4ConvertLayers(unswizzle_data_buffer, info,
                                         std::span<const BufferImageCopy>(input_copies.data(), input_copies.size()),
                                         piece.source, piece.layer_first, 1, layer_scratch);
                        scratch_source = piece.source;
                        scratch_layer = piece.layer_first;
                    }
                    const size_t layer_start =
                        source.copy.buffer_offset + size_t(piece.layer_first) * source.layer_bytes;
                    std::memcpy(out.data(), layer_scratch.data() + (piece.src_offset - layer_start), piece.bytes);
                }
                copies.push_back(piece.copy);
            }
            image.UploadMemory(staging, FixSmallVectorADL(copies));
        }
        stats.image_uploads.fetch_add(1, std::memory_order_relaxed);
        stats.oversize.fetch_add(plan.oversize, std::memory_order_relaxed);
        return 1;
    }
}

template <class P>
bool TextureCache<P>::PS4SplitUploadHost(Image& image, std::span<const u8> data,
                                         std::span<const BufferImageCopy> copies) {
    if constexpr (!PS4SplitRuntime<Runtime, Image>) {
        return false;
    } else {
        if (!PS4Mem::GetFlags().staging_split || data.size() <= PS4Split::kChunkBytes ||
            image.info.num_samples > 1 || True(image.flags & ImageFlagBits::Rescaled)) {
            return false;
        }
        // The decoded layout is ConvertImage's: its sources follow from the unswizzled copies. The
        // given copies (a tex-astc-chunked part: some layers, base_layer set) must match them.
        std::vector<PS4Split::Source> unswizzled;
        std::vector<PS4Split::Source> sources;
        if (!PS4UnswizzleSources(image.info, unswizzled) || copies.empty()) {
            PS4Mem::staging_split.fallback.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        boost::container::small_vector<BufferImageCopy, 16> input_copies;
        for (const BufferImageCopy& copy : copies) {
            const s32 level = copy.image_subresource.base_level;
            if (level < 0 || size_t(level) >= unswizzled.size()) {
                return false;
            }
            BufferImageCopy in = unswizzled[size_t(level)].copy;
            in.image_subresource.num_layers = copy.image_subresource.num_layers;
            in.buffer_size = unswizzled[size_t(level)].layer_bytes * size_t(copy.image_subresource.num_layers);
            input_copies.push_back(in);
        }
        if (!PS4ConvertedSources(image.info, std::span<const BufferImageCopy>(input_copies.data(), input_copies.size()),
                                 sources) || sources.size() != copies.size()) {
            PS4Mem::staging_split.fallback.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        size_t end = 0;
        for (size_t i = 0; i < sources.size(); ++i) {
            const BufferImageCopy& given = copies[i];
            PS4Split::Source& source = sources[i];
            if (given.buffer_offset != source.copy.buffer_offset || given.buffer_row_length != source.copy.buffer_row_length ||
                given.buffer_image_height != source.copy.buffer_image_height || given.image_extent != source.copy.image_extent ||
                given.image_offset != source.copy.image_offset) {
                PS4Mem::staging_split.fallback.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            source.copy.image_subresource.base_layer = given.image_subresource.base_layer;
            end = (std::max)(end, size_t(source.copy.buffer_offset + source.layer_bytes * size_t(given.image_subresource.num_layers)));
        }
        if (end > data.size()) {
            PS4Mem::staging_split.fallback.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const PS4Split::Plan plan = PS4Split::MakePlan(sources);
        if (!plan.ok || plan.chunks.size() < 2) {
            return false;
        }
        runtime.TransitionImageLayout(image);
        for (const PS4Split::Chunk& chunk : plan.chunks) {
            auto staging = runtime.UploadStagingBuffer(chunk.bytes);
            PS4Mem::staging_split.chunks.fetch_add(1, std::memory_order_relaxed);
            PS4Mem::staging_split.split_bytes.fetch_add(chunk.bytes, std::memory_order_relaxed);
            boost::container::small_vector<BufferImageCopy, 16> chunk_copies;
            for (size_t i = chunk.first_piece; i < chunk.first_piece + chunk.num_pieces; ++i) {
                const PS4Split::Piece& piece = plan.pieces[i];
                std::memcpy(staging.mapped_span.data() + piece.chunk_offset, data.data() + piece.src_offset, piece.bytes);
                chunk_copies.push_back(piece.copy);
            }
            image.UploadMemory(staging, FixSmallVectorADL(chunk_copies));
        }
        PS4Mem::staging_split.image_uploads.fetch_add(1, std::memory_order_relaxed);
        PS4Mem::staging_split.oversize.fetch_add(plan.oversize, std::memory_order_relaxed);
        return true;
    }
}

template <class P>
bool TextureCache<P>::PS4SplitDownload(Image& image) {
    if constexpr (!PS4SplitRuntime<Runtime, Image>) {
        return false;
    } else {
        if (!PS4Mem::GetFlags().staging_split || image.unswizzled_size_bytes <= PS4Split::kChunkBytes ||
            image.info.num_samples > 1 || True(image.flags & ImageFlagBits::Rescaled)) {
            return false;
        }
        std::vector<PS4Split::Source> sources;
        if (!PS4DownloadSources(image.info, sources)) {
            PS4Mem::staging_split.fallback.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const PS4Split::Plan plan = PS4Split::MakePlan(sources);
        if (!plan.ok || plan.chunks.size() < 2) {
            PS4Mem::staging_split.fallback.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // Every chunk is recorded, one wait for the GPU, then each piece goes to guest memory.
        boost::container::small_vector<decltype(runtime.DownloadStagingBuffer(0)), 16> maps;
        for (const PS4Split::Chunk& chunk : plan.chunks) {
            maps.push_back(runtime.DownloadStagingBuffer(chunk.bytes));
            PS4Mem::staging_split.chunks.fetch_add(1, std::memory_order_relaxed);
            PS4Mem::staging_split.split_bytes.fetch_add(chunk.bytes, std::memory_order_relaxed);
            boost::container::small_vector<BufferImageCopy, 16> copies;
            for (size_t i = chunk.first_piece; i < chunk.first_piece + chunk.num_pieces; ++i) {
                copies.push_back(plan.pieces[i].copy);
            }
            image.DownloadMemory(maps.back(), FixSmallVectorADL(copies));
        }
        runtime.Finish();
        for (size_t c = 0; c < plan.chunks.size(); ++c) {
            const PS4Split::Chunk& chunk = plan.chunks[c];
            const std::span<const u8> mapped = maps[c].mapped_span;
            for (size_t i = chunk.first_piece; i < chunk.first_piece + chunk.num_pieces; ++i) {
                const PS4Split::Piece& piece = plan.pieces[i];
                PS4SwizzlePiece(*gpu_memory, image.gpu_addr, image.info, sources[piece.source], piece,
                                mapped.subspan(piece.chunk_offset, piece.bytes), swizzle_data_buffer);
            }
        }
        static int traced = 0;
        if (traced < 8) {
            ++traced;
            PS4Mem::Trace("gpumem: 1.1.0 staging-split: texture download of %u KiB (format %u, %ux%u, %d layers, %d "
                          "levels) in %zu chunks of at most %zu KiB",
                          image.unswizzled_size_bytes >> 10, unsigned(image.info.format), image.info.size.width,
                          image.info.size.height, int(image.info.resources.layers), int(image.info.resources.levels),
                          plan.chunks.size(), plan.largest >> 10);
        }
        PS4Mem::staging_split.image_downloads.fetch_add(1, std::memory_order_relaxed);
        PS4Mem::staging_split.oversize.fetch_add(plan.oversize, std::memory_order_relaxed);
        return true;
    }
}
#endif

template <class P>
void TextureCache<P>::QueueAsyncUnswizzle(Image& image, ImageId image_id) {
    if (True(image.flags & ImageFlagBits::IsDecoding)) {
        return;
    }

    image.flags |= ImageFlagBits::IsDecoding;

    unswizzle_queue.push_back({
        .image_id = image_id,
        .info = image.info
    });
}

template <class P>
void TextureCache<P>::TickAsyncDecode() {
    bool has_uploads{};
    auto i = async_decodes.begin();
    while (i != async_decodes.end()) {
        auto* async_decode = i->get();
        std::unique_lock lock{async_decode->mutex};
        if (!async_decode->complete) {
            ++i;
            continue;
        }
        async_decode_bytes -= async_decode->queued_bytes;
        if (async_decode->cancelled || async_decode->failed) {
            // Deleted image (its slot may already hold another image), or out of memory.
            if (async_decode->failed && !async_decode->cancelled) {
                LOG_ERROR(HW_GPU, "Asynchronous texture decode out of memory, image left blank");
                if (!async_decode->parts_left || --*async_decode->parts_left == 0) {
                    slot_images[async_decode->image_id].flags &= ~ImageFlagBits::IsDecoding;
                }
            }
            lock.unlock();
            i = async_decodes.erase(i);
            continue;
        }
        Image& image = slot_images[async_decode->image_id];
#ifdef __OPENORBIS__
        // 1.1.0 staging-split: decoded data over 8 MiB goes up in chunks of at most 8 MiB.
        if (PS4SplitUploadHost(image,
                               std::span<const u8>(async_decode->decoded_data.data(), async_decode->decoded_data.size()),
                               std::span<const BufferImageCopy>(async_decode->copies.data(), async_decode->copies.size()))) {
            if (!async_decode->parts_left || --*async_decode->parts_left == 0) {
                image.flags &= ~ImageFlagBits::IsDecoding;
            }
            has_uploads = true;
            i = async_decodes.erase(i);
            continue;
        }
#endif
        // A part (tex-astc-chunked) needs a staging buffer of its own size only.
        auto staging = runtime.UploadStagingBuffer(async_decode->parts_left ? async_decode->decoded_data.size()
                                                                            : MapSizeBytes(image));
        std::memcpy(staging.mapped_span.data(), async_decode->decoded_data.data(),
                    async_decode->decoded_data.size());
        image.UploadMemory(staging, FixSmallVectorADL(async_decode->copies));
        if (!async_decode->parts_left || --*async_decode->parts_left == 0) {
            image.flags &= ~ImageFlagBits::IsDecoding;
        }
        has_uploads = true;
        i = async_decodes.erase(i);
    }
    if (has_uploads) {
        runtime.InsertUploadMemoryBarrier();
    }
}

template <class P>
void TextureCache<P>::TickAsyncUnswizzle() {
    if (unswizzle_queue.empty()) {
        return;
    }

    if(current_unswizzle_frame > 0) {
        current_unswizzle_frame--;
        return;
    }

    PendingUnswizzle& task = unswizzle_queue.front();
    Image& image = slot_images[task.image_id];

    if (!task.initialized) {
        task.total_size = MapSizeBytes(image);
        task.staging_buffer = runtime.UploadStagingBuffer(task.total_size, true);

        const auto& info = image.info;
        const u32 bytes_per_block = BytesPerBlock(info.format);
        const u32 width_blocks = Common::DivCeil(info.size.width, 4u);
        const u32 height_blocks = Common::DivCeil(info.size.height, 4u);

        const u32 stride = width_blocks * bytes_per_block;
        const u32 aligned_height = height_blocks;
        task.bytes_per_slice = static_cast<size_t>(stride) * aligned_height;
        task.last_submitted_offset = 0;
        task.initialized = true;
    }

    // Read data
    if (task.current_offset < task.total_size) {
        const size_t remaining = task.total_size - task.current_offset;

        size_t copy_amount = (std::min)(swizzle_chunk_size, remaining);

        if (remaining > swizzle_chunk_size) {
            copy_amount = (copy_amount / task.bytes_per_slice) * task.bytes_per_slice;
            if (copy_amount == 0) copy_amount = task.bytes_per_slice;
        }

        gpu_memory->ReadBlock(image.gpu_addr + task.current_offset,
                              task.staging_buffer.mapped_span.data() + task.current_offset,
                              copy_amount);
        task.current_offset += copy_amount;
    }

    const bool is_final_batch = task.current_offset >= task.total_size;
    const size_t bytes_ready = task.current_offset - task.last_submitted_offset;
    const u32 complete_slices = static_cast<u32>(bytes_ready / task.bytes_per_slice);

    if (complete_slices >= swizzle_slices_per_batch || (is_final_batch && complete_slices > 0)) {
        const u32 z_start = static_cast<u32>(task.last_submitted_offset / task.bytes_per_slice);
        const u32 slices_to_process = (std::min)(complete_slices, swizzle_slices_per_batch);
        const u32 z_count = (std::min)(slices_to_process, image.info.size.depth - z_start);

        if (z_count > 0) {
            const auto uploads = FullUploadSwizzles(task.info);
            runtime.AccelerateImageUpload(image, task.staging_buffer, FixSmallVectorADL(uploads), z_start, z_count);
            task.last_submitted_offset += (static_cast<size_t>(z_count) * task.bytes_per_slice);
        }
    }

    // Check if complete
    const u32 slices_submitted = static_cast<u32>(task.last_submitted_offset / task.bytes_per_slice);
    const bool all_slices_submitted = slices_submitted >= image.info.size.depth;

    if (is_final_batch && all_slices_submitted) {
        runtime.FreeDeferredStagingBuffer(task.staging_buffer);
        image.flags &= ~ImageFlagBits::IsDecoding;
        unswizzle_queue.pop_front();

        // Wait 4 frames to process the next entry
        current_unswizzle_frame = 4u;
    }
}

template <class P>
bool TextureCache<P>::ScaleUp(Image& image) {
    const bool has_copy = image.HasScaled();
    const bool rescaled = image.ScaleUp();
    if (!has_copy && image.HasScaled()) {
        total_used_memory += GetScaledImageSizeBytes(image);
    }
    if (!rescaled) {
        return false;
    }
    InvalidateScale(image);
    return true;
}

template <class P>
bool TextureCache<P>::ScaleDown(Image& image) {
    const bool rescaled = image.ScaleDown();
    if (!rescaled) {
        return false;
    }
    InvalidateScale(image);
    return true;
}

template <class P>
ImageId TextureCache<P>::InsertImage(const ImageInfo& info, GPUVAddr gpu_addr,
                                     RelaxedOptions options) {
    std::optional<DAddr> cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    if (!cpu_addr) {
        const auto size = CalculateGuestSizeInBytes(info);
        cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr, size);
        if (!cpu_addr) {
            const DAddr fake_addr = ~(1ULL << 40ULL) + virtual_invalid_space;
            virtual_invalid_space += Common::AlignUp(size, 32);
            cpu_addr = std::optional<DAddr>(fake_addr);
        }
    }
    ASSERT_MSG(cpu_addr, "Tried to insert an image to an invalid gpu_addr={:#x}", gpu_addr);
    const ImageId image_id = JoinImages(info, gpu_addr, *cpu_addr);
    if (!image_id) {
        return ImageId{}; // PS4 1.1.0 tex-oom-skip: a sampled texture skipped for lack of GPU memory
    }
    const Image& image = slot_images[image_id];
    // Using "image.gpu_addr" instead of "gpu_addr" is important because it might be different
    const auto [it, is_new] = image_allocs_table.try_emplace(image.gpu_addr);
    if (is_new) {
        it->second = slot_image_allocs.insert();
    }
    slot_image_allocs[it->second].images.push_back(image_id);
    return image_id;
}

template <class P>
ImageId TextureCache<P>::JoinImages(const ImageInfo& info, GPUVAddr gpu_addr, DAddr cpu_addr) {
    ImageInfo new_info = info;
    const size_t size_bytes = CalculateGuestSizeInBytes(new_info);
#ifdef __OPENORBIS__
    // 1.1.0 tex-oom-skip: a sampled texture that failed recently waits out its backoff (no new try,
    // so no relief stall), before anything below touches the overlapping images.
    const GPUVAddr ps4_request_addr = gpu_addr;
    if (PS4Mem::tex_oom_skip.scope && PS4Mem::GetFlags().tex_oom_skip &&
        PS4Mem::tex_oom_skip.Waiting(ps4_request_addr, u32(info.format), PS4Mem::NowMs())) {
        PS4Mem::tex_oom_skip.skipped = true;
        PS4Mem::tex_oom_skip.skips += 1;
        return ImageId{};
    }
#endif
    const bool broken_views = runtime.HasBrokenTextureViewFormats();
    const bool native_bgr = runtime.HasNativeBgr();
    join_overlap_ids.clear();
    join_overlaps_found.clear();
    join_left_aliased_ids.clear();
    join_right_aliased_ids.clear();
    join_ignore_textures.clear();
    join_bad_overlap_ids.clear();
    join_copies_to_do.clear();
    join_alias_indices.clear();
    const bool this_is_linear = info.type == ImageType::Linear;
    const auto region_check = [&](ImageId overlap_id, ImageBase& overlap) {
        if (True(overlap.flags & ImageFlagBits::Remapped)) {
            join_ignore_textures.insert(overlap_id);
            return;
        }
        const bool overlap_is_linear = overlap.info.type == ImageType::Linear;
        if (this_is_linear != overlap_is_linear) {
            return;
        }
        if (this_is_linear && overlap_is_linear) {
            if (info.pitch == overlap.info.pitch && gpu_addr == overlap.gpu_addr) {
                // Alias linear images with the same pitch
                join_left_aliased_ids.push_back(overlap_id);
            }
            return;
        }
        join_overlaps_found.insert(overlap_id);
        constexpr bool strict_size = true;
        const std::optional<OverlapResult> solution = ResolveOverlap(
            new_info, gpu_addr, cpu_addr, overlap, strict_size, broken_views, native_bgr);
        if (solution) {
            gpu_addr = solution->gpu_addr;
            cpu_addr = solution->cpu_addr;
            new_info.resources = solution->resources;
            join_overlap_ids.push_back(overlap_id);
            join_copies_to_do.emplace_back(JoinCopy{false, overlap_id});
            return;
        }
        constexpr auto options = RelaxedOptions::Size | RelaxedOptions::Format;
        const ImageBase new_image_base(new_info, gpu_addr, cpu_addr);
        if (IsSubresource(new_info, overlap, gpu_addr, options, broken_views, native_bgr)) {
            join_left_aliased_ids.push_back(overlap_id);
            overlap.flags |= ImageFlagBits::Alias;
            join_copies_to_do.emplace_back(JoinCopy{true, overlap_id});
        } else if (IsSubresource(overlap.info, new_image_base, overlap.gpu_addr, options,
                                 broken_views, native_bgr)) {
            join_right_aliased_ids.push_back(overlap_id);
            overlap.flags |= ImageFlagBits::Alias;
            join_copies_to_do.emplace_back(JoinCopy{true, overlap_id});
        } else {
            join_bad_overlap_ids.push_back(overlap_id);
        }
    };
    ForEachImageInRegion(cpu_addr, size_bytes, region_check);
    const auto region_check_gpu = [&](ImageId overlap_id, ImageBase& overlap) {
        if (!join_overlaps_found.contains(overlap_id)) {
            if (True(overlap.flags & ImageFlagBits::Remapped)) {
                join_ignore_textures.insert(overlap_id);
            }
            if (overlap.gpu_addr == gpu_addr && overlap.guest_size_bytes == size_bytes) {
                join_ignore_textures.insert(overlap_id);
            }
        }
    };
    ForEachSparseImageInRegion(channel_state->gpu_memory.GetID(), gpu_addr, size_bytes,
                               region_check_gpu);

    bool can_rescale = info.rescaleable;
    bool any_rescaled = false;
    for (const auto& copy : join_copies_to_do) {
        if (!can_rescale) {
            break;
        }
        Image& sibling = slot_images[copy.id];
        can_rescale &= ImageCanRescale(sibling);
        any_rescaled |= True(sibling.flags & ImageFlagBits::Rescaled);
    }

    can_rescale &= any_rescaled;

    if (can_rescale) {
        for (const auto& copy : join_copies_to_do) {
            Image& sibling = slot_images[copy.id];
            ScaleUp(sibling);
        }
    } else {
        for (const auto& copy : join_copies_to_do) {
            Image& sibling = slot_images[copy.id];
            ScaleDown(sibling);
        }
    }

    const ImageId new_image_id = slot_images.insert(runtime, new_info, gpu_addr, cpu_addr);
#ifdef __OPENORBIS__
    // 1.1.0 tex-oom-skip (texture_cache/ps4_memory.h): the image got no GPU memory, even after
    // gpu-oom-relief (vk_texture_cache.cpp MakeImageOrOom). Nothing has used it yet and none of the
    // overlapping images has been changed beyond flags and scaling, so it can simply be dropped.
    if constexpr (requires { slot_images[new_image_id].PS4AllocFailed(); }) {
        Image& failed = slot_images[new_image_id];
        if (failed.PS4AllocFailed()) {
            auto& skip = PS4Mem::tex_oom_skip;
            const bool sampled = skip.scope;
            const u64 now = PS4Mem::NowMs();
            if (sampled) {
                skip.NoteFailure(ps4_request_addr, u32(info.format), now);
            }
            if (skip.lines < 24) {
                ++skip.lines;
                const PS4Mem::DirectMemoryFreeInfo dfree = PS4Mem::DirectMemoryFreeWalk();
                PS4Mem::Trace("gpumem: 1.1.0 tex-oom-skip: no GPU memory for a %s image at gpu 0x%llx: format %u%s, "
                              "type %u, %ux%ux%u, %d layers, %d levels, %u samples; guest %u KiB, converted %u KiB, "
                              "host ~%u KiB; direct memory free %llu MiB (largest %llu); %s",
                              sampled ? "sampled" : "render target/blit/DMA", (unsigned long long)gpu_addr,
                              unsigned(new_info.format), IsPixelFormatASTC(new_info.format) ? " (ASTC)" : "",
                              unsigned(new_info.type), new_info.size.width, new_info.size.height,
                              new_info.size.depth, int(new_info.resources.layers),
                              int(new_info.resources.levels), unsigned(new_info.num_samples),
                              failed.guest_size_bytes >> 10, failed.converted_size_bytes >> 10,
                              MapSizeBytes(failed) >> 10, (unsigned long long)(dfree.total >> 20),
                              (unsigned long long)(dfree.largest >> 20),
                              sampled ? "skipped: drawn black, tried again later (2-32 s backoff)"
                                      : "not a sampled texture: aborting as before");
            }
            // Drop the object (moved out first: when not sampled, its error is thrown below).
            Image dropped = std::move(failed);
            slot_images.erase(new_image_id);
            for (const ImageId id : join_left_aliased_ids) {
                slot_images[id].CheckAliasState(); // region_check flagged them Alias; no alias was added
            }
            for (const ImageId id : join_right_aliased_ids) {
                slot_images[id].CheckAliasState();
            }
            if (!sampled) {
                // The exception the constructor threw before tex-oom-skip, now outside the noexcept
                // SlotVector::insert. Nothing on the GPU thread catches it: it still aborts, as before.
                dropped.PS4ThrowAllocFailure();
            }
            skip.skipped = true;
            skip.skips += 1;
            return ImageId{};
        }
        if (PS4Mem::tex_oom_skip.scope && PS4Mem::tex_oom_skip.failures != 0) {
            PS4Mem::tex_oom_skip.NoteSuccess(ps4_request_addr, u32(info.format));
        }
    }
#endif
    Image& new_image = slot_images[new_image_id];

    new_image.allocation_tick = frame_tick;

    if (!gpu_memory->IsContinuousRange(new_image.gpu_addr, new_image.guest_size_bytes) &&
        new_info.is_sparse) {
        new_image.flags |= ImageFlagBits::Sparse;
    }

    for (const ImageId overlap_id : join_ignore_textures) {
        Image& overlap = slot_images[overlap_id];
        if (True(overlap.flags & ImageFlagBits::GpuModified)) {
            UNIMPLEMENTED();
        }
        if (True(overlap.flags & ImageFlagBits::Tracked)) {
            UntrackImage(overlap, overlap_id);
        }
        UnregisterImage(overlap_id);
        DeleteImage(overlap_id);
    }

    // TODO: Only upload what we need
    RefreshContents(new_image, new_image_id);

    if (can_rescale) {
        ScaleUp(new_image);
    } else {
        ScaleDown(new_image);
    }

    std::ranges::sort(join_copies_to_do, [this](const JoinCopy& lhs, const JoinCopy& rhs) {
        const ImageBase& lhs_image = slot_images[lhs.id];
        const ImageBase& rhs_image = slot_images[rhs.id];
        return lhs_image.modification_tick < rhs_image.modification_tick;
    });

    ImageBase& new_image_base = new_image;
    for (const ImageId aliased_id : join_right_aliased_ids) {
        ImageBase& aliased = slot_images[aliased_id];
        size_t alias_index = new_image_base.aliased_images.size();
        if (!AddImageAlias(new_image_base, aliased, new_image_id, aliased_id)) {
            continue;
        }
        join_alias_indices.emplace(aliased_id, alias_index);
        new_image.flags |= ImageFlagBits::Alias;
    }
    for (const ImageId aliased_id : join_left_aliased_ids) {
        ImageBase& aliased = slot_images[aliased_id];
        size_t alias_index = new_image_base.aliased_images.size();
        if (!AddImageAlias(aliased, new_image_base, aliased_id, new_image_id)) {
            continue;
        }
        join_alias_indices.emplace(aliased_id, alias_index);
        new_image.flags |= ImageFlagBits::Alias;
    }
    for (const ImageId aliased_id : join_bad_overlap_ids) {
        ImageBase& aliased = slot_images[aliased_id];
        aliased.overlapping_images.push_back(new_image_id);
        new_image.overlapping_images.push_back(aliased_id);
        if (aliased.info.resources.levels == 1 && aliased.info.block.depth == 0 &&
            aliased.overlapping_images.size() > 1) {
            aliased.flags |= ImageFlagBits::BadOverlap;
        }
        if (new_image.info.resources.levels == 1 && new_image.info.block.depth == 0 &&
            new_image.overlapping_images.size() > 1) {
            new_image.flags |= ImageFlagBits::BadOverlap;
        }
    }

    for (const auto& copy_object : join_copies_to_do) {
        Image& overlap = slot_images[copy_object.id];
        if (copy_object.is_alias) {
            if (!overlap.IsSafeGpuCopy()) {
                continue;
            }
            if (overlap.info.num_samples != new_image.info.num_samples) {
                continue;
            }
            const auto alias_pointer = join_alias_indices.find(copy_object.id);
            if (alias_pointer == join_alias_indices.end()) {
                continue;
            }
            const AliasedImage& aliased = new_image.aliased_images[alias_pointer->second];
            CopyImage(new_image_id, aliased.id, aliased.copies);
            new_image.modification_tick = overlap.modification_tick;
            continue;
        }
        if (True(overlap.flags & ImageFlagBits::GpuModified)) {
            new_image.flags |= ImageFlagBits::GpuModified;
            const auto& resolution = Settings::values.resolution_info;
            const SubresourceBase base = new_image.TryFindBase(overlap.gpu_addr).value();
            const u32 up_scale = can_rescale ? resolution.up_scale : 1;
            const u32 down_shift = can_rescale ? resolution.down_shift : 0;
            auto copies = MakeShrinkImageCopies(new_info, overlap.info, base, up_scale, down_shift);
            if (overlap.info.num_samples != new_image.info.num_samples) {
                runtime.CopyImageMSAA(new_image, overlap, FixSmallVectorADL(copies));
            } else {
                runtime.CopyImage(new_image, overlap, FixSmallVectorADL(copies));
            }
            new_image.modification_tick = overlap.modification_tick;
        }
        if (True(overlap.flags & ImageFlagBits::Tracked)) {
            UntrackImage(overlap, copy_object.id);
        }
        UnregisterImage(copy_object.id);
        DeleteImage(copy_object.id);
    }

    RegisterImage(new_image_id);
    return new_image_id;
}

template <class P>
std::optional<typename TextureCache<P>::BlitImages> TextureCache<P>::GetBlitImages(
    const Tegra::Engines::Fermi2D::Surface& dst, const Tegra::Engines::Fermi2D::Surface& src,
    const Tegra::Engines::Fermi2D::Config& copy) {

    constexpr auto FIND_OPTIONS = RelaxedOptions::Samples;
    const GPUVAddr dst_addr = dst.Address();
    const GPUVAddr src_addr = src.Address();
    ImageInfo dst_info(dst);
    ImageInfo src_info(src);
    const bool can_be_depth_blit =
        dst_info.format == src_info.format && copy.filter == Tegra::Engines::Fermi2D::Filter::Point;
    ImageId dst_id;
    ImageId src_id;
    RelaxedOptions try_options = FIND_OPTIONS;
    if (can_be_depth_blit) {
        try_options |= RelaxedOptions::Format;
    }
    do {
        has_deleted_images = false;
        src_id = FindImage(src_info, src_addr, try_options);
        dst_id = FindImage(dst_info, dst_addr, try_options);
        if (!copy.must_accelerate) {
            do {
                if (!src_id && !dst_id) {
                    return std::nullopt;
                }
                if (src_id && True(slot_images[src_id].flags & ImageFlagBits::GpuModified)) {
                    break;
                }
                if (dst_id && True(slot_images[dst_id].flags & ImageFlagBits::GpuModified)) {
                    break;
                }
                return std::nullopt;
            } while (false);
        }
        const ImageBase* const src_image = src_id ? &slot_images[src_id] : nullptr;
        if (src_image && src_image->info.num_samples > 1) {
            RelaxedOptions find_options{FIND_OPTIONS | RelaxedOptions::ForceBrokenViews};
            src_id = FindOrInsertImage(src_info, src_addr, find_options);
            dst_id = FindOrInsertImage(dst_info, dst_addr, find_options);
            if (has_deleted_images) {
                continue;
            }
            break;
        }
        if (can_be_depth_blit) {
            const ImageBase* const dst_image = dst_id ? &slot_images[dst_id] : nullptr;
            DeduceBlitImages(dst_info, src_info, dst_image, src_image);
            if (GetFormatType(dst_info.format) != GetFormatType(src_info.format)) {
                continue;
            }
        }
        if (!src_id) {
            src_id = InsertImage(src_info, src_addr, RelaxedOptions{});
        }
        if (!dst_id) {
            dst_id = InsertImage(dst_info, dst_addr, RelaxedOptions{});
        }
    } while (has_deleted_images);
    const ImageBase& src_image = slot_images[src_id];
    const ImageBase& dst_image = slot_images[dst_id];
    const bool native_bgr = runtime.HasNativeBgr();
    if (GetFormatType(dst_info.format) != GetFormatType(dst_image.info.format) ||
        GetFormatType(src_info.format) != GetFormatType(src_image.info.format) ||
        !VideoCore::Surface::IsViewCompatible(dst_info.format, dst_image.info.format, false,
                                              native_bgr) ||
        !VideoCore::Surface::IsViewCompatible(src_info.format, src_image.info.format, false,
                                              native_bgr)) {
        // Make sure the images match the expected format.
        do {
            has_deleted_images = false;
            src_id = FindOrInsertImage(src_info, src_addr, RelaxedOptions{});
            dst_id = FindOrInsertImage(dst_info, dst_addr, RelaxedOptions{});
        } while (has_deleted_images);
    }
    return {BlitImages{
        .dst_id = dst_id,
        .src_id = src_id,
        .dst_format = dst_info.format,
        .src_format = src_info.format,
    }};
}

template <class P>
ImageId TextureCache<P>::FindDMAImage(const ImageInfo& info, GPUVAddr gpu_addr) {
    std::optional<DAddr> cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    if (!cpu_addr) {
        cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr, CalculateGuestSizeInBytes(info));
        if (!cpu_addr) {
            return ImageId{};
        }
    }
    ImageId image_id{};
    boost::container::small_vector<ImageId, 8> image_ids;
    const auto lambda = [&](ImageId existing_image_id, ImageBase& existing_image) {
        if (True(existing_image.flags & ImageFlagBits::Remapped)) {
            return false;
        }
        if (info.type == ImageType::Linear || existing_image.info.type == ImageType::Linear)
            [[unlikely]] {
            const bool strict_size = True(existing_image.flags & ImageFlagBits::Strong);
            const ImageInfo& existing = existing_image.info;
            if (existing_image.gpu_addr == gpu_addr && existing.type == info.type &&
                existing.pitch == info.pitch &&
                IsPitchLinearSameSize(existing, info, strict_size) &&
                IsViewCompatible(existing.format, info.format, false, true)) {
                image_id = existing_image_id;
                image_ids.push_back(existing_image_id);
                return true;
            }
        } else if (IsSubCopy(info, existing_image, gpu_addr)) {
            image_id = existing_image_id;
            image_ids.push_back(existing_image_id);
            return true;
        }
        return false;
    };
    ForEachImageInRegion(*cpu_addr, CalculateGuestSizeInBytes(info), lambda);
    if (image_ids.size() <= 1) [[likely]] {
        return image_id;
    }
    auto image_ids_compare = [this](ImageId a, ImageId b) {
        auto& image_a = slot_images[a];
        auto& image_b = slot_images[b];
        return image_a.modification_tick < image_b.modification_tick;
    };
    return *std::ranges::max_element(image_ids, image_ids_compare);
}

template <class P>
std::pair<u32, u32> TextureCache<P>::PrepareDmaImage(ImageId dst_id, GPUVAddr base_addr,
                                                     bool mark_as_modified) {
    const auto& image = slot_images[dst_id];
    const auto base = image.TryFindBase(base_addr);
    PrepareImage(dst_id, mark_as_modified, false);
    const auto& new_image = slot_images[dst_id];
    lru_cache.Touch(new_image.lru_index, frame_tick);
    return std::make_pair(base->level, base->layer);
}

template <class P>
SamplerId TextureCache<P>::FindSampler(const TSCEntry& config, bool compute) {
    if (std::ranges::all_of(config.raw, [](u64 value) { return value == 0; })) {
        return NULL_SAMPLER_ID;
    }
    const auto [pair, is_new] = channel_state->samplers.try_emplace(config);
    if (is_new) {
        pair->second = slot_samplers.insert(runtime, config);
    }
    return pair->second;
}

template <class P>
ImageViewId TextureCache<P>::FindColorBuffer(size_t index) {
    const auto& regs = maxwell3d->regs;
    if (index >= regs.rt_control.count) {
        return ImageViewId{};
    }
    const auto& rt = regs.rt[index];
    const GPUVAddr gpu_addr = rt.Address();
    if (gpu_addr == 0) {
        return ImageViewId{};
    }
    if (rt.format == Tegra::RenderTargetFormat::NONE) {
        return ImageViewId{};
    }
    const ImageInfo info(regs.rt[index], regs.anti_alias_samples_mode);
    return FindRenderTargetView(info, gpu_addr);
}

template <class P>
ImageViewId TextureCache<P>::FindDepthBuffer() {
    const auto& regs = maxwell3d->regs;
    if (!regs.zeta_enable) {
        return ImageViewId{};
    }
    const GPUVAddr gpu_addr = regs.zeta.Address();
    if (gpu_addr == 0) {
        return ImageViewId{};
    }
    const ImageInfo info(regs.zeta, regs.zeta_size, regs.anti_alias_samples_mode);
    return FindRenderTargetView(info, gpu_addr);
}

template <class P>
ImageViewId TextureCache<P>::FindRenderTargetView(const ImageInfo& info, GPUVAddr gpu_addr) {
    ImageId image_id{};
    bool delete_state = has_deleted_images;
    do {
        has_deleted_images = false;
        image_id = FindOrInsertImage(info, gpu_addr);
        delete_state |= has_deleted_images;
    } while (has_deleted_images);
    has_deleted_images = delete_state;
    if (!image_id) {
        return NULL_IMAGE_VIEW_ID;
    }
    Image& image = slot_images[image_id];
    const ImageViewType view_type = RenderTargetImageViewType(info);
    SubresourceBase base;
    if (image.info.type == ImageType::Linear) {
        base = SubresourceBase{.level = 0, .layer = 0};
    } else {
        base = image.TryFindBase(gpu_addr).value();
    }
    const s32 layers = image.info.type == ImageType::e3D ? info.size.depth : info.resources.layers;
    const SubresourceRange range{
        .base = base,
        .extent = {.levels = 1, .layers = layers},
    };
    return FindOrEmplaceImageView(image_id, ImageViewInfo(view_type, info.format, range));
}

template <class P>
template <typename Func>
void TextureCache<P>::ForEachImageInRegion(DAddr cpu_addr, size_t size, Func&& func) {
    using FuncReturn = typename std::invoke_result<Func, ImageId, Image&>::type;
    constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
    boost::container::small_vector<ImageId, 32> images;
    boost::container::small_vector<ImageMapId, 32> maps;
    ForEachCPUPage(cpu_addr, size, [this, &images, &maps, cpu_addr, size, func](u64 page) {
        const auto it = page_table.find(page);
        if (it == page_table.end()) {
            if constexpr (BOOL_BREAK) {
                return false;
            } else {
                return;
            }
        }
        for (const ImageMapId map_id : it->second) {
            ImageMapView& map = slot_map_views[map_id];
            if (map.picked) {
                continue;
            }
            if (!map.Overlaps(cpu_addr, size)) {
                continue;
            }
            map.picked = true;
            maps.push_back(map_id);
            Image& image = slot_images[map.image_id];
            if (True(image.flags & ImageFlagBits::Picked)) {
                continue;
            }
            image.flags |= ImageFlagBits::Picked;
            images.push_back(map.image_id);
            if constexpr (BOOL_BREAK) {
                if (func(map.image_id, image)) {
                    return true;
                }
            } else {
                func(map.image_id, image);
            }
        }
        if constexpr (BOOL_BREAK) {
            return false;
        }
    });
    for (const ImageId image_id : images) {
        slot_images[image_id].flags &= ~ImageFlagBits::Picked;
    }
    for (const ImageMapId map_id : maps) {
        slot_map_views[map_id].picked = false;
    }
}

template <class P>
template <typename Func>
void TextureCache<P>::ForEachImageInRegionGPU(size_t as_id, GPUVAddr gpu_addr, size_t size,
                                              Func&& func) {
    using FuncReturn = typename std::invoke_result<Func, ImageId, Image&>::type;
    constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
    boost::container::small_vector<ImageId, 8> images;
    auto storage_id = getStorageID(as_id);
    if (!storage_id) {
        return;
    }
    auto& gpu_page_table = gpu_page_table_storage[*storage_id * 2];
    ForEachGPUPage(gpu_addr, size,
                   [this, &gpu_page_table, &images, gpu_addr, size, func](u64 page) {
                       const auto it = gpu_page_table.find(page);
                       if (it == gpu_page_table.end()) {
                           if constexpr (BOOL_BREAK) {
                               return false;
                           } else {
                               return;
                           }
                       }
                       for (const ImageId image_id : it->second) {
                           Image& image = slot_images[image_id];
                           if (True(image.flags & ImageFlagBits::Picked)) {
                               continue;
                           }
                           if (!image.OverlapsGPU(gpu_addr, size)) {
                               continue;
                           }
                           image.flags |= ImageFlagBits::Picked;
                           images.push_back(image_id);
                           if constexpr (BOOL_BREAK) {
                               if (func(image_id, image)) {
                                   return true;
                               }
                           } else {
                               func(image_id, image);
                           }
                       }
                       if constexpr (BOOL_BREAK) {
                           return false;
                       }
                   });
    for (const ImageId image_id : images) {
        slot_images[image_id].flags &= ~ImageFlagBits::Picked;
    }
}

template <class P>
template <typename Func>
void TextureCache<P>::ForEachSparseImageInRegion(size_t as_id, GPUVAddr gpu_addr, size_t size,
                                                 Func&& func) {
    using FuncReturn = typename std::invoke_result<Func, ImageId, Image&>::type;
    constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
    boost::container::small_vector<ImageId, 8> images;
    auto storage_id = getStorageID(as_id);
    if (!storage_id) {
        return;
    }
    auto& sparse_page_table = gpu_page_table_storage[*storage_id * 2 + 1];
    ForEachGPUPage(gpu_addr, size,
                   [this, &sparse_page_table, &images, gpu_addr, size, func](u64 page) {
                       const auto it = sparse_page_table.find(page);
                       if (it == sparse_page_table.end()) {
                           if constexpr (BOOL_BREAK) {
                               return false;
                           } else {
                               return;
                           }
                       }
                       for (const ImageId image_id : it->second) {
                           Image& image = slot_images[image_id];
                           if (True(image.flags & ImageFlagBits::Picked)) {
                               continue;
                           }
                           if (!image.OverlapsGPU(gpu_addr, size)) {
                               continue;
                           }
                           image.flags |= ImageFlagBits::Picked;
                           images.push_back(image_id);
                           if constexpr (BOOL_BREAK) {
                               if (func(image_id, image)) {
                                   return true;
                               }
                           } else {
                               func(image_id, image);
                           }
                       }
                       if constexpr (BOOL_BREAK) {
                           return false;
                       }
                   });
    for (const ImageId image_id : images) {
        slot_images[image_id].flags &= ~ImageFlagBits::Picked;
    }
}

template <class P>
template <typename Func>
void TextureCache<P>::ForEachSparseSegment(ImageBase& image, Func&& func) {
    using FuncReturn = typename std::invoke_result<Func, GPUVAddr, DAddr, size_t>::type;
    constexpr bool RETURNS_BOOL = std::is_same_v<FuncReturn, bool>;
    const auto segments = gpu_memory->GetSubmappedRange(image.gpu_addr, image.guest_size_bytes);
    for (const auto& [gpu_addr, size] : segments) {
        std::optional<DAddr> cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
        ASSERT(cpu_addr);
        if constexpr (RETURNS_BOOL) {
            if (func(gpu_addr, *cpu_addr, size)) {
                break;
            }
        } else {
            func(gpu_addr, *cpu_addr, size);
        }
    }
}

template <class P>
ImageViewId TextureCache<P>::FindOrEmplaceImageView(ImageId image_id, const ImageViewInfo& info) {
    Image& image = slot_images[image_id];
    if (const ImageViewId image_view_id = image.FindView(info); image_view_id) {
        return image_view_id;
    }
    const ImageViewId image_view_id = slot_image_views.insert(runtime, info, image_id, image, slot_images);
    image.InsertView(info, image_view_id);
    return image_view_id;
}

template <class P>
void TextureCache<P>::RegisterImage(ImageId image_id) {
    ImageBase& image = slot_images[image_id];
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered),
               "Trying to register an already registered image");
    image.flags |= ImageFlagBits::Registered;
    u64 tentative_size = (std::max)(image.guest_size_bytes, image.unswizzled_size_bytes);
    if ((IsPixelFormatASTC(image.info.format) &&
         True(image.flags & ImageFlagBits::AcceleratedUpload)) ||
        True(image.flags & ImageFlagBits::Converted)) {
        tentative_size = TranscodedAstcSize(tentative_size, image.info.format);
    }
    total_used_memory += Common::AlignUp(tentative_size, 1024);
    {
        // PS4 memory report (texture_cache/ps4_memory.h): the cache's own estimate, and every
        // image of 64 MiB or more (TotK's loading screen: one of ~645 MiB, decoded ASTC).
        auto& c = PS4Mem::counters;
        const u64 bytes = Common::AlignUp(tentative_size, 1024);
        c.tex_bytes += bytes;
        c.tex_count += 1;
        u64 largest = c.tex_largest.load(std::memory_order_relaxed);
        while (bytes > largest && !c.tex_largest.compare_exchange_weak(largest, bytes)) {
        }
        const u64 host_bytes = (std::max<u64>)(bytes, MapSizeBytes(image));
        if (host_bytes >= 64_MiB) {
            static int logged = 0;
            if (logged < 32) {
                ++logged;
                PS4Mem::Trace("gpumem: big image at gpu 0x%llx: ~%llu MiB on the host (guest %u KiB, unswizzled %u "
                              "KiB, converted %u KiB), format %u%s, type %u, %ux%ux%u, %d layers, %d levels, "
                              "%u samples, flags 0x%x",
                              (unsigned long long)image.gpu_addr, (unsigned long long)(host_bytes >> 20),
                              image.guest_size_bytes >> 10, image.unswizzled_size_bytes >> 10,
                              image.converted_size_bytes >> 10, unsigned(image.info.format),
                              IsPixelFormatASTC(image.info.format) ? " (ASTC)" : "", unsigned(image.info.type),
                              image.info.size.width, image.info.size.height, image.info.size.depth,
                              int(image.info.resources.layers), int(image.info.resources.levels),
                              unsigned(image.info.num_samples), unsigned(image.flags));
            }
        }
    }
#ifdef __OPENORBIS__
    if (PS4Mem::GetFlags().guard2) {
        PS4Mem::guard2.NoteRegistered(image.gpu_addr, PS4Mem::NowMs()); // a victim coming back?
    }
#endif
    image.lru_index = lru_cache.Insert(image_id, frame_tick);

    ForEachGPUPage(image.gpu_addr, image.guest_size_bytes, [this, image_id](u64 page) {
        (*channel_state->gpu_page_table)[page].push_back(image_id);
    });
    if (False(image.flags & ImageFlagBits::Sparse)) {
        auto map_id =
            slot_map_views.insert(image.gpu_addr, image.cpu_addr, image.guest_size_bytes, image_id);
        ForEachCPUPage(image.cpu_addr, image.guest_size_bytes,
                       [this, map_id](u64 page) { page_table[page].push_back(map_id); });
        image.map_view_id = map_id;
        return;
    }
    boost::container::small_vector<ImageViewId, 16> sparse_maps;
    ForEachSparseSegment(
        image, [this, image_id, &sparse_maps](GPUVAddr gpu_addr, DAddr cpu_addr, size_t size) {
            auto map_id = slot_map_views.insert(gpu_addr, cpu_addr, size, image_id);
            ForEachCPUPage(cpu_addr, size,
                           [this, map_id](u64 page) { page_table[page].push_back(map_id); });
            sparse_maps.push_back(map_id);
        });
    sparse_views.emplace(image_id, std::move(sparse_maps));
    ForEachGPUPage(image.gpu_addr, image.guest_size_bytes, [this, image_id](u64 page) {
        (*channel_state->sparse_page_table)[page].push_back(image_id);
    });
}

template <class P>
void TextureCache<P>::UnregisterImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(True(image.flags & ImageFlagBits::Registered),
               "Trying to unregister an already registered image");
    image.flags &= ~ImageFlagBits::Registered;
    image.flags &= ~ImageFlagBits::BadOverlap;
    lru_cache.Free(image.lru_index);
    const auto& clear_page_table =
        [image_id](u64 page, ::Common::unordered_map<u64, std::vector<ImageId>, Common::IdentityHash<u64>>& selected_page_table) {
            const auto page_it = selected_page_table.find(page);
            if (page_it == selected_page_table.end()) {
                ASSERT_MSG(false, "Unregistering unregistered page={:#x}", page << YUZU_PAGEBITS);
                return;
            }
            std::vector<ImageId>& image_ids = page_it->second;
            const auto vector_it = std::ranges::find(image_ids, image_id);
            if (vector_it == image_ids.end()) {
                ASSERT_MSG(false, "Unregistering unregistered image in page={:#x}",
                           page << YUZU_PAGEBITS);
                return;
            }
            image_ids.erase(vector_it);
        };
    ForEachGPUPage(image.gpu_addr, image.guest_size_bytes, [this, &clear_page_table](u64 page) {
        clear_page_table(page, (*channel_state->gpu_page_table));
    });
    if (False(image.flags & ImageFlagBits::Sparse)) {
        const auto map_id = image.map_view_id;
        ForEachCPUPage(image.cpu_addr, image.guest_size_bytes, [this, map_id](u64 page) {
            const auto page_it = page_table.find(page);
            if (page_it == page_table.end()) {
                ASSERT_MSG(false, "Unregistering unregistered page={:#x}", page << YUZU_PAGEBITS);
                return;
            }
            std::vector<ImageMapId>& image_map_ids = page_it->second;
            const auto vector_it = std::ranges::find(image_map_ids, map_id);
            if (vector_it == image_map_ids.end()) {
                ASSERT_MSG(false, "Unregistering unregistered image in page={:#x}",
                           page << YUZU_PAGEBITS);
                return;
            }
            image_map_ids.erase(vector_it);
        });
        slot_map_views.erase(map_id);
        return;
    }
    ForEachGPUPage(image.gpu_addr, image.guest_size_bytes, [this, &clear_page_table](u64 page) {
        clear_page_table(page, (*channel_state->sparse_page_table));
    });
    auto it = sparse_views.find(image_id);
    ASSERT(it != sparse_views.end());
    auto& sparse_maps = it->second;
    for (auto& map_view_id : sparse_maps) {
        const auto& map_range = slot_map_views[map_view_id];
        const DAddr cpu_addr = map_range.cpu_addr;
        const std::size_t size = map_range.size;
        ForEachCPUPage(cpu_addr, size, [this, image_id](u64 page) {
            const auto page_it = page_table.find(page);
            if (page_it == page_table.end()) {
                ASSERT_MSG(false, "Unregistering unregistered page={:#x}", page << YUZU_PAGEBITS);
                return;
            }
            std::vector<ImageMapId>& image_map_ids = page_it->second;
            auto vector_it = image_map_ids.begin();
            while (vector_it != image_map_ids.end()) {
                ImageMapView& map = slot_map_views[*vector_it];
                if (map.image_id != image_id) {
                    vector_it++;
                    continue;
                }
                if (!map.picked) {
                    map.picked = true;
                }
                vector_it = image_map_ids.erase(vector_it);
            }
        });
        slot_map_views.erase(map_view_id);
    }
    sparse_views.erase(it);
}

template <class P>
void TextureCache<P>::TrackImage(ImageBase& image, ImageId image_id) {
    ASSERT(False(image.flags & ImageFlagBits::Tracked));
    image.flags |= ImageFlagBits::Tracked;
    if (False(image.flags & ImageFlagBits::Sparse)) {
        if (image.cpu_addr < ~(1ULL << 40)) {
            device_memory.UpdatePagesCachedCount(image.cpu_addr, image.guest_size_bytes, 1);
        }
        return;
    }
    if (True(image.flags & ImageFlagBits::Registered)) {
        auto it = sparse_views.find(image_id);
        ASSERT(it != sparse_views.end());
        auto& sparse_maps = it->second;
        for (auto& map_view_id : sparse_maps) {
            const auto& map = slot_map_views[map_view_id];
            const DAddr cpu_addr = map.cpu_addr;
            const std::size_t size = map.size;
            device_memory.UpdatePagesCachedCount(cpu_addr, size, 1);
        }
        return;
    }
    ForEachSparseSegment(image,
                         [this]([[maybe_unused]] GPUVAddr gpu_addr, DAddr cpu_addr, size_t size) {
                             device_memory.UpdatePagesCachedCount(cpu_addr, size, 1);
                         });
}

template <class P>
void TextureCache<P>::UntrackImage(ImageBase& image, ImageId image_id) {
    ASSERT(True(image.flags & ImageFlagBits::Tracked));
    image.flags &= ~ImageFlagBits::Tracked;
    if (False(image.flags & ImageFlagBits::Sparse)) {
        if (image.cpu_addr < ~(1ULL << 40)) {
            device_memory.UpdatePagesCachedCount(image.cpu_addr, image.guest_size_bytes, -1);
        }
        return;
    }
    ASSERT(True(image.flags & ImageFlagBits::Registered));
    auto it = sparse_views.find(image_id);
    ASSERT(it != sparse_views.end());
    auto& sparse_maps = it->second;
    for (auto& map_view_id : sparse_maps) {
        const auto& map = slot_map_views[map_view_id];
        const DAddr cpu_addr = map.cpu_addr;
        const std::size_t size = map.size;
        device_memory.UpdatePagesCachedCount(cpu_addr, size, -1);
    }
}

template <class P>
void TextureCache<P>::DeleteImage(ImageId image_id, bool immediate_delete) {
    ImageBase& image = slot_images[image_id];
    if (True(image.flags & ImageFlagBits::AsynchronousDecode) &&
        True(image.flags & ImageFlagBits::IsDecoding)) {
        // Its pending decodes must not be uploaded into whatever image takes this slot next.
        for (const auto& decode : async_decodes) {
            if (decode->image_id == image_id) {
                decode->cancelled = true;
            }
        }
    }
    if (image.HasScaled()) {
        total_used_memory -= GetScaledImageSizeBytes(image);
    }
    u64 tentative_size = (std::max)(image.guest_size_bytes, image.unswizzled_size_bytes);
    if ((IsPixelFormatASTC(image.info.format) &&
         True(image.flags & ImageFlagBits::AcceleratedUpload)) ||
        True(image.flags & ImageFlagBits::Converted)) {
        tentative_size = TranscodedAstcSize(tentative_size, image.info.format);
    }
    total_used_memory -= Common::AlignUp(tentative_size, 1024);
    PS4Mem::counters.tex_bytes -= Common::AlignUp(tentative_size, 1024);
    PS4Mem::counters.tex_count -= 1;
    const GPUVAddr gpu_addr = image.gpu_addr;
    const auto alloc_it = image_allocs_table.find(gpu_addr);
    if (alloc_it == image_allocs_table.end()) {
        ASSERT_MSG(false, "Trying to delete an image alloc that does not exist in address {:#x}",
                   gpu_addr);
        return;
    }
    const ImageAllocId alloc_id = alloc_it->second;
    std::vector<ImageId>& alloc_images = slot_image_allocs[alloc_id].images;
    const auto alloc_image_it = std::ranges::find(alloc_images, image_id);
    if (alloc_image_it == alloc_images.end()) {
        ASSERT_MSG(false, "Trying to delete an image that does not exist");
        return;
    }
    ASSERT_MSG(False(image.flags & ImageFlagBits::Tracked), "Image was not untracked");
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered), "Image was not unregistered");

    // Mark render targets as dirty
    auto& dirty = maxwell3d->dirty.flags;
    dirty[Dirty::RenderTargets] = true;
    dirty[Dirty::ZetaBuffer] = true;
    for (size_t rt = 0; rt < NUM_RT; ++rt) {
        dirty[Dirty::ColorBuffer0 + rt] = true;
    }
    const std::span<const ImageViewId> image_view_ids = image.image_view_ids;
    for (const ImageViewId image_view_id : image_view_ids) {
        std::ranges::replace(render_targets.color_buffer_ids, image_view_id, ImageViewId{});
        if (render_targets.depth_buffer_id == image_view_id) {
            render_targets.depth_buffer_id = ImageViewId{};
        }
    }
    RemoveImageViewReferences(image_view_ids);
    RemoveFramebuffers(image_view_ids);

    for (const AliasedImage& alias : image.aliased_images) {
        ImageBase& other_image = slot_images[alias.id];
        [[maybe_unused]] const size_t num_removed_aliases =
            std::erase_if(other_image.aliased_images, [image_id](const AliasedImage& other_alias) {
                return other_alias.id == image_id;
            });
        other_image.CheckAliasState();
        ASSERT_MSG(num_removed_aliases == 1, "Invalid number of removed aliases: {}",
                   num_removed_aliases);
    }
    for (const ImageId overlap_id : image.overlapping_images) {
        ImageBase& other_image = slot_images[overlap_id];
        [[maybe_unused]] const size_t num_removed_overlaps = std::erase_if(
            other_image.overlapping_images,
            [image_id](const ImageId other_overlap_id) { return other_overlap_id == image_id; });
        other_image.CheckBadOverlapState();
        ASSERT_MSG(num_removed_overlaps == 1, "Invalid number of removed overlapps: {}",
                   num_removed_overlaps);
    }
    for (const ImageViewId image_view_id : image_view_ids) {
        if (!immediate_delete) {
            sentenced_image_view.Push(std::move(slot_image_views[image_view_id]));
        }
        slot_image_views.erase(image_view_id);
    }
    if (!immediate_delete) {
        sentenced_images.Push(std::move(slot_images[image_id]));
    }
    slot_images.erase(image_id);

    alloc_images.erase(alloc_image_it);
    if (alloc_images.empty()) {
        image_allocs_table.erase(alloc_it);
    }
    for (size_t c : active_channel_ids) {
        auto& channel_info = channel_storage[c];
        if constexpr (ENABLE_VALIDATION)
            for (auto& e : channel_info.image_view_ids)
                e.second = CORRUPT_ID;
        channel_info.graphics_image_table.Invalidate();
        channel_info.compute_image_table.Invalidate();
    }
    has_deleted_images = true;
}

template <class P>
void TextureCache<P>::RemoveImageViewReferences(std::span<const ImageViewId> removed_views) {
    for (size_t c : active_channel_ids) {
        auto& channel_info = channel_storage[c];
        auto it = channel_info.image_views.begin();
        while (it != channel_info.image_views.end()) {
            const auto found = std::ranges::find(removed_views, it->second);
            if (found != removed_views.end()) {
                it = channel_info.image_views.erase(it);
            } else {
                ++it;
            }
        }
    }
}

template <class P>
void TextureCache<P>::RemoveFramebuffers(std::span<const ImageViewId> removed_views) {
    runtime.FlushDeferredClear();
    auto it = framebuffers.begin();
    while (it != framebuffers.end()) {
        if (it->first.Contains(removed_views)) {
            auto framebuffer_id = it->second;
            ASSERT(framebuffer_id);
            if (framebuffer_id == last_framebuffer_id) {
                last_framebuffer_id = {};
                last_framebuffer_serial = 0;
            }
            sentenced_framebuffers.Push(std::move(slot_framebuffers[framebuffer_id]));
            it = framebuffers.erase(it);
        } else {
            ++it;
        }
    }
}

template <class P>
void TextureCache<P>::MarkModification(ImageBase& image) noexcept {
    image.flags |= ImageFlagBits::GpuModified;
    image.modification_tick = ++modification_tick;
}

template <class P>
void TextureCache<P>::SynchronizeAliases(ImageId image_id) {
    boost::container::small_vector<const AliasedImage*, 8> aliased_images;
    Image& image = slot_images[image_id];
    bool any_rescaled = True(image.flags & ImageFlagBits::Rescaled);
    bool any_modified = True(image.flags & ImageFlagBits::GpuModified);
    u64 most_recent_tick = image.modification_tick;
    for (const AliasedImage& aliased : image.aliased_images) {
        ImageBase& aliased_image = slot_images[aliased.id];
        if (image.modification_tick < aliased_image.modification_tick) {
            most_recent_tick = (std::max)(most_recent_tick, aliased_image.modification_tick);
            aliased_images.push_back(&aliased);
            any_rescaled |= True(aliased_image.flags & ImageFlagBits::Rescaled);
            any_modified |= True(aliased_image.flags & ImageFlagBits::GpuModified);
        }
    }
    if (aliased_images.empty()) {
        return;
    }
    const bool can_rescale = ImageCanRescale(image);
    if (any_rescaled) {
        if (can_rescale) {
            ScaleUp(image);
        } else {
            ScaleDown(image);
        }
    }
    image.modification_tick = most_recent_tick;
    if (any_modified) {
        image.flags |= ImageFlagBits::GpuModified;
    }
    std::ranges::sort(aliased_images, [this](const AliasedImage* lhs, const AliasedImage* rhs) {
        const ImageBase& lhs_image = slot_images[lhs->id];
        const ImageBase& rhs_image = slot_images[rhs->id];
        return lhs_image.modification_tick < rhs_image.modification_tick;
    });
    const auto& resolution = Settings::values.resolution_info;
    for (const AliasedImage* const aliased : aliased_images) {
        if (!resolution.active || !any_rescaled) {
            CopyImage(image_id, aliased->id, aliased->copies);
            continue;
        }
        Image& aliased_image = slot_images[aliased->id];
        if (!can_rescale) {
            ScaleDown(aliased_image);
            CopyImage(image_id, aliased->id, aliased->copies);
            continue;
        }
        ScaleUp(aliased_image);
        CopyImage(image_id, aliased->id, aliased->copies);
    }
}

template <class P>
void TextureCache<P>::PrepareImage(ImageId image_id, bool is_modification, bool invalidate) {
    Image& image = slot_images[image_id];
    if (invalidate) {
        image.flags &= ~(ImageFlagBits::CpuModified | ImageFlagBits::GpuModified);
        if (False(image.flags & ImageFlagBits::Tracked)) {
            TrackImage(image, image_id);
        }
    } else {
        RefreshContents(image, image_id);
        if (!image.aliased_images.empty()) {
            SynchronizeAliases(image_id);
        }
    }
    if (is_modification) {
        MarkModification(image);
    }
    lru_cache.Touch(image.lru_index, frame_tick);
}

template <class P>
void TextureCache<P>::PrepareImageView(ImageViewId image_view_id, bool is_modification,
                                       bool invalidate) {
    if (!image_view_id) {
        return;
    }
    const ImageViewBase& image_view = slot_image_views[image_view_id];
    if (image_view.IsBuffer()) {
        return;
    }
    PrepareImage(image_view.image_id, is_modification, invalidate);
}

template <class P>
void TextureCache<P>::CopyImage(ImageId dst_id, ImageId src_id, std::vector<ImageCopy> copies) {
    Image& dst = slot_images[dst_id];
    Image& src = slot_images[src_id];
    const bool is_rescaled = True(src.flags & ImageFlagBits::Rescaled);
    if (is_rescaled) {
        ASSERT(True(dst.flags & ImageFlagBits::Rescaled));
        const bool both_2d{src.info.type == ImageType::e2D && dst.info.type == ImageType::e2D};
        const auto& resolution = Settings::values.resolution_info;
        for (auto& copy : copies) {
            copy.src_offset.x = resolution.ScaleUp(copy.src_offset.x);
            copy.dst_offset.x = resolution.ScaleUp(copy.dst_offset.x);
            copy.extent.width = resolution.ScaleUp(copy.extent.width);
            if (both_2d) {
                copy.src_offset.y = resolution.ScaleUp(copy.src_offset.y);
                copy.dst_offset.y = resolution.ScaleUp(copy.dst_offset.y);
                copy.extent.height = resolution.ScaleUp(copy.extent.height);
            }
        }
    }
    const auto dst_format_type = GetFormatType(dst.info.format);
    const auto src_format_type = GetFormatType(src.info.format);
    if (src_format_type == dst_format_type) {
        if constexpr (HAS_EMULATED_COPIES) {
            if (!runtime.CanImageBeCopied(dst, src)) {
                return runtime.EmulateCopyImage(dst, src, copies);
            }
        }
        return runtime.CopyImage(dst, src, copies);
    }
    UNIMPLEMENTED_IF(dst.info.type != ImageType::e2D);
    UNIMPLEMENTED_IF(src.info.type != ImageType::e2D);
    if (runtime.ShouldReinterpret(dst, src)) {
        return runtime.ReinterpretImage(dst, src, copies);
    }
    for (const ImageCopy& copy : copies) {
        UNIMPLEMENTED_IF(copy.dst_subresource.num_layers != 1);
        UNIMPLEMENTED_IF(copy.src_subresource.num_layers != 1);
        UNIMPLEMENTED_IF(copy.src_offset != Offset3D{});
        UNIMPLEMENTED_IF(copy.dst_offset != Offset3D{});

        const SubresourceBase dst_base{
            .level = copy.dst_subresource.base_level,
            .layer = copy.dst_subresource.base_layer,
        };
        const SubresourceBase src_base{
            .level = copy.src_subresource.base_level,
            .layer = copy.src_subresource.base_layer,
        };
        const SubresourceExtent dst_extent{.levels = 1, .layers = 1};
        const SubresourceExtent src_extent{.levels = 1, .layers = 1};
        const SubresourceRange dst_range{.base = dst_base, .extent = dst_extent};
        const SubresourceRange src_range{.base = src_base, .extent = src_extent};
        PixelFormat dst_format = dst.info.format;
        if (GetFormatType(src.info.format) == SurfaceType::DepthStencil &&
            GetFormatType(dst_format) == SurfaceType::ColorTexture &&
            BytesPerBlock(dst_format) == 4) {
            dst_format = PixelFormat::A8B8G8R8_UNORM;
        }
        const ImageViewInfo dst_view_info(ImageViewType::e2D, dst_format, dst_range);
        const ImageViewInfo src_view_info(ImageViewType::e2D, src.info.format, src_range);
        const auto [dst_framebuffer_id, dst_view_id] = RenderTargetFromImage(dst_id, dst_view_info);
        Framebuffer* const dst_framebuffer = &slot_framebuffers[dst_framebuffer_id];
        const ImageViewId src_view_id = FindOrEmplaceImageView(src_id, src_view_info);
        ImageView& dst_view = slot_image_views[dst_view_id];
        ImageView& src_view = slot_image_views[src_view_id];
        [[maybe_unused]] const Extent3D expected_size{
            .width = (std::min)(dst_view.size.width, src_view.size.width),
            .height = (std::min)(dst_view.size.height, src_view.size.height),
            .depth = (std::min)(dst_view.size.depth, src_view.size.depth),
        };
        const Extent3D scaled_extent = [is_rescaled, expected_size]() {
            if (!is_rescaled) {
                return expected_size;
            }
            const auto& resolution = Settings::values.resolution_info;
            return Extent3D{
                .width = resolution.ScaleUp(expected_size.width),
                .height = resolution.ScaleUp(expected_size.height),
                .depth = expected_size.depth,
            };
        }();
        UNIMPLEMENTED_IF(copy.extent != scaled_extent);

        runtime.ConvertImage(dst_framebuffer, dst_view, src_view);
    }
}

template <class P>
void TextureCache<P>::BindRenderTarget(ImageViewId* old_id, ImageViewId new_id) {
    if (*old_id == new_id) {
        return;
    }
    if (new_id) {
        const ImageViewBase& old_view = slot_image_views[new_id];
        if (True(old_view.flags & ImageViewFlagBits::PreemtiveDownload)) {
            const PendingDownload new_download{true, 0, old_view.image_id};
            uncommitted_downloads.emplace_back(new_download);
        }
    }
    *old_id = new_id;
}

template <class P>
std::pair<FramebufferId, ImageViewId> TextureCache<P>::RenderTargetFromImage(
    ImageId image_id, const ImageViewInfo& view_info) {
    const ImageViewId view_id = FindOrEmplaceImageView(image_id, view_info);
    const ImageBase& image = slot_images[image_id];
    const bool is_rescaled = True(image.flags & ImageFlagBits::Rescaled);
    const bool is_color = GetFormatType(image.info.format) == SurfaceType::ColorTexture;
    const ImageViewId color_view_id = is_color ? view_id : ImageViewId{};
    const ImageViewId depth_view_id = is_color ? ImageViewId{} : view_id;
    Extent3D extent = MipSize(image.info.size, view_info.range.base.level);
    if (is_rescaled) {
        const auto& resolution = Settings::values.resolution_info;
        extent.width = resolution.ScaleUp(extent.width);
        if (image.info.type == ImageType::e2D) {
            extent.height = resolution.ScaleUp(extent.height);
        }
    }
    const u32 num_samples = image.info.num_samples;
    const auto [samples_x, samples_y] = SamplesLog2(num_samples);
    const FramebufferId framebuffer_id = GetFramebufferId(RenderTargets{
        .color_buffer_ids = {color_view_id},
        .depth_buffer_id = depth_view_id,
        .size = {extent.width >> samples_x, extent.height >> samples_y},
        .is_rescaled = is_rescaled,
    });
    return {framebuffer_id, view_id};
}

template <class P>
bool TextureCache<P>::IsFullClear(ImageViewId id) {
    if (!id) {
        return true;
    }
    const ImageViewBase& image_view = slot_image_views[id];
    const ImageBase& image = slot_images[image_view.image_id];
    const Extent3D size = image_view.size;
    const auto& regs = maxwell3d->regs;
    const auto& scissor = regs.scissor_test[0];
    if (image.info.resources.levels > 1 || image.info.resources.layers > 1) {
        // Images with multiple resources can't be cleared in a single call
        return false;
    }
    if (regs.clear_control.use_scissor == 0) {
        // If scissor testing is disabled, the clear is always full
        return true;
    }
    // Make sure the clear covers all texels in the subresource
    return scissor.min_x == 0 && scissor.min_y == 0 && scissor.max_x >= size.width &&
           scissor.max_y >= size.height;
}

template <class P>
void TextureCache<P>::CreateChannel(struct Tegra::Control::ChannelState& channel) {
    VideoCommon::ChannelSetupCaches<TextureCacheChannelInfo>::CreateChannel(channel);
    const auto it = channel_map.find(channel.bind_id);
    auto* this_state = &channel_storage[it->second];
    const auto& this_as_ref = address_spaces[channel.memory_manager->GetID()];
    this_state->gpu_page_table = &gpu_page_table_storage[this_as_ref.storage_id * 2];
    this_state->sparse_page_table = &gpu_page_table_storage[this_as_ref.storage_id * 2 + 1];
}

/// Bind a channel for execution.
template <class P>
void TextureCache<P>::OnGPUASRegister([[maybe_unused]] size_t map_id) {
    gpu_page_table_storage.emplace_back();
    gpu_page_table_storage.emplace_back();
}

} // namespace VideoCommon
