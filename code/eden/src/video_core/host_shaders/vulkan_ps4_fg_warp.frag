// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 1.1.0 (agent BG) Smooth frames, optical-flow-lite pass 7 of 7: the generated frame, drawn with
// full_screen_triangle.vert straight into the swap image. Per pixel: the block field (bilinear
// between block centres), H fetched at p - v/2 and F at p + v/2 (bilinear), averaged. It falls back
// to the plain 50/50 blend where the block's confidence is low, where the two warped colours
// disagree (occlusion, wrong vector), or where the pixel did not change between the frames (a HUD
// over a moving background stays sharp). A scene cut shows F. Reference: flow_ref.py (warp).

#version 450

layout(binding = 0) uniform sampler2D tex_h; // linear filter, clamp to edge
layout(binding = 1) uniform sampler2D tex_f;
layout(binding = 2) uniform sampler2D final_field; // texelFetch only
layout(binding = 3) uniform sampler2D glob;        // texelFetch only

layout(push_constant) uniform Push {
    layout(offset = 16) ivec4 rdim; // RW, RH, 0, 0
};

layout(location = 0) in vec2 texcoord;
layout(location = 0) out vec4 color;

const float FG_D0 = 0.04;
const float FG_D1 = 0.16;
const float FG_Z0 = 0.004;
const float FG_Z1 = 0.02;
const vec3 LUMA = vec3(0.299, 0.587, 0.114);

float Ramp(float x, float a, float b) {
    return clamp(1.0 - (x - a) / (b - a), 0.0, 1.0);
}

vec4 Field(vec2 pos) {
    const vec2 g = pos / 32.0 - 0.5; // block centres at whole numbers (32 px blocks at full res)
    const vec2 g0 = floor(g);
    const vec2 f = g - g0;
    const ivec2 hi = rdim.xy - 1;
    const ivec2 a = clamp(ivec2(g0), ivec2(0), hi);
    const ivec2 b = clamp(ivec2(g0) + 1, ivec2(0), hi);
    const vec4 t = mix(texelFetch(final_field, a, 0), texelFetch(final_field, ivec2(b.x, a.y), 0), f.x);
    const vec4 u = mix(texelFetch(final_field, ivec2(a.x, b.y), 0), texelFetch(final_field, b, 0), f.x);
    return mix(t, u, f.y);
}

void main() {
    const ivec2 px = ivec2(gl_FragCoord.xy);
    const vec3 h = texelFetch(tex_h, px, 0).rgb;
    const vec3 f = texelFetch(tex_f, px, 0).rgb;
    if (texelFetch(glob, ivec2(0), 0).x > 0.5) {
        color = vec4(f, 1.0);
        return;
    }
    const vec2 pos = gl_FragCoord.xy; // pixel centre (x + 0.5, y + 0.5)
    const vec4 fld = Field(pos);
    const vec2 v = 4.0 * fld.xy; // L0 texels -> pixels
    const vec2 inv = 1.0 / vec2(textureSize(tex_f, 0));
    const vec3 ch = textureLod(tex_h, (pos - 0.5 * v) * inv, 0.0).rgb;
    const vec3 cf = textureLod(tex_f, (pos + 0.5 * v) * inv, 0.0).rgb;
    const vec3 warped = 0.5 * (ch + cf);
    const vec3 blend = 0.5 * (h + f);
    const float d = abs(dot(ch, LUMA) - dot(cf, LUMA));
    const float still = abs(dot(h, LUMA) - dot(f, LUMA));
    const float pc = fld.z * Ramp(d, FG_D0, FG_D1) * (1.0 - Ramp(still, FG_Z0, FG_Z1));
    color = vec4(mix(blend, warped, pc), 1.0);
}
