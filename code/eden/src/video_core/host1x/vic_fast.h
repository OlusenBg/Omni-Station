// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// PS4 1.1.0 vic-fast (agent AW; default on, off: flag file vic-fast-off).
//
// The VIC path in vic.cpp runs a frame through three full-surface passes with 16-bit-per-channel
// intermediate surfaces: Read (YUV -> slot_surface, 8 bytes/pixel), Blend (colour matrix,
// slot_surface -> output_surface, 8 bytes/pixel) and WriteABGR (output_surface -> 8-bit pixels,
// then a block-linear swizzle from a scratch copy). For a 1080p frame that is ~100 MiB of memory
// traffic, which on the Jaguar (one core, ~5 GB/s) is most of the ~23 ms per frame.
//
// This header does the same arithmetic for the common case (one progressive NV12/YUV420 slot,
// output ABGR/ARGB, pitch or block-linear) in ONE pass per output row: the frame's planes are read
// once, the colour matrix runs in registers, and the 8-bit row goes straight to the guest surface
// (pitch) or into its 64x8-byte GOBs at the same offsets the old swizzles used (block-linear).
// NV12 output without the colour matrix (ComposeNV12) fills the scratch planes straight from the
// frame. The results are bit-identical to the old passes (host test: src/tools/vic-fast-test);
// vic_fast_plan.h decides when this applies, and vic.cpp keeps its old surfaces exact by replaying
// the old passes for the last one-pass frame before the old path runs again.
//
// Header-only (inline) so the host test compiles the same code; no emulator state is used here.

#pragma once

#include <cstring>
#include <utility>

#include "common/common_types.h"

#if defined(__SSE4_1__) && (defined(__x86_64__) || defined(_M_X64))
#include <immintrin.h>
#define VIC_FAST_COMPILED 1
#else
#define VIC_FAST_COMPILED 0
#endif

namespace Tegra::Host1x::VicFast {

/// One 16-bit-per-channel pixel of vic.cpp's output_surface (same layout as Host1x::Pixel).
struct Pixel16 {
    u16 r;
    u16 g;
    u16 b;
    u16 a;
};

/// Everything one output row needs. Covered = the rectangle Blend writes this frame
/// ([0, cover_w) x [0, cover_h)); every other pixel comes from the old output_surface.
struct RowParams {
    // Source frame (Read's inputs).
    const u8* luma = nullptr;
    const u8* chroma_u = nullptr; // NV12: the interleaved UV plane
    const u8* chroma_v = nullptr; // planar only
    s64 luma_stride = 0;
    s64 chroma_stride = 0; // Read uses plane 1's stride for both chroma planes
    bool planar = false;

    // Blend.
    bool matrix = false;
    s32 coeff[3][4]{}; // [output channel][input r, g, b, constant]
    u32 r_shift = 0;
    u16 clamp_lo = 0;
    u16 clamp_hi = 0;
    u16 alpha = 0; // planar_alpha (10-bit)
    u32 cover_w = 0;
    u32 cover_h = 0;

    // WriteABGR.
    bool argb = false; // A8R8G8B8: bytes B, G, R, A
    u32 width = 0;     // surface_width (bytes per row = width * 4)
    const u8* surface = nullptr; // old output_surface (Pixel16 layout), for the uncovered pixels
    u32 surface_stride = 0;
    bool saturate_uncovered = false; // WriteABGR's SSE path (packus) vs its scalar path (u8 cast)
};

/// True when all nine multiplying coefficients fit in s16: the pmaddwd path is then exact.
inline bool CoeffsFitS16(const RowParams& p) {
    for (int c = 0; c < 3; c++) {
        for (int k = 0; k < 3; k++) {
            if (p.coeff[c][k] < -32768 || p.coeff[c][k] > 32767) {
                return false;
            }
        }
    }
    return true;
}

namespace Detail {

/// Where a composed row goes. Store8 takes 8 pixels (32 bytes) at pixel x, x % 8 == 0.
struct LinearSink {
    u8* dst;
    u8* Px(u32 x) const {
        return dst + size_t(x) * 4;
    }
#if VIC_FAST_COMPILED
    void Store8(u32 x, __m128i a, __m128i b) const {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + size_t(x) * 4), a);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + size_t(x) * 4 + 16), b);
    }
