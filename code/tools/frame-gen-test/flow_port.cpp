// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 1.1.0 (agent BG): a line-by-line C++ port of the Smooth frames shaders
// (video_core/host_shaders/vulkan_ps4_fg_{luma,down,coarse,refine,median,final}.comp and
// vulkan_ps4_fg_warp.frag), with their work-group structure: each "dispatch" below loops over the
// work groups, each barrier() is the end of a phase over all threads of the group, shared arrays are
// locals of the group, float maths in fp32 in the shaders' order. flow_test.py runs it and compares
// every image with the numpy reference (flow_ref.py). No GPU: texture filtering is exact here (the
// GPU's 8-bit filter weights are within the test's tolerance).
//
//   flow_port W H h.rgba f.rgba out_prefix   -> out_prefix.{l0h,l0f,l1h,coarse,field,med,final,glob} (float32)
//                                               and out_prefix.rgba (the generated frame)

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

struct vec2 {
    float x = 0, y = 0;
};
struct vec3 {
    float x = 0, y = 0, z = 0;
};
struct vec4 {
    float x = 0, y = 0, z = 0, w = 0;
};
struct ivec2 {
    int x = 0, y = 0;
};

vec3 operator+(vec3 a, vec3 b) {
    return {a.x + b.x, a.y + b.y, a.z + b.z};
}
vec3 operator-(vec3 a, vec3 b) {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}
vec3 operator*(vec3 a, float s) {
    return {a.x * s, a.y * s, a.z * s};
}
vec2 operator+(vec2 a, vec2 b) {
    return {a.x + b.x, a.y + b.y};
}
vec2 operator-(vec2 a, vec2 b) {
    return {a.x - b.x, a.y - b.y};
}
vec2 operator*(vec2 a, float s) {
    return {a.x * s, a.y * s};
}
vec4 mix(vec4 a, vec4 b, float t) {
    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t};
}
vec3 mix(vec3 a, vec3 b, float t) {
    return a + (b - a) * t;
}
float dot(vec3 a, vec3 b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}
float length(vec2 v) {
    return std::sqrt(v.x * v.x + v.y * v.y);
}
int clampi(int v, int lo, int hi) {
    return std::min(std::max(v, lo), hi);
}
float clampf(float v, float lo, float hi) {
    return std::min(std::max(v, lo), hi);
}

// ---- constants (the shaders' FG_* constants; flow_test.py checks the shaders against the reference)
constexpr int FG_COARSE_R = 4;
constexpr float FG_LAMBDA_C = 0.002f;
constexpr int FG_REFINE_R = 2;
constexpr int FG_WIN = 19;
constexpr int ESIDE = 2 * FG_REFINE_R + 1;
constexpr float FG_LAMBDA_R = 0.0005f;
constexpr float FG_E0 = 1.0f, FG_E1 = 3.0f, FG_S0 = 0.03f, FG_S1 = 0.10f, FG_MAX_MOTION = 8.0f;
constexpr float FG_CUT_MEAN = 0.08f, FG_CUT_BLOCK = 0.10f, FG_CUT_FRAC = 0.5f, FG_CUT_UNREL = 0.6f;
constexpr float FG_D0 = 0.04f, FG_D1 = 0.16f, FG_Z0 = 0.004f, FG_Z1 = 0.02f;
const vec3 LUMA{0.299f, 0.587f, 0.114f};

/// A storage image (r32f or rgba32f), imageLoad/imageStore.
struct Image {
    int w = 0, h = 0;
    std::vector<vec4> px;
    Image(int w_, int h_) : w(w_), h(h_), px(size_t(w_) * size_t(h_)) {}
    vec4 load(ivec2 p) const {
        if (p.x < 0 || p.y < 0 || p.x >= w || p.y >= h) {
            std::fprintf(stderr, "out-of-bounds imageLoad (%d,%d) on %dx%d\n", p.x, p.y, w, h);
            std::abort();
        }
        return px[size_t(p.y) * size_t(w) + size_t(p.x)];
    }
    void store(ivec2 p, vec4 v) {
        if (p.x < 0 || p.y < 0 || p.x >= w || p.y >= h) {
            std::fprintf(stderr, "out-of-bounds imageStore (%d,%d) on %dx%d\n", p.x, p.y, w, h);
            std::abort();
        }
        px[size_t(p.y) * size_t(w) + size_t(p.x)] = v;
    }
};

