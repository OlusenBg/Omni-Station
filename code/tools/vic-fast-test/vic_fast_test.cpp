// PS4 1.1.0 vic-fast host test (agent AW).
//
// Oracle: the OLD VIC passes (Read -> Blend -> WriteABGR, swizzles), generated from the saved
// original vic.cpp by gen_reference.py, plus a verbatim copy of Texture::SwizzleTexture.
// Candidate: vic_fast_plan.h + vic_fast.h (the exact headers vic.cpp uses).
// 1. Correctness: random frames / sizes / formats / rects / matrices / output kinds; whenever
//    MakePlan accepts a frame, the guest bytes must be identical (guest buffer pre-filled with the
//    same random bytes and sized exactly, so ASan sees overruns; output_surface pre-filled with the
//    same random "older" pixels). NV12 output: the scratch planes must be identical.
// 2. Sequences: vic.cpp's state handling (one-pass frames, replay, re-render with no new frame,
//    geometry changes, refused configs) against the old path over runs of 8 frames, including the
//    final contents of slot_surface / output_surface / luma_scratch / chroma_scratch.
// 3. Bench: 1280x720 and 1920x1080, old vs new (ms per frame, best of 30).
// Build with -fsanitize=address once in a while (edit build.sh): it must stay clean.
//
//   ./build.sh && ./vic_fast_test [iterations]

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <immintrin.h>

#include "common/alignment.h"
#include "common/div_ceil.h"
#include "video_core/host1x/vic.h"
#include "video_core/host1x/vic_fast.h"
#include "video_core/host1x/vic_fast_plan.h"
#include "video_core/textures/decoders.h"

extern "C" {
#include <libavutil/frame.h>
}

// FFmpeg::Frame's out-of-line members live in ffmpeg.cpp; the test only needs these two.
namespace FFmpeg {
Frame::Frame() {
    m_frame = av_frame_alloc();
}
Frame::~Frame() {
    av_frame_free(&m_frame);
}
} // namespace FFmpeg

// UNREACHABLE() in the old WriteABGR references these (never reached by the test).
namespace Common::Log {
void FmtLogMessageImpl(Class, Level, const char*, unsigned int, const char*, fmt::string_view, const fmt::format_args&) {}
} // namespace Common::Log
void AssertFatalImpl() {
    std::abort();
}

// ---- Texture::SwizzleTexture / CalculateSize, verbatim from textures/decoders.cpp ----
namespace Tegra::Texture {
namespace {
template <u32 mask>
constexpr u32 pdep(u32 value) {
    u32 result = 0;
    u32 m = mask;
    for (u32 bit = 1; m; bit += bit) {
        if (value & bit)
            result |= m & (~m + 1);
        m &= m - 1;
    }
    return result;
}

template <u32 mask, u32 incr_amount>
void incrpdep(u32& value) {
    static constexpr u32 swizzled_incr = pdep<mask>(incr_amount);
    value = ((value | ~mask) + swizzled_incr) & mask;
}

template <bool TO_LINEAR, u32 BYTES_PER_PIXEL>
void SwizzleImpl(std::span<u8> output, std::span<const u8> input, u32 width, u32 height, u32 depth,
                 u32 block_height, u32 block_depth, u32 stride) {
    static constexpr u32 origin_x = 0;
    static constexpr u32 origin_y = 0;
    static constexpr u32 origin_z = 0;
    const u32 pitch = width * BYTES_PER_PIXEL;
    const u32 gobs_in_x = Common::DivCeilLog2(stride, GOB_SIZE_X_SHIFT);
    const u32 block_size = gobs_in_x << (GOB_SIZE_SHIFT + block_height + block_depth);
    const u32 slice_size =
        Common::DivCeilLog2(height, block_height + GOB_SIZE_Y_SHIFT) * block_size;
    const u32 block_height_mask = (1U << block_height) - 1;
    const u32 block_depth_mask = (1U << block_depth) - 1;
    const u32 x_shift = GOB_SIZE_SHIFT + block_height + block_depth;
    for (u32 slice = 0; slice < depth; ++slice) {
        const u32 z = slice + origin_z;
        const u32 offset_z = (z >> block_depth) * slice_size +
                             ((z & block_depth_mask) << (GOB_SIZE_SHIFT + block_height));
        for (u32 line = 0; line < height; ++line) {
            const u32 y = line + origin_y;
            const u32 swizzled_y = pdep<SWIZZLE_Y_BITS>(y);
            const u32 block_y = y >> GOB_SIZE_Y_SHIFT;
            const u32 offset_y = (block_y >> block_height) * block_size +
                                 ((block_y & block_height_mask) << GOB_SIZE_SHIFT);
            u32 swizzled_x = pdep<SWIZZLE_X_BITS>(origin_x * BYTES_PER_PIXEL);
            for (u32 column = 0; column < width;
                 ++column, incrpdep<SWIZZLE_X_BITS, BYTES_PER_PIXEL>(swizzled_x)) {
                const u32 x = (column + origin_x) * BYTES_PER_PIXEL;
                const u32 offset_x = (x >> GOB_SIZE_X_SHIFT) << x_shift;
                const u32 base_swizzled_offset = offset_z + offset_y + offset_x;
                const u32 swizzled_offset = base_swizzled_offset + (swizzled_x | swizzled_y);
                const u32 unswizzled_offset =
                    slice * pitch * height + line * pitch + column * BYTES_PER_PIXEL;
                u8* const dst = &output[TO_LINEAR ? swizzled_offset : unswizzled_offset];
                const u8* const src = &input[TO_LINEAR ? unswizzled_offset : swizzled_offset];
                std::memcpy(dst, src, BYTES_PER_PIXEL);
            }
        }
    }
}

template <bool TO_LINEAR>
void Swizzle(std::span<u8> output, std::span<const u8> input, u32 bytes_per_pixel, u32 width,
             u32 height, u32 depth, u32 block_height, u32 block_depth, u32 stride_alignment) {
    switch (bytes_per_pixel) {
#define BPP_CASE(x)                                                                                \
    case x:                                                                                        \
        return SwizzleImpl<TO_LINEAR, x>(output, input, width, height, depth, block_height,        \
                                         block_depth, stride_alignment);
        BPP_CASE(1)
        BPP_CASE(2)
        BPP_CASE(3)
        BPP_CASE(4)
        BPP_CASE(6)
        BPP_CASE(8)
        BPP_CASE(12)
        BPP_CASE(16)
#undef BPP_CASE
    default:
        std::abort();
    }
}
} // namespace

void SwizzleTexture(std::span<u8> output, std::span<const u8> input, u32 bytes_per_pixel, u32 width,
                    u32 height, u32 depth, u32 block_height, u32 block_depth,
                    u32 stride_alignment) {
    const u32 stride = Common::AlignUpLog2(width, stride_alignment) * bytes_per_pixel;
    const u32 new_bpp = (std::min)(4U, static_cast<u32>(std::countr_zero(width * bytes_per_pixel)));
    width = (width * bytes_per_pixel) >> new_bpp;
    bytes_per_pixel = 1U << new_bpp;
    Swizzle<true>(output, input, bytes_per_pixel, width, height, depth, block_height, block_depth,
                  stride);
}

std::size_t CalculateSize(bool tiled, u32 bytes_per_pixel, u32 width, u32 height, u32 depth,
                          u32 block_height, u32 block_depth) {
    if (tiled) {
        const u32 aligned_width = Common::AlignUpLog2(width * bytes_per_pixel, GOB_SIZE_X_SHIFT);
        const u32 aligned_height = Common::AlignUpLog2(height, GOB_SIZE_Y_SHIFT + block_height);
        const u32 aligned_depth = Common::AlignUpLog2(depth, GOB_SIZE_Z_SHIFT + block_depth);
        return aligned_width * aligned_height * aligned_depth;
    } else {
        return width * height * depth * bytes_per_pixel;
    }
}
} // namespace Tegra::Texture