#endif
};

/// One row of a block-linear surface (base = surface + BlockLinearLayout::RowOffset(y)). Inside a
/// GOB the four 16-byte pieces of a 64-byte row sit at +0, +32, +256, +288 (pdep of the x bits);
/// GOBs follow each other every 1 << x_shift bytes.
struct GobSink {
    u8* base;
    u32 x_shift;
    u8* Px(u32 x) const {
        const u32 xb = x * 4;
        constexpr u32 piece[4] = {0, 32, 256, 288};
        return base + (size_t(xb >> 6) << x_shift) + piece[(xb >> 4) & 3] + (xb & 15);
    }
#if VIC_FAST_COMPILED
    void Store8(u32 x, __m128i a, __m128i b) const {
        u8* q = base + (size_t(x >> 4) << x_shift) + ((x & 8) ? 256 : 0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(q), a);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(q + 32), b);
    }
#endif
};

/// Old Blend (SSE semantics) + WriteABGR for one channel value: 32-bit wrapping sum, arithmetic
/// shifts, unsigned saturation to 16 bits (packus_epi32), max(lo) then min(hi), >> 2 (<= 255).
inline u8 MatrixChannel(const s32* c, u32 r0, u32 g0, u32 b0, u32 shift, u16 lo, u16 hi) {
    u32 sum = r0 * u32(c[0]) + g0 * u32(c[1]) + b0 * u32(c[2]);
    s32 v = s32(sum) >> shift;
    v = s32(u32(v) + u32(c[3])) >> 8;
    u32 w = v < 0 ? 0u : (v > 65535 ? 65535u : u32(v));
    w = w < lo ? lo : w;
    w = w > hi ? hi : w;
    return u8(w >> 2);
}

inline void StorePixel(u8* dst, u8 r, u8 g, u8 b, u8 a, bool argb) {
    if (argb) {
        dst[0] = b;
        dst[1] = g;
        dst[2] = r;
        dst[3] = a;
    } else {
        dst[0] = r;
        dst[1] = g;
        dst[2] = b;
        dst[3] = a;
    }
}

inline u8 Uncovered(u16 v, bool saturate) {
    const u32 s = u32(v) >> 2;
    return saturate ? u8(s > 255 ? 255 : s) : u8(s);
}

/// Scalar version of one covered pixel (used for the row tail and without SSE4.1).
inline void CoveredPixel(const RowParams& p, const u8* luma_row, const u8* cu_row,
                         const u8* cv_row, u32 x, u8* dst) {
    const u32 r0 = u32(luma_row[x]) << 2;
    u32 g0, b0;
    if (p.planar) {
        g0 = u32(cu_row[x / 2]) << 2;
        b0 = u32(cv_row[x / 2]) << 2;
    } else {
        g0 = u32(cu_row[(x & ~1u) + 0]) << 2;
        b0 = u32(cu_row[(x & ~1u) + 1]) << 2;
    }
    if (p.matrix) {
        const u8 r = MatrixChannel(p.coeff[0], r0, g0, b0, p.r_shift, p.clamp_lo, p.clamp_hi);
        const u8 g = MatrixChannel(p.coeff[1], r0, g0, b0, p.r_shift, p.clamp_lo, p.clamp_hi);
        const u8 b = MatrixChannel(p.coeff[2], r0, g0, b0, p.r_shift, p.clamp_lo, p.clamp_hi);
        u32 a = p.alpha;
        a = a < p.clamp_lo ? p.clamp_lo : a;
        a = a > p.clamp_hi ? p.clamp_hi : a;
        StorePixel(dst, r, g, b, u8(a >> 2), p.argb);
    } else {
        StorePixel(dst, u8(r0 >> 2), u8(g0 >> 2), u8(b0 >> 2), u8(p.alpha >> 2), p.argb);
    }
}

