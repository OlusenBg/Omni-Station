// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <vector>

#include "common/alignment.h"
#include "common/common_types.h"
#include "common/div_ceil.h"
#include "common/assert.h"
#include "common/ps4_fixed_mem.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"

namespace VideoCommon {

// 0.8.2 desc-table-exact flag (one flag check for all table types).
inline bool DescriptorTableExactSize() noexcept {
    static const bool on = Common::PS4FixedMem::FlagDefaultOn(
        "desc-table-exact", "texture/sampler descriptor tables sized to the game's limit (were >= 16 MiB each)");
    return on;
}

template <typename T>
class DescriptorTable {
public:
    [[nodiscard]] bool Synchronize(GPUVAddr gpu_addr, u32 limit) noexcept {
        bool ret = !(current_gpu_addr == gpu_addr && current_limit == limit);
        if (ret) {
            Refresh(gpu_addr, limit);
        }
        return ret;
    }

    void Invalidate() noexcept {
        std::ranges::fill(read_descriptors, 0);
    }

    [[nodiscard]] std::pair<T, bool> Read(Tegra::MemoryManager const& gpu_memory, u32 index) noexcept {
        DEBUG_ASSERT(index <= current_limit);
        if (index >= descriptors.size()) [[unlikely]] {
            // 0.8.2 guard (desc-table-exact): never index past the table; grow like Refresh would.
            const size_t n = PowerOfTwoSize(size_t{index} + 1);
            read_descriptors.resize(Common::DivCeil(n, 64U));
            descriptors.resize(n);
        }
        const GPUVAddr gpu_addr = current_gpu_addr + index * sizeof(T);
        std::pair<T, bool> result;
        gpu_memory.ReadBlockUnsafe(gpu_addr, std::addressof(result.first), sizeof(T));
        if ((read_descriptors[index / 64] & (1ULL << (index % 64))) != 0) {
            result.second = result.first != descriptors[index];
        } else {
            read_descriptors[index / 64] |= 1ULL << (index % 64);
            result.second = true;
        }
        if (result.second) {
            descriptors[index] = result.first;
        }
        return result;
    }

    void Refresh(GPUVAddr gpu_addr, u32 limit) noexcept {
        current_gpu_addr = gpu_addr;
        current_limit = limit;
        // Mario Brothership reallocates a lot of times, so use aggressive pre-alloc sizes
        // std::vector<T> by default uses quadratic growth, but that isn't even enough to satisfy brothership
        // 0.8.2 desc-table-exact (agent P; PS4 default on, off: desc-table-exact-off): the rule
        // above gives every table at least 0x80001 entries (16 MiB for TIC/TSC; heap-census on
        // Dread: 2 x 16 MiB). On the PS4: the next power of two >= limit + 1 (at least 4096), so a
        // growing limit still reallocates only a few times. Every reader checks index <= limit
        // (VisitImageView, GetSamplerId, the PS4 debug dumps), and Read() has its own bounds check.
        const size_t num_descriptors = ExactSize() ? PowerOfTwoSize(size_t{limit} + 1)
                                                   : ((limit + 0x80000) & (~0x7ffff)) + 1;
        if (ExactSize() && num_descriptors > descriptors.capacity() && num_descriptors >= 0x10000) {
            Common::PS4FixedMem::Trace("gpu: 0.8.2 desc-table-exact: a TIC/TSC table grew to %zu entries "
                                       "(limit %u, %zu KiB)",
                                       num_descriptors, limit, num_descriptors * sizeof(T) / 1024);
        }
        size_t old_size = read_descriptors.size();
        read_descriptors.resize(Common::DivCeil(num_descriptors, 64U));
        old_size = (std::min)(old_size, read_descriptors.size());
        std::fill(read_descriptors.begin(), read_descriptors.begin() + old_size, 0);
        //
        descriptors.resize(num_descriptors);
    }

    static bool ExactSize() noexcept {
        return DescriptorTableExactSize();
    }
    static size_t PowerOfTwoSize(size_t n) noexcept {
        size_t size = 4096;
        while (size < n) {
            size <<= 1;
        }
        return size;
    }

    std::vector<u64> read_descriptors;
    std::vector<T> descriptors;
    GPUVAddr current_gpu_addr{};
    u32 current_limit{};
};

} // namespace VideoCommon