// ---- The old passes ----
namespace Tegra::Host1x {
#define COMPILED_HAS_SSE41 1
static bool HasSSE41() {
    return true;
}
static void LogAllocFailure(const char*, size_t) {}

struct OldVic {
    Common::ScratchBuffer<u8> swizzle_scratch;
    Common::ScratchBuffer<Pixel> output_surface;
    Common::ScratchBuffer<Pixel> slot_surface;
    Common::ScratchBuffer<u8> luma_scratch;
    Common::ScratchBuffer<u8> chroma_scratch;
    bool slot_alloc_failed{};
    u8* guest = nullptr;
    u8* guest_chroma = nullptr;

    void ReadProgressiveY8__V8U8_N420(const SlotStruct& slot, std::span<const PlaneOffsets> offsets,
                                      std::shared_ptr<const FFmpeg::Frame> frame, bool planar,
                                      bool interlaced) noexcept;
    void Blend(const ConfigStruct& config, const SlotStruct& slot, VideoPixelFormat format) noexcept;
    void WriteABGR(const OutputSurfaceConfig& output_surface_config, VideoPixelFormat format) noexcept;
    void WriteY8__V8U8_N420(const OutputSurfaceConfig& output_surface_config) noexcept;
};

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-variable"
#include "reference_vic.inc"
#pragma GCC diagnostic pop
} // namespace Tegra::Host1x

using namespace Tegra::Host1x;