#if VIC_FAST_COMPILED
/// 8 covered pixels at x (x even): returns the 16-bit lanes of R0 (luma << 2) and the chroma
/// pairs (G0, B0) << 2 for the 4 chroma samples.
inline void Load8(const RowParams& p, const u8* luma_row, const u8* cu_row, const u8* cv_row,
                  u32 x, __m128i& l16, __m128i& uv16) {
    l16 = _mm_slli_epi16(_mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(luma_row + x))), 2);
    __m128i uv8;
    if (p.planar) {
        u32 u4, v4;
        std::memcpy(&u4, cu_row + x / 2, 4);
        std::memcpy(&v4, cv_row + x / 2, 4);
        uv8 = _mm_unpacklo_epi8(_mm_cvtsi32_si128(s32(u4)), _mm_cvtsi32_si128(s32(v4)));
    } else {
        uv8 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(cu_row + x));
    }
    uv16 = _mm_slli_epi16(_mm_cvtepu8_epi16(uv8), 2);
}

/// Sum (32-bit, 8 pixels as lo/hi) -> the old Blend's per-channel result >> 2, as 16-bit lanes.
inline __m128i Finish(__m128i lo, __m128i hi, __m128i shift, __m128i c3, __m128i clo, __m128i chi) {
    lo = _mm_srai_epi32(_mm_add_epi32(_mm_sra_epi32(lo, shift), c3), 8);
    hi = _mm_srai_epi32(_mm_add_epi32(_mm_sra_epi32(hi, shift), c3), 8);
    __m128i v = _mm_packus_epi32(lo, hi);
    v = _mm_min_epu16(_mm_max_epu16(v, clo), chi);
    return _mm_srli_epi16(v, 2);
}

template <class Sink>
inline void Store8(const Sink& sink, u32 x, __m128i r, __m128i g, __m128i b, __m128i a_hi, bool argb) {
    if (argb) {
        std::swap(r, b);
    }
    const __m128i rg = _mm_or_si128(r, _mm_slli_epi16(g, 8));
    const __m128i ba = _mm_or_si128(b, a_hi);
    sink.Store8(x, _mm_unpacklo_epi16(rg, ba), _mm_unpackhi_epi16(rg, ba));
}

template <bool S16, class Sink>
inline u32 CoveredSimd(const RowParams& p, const u8* luma_row, const u8* cu_row, const u8* cv_row,
                       u32 end, const Sink& dst) {
    const __m128i shift = _mm_cvtsi32_si128(s32(p.r_shift));
    const __m128i clo = _mm_set1_epi16(s16(p.clamp_lo));
    const __m128i chi = _mm_set1_epi16(s16(p.clamp_hi));
    u32 a = p.alpha;
    a = a < p.clamp_lo ? p.clamp_lo : a;
    a = a > p.clamp_hi ? p.clamp_hi : a;
    const __m128i a_hi = _mm_set1_epi16(s16((a >> 2) << 8));
    __m128i c0[3], cgb[3], c1[3], c2[3], c3[3];
    for (int c = 0; c < 3; c++) {
        c3[c] = _mm_set1_epi32(p.coeff[c][3]);
        if constexpr (S16) {
            c0[c] = _mm_set1_epi16(s16(p.coeff[c][0]));
            cgb[c] = _mm_set1_epi32(s32((u32(u16(s16(p.coeff[c][2]))) << 16) | u32(u16(s16(p.coeff[c][1])))));
        } else {
            c0[c] = _mm_set1_epi32(p.coeff[c][0]);
            c1[c] = _mm_set1_epi32(p.coeff[c][1]);
            c2[c] = _mm_set1_epi32(p.coeff[c][2]);
        }
    }
    const __m128i low16 = _mm_set1_epi32(0xFFFF);
    u32 x = 0;
    for (; x + 8 <= end; x += 8) {
        __m128i l16, uv16;
        Load8(p, luma_row, cu_row, cv_row, x, l16, uv16);
        __m128i out[3];
        if constexpr (S16) {
            for (int c = 0; c < 3; c++) {
                const __m128i ch = _mm_madd_epi16(uv16, cgb[c]); // G0*c1 + B0*c2, 4 samples
                const __m128i pl = _mm_mullo_epi16(l16, c0[c]);
                const __m128i ph = _mm_mulhi_epi16(l16, c0[c]);
                const __m128i lo = _mm_add_epi32(_mm_unpacklo_epi16(pl, ph), _mm_unpacklo_epi32(ch, ch));
                const __m128i hi = _mm_add_epi32(_mm_unpackhi_epi16(pl, ph), _mm_unpackhi_epi32(ch, ch));
                out[c] = Finish(lo, hi, shift, c3[c], clo, chi);
            }
        } else {
            const __m128i l_lo = _mm_cvtepu16_epi32(l16);
            const __m128i l_hi = _mm_cvtepu16_epi32(_mm_srli_si128(l16, 8));
            const __m128i g32 = _mm_and_si128(uv16, low16);
            const __m128i b32 = _mm_srli_epi32(uv16, 16);
            for (int c = 0; c < 3; c++) {
                const __m128i ch = _mm_add_epi32(_mm_mullo_epi32(g32, c1[c]), _mm_mullo_epi32(b32, c2[c]));
                const __m128i lo = _mm_add_epi32(_mm_mullo_epi32(l_lo, c0[c]), _mm_unpacklo_epi32(ch, ch));
                const __m128i hi = _mm_add_epi32(_mm_mullo_epi32(l_hi, c0[c]), _mm_unpackhi_epi32(ch, ch));
                out[c] = Finish(lo, hi, shift, c3[c], clo, chi);
            }
        }
        Store8(dst, x, out[0], out[1], out[2], a_hi, p.argb);
    }
    return x;
}