/// An RGBA8 texture with a linear clamp-to-edge sampler.
struct Texture {
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;
    vec3 fetch(int x, int y) const {
        x = clampi(x, 0, w - 1);
        y = clampi(y, 0, h - 1);
        const uint8_t* p = &rgba[(size_t(y) * size_t(w) + size_t(x)) * 4];
        return {p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f};
    }
    /// textureLod(tex, uv, 0) with normalized uv.
    vec3 sample(vec2 uv) const {
        const float tx = uv.x * float(w) - 0.5f, ty = uv.y * float(h) - 0.5f;
        const float x0 = std::floor(tx), y0 = std::floor(ty);
        const float fx = tx - x0, fy = ty - y0;
        const int ix = int(x0), iy = int(y0);
        const vec3 t = mix(fetch(ix, iy), fetch(ix + 1, iy), fx);
        const vec3 b = mix(fetch(ix, iy + 1), fetch(ix + 1, iy + 1), fx);
        return mix(t, b, fy);
    }
};

struct Dims {
    int W0, H0, W1, H1; // lv
    int CW, CH, RW, RH; // grid
};

// ---- vulkan_ps4_fg_luma.comp (8x8 groups) ----
float BlockLuma(const Texture& src, ivec2 p, vec2 inv) {
    vec3 sum{};
    for (int dy = 0; dy < 2; dy++)
        for (int dx = 0; dx < 2; dx++) {
            const vec2 corner{float(4 * p.x + 1 + 2 * dx), float(4 * p.y + 1 + 2 * dy)};
            sum = sum + src.sample({corner.x * inv.x, corner.y * inv.y});
        }
    return dot(sum * 0.25f, LUMA);
}
void Luma(const Dims& d, const Texture& h, const Texture& f, Image& l0h, Image& l0f) {
    const vec2 inv{1.0f / float(f.w), 1.0f / float(f.h)};
    for (int y = 0; y < d.H0; y++)
        for (int x = 0; x < d.W0; x++) {
            l0h.store({x, y}, {BlockLuma(h, {x, y}, inv), 0, 0, 0});
            l0f.store({x, y}, {BlockLuma(f, {x, y}, inv), 0, 0, 0});
        }
}

// ---- vulkan_ps4_fg_down.comp ----
void Down(const Dims& d, const Image& l0h, const Image& l0f, Image& l1h, Image& l1f) {
    for (int y = 0; y < d.H1; y++)
        for (int x = 0; x < d.W1; x++) {
            float sh = 0, sf = 0;
            for (int j = 0; j < 4; j++)
                for (int i = 0; i < 4; i++) {
                    const ivec2 q{clampi(4 * x + i, 0, d.W0 - 1), clampi(4 * y + j, 0, d.H0 - 1)};
                    sh += l0h.load(q).x;
                    sf += l0f.load(q).x;
                }
            l1h.store({x, y}, {sh * (1.0f / 16.0f), 0, 0, 0});
            l1f.store({x, y}, {sf * (1.0f / 16.0f), 0, 0, 0});
        }
}

// ---- vulkan_ps4_fg_coarse.comp (one group of 64 per coarse block) ----
void Coarse(const Dims& d, const Image& l1h, const Image& l1f, Image& coarse) {
    constexpr int SIDE = 2 * FG_COARSE_R + 1, CANDS = SIDE * SIDE;
    for (int by = 0; by < d.CH; by++)
        for (int bx = 0; bx < d.CW; bx++) {
            std::array<float, 2 * CANDS> cost{};
            std::array<vec2, 2> best{};
            for (int tid = 0; tid < 64; tid++)
                for (int c = tid; c < 2 * CANDS; c += 64) {
                    const int dir = c / CANDS, k = c - dir * CANDS;
                    const ivec2 dd{k % SIDE - FG_COARSE_R, k / SIDE - FG_COARSE_R};
                    float sad = 0;
                    for (int j = 0; j < 4; j++)
                        for (int i = 0; i < 4; i++) {
                            const ivec2 p{4 * bx + i, 4 * by + j};
                            const ivec2 pa{clampi(p.x, 0, d.W1 - 1), clampi(p.y, 0, d.H1 - 1)};
                            const ivec2 pb{clampi(p.x + dd.x, 0, d.W1 - 1), clampi(p.y + dd.y, 0, d.H1 - 1)};
                            const float a = dir == 0 ? l1h.load(pa).x : l1f.load(pa).x;
                            const float b = dir == 0 ? l1f.load(pb).x : l1h.load(pb).x;
                            sad += std::fabs(a - b);
                        }
                    cost[size_t(c)] = sad * (1.0f / 16.0f) + FG_LAMBDA_C * float(std::abs(dd.x) + std::abs(dd.y));
                }
            // barrier()
            for (int tid = 0; tid < 2; tid++) {
                int bi = 0;
                float bc = cost[size_t(tid * CANDS)];
                for (int k = 1; k < CANDS; k++) {
                    const float v = cost[size_t(tid * CANDS + k)];
                    if (v < bc) {
                        bc = v;
                        bi = k;
                    }
                }
                best[size_t(tid)] = {float(bi % SIDE - FG_COARSE_R), float(bi / SIDE - FG_COARSE_R)};
            }
            // barrier()
            coarse.store({bx, by}, {best[0].x, best[0].y, best[1].x, best[1].y});
        }
}