namespace {

std::mt19937_64 rng{12345};
u32 Rand(u32 n) {
    return u32(rng() % n);
}

struct TestFrame {
    std::shared_ptr<FFmpeg::Frame> frame = std::make_shared<FFmpeg::Frame>();
    std::shared_ptr<std::vector<u8>> storage = std::make_shared<std::vector<u8>>(); // shared by copies
};

// Planes with 32-byte aligned base and stride (the old NV12 SSE read uses aligned loads).
TestFrame MakeFrame(int w, int h, bool planar) {
    TestFrame t;
    AVFrame* f = t.frame->GetFrame();
    f->width = w;
    f->height = h;
    f->format = planar ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_NV12;
    const int ls = (w + 31 + int(Rand(2)) * 32) & ~31;
    const int cw = planar ? (w + 1) / 2 : ((w + 1) / 2) * 2;
    const int cs = (cw + 31 + int(Rand(2)) * 32) & ~31;
    const int ch = (h + 1) / 2;
    const size_t total = size_t(ls) * h + size_t(cs) * ch * (planar ? 2 : 1) + 256;
    t.storage->resize(total + 64);
    for (auto& b : *t.storage) {
        b = u8(rng());
    }
    u8* base = reinterpret_cast<u8*>((reinterpret_cast<uintptr_t>(t.storage->data()) + 63) & ~uintptr_t(63));
    f->data[0] = base;
    f->linesize[0] = ls;
    f->data[1] = base + size_t(ls) * h;
    f->linesize[1] = cs;
    if (planar) {
        f->data[2] = f->data[1] + size_t(cs) * ch;
        f->linesize[2] = cs;
    }
    return t;
}

void SetRectRaw(SlotStruct& s, ConfigStruct& c, u32 sl, u32 sr, u32 st, u32 sb, u32 dl, u32 dr, u32 dt,
                u32 db, u32 tl, u32 tr, u32 tt, u32 tb) {
    s.config.source_rect_left.Assign(sl);
    s.config.source_rect_right.Assign(sr);
    s.config.source_rect_top.Assign(st);
    s.config.source_rect_bottom.Assign(sb);
    s.config.dest_rect_left.Assign(dl);
    s.config.dest_rect_right.Assign(dr);
    s.config.dest_rect_top.Assign(dt);
    s.config.dest_rect_bottom.Assign(db);
    c.output_config.target_rect_left.Assign(tl);
    c.output_config.target_rect_right.Assign(tr);
    c.output_config.target_rect_top.Assign(tt);
    c.output_config.target_rect_bottom.Assign(tb);
}

struct Case {
    ConfigStruct config{};
    TestFrame tf;
    bool planar = false;
};

// A random case biased towards what games send (full-frame rects, the BT.601/709 style matrix).
Case MakeCase(int fw, int fh, bool typical) {
    Case k;
    k.planar = Rand(2) == 0;
    k.tf = MakeFrame(fw, fh, k.planar);
    ConfigStruct& c = k.config;
    std::memset(&c, 0, sizeof(c));
    SlotStruct& s = c.slot_structs[0];
    s.config.slot_enable.Assign(1);
    s.config.frame_format.Assign(DxvhadFrameFormat::Progressive);
    u32 sw = u32(fw), sh = u32(fh);
    if (!typical && Rand(3) == 0) {
        sw = u32(std::max(1, fw + int(Rand(33)) - 16));
        sh = u32(std::max(1, fh + int(Rand(33)) - 16));
    }
    s.surface_config.slot_surface_width.Assign(sw - 1);
    s.surface_config.slot_surface_height.Assign(sh - 1);

    u32 ow = u32(fw), oh = u32(fh);
    if (!typical && Rand(3) == 0) {
        ow = u32(std::max(1, int(ow) + int(Rand(41)) - 20));
        oh = u32(std::max(1, int(oh) + int(Rand(41)) - 20));
    }
    u32 lw = ow, lh = oh;
    if (!typical && Rand(4) == 0) {
        lw = u32(std::max(1, int(lw) + int(Rand(17)) - 8));
        lh = u32(std::max(1, int(lh) + int(Rand(17)) - 8));
    }
    auto& o = c.output_surface_config;
    const VideoPixelFormat formats[] = {VideoPixelFormat::A8B8G8R8, VideoPixelFormat::X8B8G8R8,
                                        VideoPixelFormat::A8R8G8B8};
    const bool nv12_out = Rand(4) == 0;
    o.out_pixel_format.Assign(nv12_out ? VideoPixelFormat::Y8__V8U8_N420 : formats[Rand(3)]);
    u32 cw = (lw + 1) / 2, ch = (lh + 1) / 2;
    if (!typical && Rand(5) == 0) {
        cw = u32(std::max(1, int(cw) + int(Rand(9)) - 6));
        ch = u32(std::max(1, int(ch) + int(Rand(9)) - 6));
    }
    o.out_chroma_width.Assign(cw - 1);
    o.out_chroma_height.Assign(ch - 1);
    // NV12 cases are pitch (block kind below): the NV12 one pass only replaces Decode (the scratch
    // buffers); the swizzle after it is the old code, unchanged, and its block-height-1 swizzle
    // reads past the scratch for some sizes. Decode is identical for both block kinds.
    o.out_block_kind.Assign(!nv12_out && Rand(2) ? BlkKind::Generic_16Bx2 : BlkKind::Pitch);
    o.out_block_height.Assign(Rand(6));
    o.out_surface_width.Assign(ow - 1);
    o.out_surface_height.Assign(oh - 1);
    o.out_luma_width.Assign(lw - 1);
    o.out_luma_height.Assign(lh - 1);

    // Rects: hardware style is "last pixel" (w - 1); add_one() turns that into w.
    if (typical || Rand(3) != 0) {
        SetRectRaw(s, c, 0, u32(fw) - 1, 0, u32(fh) - 1, 0, ow - 1, 0, oh - 1, 0, ow - 1, 0, oh - 1);
    } else {
        auto r = [&](u32 m) { return Rand(m + 8); };
        SetRectRaw(s, c, Rand(3) ? 0 : r(16), r(u32(fw)), Rand(3) ? 0 : r(16), r(u32(fh)), Rand(4) ? 0 : r(8),
                   r(ow), Rand(4) ? 0 : r(8), r(oh), 0, Rand(2) ? ow - 1 : r(ow), 0,
                   Rand(2) ? oh - 1 : r(oh));
    }
    s.config.planar_alpha.Assign(Rand(4) ? 1023 : Rand(1024));
    if (typical || Rand(4) != 0) {
        s.config.soft_clamp_low.Assign(Rand(3) ? 0 : Rand(64));
        s.config.soft_clamp_high.Assign(Rand(3) ? 1023 : 900 + Rand(124));
    } else {
        s.config.soft_clamp_low.Assign(Rand(1024));
        s.config.soft_clamp_high.Assign(Rand(1024));
    }
    auto& m = s.color_matrix;
    m.matrix_enable.Assign(typical || Rand(5) != 0 ? 1 : 0);
    auto coeff = [&](s64 typical_value) -> s64 {
        if (typical) {
            return typical_value;
        }
        switch (Rand(4)) {
        case 0:
            return s64(Rand(1 << 20)) - (1 << 19); // anything in 20 bits (pmulld path)
        case 1:
            return s64(Rand(65536)) - 32768;
        default:
            return typical_value + s64(Rand(64)) - 32;
        }
    };
    // BT.601 limited range, S12.8-ish values as a game would send (r_shift 0..15 when random).
    m.matrix_coeff00.Assign(coeff(298));
    m.matrix_coeff01.Assign(coeff(0));
    m.matrix_coeff02.Assign(coeff(409));
    m.matrix_coeff03.Assign(coeff(-57088));
    m.matrix_coeff10.Assign(coeff(298));
    m.matrix_coeff11.Assign(coeff(-100));
    m.matrix_coeff12.Assign(coeff(-208));
    m.matrix_coeff13.Assign(coeff(34816));
    m.matrix_coeff20.Assign(coeff(298));
    m.matrix_coeff21.Assign(coeff(516));
    m.matrix_coeff22.Assign(coeff(0));
    m.matrix_coeff23.Assign(coeff(-70912));
    m.matrix_r_shift.Assign(typical ? 0 : Rand(16));
    if (nv12_out && Rand(4) != 0) {
        m.matrix_enable.Assign(0); // NV12 output normally passes YUV through
    }
    return k;
}

struct NewVic {
    VicFast::BlockLinearLayout layout;
};

bool IsNV12(const ConfigStruct& c) {
    return c.output_surface_config.out_pixel_format == VideoPixelFormat::Y8__V8U8_N420;
}

// Exactly the span vic.cpp writes (no slack), so ASan catches any write past it. NV12: the old
// writer's own swizzle (unchanged by vic-fast, not compared) can overrun, so it gets slack.
size_t GuestSize(const ConfigStruct& c) {
    const auto& o = c.output_surface_config;
    const u32 lw = o.out_luma_width + 1, lh = o.out_luma_height + 1;
    if (IsNV12(c)) {
        return 2 * (size_t(lh) * Common::AlignUp(lw, 0x10) +
                    Tegra::Texture::CalculateSize(true, 1, lw, lh, 1, o.out_block_height, 0)) + 4096;
    }
    if (o.out_block_kind == BlkKind::Pitch) {
        return size_t(lh) * Common::AlignUp(lw * 4, 0x10);
    }
    return Tegra::Texture::CalculateSize(true, 4, lw, lh, 1, o.out_block_height, 0);
}

size_t GuestChromaSize(const ConfigStruct& c) {
    const auto& o = c.output_surface_config;
    const u32 cw = o.out_chroma_width + 1, ch = o.out_chroma_height + 1;
    return 2 * (size_t(ch) * Common::AlignUp(cw * 2, 0x10) +
                Tegra::Texture::CalculateSize(true, 2, cw, ch, 1, o.out_block_height, 0)) + 4096;
}

void WriteOld(OldVic& v, const Case& k) {
    if (IsNV12(k.config)) {
        v.WriteY8__V8U8_N420(k.config.output_surface_config);
    } else {
        v.WriteABGR(k.config.output_surface_config, k.config.output_surface_config.out_pixel_format);
    }
}

void RunOld(OldVic& v, const Case& k) {
    const SlotStruct& s = k.config.slot_structs[0];
    v.ReadProgressiveY8__V8U8_N420(s, {}, k.tf.frame, k.planar, false);
    v.Blend(k.config, s, k.config.output_surface_config.out_pixel_format);
    WriteOld(v, k);
}

// vic.cpp's NV12 one pass: Decode's output into the scratch buffers (the rest of
// WriteY8__V8U8_N420 then runs unchanged on them, so comparing the scratch buffers is enough).
void ComposeNV12New(const VicFast::Plan& plan_in, const Case& k, const Pixel* surface, u8* luma, u8* chroma) {
    VicFast::Plan plan = plan_in;
    const FFmpeg::Frame& f = *k.tf.frame;
    plan.row.luma = f.GetPlane(0);
    plan.row.chroma_u = f.GetPlane(1);
    plan.row.chroma_v = f.GetPlane(2);
    plan.row.luma_stride = f.GetStride(0);
    plan.row.chroma_stride = f.GetStride(1);
    plan.row.surface = reinterpret_cast<const u8*>(surface);
    VicFast::ComposeNV12(plan.row, plan.surface_height, luma, plan.out_luma_stride, chroma, plan.out_chroma_stride);
}

// What vic.cpp's fast path does with a plan (same calls, same order).
void RunNew(NewVic& n, const VicFast::Plan& plan_in, const Case& k, const Pixel* surface, u8* guest) {
    VicFast::Plan plan = plan_in;
    const FFmpeg::Frame& f = *k.tf.frame;
    plan.row.luma = f.GetPlane(0);
    plan.row.chroma_u = f.GetPlane(1);
    plan.row.chroma_v = f.GetPlane(2);
    plan.row.luma_stride = f.GetStride(0);
    plan.row.chroma_stride = f.GetStride(1);
    plan.row.surface = reinterpret_cast<const u8*>(surface);
    if (!plan.block_linear) {
        VicFast::WritePitch(plan.row, guest, plan.out_luma_stride, 0, plan.surface_height);
    } else {
        n.layout.Build(plan.out_luma_width, plan.block_height);
        VicFast::WriteBlockLinear(plan.row, n.layout, guest, 0, plan.out_luma_height);
    }
}

// The old SSE passes use aligned 16-byte loads/stores on rows that start at y * width pixels: with
// an odd slot/output width they fault (on the PS4 too), so the oracle can't run those cases. The
// fast path has no alignment needs.
bool OldWouldCrash(const Case& k, const VicFast::Plan& plan) {
    const SlotStruct& s = k.config.slot_structs[0];
    const u32 slot_w = s.surface_config.slot_surface_width + 1;
    const u32 out_w = k.config.output_surface_config.out_surface_width + 1;
    const s32 in_w = std::min(k.tf.frame->GetWidth(), s32(slot_w));
    const bool read_sse = in_w % 16 == 0;
    const bool blend_sse = plan.row.matrix && plan.row.cover_w % 8 == 0 && plan.row.cover_h > 0;
    const bool write_sse = plan.row.width % 16 == 0;
    if ((read_sse || blend_sse) && slot_w % 2 != 0) {
        return true;
    }
    if ((blend_sse || write_sse) && out_w % 2 != 0) {
        return true;
    }
    return false;
}

int Correctness(int iterations) {
    int accepted = 0, failures = 0, nv12_accepted = 0;
    std::vector<std::string> reasons;
    const int sizes[][2] = {{1280, 720}, {1920, 1080}, {640, 360}, {256, 144}, {1920, 1088}};
    for (int it = 0; it < iterations; it++) {
        int fw, fh;
        const bool typical = Rand(3) == 0;
        if (Rand(2) == 0) {
            const auto& sz = sizes[Rand(5)];
            fw = sz[0];
            fh = sz[1];
            if (it % 7 != 0) { // keep most cases small so many run
                fw /= 4;
                fh /= 4;
            }
        } else {
            fw = 8 + int(Rand(300));
            fh = 2 + int(Rand(200));
        }
        Case k = MakeCase(fw, fh, typical);
        const SlotStruct& s = k.config.slot_structs[0];
        VicFast::Plan plan;
        const char* why = VicFast::MakePlan(k.config, s, fw, fh, k.planar, true, plan);
        if (why) {
            reasons.emplace_back(why);
            continue;
        }
        if (OldWouldCrash(k, plan)) {
            reasons.emplace_back("(test) old path would fault on a misaligned SSE access");
            continue;
        }
        accepted++;
        const u32 ow = k.config.output_surface_config.out_surface_width + 1;
        const u32 oh = k.config.output_surface_config.out_surface_height + 1;

        // Same "older" state for both: random output_surface pixels (as if left by earlier frames).
        OldVic v;
        (void)v.output_surface.try_resize(size_t(ow) * oh);
        for (size_t i = 0; i < size_t(ow) * oh; i++) {
            v.output_surface[i] = {u16(Rand(Rand(8) == 0 ? 65536 : 1024)), u16(Rand(1024)), u16(Rand(1024)), u16(Rand(1024))};
        }
        std::vector<Pixel> older(v.output_surface.data(), v.output_surface.data() + size_t(ow) * oh);

        const size_t gs = GuestSize(k.config);
        std::vector<u8> g_old(gs), g_new;
        for (auto& b : g_old) {
            b = u8(rng());
        }
        g_new = g_old;
        v.guest = g_old.data();
        if (plan.nv12) {
            std::vector<u8> gc(GuestChromaSize(k.config));
            v.guest_chroma = gc.data();
            (void)v.luma_scratch.try_resize_destructive(plan.out_luma_size);
            (void)v.chroma_scratch.try_resize_destructive(plan.out_chroma_size);
            for (u32 i = 0; i < plan.out_luma_size; i++) {
                v.luma_scratch[i] = u8(rng());
            }
            for (u32 i = 0; i < plan.out_chroma_size; i++) {
                v.chroma_scratch[i] = u8(rng());
            }
            std::vector<u8> nl(v.luma_scratch.data(), v.luma_scratch.data() + plan.out_luma_size);
            std::vector<u8> nc(v.chroma_scratch.data(), v.chroma_scratch.data() + plan.out_chroma_size);
            RunOld(v, k);
            ComposeNV12New(plan, k, older.data(), nl.data(), nc.data());
            if (std::memcmp(nl.data(), v.luma_scratch.data(), nl.size()) != 0 ||
                std::memcmp(nc.data(), v.chroma_scratch.data(), nc.size()) != 0) {
                if (failures < 10) {
                    std::printf("NV12 MISMATCH it %d: frame %dx%d %s, out %ux%u luma %ux%u, width %u cover %ux%u sse %d\n",
                                it, fw, fh, k.planar ? "yuv420p" : "nv12", ow, oh, plan.out_luma_width,
                                plan.out_luma_height, plan.row.width, plan.row.cover_w, plan.row.cover_h,
                                plan.row.saturate_uncovered);
                }
                failures++;
            }
            nv12_accepted++;
            continue;
        }
        RunOld(v, k);

        NewVic n;
        RunNew(n, plan, k, older.data(), g_new.data());
        if (g_old != g_new) {
            size_t first = 0;
            while (g_old[first] == g_new[first]) {
                first++;
            }
            if (failures < 10) {
                std::printf("MISMATCH it %d: frame %dx%d %s, out %ux%u luma %ux%u %s bh %u fmt %u matrix %d "
                            "cover %ux%u shift %u clamp %u..%u, first diff at byte %zu (old %02x new %02x)\n",
                            it, fw, fh, k.planar ? "yuv420p" : "nv12", ow, oh, plan.out_luma_width,
                            plan.out_luma_height, plan.block_linear ? "block" : "pitch", plan.block_height,
                            u32(k.config.output_surface_config.out_pixel_format.Value()), plan.row.matrix,
                            plan.row.cover_w, plan.row.cover_h, plan.row.r_shift, plan.row.clamp_lo,
                            plan.row.clamp_hi, first, g_old[first], g_new[first]);
            }
            failures++;
        }
    }
    std::sort(reasons.begin(), reasons.end());
    std::printf("correctness: %d cases, %d accepted by MakePlan (%d of them NV12 output), %d mismatches\n",
                iterations, accepted, nv12_accepted, failures);
    for (size_t i = 0; i < reasons.size();) {
        size_t j = i;
        while (j < reasons.size() && reasons[j] == reasons[i]) {
            j++;
        }
        std::printf("  refused %5zu x %s\n", j - i, reasons[i].c_str());
        i = j;
    }
    return failures;
}

double NowMs() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void Bench(int w, int h, bool block_linear, u32 bh, bool planar, bool nv12 = false) {
    Case k = MakeCase(w, h, true);
    k.planar = planar;
    k.tf = MakeFrame(w, h, planar);
    auto& o = k.config.output_surface_config;
    o.out_pixel_format.Assign(nv12 ? VideoPixelFormat::Y8__V8U8_N420 : VideoPixelFormat::A8B8G8R8);
    o.out_chroma_width.Assign(u32(w / 2 - 1));
    o.out_chroma_height.Assign(u32(h / 2 - 1));
    if (nv12) {
        k.config.slot_structs[0].color_matrix.matrix_enable.Assign(0);
    }
    o.out_block_kind.Assign(block_linear ? BlkKind::Generic_16Bx2 : BlkKind::Pitch);
    o.out_block_height.Assign(bh);
    VicFast::Plan plan;
    const char* why = VicFast::MakePlan(k.config, k.config.slot_structs[0], w, h, planar, true, plan);
    if (why) {
        std::printf("bench refused: %s\n", why);
        return;
    }
    const size_t gs = GuestSize(k.config);
    std::vector<u8> g_old(gs), g_new(gs);
    OldVic v;
    v.guest = g_old.data();
    (void)v.output_surface.try_resize(size_t(w) * h);
    if (nv12) {
        // New = one pass into the scratch buffers + the old pitch tail (two block copies).
        std::vector<u8> gc_old(GuestChromaSize(k.config)), gc_new(GuestChromaSize(k.config));
        v.guest_chroma = gc_old.data();
        std::vector<u8> nl(plan.out_luma_size), nc(plan.out_chroma_size);
        double best_old = 1e9, best_new = 1e9;
        for (int r = 0; r < 30; r++) {
            double t0 = NowMs();
            RunOld(v, k);
            double t1 = NowMs();
            ComposeNV12New(plan, k, v.output_surface.data(), nl.data(), nc.data());
            std::memcpy(g_new.data(), nl.data(), nl.size());
            std::memcpy(gc_new.data(), nc.data(), nc.size());
            double t2 = NowMs();
            best_old = std::min(best_old, t1 - t0);
            best_new = std::min(best_new, t2 - t1);
        }
        const bool same = std::memcmp(nl.data(), v.luma_scratch.data(), nl.size()) == 0 &&
                          std::memcmp(nc.data(), v.chroma_scratch.data(), nc.size()) == 0;
        std::printf("bench %4dx%-4d %-7s -> NV12 pitch    : old %.2f ms, new %.2f ms, %.1fx%s\n", w, h,
                    planar ? "yuv420p" : "nv12", best_old, best_new, best_old / best_new,
                    same ? "" : "  (OUTPUT DIFFERS!)");
        return;
    }
    NewVic n;
    RunOld(v, k); // warm up / allocate
    RunNew(n, plan, k, v.output_surface.data(), g_new.data());
    const int reps = 30;
    double best_old = 1e9, best_new = 1e9, sum_old = 0, sum_new = 0;
    for (int r = 0; r < reps; r++) {
        double t0 = NowMs();
        RunOld(v, k);
        double t1 = NowMs();
        RunNew(n, plan, k, v.output_surface.data(), g_new.data());
        double t2 = NowMs();
        best_old = std::min(best_old, t1 - t0);
        best_new = std::min(best_new, t2 - t1);
        sum_old += t1 - t0;
        sum_new += t2 - t1;
    }
    std::printf("bench %4dx%-4d %-7s %s %s: old %.2f ms (avg %.2f), new %.2f ms (avg %.2f), %.1fx%s\n", w, h,
                planar ? "yuv420p" : "nv12", block_linear ? "block" : "pitch",
                block_linear ? (bh == 1 ? "bh1" : ("bh" + std::to_string(bh)).c_str()) : "   ", best_old,
                sum_old / reps, best_new, sum_new / reps, best_old / best_new,
                g_old == g_new ? "" : "  (OUTPUT DIFFERS!)");
}

} // namespace