/// The common case, all exact (host test): coefficients in s16 (pmaddwd/pmullw/pmulhw are exact)
/// and the constant column folded into the sum. Old: v = ((s >> sh) + c3) >> 8, then
/// min(max(sat16(v), lo), hi) >> 2. Nested floor shifts combine, and >> 2 is monotone so it moves
/// inside the clamp: byte = min(max(sat16((s + (c3 << sh)) >> (sh + 10)), lo >> 2), hi >> 2),
/// provided s + (c3 << sh) can't overflow (FoldOk). The chroma part is computed once per chroma
/// sample (2 pixels), the luma product once per pixel when all three rows share c0 (YUV->RGB).
template <bool PLANAR, bool ARGB, bool SAME_C0, class Sink>
inline u32 CoveredFold(const RowParams& p, const u8* luma_row, const u8* cu_row, const u8* cv_row,
                       u32 end, const Sink& dst) {
    const __m128i shift = _mm_cvtsi32_si128(s32(p.r_shift + 10));
    const __m128i clo = _mm_set1_epi16(s16(p.clamp_lo >> 2));
    const __m128i chi = _mm_set1_epi16(s16(p.clamp_hi >> 2));
    u32 a = p.alpha;
    a = a < p.clamp_lo ? p.clamp_lo : a;
    a = a > p.clamp_hi ? p.clamp_hi : a;
    const __m128i a_hi = _mm_set1_epi16(s16((a >> 2) << 8));
    __m128i c0[3], cgb[3], cst[3];
    for (int c = 0; c < 3; c++) {
        c0[c] = _mm_set1_epi16(s16(p.coeff[c][0]));
        cgb[c] = _mm_set1_epi32(s32((u32(u16(s16(p.coeff[c][2]))) << 16) | u32(u16(s16(p.coeff[c][1])))));
        cst[c] = _mm_set1_epi32(s32(u32(p.coeff[c][3]) << p.r_shift));
    }
    u32 x = 0;
    for (; x + 8 <= end; x += 8) {
        const __m128i l16 = _mm_slli_epi16(
            _mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(luma_row + x))), 2);
        __m128i uv8;
        if constexpr (PLANAR) {
            u32 u4, v4;
            std::memcpy(&u4, cu_row + x / 2, 4);
            std::memcpy(&v4, cv_row + x / 2, 4);
            uv8 = _mm_unpacklo_epi8(_mm_cvtsi32_si128(s32(u4)), _mm_cvtsi32_si128(s32(v4)));
        } else {
            uv8 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(cu_row + x));
        }
        const __m128i uv16 = _mm_slli_epi16(_mm_cvtepu8_epi16(uv8), 2);
        __m128i l_lo{}, l_hi{};
        if constexpr (SAME_C0) {
            const __m128i pl = _mm_mullo_epi16(l16, c0[0]);
            const __m128i ph = _mm_mulhi_epi16(l16, c0[0]);
            l_lo = _mm_unpacklo_epi16(pl, ph);
            l_hi = _mm_unpackhi_epi16(pl, ph);
        }
        __m128i out[3];
        for (int c = 0; c < 3; c++) {
            if constexpr (!SAME_C0) {
                const __m128i pl = _mm_mullo_epi16(l16, c0[c]);
                const __m128i ph = _mm_mulhi_epi16(l16, c0[c]);
                l_lo = _mm_unpacklo_epi16(pl, ph);
                l_hi = _mm_unpackhi_epi16(pl, ph);
            }
            const __m128i d = _mm_add_epi32(_mm_madd_epi16(uv16, cgb[c]), cst[c]);
            const __m128i lo = _mm_sra_epi32(_mm_add_epi32(l_lo, _mm_unpacklo_epi32(d, d)), shift);
            const __m128i hi = _mm_sra_epi32(_mm_add_epi32(l_hi, _mm_unpackhi_epi32(d, d)), shift);
            out[c] = _mm_min_epu16(_mm_max_epu16(_mm_packus_epi32(lo, hi), clo), chi);
        }
        const __m128i r = ARGB ? out[2] : out[0];
        const __m128i b = ARGB ? out[0] : out[2];
        const __m128i rg = _mm_or_si128(r, _mm_slli_epi16(out[1], 8));
        const __m128i ba = _mm_or_si128(b, a_hi);
        dst.Store8(x, _mm_unpacklo_epi16(rg, ba), _mm_unpackhi_epi16(rg, ba));
    }
    return x;
}