// ---- vulkan_ps4_fg_refine.comp (one group of 64 per refine block) ----
constexpr int RSIDE = 8 + 2 * FG_WIN;
struct RefineShared {
    std::array<float, RSIDE * RSIDE> win_h{}, win_f{};
    float Sad(int dir, ivec2 v) const {
        v = {clampi(v.x, -FG_WIN, FG_WIN), clampi(v.y, -FG_WIN, FG_WIN)};
        float sad = 0;
        for (int j = 0; j < 8; j++)
            for (int i = 0; i < 8; i++) {
                const int ia = (j + FG_WIN) * RSIDE + (i + FG_WIN);
                const int ib = (j + FG_WIN + v.y) * RSIDE + (i + FG_WIN + v.x);
                const float a = dir == 0 ? win_h[size_t(ia)] : win_f[size_t(ia)];
                const float b = dir == 0 ? win_f[size_t(ib)] : win_h[size_t(ib)];
                sad += std::fabs(a - b);
            }
        return sad * (1.0f / 64.0f);
    }
};
float Parabola(float cm, float c0, float cp) {
    const float den = cm - 2.0f * c0 + cp;
    return den > 1e-6f ? clampf(0.5f * (cm - cp) / den, -0.5f, 0.5f) : 0.0f;
}
ivec2 ClampCand(ivec2 v) {
    return {clampi(v.x, -(FG_WIN - 1), FG_WIN - 1), clampi(v.y, -(FG_WIN - 1), FG_WIN - 1)};
}
void Refine(const Dims& d, const Image& l0h, const Image& l0f, const Image& coarse, Image& field, Image& costs) {
    constexpr int CANDS = 6 * ESIDE * ESIDE;
    for (int by = 0; by < d.RH; by++)
        for (int bx = 0; bx < d.RW; bx++) {
            RefineShared sh;
            std::array<float, 2 * CANDS> cost{};
            ivec2 pred[2][6];
            ivec2 best[2];
            float sub[2][5];
            const ivec2 origin{8 * bx - FG_WIN, 8 * by - FG_WIN};
            for (int tid = 0; tid < 64; tid++) {
                for (int idx = tid; idx < RSIDE * RSIDE; idx += 64) {
                    const ivec2 q{clampi(origin.x + idx % RSIDE, 0, d.W0 - 1), clampi(origin.y + idx / RSIDE, 0, d.H0 - 1)};
                    sh.win_h[size_t(idx)] = l0h.load(q).x;
                    sh.win_f[size_t(idx)] = l0f.load(q).x;
                }
                if (tid < 12) {
                    const int dir = tid / 6, k = tid - dir * 6;
                    const ivec2 cb{bx >> 1, by >> 1};
                    ivec2 at = cb;
                    if (k == 1) at = {std::max(cb.x - 1, 0), cb.y};
                    if (k == 2) at = {std::min(cb.x + 1, d.CW - 1), cb.y};
                    if (k == 3) at = {cb.x, std::max(cb.y - 1, 0)};
                    if (k == 4) at = {cb.x, std::min(cb.y + 1, d.CH - 1)};
                    const vec4 c = coarse.load(at);
                    pred[dir][k] = k == 5 ? ivec2{0, 0}
                                          : ivec2{4 * int(dir == 0 ? c.x : c.z), 4 * int(dir == 0 ? c.y : c.w)};
                }
            }
            // barrier()
            for (int tid = 0; tid < 64; tid++)
                for (int c = tid; c < 2 * CANDS; c += 64) {
                    const int dir = c / CANDS, k = c - dir * CANDS, e = k % (ESIDE * ESIDE);
                    const ivec2 p = pred[dir][k / (ESIDE * ESIDE)];
                    const ivec2 v = ClampCand({p.x + e % ESIDE - FG_REFINE_R, p.y + e / ESIDE - FG_REFINE_R});
                    cost[size_t(c)] = sh.Sad(dir, v) + FG_LAMBDA_R * float(std::abs(v.x) + std::abs(v.y));
                }
            // barrier()
            for (int tid = 0; tid < 2; tid++) {
                int bi = 0;
                float bc = cost[size_t(tid * CANDS)];
                for (int k = 1; k < CANDS; k++) {
                    const float v = cost[size_t(tid * CANDS + k)];
                    if (v < bc) {
                        bc = v;
                        bi = k;
                    }
                }
                const int e = bi % (ESIDE * ESIDE);
                const ivec2 p = pred[tid][bi / (ESIDE * ESIDE)];
                best[tid] = ClampCand({p.x + e % ESIDE - FG_REFINE_R, p.y + e / ESIDE - FG_REFINE_R});
            }
            // barrier()
            for (int tid = 0; tid < 10; tid++) {
                const int dir = tid / 5, k = tid - dir * 5;
                const ivec2 off = k == 0 ? ivec2{-1, 0} : k == 1 ? ivec2{1, 0} : k == 2 ? ivec2{0, -1} : k == 3 ? ivec2{0, 1} : ivec2{0, 0};
                sub[dir][k] = sh.Sad(dir, {best[dir].x + off.x, best[dir].y + off.y});
            }
            // barrier()
            vec4 v;
            v.x = float(best[0].x) + Parabola(sub[0][0], sub[0][4], sub[0][1]);
            v.y = float(best[0].y) + Parabola(sub[0][2], sub[0][4], sub[0][3]);
            v.z = float(best[1].x) + Parabola(sub[1][0], sub[1][4], sub[1][1]);
            v.w = float(best[1].y) + Parabola(sub[1][2], sub[1][4], sub[1][3]);
            field.store({bx, by}, v);
            costs.store({bx, by}, {sub[0][4], sub[1][4], 0, 0});
        }
}