// ---- Sequence test: vic.cpp's state handling (one-pass frames, replay, re-render) ----
// Mirrors Vic::Execute / TryFastFrame / ReplayFastFrame over runs of frames with changing
// geometry, missing frames and configs the fast path refuses. After every frame the guest bytes
// must match the old path's, and at the end (after a final replay) slot_surface, output_surface
// and luma_scratch must hold exactly what the old path left in them.
constexpr size_t kCap = 400 * 300 * 2;

void Prefill(OldVic& v) {
    (void)v.slot_surface.try_resize_destructive(kCap);
    (void)v.output_surface.try_resize_destructive(kCap);
    (void)v.luma_scratch.try_resize_destructive(kCap * 8);
    (void)v.chroma_scratch.try_resize_destructive(kCap * 2);
    std::memset(v.slot_surface.data(), 0x5A, kCap * sizeof(Pixel));
    std::memset(v.output_surface.data(), 0x33, kCap * sizeof(Pixel));
    std::memset(v.luma_scratch.data(), 0x77, kCap * 8);
    std::memset(v.chroma_scratch.data(), 0x11, kCap * 2);
}

struct Key {
    u32 v[12];
    bool operator==(const Key&) const = default;
};

struct SeqNew {
    OldVic bufs;
    bool pending = false;
    std::shared_ptr<Case> fast_case;
    Key key{};
    std::vector<u8> throwaway;