/// CoveredFold is exact when every coefficient fits s16 and s + (c3 << shift) fits s32
/// (|s| <= 3 * 1020 * 32768 with 10-bit inputs).
inline bool FoldOk(const RowParams& p) {
    if (!CoeffsFitS16(p)) {
        return false;
    }
    constexpr s64 max_sum = 3LL * 1020 * 32768;
    for (int c = 0; c < 3; c++) {
        const s64 cst = s64(p.coeff[c][3]) * (s64(1) << p.r_shift);
        const s64 mag = cst < 0 ? -cst : cst;
        if (mag + max_sum > s64(0x7FFFFFFF)) {
            return false;
        }
    }
    return true;
}

template <bool PLANAR, bool ARGB, class Sink>
inline u32 CoveredFoldC0(const RowParams& p, const u8* luma_row, const u8* cu_row, const u8* cv_row,
                         u32 end, const Sink& dst) {
    const bool same_c0 = p.coeff[0][0] == p.coeff[1][0] && p.coeff[0][0] == p.coeff[2][0];
    return same_c0 ? CoveredFold<PLANAR, ARGB, true>(p, luma_row, cu_row, cv_row, end, dst)
                   : CoveredFold<PLANAR, ARGB, false>(p, luma_row, cu_row, cv_row, end, dst);
}

template <class Sink>
inline u32 CoveredFast(const RowParams& p, const u8* luma_row, const u8* cu_row, const u8* cv_row,
                       u32 end, const Sink& dst) {
    if (p.planar) {
        return p.argb ? CoveredFoldC0<true, true>(p, luma_row, cu_row, cv_row, end, dst)
                      : CoveredFoldC0<true, false>(p, luma_row, cu_row, cv_row, end, dst);
    }
    return p.argb ? CoveredFoldC0<false, true>(p, luma_row, cu_row, cv_row, end, dst)
                  : CoveredFoldC0<false, false>(p, luma_row, cu_row, cv_row, end, dst);
}