// ---- vulkan_ps4_fg_median.comp ----
void Median(const Dims& d, const Image& field, Image& med) {
    for (int y = 0; y < d.RH; y++)
        for (int x = 0; x < d.RW; x++) {
            vec4 v[9];
            int n = 0;
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++)
                    v[n++] = field.load({clampi(x + dx, 0, d.RW - 1), clampi(y + dy, 0, d.RH - 1)});
            for (int i = 1; i < 9; i++) {
                const vec4 xx = v[i];
                vec4 lo = xx;
                for (int j = i - 1; j >= 0; j--) {
                    const vec4 a = v[j];
                    const vec4 mn{std::min(a.x, lo.x), std::min(a.y, lo.y), std::min(a.z, lo.z), std::min(a.w, lo.w)};
                    const vec4 mx{std::max(a.x, lo.x), std::max(a.y, lo.y), std::max(a.z, lo.z), std::max(a.w, lo.w)};
                    v[j + 1] = mx;
                    lo = mn;
                }
                v[0] = lo;
            }
            med.store({x, y}, v[4]);
        }
}

// ---- vulkan_ps4_fg_final.comp (one group of 256) ----
float Ramp(float x, float a, float b) {
    return clampf(1.0f - (x - a) / (b - a), 0.0f, 1.0f);
}
void Final(const Dims& d, const Image& med, const Image& costs, Image& fin, Image& glob) {
    std::array<float, 256> sum_err{}, sum_bad{}, sum_unrel{};
    const int blocks = d.RW * d.RH;
    for (int tid = 0; tid < 256; tid++) {
        float err_acc = 0, bad_acc = 0, unrel_acc = 0;
        for (int i = tid; i < blocks; i += 256) {
            const ivec2 b{i % d.RW, i / d.RW};
            const vec4 m = med.load(b);
            const vec4 c = costs.load(b);
            const vec2 p{float(8 * b.x) + 4.0f, float(8 * b.y) + 4.0f};
            const vec2 vf{m.x, m.y}, vb{m.z, m.w};
            const vec2 pf = (p + vf) * (1.0f / 8.0f), pb = (p + vb) * (1.0f / 8.0f);
            const ivec2 qf{clampi(int(std::floor(pf.x)), 0, d.RW - 1), clampi(int(std::floor(pf.y)), 0, d.RH - 1)};
            const ivec2 qb{clampi(int(std::floor(pb.x)), 0, d.RW - 1), clampi(int(std::floor(pb.y)), 0, d.RH - 1)};
            const vec4 mf = med.load(qf), mb = med.load(qb);
            const float ef = length(vf + vec2{mf.z, mf.w});
            const float eb = length(vb + vec2{mb.x, mb.y});
            const float rf = Ramp(ef, FG_E0, FG_E1) * Ramp(c.x, FG_S0, FG_S1);
            const float rb = Ramp(eb, FG_E0, FG_E1) * Ramp(c.y, FG_S0, FG_S1);
            const float cf = length(vf) > FG_MAX_MOTION ? 0.0f : rf;
            const float cb = length(vb) > FG_MAX_MOTION ? 0.0f : rb;
            vec2 v{};
            float conf = 0;
            if (cf + cb > 1e-4f) {
                conf = std::max(cf, cb);
                if (length(vf + vb) <= FG_E1)
                    v = (vf * cf - vb * cb) * (1.0f / (cf + cb));
                else
                    v = cf >= cb ? vf : vec2{-vb.x, -vb.y};
            }
            fin.store(b, {v.x, v.y, conf, 0});
            const float best = std::min(c.x, c.y);
            err_acc += best;
            bad_acc += best > FG_CUT_BLOCK ? 1.0f : 0.0f;
            unrel_acc += std::max(rf, rb) < 0.05f ? 1.0f : 0.0f;
        }
        sum_err[size_t(tid)] = err_acc;
        sum_bad[size_t(tid)] = bad_acc;
        sum_unrel[size_t(tid)] = unrel_acc;
    }
    // barrier(); the reduction tree
    for (int s = 128; s > 0; s >>= 1)
        for (int tid = 0; tid < s; tid++) {
            sum_err[size_t(tid)] += sum_err[size_t(tid + s)];
            sum_bad[size_t(tid)] += sum_bad[size_t(tid + s)];
            sum_unrel[size_t(tid)] += sum_unrel[size_t(tid + s)];
        }
    const float n = float(blocks);
    const float mean = sum_err[0] / n, bad = sum_bad[0] / n, unrel = sum_unrel[0] / n;
    const bool cut = mean > FG_CUT_MEAN || bad > FG_CUT_FRAC || unrel > FG_CUT_UNREL;
    glob.store({0, 0}, {cut ? 1.0f : 0.0f, mean, bad, unrel});
}