    void Replay() {
        if (!pending) {
            return;
        }
        pending = false;
        const Case& k = *fast_case;
        const SlotStruct& s = k.config.slot_structs[0];
        bufs.ReadProgressiveY8__V8U8_N420(s, {}, k.tf.frame, k.planar, false);
        bufs.Blend(k.config, s, k.config.output_surface_config.out_pixel_format);
        if (!IsNV12(k.config) && k.config.output_surface_config.out_block_kind == BlkKind::Generic_16Bx2) {
            // WriteABGR(scratch_only): the luma_scratch part; the guest write goes nowhere.
            throwaway.assign(GuestSize(k.config), 0);
            u8* g = bufs.guest;
            bufs.guest = throwaway.data();
            bufs.WriteABGR(k.config.output_surface_config, k.config.output_surface_config.out_pixel_format);
            bufs.guest = g;
        }
    }

    bool TryFast(const std::shared_ptr<Case>& k, u8* guest) {
        const SlotStruct& s = k->config.slot_structs[0];
        const int fw = k->tf.frame->GetWidth(), fh = k->tf.frame->GetHeight();
        VicFast::Plan plan;
        if (VicFast::MakePlan(k->config, s, fw, fh, k->planar, true, plan)) {
            return false;
        }
        const auto& o = k->config.output_surface_config;
        const Key nk{{u32(s.surface_config.slot_surface_width) + 1, u32(s.surface_config.slot_surface_height) + 1,
                      u32(std::min(fw, s32(s.surface_config.slot_surface_width + 1))),
                      u32(std::min(fh, s32(s.surface_config.slot_surface_height + 1))), plan.row.cover_w,
                      plan.row.cover_h, u32(o.out_surface_width) + 1, u32(o.out_surface_height) + 1,
                      plan.out_luma_width, plan.out_luma_height, plan.block_linear ? 1u : 0u, plan.nv12 ? 1u : 0u}};
        if (pending && !(nk == key)) {
            Replay();
        }
        if (plan.nv12) {
            (void)bufs.luma_scratch.try_resize_destructive(plan.out_luma_size);
            (void)bufs.chroma_scratch.try_resize_destructive(plan.out_chroma_size);
            ComposeNV12New(plan, *k, bufs.output_surface.data(), bufs.luma_scratch.data(), bufs.chroma_scratch.data());
            // (the guest write after it is the old WriteY8 code; compared through the scratch)
        } else {
            if (!plan.block_linear) {
                (void)bufs.luma_scratch.try_resize_destructive(plan.out_luma_size);
            }
            NewVic n;
            RunNew(n, plan, *k, bufs.output_surface.data(), guest);
        }
        fast_case = k;
        key = nk;
        pending = true;
        return true;
    }
};