template <class Sink>
inline u32 CopySimd(const RowParams& p, const u8* luma_row, const u8* cu_row, const u8* cv_row,
                    u32 end, const Sink& dst) {
    const __m128i a_hi = _mm_set1_epi16(s16(u32(p.alpha >> 2) << 8));
    u32 x = 0;
    for (; x + 8 <= end; x += 8) {
        __m128i l16, uv16;
        Load8(p, luma_row, cu_row, cv_row, x, l16, uv16);
        l16 = _mm_srli_epi16(l16, 2);
        uv16 = _mm_srli_epi16(uv16, 2); // [u0 v0 u1 v1 ...] as 16-bit lanes
        // uv16 lanes: u0 v0 u1 v1 u2 v2 u3 v3 -> uu: u0 u0 u1 u1 u2 u2 u3 u3, vv: v0 v0 v1 v1 ...
        const __m128i uu = _mm_shufflelo_epi16(_mm_shufflehi_epi16(uv16, 0xA0), 0xA0);
        const __m128i vv = _mm_shufflelo_epi16(_mm_shufflehi_epi16(uv16, 0xF5), 0xF5);
        Store8(dst, x, l16, uu, vv, a_hi, p.argb);
    }
    return x;
}
#endif

} // namespace Detail

/// Writes row y of the WriteABGR output (p.width pixels) through the sink.
template <class Sink>
inline void ComposeRow(const RowParams& p, u32 y, const Sink& dst) {
    u32 x = 0;
    if (y < p.cover_h) {
        const u32 end = p.cover_w < p.width ? p.cover_w : p.width;
        const u8* luma_row = p.luma + s64(y) * p.luma_stride;
        const u8* cu_row = p.chroma_u + s64(y / 2) * p.chroma_stride;
        const u8* cv_row = p.planar ? p.chroma_v + s64(y / 2) * p.chroma_stride : nullptr;
#if VIC_FAST_COMPILED
        if (p.matrix) {
            if (Detail::FoldOk(p)) {
                x = Detail::CoveredFast(p, luma_row, cu_row, cv_row, end, dst);
            } else if (CoeffsFitS16(p)) {
                x = Detail::CoveredSimd<true>(p, luma_row, cu_row, cv_row, end, dst);
            } else {
                x = Detail::CoveredSimd<false>(p, luma_row, cu_row, cv_row, end, dst);
            }
        } else {
            x = Detail::CopySimd(p, luma_row, cu_row, cv_row, end, dst);
        }
#endif
        for (; x < end; x++) {
            Detail::CoveredPixel(p, luma_row, cu_row, cv_row, x, dst.Px(x));
        }
    }
    const u8* src = p.surface + size_t(y) * p.surface_stride * sizeof(Pixel16);
    for (; x < p.width; x++) {
        Pixel16 px;
        std::memcpy(&px, src + size_t(x) * sizeof(Pixel16), sizeof(Pixel16));
        Detail::StorePixel(dst.Px(x), Detail::Uncovered(px.r, p.saturate_uncovered),
                           Detail::Uncovered(px.g, p.saturate_uncovered),
                           Detail::Uncovered(px.b, p.saturate_uncovered),
                           Detail::Uncovered(px.a, p.saturate_uncovered), p.argb);
    }
}

