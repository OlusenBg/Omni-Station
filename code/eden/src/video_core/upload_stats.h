// SPDX-FileCopyrightText: Copyright 2026 PS4 Switch Emu
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

#include "common/common_types.h"

namespace VideoCommon {

// Bytes moved from guest memory to the GPU, for the PS4's perf trace (and EDEN_UPLOAD_STATS=1 on a
// PC): how much work Eden's copies cost before a zero-copy path for unified memory is worth it.
struct UploadStats {
    std::atomic<u64> buffer_bytes{0};      // buffer cache: guest memory -> staging -> GPU buffer
    std::atomic<u64> inline_bytes{0};      // inline data (the guest's GPU commands) into buffers
    std::atomic<u64> uniform_bytes{0};     // per-draw constant buffers copied into the stream buffer
    std::atomic<u64> direct_bytes{0};      // of buffer + inline: written in place (no staging copy)
    std::atomic<u64> texture_cpu_bytes{0}; // textures unswizzled on the CPU
    std::atomic<u64> texture_converted_bytes{0}; // of those, also converted on the CPU (ASTC etc.)
    std::atomic<u64> texture_gpu_bytes{0}; // textures unswizzled/decoded by the GPU
    std::atomic<u64> texture_count{0};
    std::atomic<u64> draw_count{0};        // 0.8.3: graphics draws (buffer-cache updates; GPU thread only)
};

inline UploadStats upload_stats;

// 1.1.0 (agent BB): add to a counter that only ONE thread ever writes (readers only load it), with
// a plain load + store instead of a locked read-modify-write. In Odyssey (profile-110b d14-smo) the
// `lock add` of uniform_bytes after each per-draw uniform copy was the GPU thread's single hottest
// instruction (1.2% of its samples): a locked instruction waits for every earlier store (the
// uniform data just copied into the mapped stream buffer) to drain. Stats only, no behaviour.
inline void AddSingleWriter(std::atomic<u64>& counter, u64 value) {
    counter.store(counter.load(std::memory_order_relaxed) + value, std::memory_order_relaxed);
}

} // namespace VideoCommon
