// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// PS4 1.1.0 vic-fast (agent AW): decides whether one VIC frame can take the one-pass path in
// vic_fast.h, and fills its parameters. Every number below is computed exactly as vic.cpp's
// ReadProgressiveY8__V8U8_N420 / Blend / WriteABGR compute it; a frame that would make the old
// path do anything the one-pass path doesn't model (reading slot_surface outside what Read wrote
// this frame, Blend's left/top double offset, swizzling scratch bytes Decode didn't write, the
// scalar clamp disagreeing with the SSE clamp, ...) is refused with a short reason.
// Header-only so the host test (tools/vic-fast-test) runs the same decision.

#pragma once

#include <algorithm>

#include "video_core/host1x/vic.h"
#include "video_core/host1x/vic_fast.h"

namespace Tegra::Host1x::VicFast {

struct Plan {
    RowParams row;
    bool nv12 = false;       // Y8__V8U8_N420 output (ComposeNV12 into the scratch buffers)
    bool block_linear = false;
    u32 block_height = 0;    // log2 GOBs (block_linear)
    u32 out_luma_width = 0;  // WriteABGR's values
    u32 out_luma_height = 0;
    u32 out_luma_stride = 0;
    u32 out_luma_size = 0;
    u32 surface_height = 0;  // rows written (pitch, NV12)
    u32 out_chroma_stride = 0; // NV12
    u32 out_chroma_size = 0;   // NV12
};

/// nullptr = the fast path applies and plan is filled (except the frame's plane pointers and
/// row.surface, which the caller sets). Otherwise a short reason for the boot trace.
/// planar: the frame is YUV420P (else NV12). sse41: vic.cpp's COMPILED_HAS_SSE41 && HasSSE41().
inline const char* MakePlan(const ConfigStruct& config, const SlotStruct& slot, s32 frame_width,
                            s32 frame_height, bool planar, bool sse41, Plan& plan) {
    if (!VIC_FAST_COMPILED || !sse41) {
        return "no SSE4.1";
    }
    if (slot.config.frame_format != DxvhadFrameFormat::Progressive) {
        return "interlaced slot";
    }
    const auto format = config.output_surface_config.out_pixel_format.Value();
    plan.nv12 = format == VideoPixelFormat::Y8__V8U8_N420;
    if (format != VideoPixelFormat::A8B8G8R8 && format != VideoPixelFormat::X8B8G8R8 &&
        format != VideoPixelFormat::A8R8G8B8 && !plan.nv12) {
        return "output format not ABGR/ARGB/NV12";
    }
    const auto block_kind = config.output_surface_config.out_block_kind.Value();
    if (block_kind != BlkKind::Pitch && block_kind != BlkKind::Generic_16Bx2) {
        return "output block kind";
    }

    // ReadProgressiveY8__V8U8_N420 (not interlaced).
    const u32 slot_width = slot.surface_config.slot_surface_width + 1;
    const u32 slot_height = slot.surface_config.slot_surface_height + 1;
    const s32 in_luma_width = (std::min)(frame_width, s32(slot_width));
    const s32 in_luma_height = (std::min)(frame_height, s32(slot_height));
    if (in_luma_width <= 0 || in_luma_height <= 0) {
        return "empty frame";
    }

    // Blend.
    auto const add_one = [](u32 const v) -> u32 { return v + u32(v > 0); };
    auto source_left = add_one(u32(slot.config.source_rect_left.Value()));
    auto source_right = add_one(u32(slot.config.source_rect_right.Value()));
    auto source_top = add_one(u32(slot.config.source_rect_top.Value()));
    auto source_bottom = add_one(u32(slot.config.source_rect_bottom.Value()));
    auto const dest_left = add_one(u32(slot.config.dest_rect_left.Value()));
    auto const dest_right = add_one(u32(slot.config.dest_rect_right.Value()));
    auto const dest_top = add_one(u32(slot.config.dest_rect_top.Value()));
    auto const dest_bottom = add_one(u32(slot.config.dest_rect_bottom.Value()));
    auto rect_left = add_one(u32(config.output_config.target_rect_left.Value()));
    auto rect_right = add_one(u32(config.output_config.target_rect_right.Value()));
    auto rect_top = add_one(u32(config.output_config.target_rect_top.Value()));
    auto rect_bottom = add_one(u32(config.output_config.target_rect_bottom.Value()));
    rect_left = (std::max)(rect_left, dest_left);
    rect_right = (std::min)(rect_right, dest_right);
    rect_top = (std::max)(rect_top, dest_top);
    rect_bottom = (std::min)(rect_bottom, dest_bottom);
    source_left = (std::max)(source_left, rect_left);
    source_right = (std::min)(source_right, rect_right);
    source_top = (std::max)(source_top, rect_top);
    source_bottom = (std::min)(source_bottom, rect_bottom);
    auto const out_surface_width = u32(config.output_surface_config.out_surface_width + 1);
    auto const out_surface_height = u32(config.output_surface_config.out_surface_height + 1);
    source_bottom = (std::min)(source_bottom, out_surface_height);
    source_right = (std::min)(source_right, out_surface_width);

    if (source_left != 0 || source_top != 0) {
        return "source rect not at 0,0"; // the old Blend adds source_left twice
    }
    if (source_right > u32(in_luma_width) || source_bottom > u32(in_luma_height)) {
        return "source rect larger than the frame"; // the old Blend would read stale slot pixels
    }
    const bool matrix = slot.color_matrix.matrix_enable != 0;
    const u16 clamp_lo = u16(slot.config.soft_clamp_low.Value());
    const u16 clamp_hi = u16(slot.config.soft_clamp_high.Value());
    if (matrix && source_right % 8 != 0 && clamp_lo > clamp_hi) {
        return "scalar blend with clamp low > high";
    }

    if (plan.nv12) {
        // WriteY8__V8U8_N420.
        if (matrix) {
            return "NV12 output with the colour matrix on";
        }
        const u32 out_luma_width = config.output_surface_config.out_luma_width + 1;
        const u32 out_luma_height = config.output_surface_config.out_luma_height + 1;
        const u32 out_chroma_width = config.output_surface_config.out_chroma_width + 1;
        const u32 out_chroma_height = config.output_surface_config.out_chroma_height + 1;
        const u32 surface_width = (std::min)(out_surface_width, out_luma_width);
        const u32 surface_height = (std::min)(out_surface_height, out_luma_height);
        if (surface_width % 2 != 0) {
            return "NV12 output with an odd width"; // the old scalar loop writes one pixel past
        }
        plan.out_luma_width = out_luma_width;
        plan.out_luma_height = out_luma_height;
        plan.out_luma_stride = (out_luma_width + 15u) & ~15u;
        plan.out_luma_size = out_luma_height * plan.out_luma_stride;
        plan.out_chroma_stride = ((out_chroma_width * 2) + 15u) & ~15u;
        plan.out_chroma_size = out_chroma_height * plan.out_chroma_stride;
        if (surface_width > plan.out_chroma_stride || (surface_height + 1) / 2 > out_chroma_height) {
            return "NV12 chroma plane smaller than the picture"; // the old Decode overruns it
        }
        plan.surface_height = surface_height;
        plan.block_linear = config.output_surface_config.out_block_kind.Value() == BlkKind::Generic_16Bx2;
        plan.block_height = u32(config.output_surface_config.out_block_height);
        RowParams& q = plan.row;
        q = RowParams{};
        q.planar = planar;
        q.alpha = u16(slot.config.planar_alpha.Value());
        q.cover_w = source_right;
        q.cover_h = source_bottom;
        q.width = surface_width;
        q.surface_stride = out_surface_width;
        q.saturate_uncovered = surface_width % 16 == 0; // Decode's SSE condition
        return nullptr;
    }

    // WriteABGR.
    const u32 out_luma_width = config.output_surface_config.out_luma_width + 1;
    const u32 out_luma_height = config.output_surface_config.out_luma_height + 1;
    const u32 surface_width = (std::min)(out_surface_width, out_luma_width);
    const u32 surface_height = (std::min)(out_surface_height, out_luma_height);
    plan.block_linear = block_kind == BlkKind::Generic_16Bx2;
    plan.block_height = u32(config.output_surface_config.out_block_height);
    if (plan.block_linear) {
        // The swizzle reads the whole out_luma_width x out_luma_height scratch image with pitch
        // out_luma_width * 4: only safe to compose directly when Decode writes all of it.
        if (surface_width != out_luma_width || surface_height != out_luma_height) {
            return "block-linear output larger than the surface";
        }
        if (out_luma_width % 4 != 0) {
            return "block-linear width not a multiple of 4";
        }
        if (plan.block_height == 1 && out_luma_height % 2 != 0) {
            return "block height 1 with an odd height";
        }
        if (plan.block_height == 1 && out_luma_width % 16 != 0) {
            // SwizzleSurface's tile rows are width * 4 bytes, not whole GOBs: it writes past the
            // surface (found by the host test under ASan). Left to the old path as it was.
            return "block height 1 with a width not a multiple of 16";
        }
    }
    plan.out_luma_width = out_luma_width;
    plan.out_luma_height = out_luma_height;
    plan.out_luma_stride = ((out_luma_width * 4) + 15u) & ~15u;
    plan.out_luma_size = out_luma_height * plan.out_luma_stride;
    plan.surface_height = surface_height;

    RowParams& p = plan.row;
    p = RowParams{};
    p.planar = planar;
    p.matrix = matrix;
    const auto& m = slot.color_matrix;
    p.coeff[0][0] = s32(m.matrix_coeff00.Value());
    p.coeff[0][1] = s32(m.matrix_coeff01.Value());
    p.coeff[0][2] = s32(m.matrix_coeff02.Value());
    p.coeff[0][3] = s32(m.matrix_coeff03.Value());
    p.coeff[1][0] = s32(m.matrix_coeff10.Value());
    p.coeff[1][1] = s32(m.matrix_coeff11.Value());
    p.coeff[1][2] = s32(m.matrix_coeff12.Value());
    p.coeff[1][3] = s32(m.matrix_coeff13.Value());
    p.coeff[2][0] = s32(m.matrix_coeff20.Value());
    p.coeff[2][1] = s32(m.matrix_coeff21.Value());
    p.coeff[2][2] = s32(m.matrix_coeff22.Value());
    p.coeff[2][3] = s32(m.matrix_coeff23.Value());
    p.r_shift = u32(m.matrix_r_shift.Value());
    p.clamp_lo = clamp_lo;
    p.clamp_hi = clamp_hi;
    p.alpha = u16(slot.config.planar_alpha.Value());
    p.cover_w = source_right;
    p.cover_h = source_bottom;
    p.argb = format == VideoPixelFormat::A8R8G8B8;
    p.width = surface_width;
    p.surface_stride = out_surface_width;
    p.saturate_uncovered = surface_width % 16 == 0; // WriteABGR's SSE condition
    return nullptr;
}

} // namespace Tegra::Host1x::VicFast