/// Y8__V8U8_N420 output: what WriteY8__V8U8_N420's Decode puts in the luma/chroma scratch
/// buffers, for a frame Blend copies without the colour matrix (MakePlan: matrix off, even width).
/// Decode's SSE path (p.saturate_uncovered, width % 16 == 0) writes chroma from even rows only and
/// saturates; its scalar path writes chroma from every row (the odd row's values win) and
/// truncates. Covered pixels are identical either way; the loop below follows the chosen path.
inline void ComposeNV12(const RowParams& p, u32 height, u8* out_luma, u32 luma_stride, u8* out_chroma,
                        u32 chroma_stride) {
    const bool sse = p.saturate_uncovered;
    for (u32 y = 0; y < height; y++) {
        u8* lrow = out_luma + size_t(y) * luma_stride;
        u8* crow = out_chroma + size_t(y / 2) * chroma_stride;
        const bool write_chroma = !sse || y % 2 == 0;
        u32 x = 0;
        u32 cx = 0; // first chroma byte not yet written (even)
        if (y < p.cover_h) {
            const u32 end = p.cover_w < p.width ? p.cover_w : p.width;
            const u8* luma_row = p.luma + s64(y) * p.luma_stride;
            const u8* cu_row = p.chroma_u + s64(y / 2) * p.chroma_stride;
            std::memcpy(lrow, luma_row, end);
            if (write_chroma) {
                cx = (end + 1) & ~1u; // the pixel pair of an odd end is covered (its x is even)
                if (p.planar) {
                    const u8* cv_row = p.chroma_v + s64(y / 2) * p.chroma_stride;
                    u32 i = 0;
#if VIC_FAST_COMPILED
                    for (; i + 16 <= end; i += 16) {
                        const __m128i u = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(cu_row + i / 2));
                        const __m128i v = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(cv_row + i / 2));
                        _mm_storeu_si128(reinterpret_cast<__m128i*>(crow + i), _mm_unpacklo_epi8(u, v));
                    }
#endif
                    for (; i < cx; i += 2) {
                        crow[i] = cu_row[i / 2];
                        crow[i + 1] = cv_row[i / 2];
                    }
                } else {
                    std::memcpy(crow, cu_row, cx);
                }
            }
            x = end;
        }
        const u8* src = p.surface + size_t(y) * p.surface_stride * sizeof(Pixel16);
        for (; x < p.width; x++) {
            Pixel16 px;
            std::memcpy(&px, src + size_t(x) * sizeof(Pixel16), sizeof(Pixel16));
            lrow[x] = Detail::Uncovered(px.r, sse);
        }
        if (write_chroma) {
            for (; cx < p.width; cx += 2) {
                Pixel16 px;
                std::memcpy(&px, src + size_t(cx) * sizeof(Pixel16), sizeof(Pixel16));
                crow[cx] = Detail::Uncovered(px.g, sse);
                crow[cx + 1] = Detail::Uncovered(px.b, sse);
            }
        }
    }
}

/// Pitch output: rows of p.width * 4 bytes at out + y * out_stride (as WriteABGR's Decode).
inline void WritePitch(const RowParams& p, u8* out, u32 out_stride, u32 y_begin, u32 y_end) {
    for (u32 y = y_begin; y < y_end; y++) {
        ComposeRow(p, y, Detail::LinearSink{out + size_t(y) * out_stride});
    }
}

/// Block-linear output: the byte offsets of vic.cpp's block-linear writes for width % 4 == 0:
/// Texture::SwizzleTexture(out, linear, 4, width, height, 1, block_height, 0, 1) (16-byte units,
/// SwizzleImpl<true, 16>), and for block_height == 1 its own SwizzleSurface, which lands on the
/// same offsets when width % 16 == 0 (MakePlan requires that; the host test checks both).
struct BlockLinearLayout {
    u32 block_height = 0;
    u32 block_size = 0;
    u32 x_shift = 0;

    void Build(u32 width, u32 block_height_log2) {
        block_height = block_height_log2;
        const u32 stride = ((width + 1) & ~1u) * 4; // AlignUpLog2(width, 1) * bytes_per_pixel
        const u32 gobs_in_x = (stride + 63) >> 6;   // DivCeilLog2(stride, GOB_SIZE_X_SHIFT)
        block_size = gobs_in_x << (9 + block_height);
        x_shift = 9 + block_height;
    }

    u32 RowOffset(u32 line) const {
        // pdep<SWIZZLE_Y_BITS = 0b011010000>(line): bits 0,1,2 of line -> bits 4,6,7.
        const u32 swizzled_y = ((line & 1u) << 4) | ((line & 2u) << 5) | ((line & 4u) << 5);
        const u32 block_y = line >> 3;
        const u32 mask = (1u << block_height) - 1;
        const u32 offset_y = (block_y >> block_height) * block_size + ((block_y & mask) << 9);
        return offset_y + swizzled_y;
    }
};

inline void WriteBlockLinear(const RowParams& p, const BlockLinearLayout& layout, u8* out,
                             u32 y_begin, u32 y_end) {
    for (u32 y = y_begin; y < y_end; y++) {
        ComposeRow(p, y, Detail::GobSink{out + layout.RowOffset(y), layout.x_shift});
    }
}

} // namespace Tegra::Host1x::VicFast