int Sequences(int count) {
    int failures = 0, fast_frames = 0, frames = 0, replays_forced = 0;
    for (int seq = 0; seq < count; seq++) {
        OldVic ref;
        SeqNew nv;
        Prefill(ref);
        Prefill(nv.bufs);
        std::shared_ptr<Case> cur;
        for (int step = 0; step < 8; step++) {
            const u32 roll = Rand(10);
            bool no_frame = false;
            if (!cur || roll < 3) {
                // New random config; often fast-eligible, sometimes not.
                const int fw = 16 + int(Rand(24)) * 8, fh = 8 + int(Rand(20)) * 2;
                cur = std::make_shared<Case>(MakeCase(fw, fh, Rand(2) == 0));
            } else if (roll < 6) {
                // Same config, a new frame of the same size.
                auto next = std::make_shared<Case>();
                next->config = cur->config;
                next->planar = cur->planar;
                next->tf = MakeFrame(cur->tf.frame->GetWidth(), cur->tf.frame->GetHeight(), cur->planar);
                cur = next;
            } else if (roll < 8) {
                no_frame = true; // the VIC runs again before a new frame is decoded
            } else {
                // Same frame source, new output rect / format (no new frame).
                auto next = std::make_shared<Case>(*cur);
                next->config.output_surface_config.out_pixel_format.Assign(
                    Rand(2) ? VideoPixelFormat::A8R8G8B8 : VideoPixelFormat::A8B8G8R8);
                if (Rand(2)) {
                    next->config.slot_structs[0].config.source_rect_right.Assign(Rand(64));
                }
                cur = next;
                no_frame = true;
            }
            const Case& k = *cur;
            const auto& o = k.config.output_surface_config;
            const u32 ow = o.out_surface_width + 1, oh = o.out_surface_height + 1;
            if (size_t(ow) * oh > kCap || size_t(k.config.slot_structs[0].surface_config.slot_surface_width + 1) *
                                                  (k.config.slot_structs[0].surface_config.slot_surface_height + 1) > kCap) {
                continue;
            }
            // Skip cases where the old SSE code itself would fault (see OldWouldCrash).
            {
                VicFast::Plan pl;
                const char* why = VicFast::MakePlan(k.config, k.config.slot_structs[0], k.tf.frame->GetWidth(),
                                                    k.tf.frame->GetHeight(), k.planar, true, pl);
                const u32 slot_w = k.config.slot_structs[0].surface_config.slot_surface_width + 1;
                if (slot_w % 2 != 0 || ow % 2 != 0) {
                    continue;
                }
                if (why && (std::string(why).find("source rect not at") != std::string::npos ||
                            std::string(why).find("larger than the frame") != std::string::npos ||
                            std::string(why).find("block height 1") != std::string::npos ||
                            std::string(why).find("larger than the surface") != std::string::npos ||
                            std::string(why).find("multiple of 4") != std::string::npos)) {
                    continue; // the old path reads/writes out of bounds there; nothing to compare
                }
            }
            frames++;
            const size_t gs = GuestSize(k.config);
            std::vector<u8> g_ref(gs), g_new;
            for (auto& b : g_ref) {
                b = u8(rng());
            }
            g_new = g_ref;
            ref.guest = g_ref.data();
            nv.bufs.guest = g_new.data();
            std::vector<u8> gc_ref(GuestChromaSize(k.config)), gc_new(GuestChromaSize(k.config));
            ref.guest_chroma = gc_ref.data();
            nv.bufs.guest_chroma = gc_new.data();
            const bool nv12 = IsNV12(k.config);
            (void)ref.output_surface.try_resize(size_t(ow) * oh);
            (void)nv.bufs.output_surface.try_resize(size_t(ow) * oh);
            const auto fmt = o.out_pixel_format.Value();

            // Reference: the old Execute.
            if (!no_frame) {
                const SlotStruct& s = k.config.slot_structs[0];
                ref.ReadProgressiveY8__V8U8_N420(s, {}, k.tf.frame, k.planar, false);
                ref.Blend(k.config, s, fmt);
            }
            WriteOld(ref, k);

            // New: Vic::Execute with vic-fast.
            if (!no_frame) {
                if (nv.TryFast(cur, g_new.data())) {
                    fast_frames++;
                } else {
                    nv.Replay();
                    const SlotStruct& s = k.config.slot_structs[0];
                    nv.bufs.ReadProgressiveY8__V8U8_N420(s, {}, k.tf.frame, k.planar, false);
                    nv.bufs.Blend(k.config, s, fmt);
                    WriteOld(nv.bufs, k);
                }
            } else {
                bool done = false;
                if (nv.pending && std::memcmp(&k.config, &nv.fast_case->config, sizeof(ConfigStruct)) == 0) {
                    // Same config: one pass again from the last frame.
                    auto again = std::make_shared<Case>();
                    again->config = k.config;
                    again->planar = nv.fast_case->planar;
                    again->tf = nv.fast_case->tf;
                    done = nv.TryFast(again, g_new.data());
                    fast_frames += done;
                }
                if (!done) {
                    replays_forced += nv.pending;
                    nv.Replay();
                    WriteOld(nv.bufs, k);
                }
            }
            if (getenv("SEQ_VERBOSE") && seq == atoi(getenv("SEQ_VERBOSE"))) {
                VicFast::Plan pl;
                const char* why = VicFast::MakePlan(k.config, k.config.slot_structs[0], k.tf.frame->GetWidth(),
                                                    k.tf.frame->GetHeight(), k.planar, true, pl);
                std::printf("  step %d roll %u no_frame %d frame %dx%d out %ux%u luma %ux%u %s bh %u matrix %d cover %ux%u: %s; pending %d, equal %d\n",
                            step, roll, no_frame, k.tf.frame->GetWidth(), k.tf.frame->GetHeight(), ow, oh,
                            u32(o.out_luma_width) + 1, u32(o.out_luma_height) + 1,
                            o.out_block_kind == BlkKind::Pitch ? "pitch" : "block", u32(o.out_block_height),
                            pl.row.matrix, pl.row.cover_w, pl.row.cover_h, why ? why : "FAST", nv.pending, g_ref == g_new);
            }
            bool same = g_ref == g_new;
            if (nv12) {
                const u32 lsz = (o.out_luma_height + 1) * Common::AlignUp(o.out_luma_width + 1, 0x10);
                const u32 csz = (o.out_chroma_height + 1) * Common::AlignUp((o.out_chroma_width + 1) * 2, 0x10);
                same = std::memcmp(ref.luma_scratch.data(), nv.bufs.luma_scratch.data(), lsz) == 0 &&
                       std::memcmp(ref.chroma_scratch.data(), nv.bufs.chroma_scratch.data(), csz) == 0;
            }
            if (!same) {
                if (failures < 10) {
                    std::printf("SEQUENCE MISMATCH seq %d step %d (no_frame %d)\n", seq, step, no_frame);
                }
                failures++;
                break;
            }
        }
        nv.Replay();
        if (std::memcmp(ref.slot_surface.data(), nv.bufs.slot_surface.data(), kCap * sizeof(Pixel)) != 0 ||
            std::memcmp(ref.output_surface.data(), nv.bufs.output_surface.data(), kCap * sizeof(Pixel)) != 0 ||
            std::memcmp(ref.luma_scratch.data(), nv.bufs.luma_scratch.data(), kCap * 8) != 0 ||
            std::memcmp(ref.chroma_scratch.data(), nv.bufs.chroma_scratch.data(), kCap * 2) != 0) {
            if (failures < 10) {
                std::printf("SEQUENCE STATE MISMATCH seq %d\n", seq);
            }
            failures++;
        }
    }
    std::printf("sequences: %d runs, %d frames (%d one-pass, %d replays before an old-path write), %d mismatches\n",
                count, frames, fast_frames, replays_forced, failures);
    return failures;
}

int main(int argc, char** argv) {
    const int iterations = argc > 1 ? std::atoi(argv[1]) : 3000;
    const int failures = Correctness(iterations) + Sequences(iterations / 4);
    if (argc > 2 && std::string(argv[2]) == "nobench") {
        return failures ? 1 : 0;
    }
    for (bool planar : {true, false}) {
        Bench(1280, 720, true, 4, planar);
        Bench(1280, 720, true, 1, planar);
        Bench(1280, 720, false, 0, planar);
        Bench(1920, 1080, true, 4, planar);
        Bench(1920, 1080, true, 1, planar);
        Bench(1920, 1080, false, 0, planar);
        Bench(1920, 1080, false, 0, planar, true);
    }
    return failures ? 1 : 0;
}