// ---- vulkan_ps4_fg_warp.frag ----
vec4 Field(const Image& fin, ivec2 rdim, vec2 pos) {
    const vec2 g{pos.x / 32.0f - 0.5f, pos.y / 32.0f - 0.5f};
    const vec2 g0{std::floor(g.x), std::floor(g.y)};
    const vec2 f = g - g0;
    const ivec2 a{clampi(int(g0.x), 0, rdim.x - 1), clampi(int(g0.y), 0, rdim.y - 1)};
    const ivec2 b{clampi(int(g0.x) + 1, 0, rdim.x - 1), clampi(int(g0.y) + 1, 0, rdim.y - 1)};
    const vec4 t = mix(fin.load(a), fin.load({b.x, a.y}), f.x);
    const vec4 u = mix(fin.load({a.x, b.y}), fin.load(b), f.x);
    return mix(t, u, f.y);
}
vec3 Warp(const Texture& th, const Texture& tf, const Image& fin, const Image& glob, ivec2 rdim, ivec2 px) {
    const vec3 h = th.fetch(px.x, px.y);
    const vec3 f = tf.fetch(px.x, px.y);
    if (glob.load({0, 0}).x > 0.5f)
        return f;
    const vec2 pos{float(px.x) + 0.5f, float(px.y) + 0.5f};
    const vec4 fld = Field(fin, rdim, pos);
    const vec2 v{4.0f * fld.x, 4.0f * fld.y};
    const vec2 inv{1.0f / float(tf.w), 1.0f / float(tf.h)};
    const vec2 ph = pos - v * 0.5f, pf = pos + v * 0.5f;
    const vec3 ch = th.sample({ph.x * inv.x, ph.y * inv.y});
    const vec3 cf = tf.sample({pf.x * inv.x, pf.y * inv.y});
    const vec3 warped = (ch + cf) * 0.5f;
    const vec3 blend = (h + f) * 0.5f;
    const float dd = std::fabs(dot(ch, LUMA) - dot(cf, LUMA));
    const float still = std::fabs(dot(h, LUMA) - dot(f, LUMA));
    const float pc = fld.z * Ramp(dd, FG_D0, FG_D1) * (1.0f - Ramp(still, FG_Z0, FG_Z1));
    return mix(blend, warped, pc);
}

bool ReadFile(const char* path, std::vector<uint8_t>& out, size_t size) {
    FILE* f = std::fopen(path, "rb");
    if (!f)
        return false;
    out.resize(size);
    const size_t n = std::fread(out.data(), 1, size, f);
    std::fclose(f);
    return n == size;
}

void WriteImage(const std::string& path, const Image& img, int comps) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        std::perror(path.c_str());
        std::exit(1);
    }
    for (const vec4& p : img.px) {
        const float v[4] = {p.x, p.y, p.z, p.w};
        std::fwrite(v, sizeof(float), size_t(comps), f);
    }
    std::fclose(f);
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 6) {
        std::fprintf(stderr, "usage: flow_port W H h.rgba f.rgba out_prefix\n");
        return 2;
    }
    const int W = std::atoi(argv[1]), H = std::atoi(argv[2]);
    Texture th{W, H, {}}, tf{W, H, {}};
    if (!ReadFile(argv[3], th.rgba, size_t(W) * size_t(H) * 4) || !ReadFile(argv[4], tf.rgba, size_t(W) * size_t(H) * 4)) {
        std::fprintf(stderr, "cannot read the frames\n");
        return 1;
    }
    Dims d{};
    d.W0 = (W + 3) / 4, d.H0 = (H + 3) / 4, d.W1 = (d.W0 + 3) / 4, d.H1 = (d.H0 + 3) / 4;
    d.CW = (d.W1 + 3) / 4, d.CH = (d.H1 + 3) / 4, d.RW = (d.W0 + 7) / 8, d.RH = (d.H0 + 7) / 8;
    Image l0h(d.W0, d.H0), l0f(d.W0, d.H0), l1h(d.W1, d.H1), l1f(d.W1, d.H1), coarse(d.CW, d.CH);
    Image field(d.RW, d.RH), costs(d.RW, d.RH), med(d.RW, d.RH), fin(d.RW, d.RH), glob(1, 1);
    Luma(d, th, tf, l0h, l0f);
    Down(d, l0h, l0f, l1h, l1f);
    Coarse(d, l1h, l1f, coarse);
    Refine(d, l0h, l0f, coarse, field, costs);
    Median(d, field, med);
    Final(d, med, costs, fin, glob);
    std::vector<uint8_t> out(size_t(W) * size_t(H) * 4);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            const vec3 c = Warp(th, tf, fin, glob, {d.RW, d.RH}, {x, y});
            uint8_t* p = &out[(size_t(y) * size_t(W) + size_t(x)) * 4];
            p[0] = uint8_t(std::lround(clampf(c.x, 0, 1) * 255.0f));
            p[1] = uint8_t(std::lround(clampf(c.y, 0, 1) * 255.0f));
            p[2] = uint8_t(std::lround(clampf(c.z, 0, 1) * 255.0f));
            p[3] = 255;
        }
    const std::string pre = argv[5];
    WriteImage(pre + ".l0h", l0h, 1);
    WriteImage(pre + ".l0f", l0f, 1);
    WriteImage(pre + ".l1h", l1h, 1);
    WriteImage(pre + ".coarse", coarse, 4);
    WriteImage(pre + ".field", field, 4);
    WriteImage(pre + ".med", med, 4);
    WriteImage(pre + ".final", fin, 4);
    WriteImage(pre + ".glob", glob, 4);
    FILE* f = std::fopen((pre + ".rgba").c_str(), "wb");
    if (!f)
        return 1;
    std::fwrite(out.data(), 1, out.size(), f);
    std::fclose(f);
    return 0;
}
