#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
"""Synthetic tests of the Smooth frames optical-flow-lite interpolator (1.1.0, agent BG).

    python3 -I flow_test.py [--no-port] [--quick]

1. The numpy reference (flow_ref.py) on moving test pictures: known motion is found, the generated
   frame is close to the true half-way picture (PSNR against the 50/50 blend), still frames stay
   exact, a scene cut shows the new frame, motion over 32 px falls back to the blend, a static HUD
   stays sharp.
2. The shader constants in video_core/host_shaders/vulkan_ps4_fg_*.{comp,frag} equal the reference's.
3. The C++ port of the shader code (flow_port.cpp: the same work-group layout, shared-memory window,
   scan order and reduction tree as the shaders) gives the same fields and picture as the reference.
"""
import os
import re
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import flow_ref as R  # noqa: E402

SHADERS = os.path.join(HERE, "..", "..", "eden", "src", "video_core", "host_shaders")
FAILS = []


def check(cond, msg):
    print(("  ok    " if cond else "  FAIL  ") + msg)
    if not cond:
        FAILS.append(msg)


class Texture:
    """Smooth random colour pattern (value noise, 3 octaves) that can be sampled anywhere."""

    def __init__(self, seed, scales=(64.0, 16.0, 5.0), weights=(0.55, 0.3, 0.15), size=64):
        rng = np.random.default_rng(seed)
        self.octaves = [(s, w, rng.random((size, size, 3))) for s, w in zip(scales, weights)]

    def __call__(self, x, y):
        out = 0.0
        for scale, weight, grid in self.octaves:
            n = grid.shape[0]
            gx, gy = x / scale, y / scale
            x0, y0 = np.floor(gx), np.floor(gy)
            fx, fy = gx - x0, gy - y0
            fx, fy = (fx * fx * (3 - 2 * fx))[..., None], (fy * fy * (3 - 2 * fy))[..., None]
            x0, y0 = x0.astype(np.int64) % n, y0.astype(np.int64) % n
            x1, y1 = (x0 + 1) % n, (y0 + 1) % n
            top = grid[y0, x0] * (1 - fx) + grid[y0, x1] * fx
            bot = grid[y1, x0] * (1 - fx) + grid[y1, x1] * fx
            out = out + weight * (top * (1 - fy) + bot * fy)
        return out


def render(w, h, t, layers):
    """layers: list of (texture, (vx, vy) px per frame, mask function or None). Later layers on top."""
    py, px = np.mgrid[0:h, 0:w].astype(np.float64) + 0.5
    img = np.zeros((h, w, 3))
    for tex, (vx, vy), mask in layers:
        sx, sy = px - t * vx, py - t * vy
        col = tex(sx, sy)
        if mask is None:
            img = col
        else:
            m = mask(sx, sy)[..., None]
            img = img * (1 - m) + col * m
    return np.round(np.clip(img, 0, 1) * 255.0) / 255.0  # 8-bit frames, as on the GPU


def box(x0, y0, x1, y1):
    return lambda x, y: ((x >= x0) & (x < x1) & (y >= y0) & (y < y1)).astype(np.float64)


def psnr(a, b):
    mse = float(((a - b) ** 2).mean())
    return 99.0 if mse <= 1e-12 else 10 * np.log10(1.0 / mse)


def q8(img):
    return np.round(np.clip(img, 0, 1) * 255.0) / 255.0


def scene(name, w, h, layers, region=None):
    hh, ff, gt = render(w, h, 0.0, layers), render(w, h, 1.0, layers), render(w, h, 0.5, layers)
    out, r = R.interpolate(hh, ff)
    out = q8(out)
    blend = q8(0.5 * (hh + ff))
    sl = region if region is not None else (slice(None), slice(None))
    p_out, p_blend = psnr(out[sl], gt[sl]), psnr(blend[sl], gt[sl])
    print(f"  {name}: flow PSNR {p_out:.1f} dB vs blend {p_blend:.1f} dB, cut {r['glob'][0]:.0f}, "
          f"mean confidence {r['out'][..., 2].mean():.2f}")
    return hh, ff, gt, out, blend, r, p_out, p_blend


def run_reference(quick):
    W, H = (960, 540) if quick else (1920, 1080)
    print(f"reference on synthetic frames ({W}x{H}):")
    bg = Texture(1)
    # 1. camera pan 10, 4 px per frame: the field says (10, 4) px nearly everywhere.
    hh, ff, gt, out, blend, r, p1, b1 = scene("pan 10,4 px", W, H, [(bg, (10.0, 4.0), None)])
    mv = r["out"][..., :2] * 4.0
    inner = (slice(2, -2), slice(2, -2))
    err = np.hypot(mv[..., 0] - 10.0, mv[..., 1] - 4.0)[inner]
    check(float(np.median(err)) < 1.0, f"pan: median vector error {np.median(err):.2f} px < 1")
    check(float((err < 2.0).mean()) > 0.9, f"pan: {100 * (err < 2).mean():.0f}% of blocks within 2 px")
    check(p1 > b1 + 6.0, f"pan: flow beats the blend by {p1 - b1:.1f} dB (> 6)")
    check(r["glob"][0] == 0.0, "pan: no scene cut")
    # 2. sub-pixel pan 2.5, -1.5 px.
    _, _, _, _, _, r2, p2, b2 = scene("pan 2.5,-1.5 px", W, H, [(bg, (2.5, -1.5), None)])
    mv2 = r2["out"][..., :2][inner] * 4.0
    e2 = np.hypot(mv2[..., 0] - 2.5, mv2[..., 1] + 1.5)
    check(float(np.median(e2)) < 1.0, f"sub-pixel pan: median vector error {np.median(e2):.2f} px")
    check(p2 > b2 + 3.0, f"sub-pixel pan: flow beats the blend by {p2 - b2:.1f} dB (> 3)")
    # 3. pan + an object moving the other way (occlusion) + a static HUD box.
    obj = Texture(2, scales=(24.0, 8.0, 3.0))
    hud = Texture(3, scales=(4.0, 2.0, 1.0))
    s = 1 if not quick else 2
    layers = [(bg, (12.0, 0.0), None), (obj, (-14.0, 6.0), box(800 // s, 300 // s, 1100 // s, 600 // s)),
              (hud, (0.0, 0.0), box(60 // s, 60 // s, 460 // s, 160 // s))]
    hh3, ff3, gt3, out3, blend3, r3, p3, b3 = scene("pan + object + HUD", W, H, layers)
    check(p3 > b3 + 4.0, f"pan + object + HUD: flow beats the blend by {p3 - b3:.1f} dB (> 4)")
    hud_sl = (slice(70 // s, 150 // s), slice(70 // s, 450 // s))
    check(psnr(out3[hud_sl], gt3[hud_sl]) > 45.0,
          f"HUD stays sharp: PSNR {psnr(out3[hud_sl], gt3[hud_sl]):.1f} dB (> 45)")
    # 4. still picture: exact.
    still = render(W, H, 0.0, [(bg, (0.0, 0.0), None)])
    o4, r4 = R.interpolate(still, still)
    check(np.array_equal(q8(o4), still), "still frames: output identical to the input")
    # 5. scene cut: unrelated pictures -> F.
    other = render(W, H, 0.0, [(Texture(9), (0.0, 0.0), None)])
    o5, r5 = R.interpolate(still, other)
    check(r5["glob"][0] == 1.0 and np.array_equal(q8(o5), other),
          f"scene cut detected (mean error {r5['glob'][1]:.3f}, unreliable blocks {r5['glob'][3]:.2f}), "
          "output = the new frame")
    for nm, rr in (("pan", r), ("sub-pixel pan", r2), ("pan + object + HUD", r3)):
        check(rr["glob"][3] < 0.2, f"{nm}: unreliable blocks {rr['glob'][3]:.2f} (no false cut)")
    # 6. fast pan (48 px per frame, beyond the 32 px limit): falls back to the blend.
    hh6, ff6, gt6, out6, blend6, r6, p6, b6 = scene("fast pan 48 px", W, H, [(bg, (48.0, 0.0), None)])
    check(float(r6["out"][..., 2].max()) == 0.0, "fast pan: confidence 0 everywhere (blend)")
    check(np.array_equal(out6, blend6), "fast pan: output = the 50/50 blend")
    check(r6["glob"][0] == 0.0, f"fast pan: not taken for a scene cut (unreliable {r6['glob'][3]:.2f})")
    cases = [dict(name="pan + object + HUD", H=hh3, F=ff3, ref=r3, out=out3),
             dict(name="scene cut", H=still, F=other, ref=r5, out=q8(o5)),
             dict(name="fast pan", H=hh6, F=ff6, ref=r6, out=out6)]
    return cases


def shader_constants():
    print("shader constants vs the reference:")
    want = dict(LAMBDA_C=R.LAMBDA_C, LAMBDA_R=R.LAMBDA_R, COARSE_R=R.COARSE_R, REFINE_R=R.REFINE_R, WIN=R.WIN, E0=R.E0, E1=R.E1, S0=R.S0,
                S1=R.S1, MAX_MOTION=R.MAX_MOTION, CUT_MEAN=R.CUT_MEAN, CUT_BLOCK=R.CUT_BLOCK, CUT_FRAC=R.CUT_FRAC,
                CUT_UNREL=R.CUT_UNREL,
                D0=R.D0, D1=R.D1, Z0=R.Z0, Z1=R.Z1)
    found = {}
    pat = re.compile(r"^\s*const\s+(?:float|int)\s+FG_(\w+)\s*=\s*([-0-9.eE]+)\s*;", re.M)
    names = sorted(f for f in os.listdir(SHADERS) if f.startswith("vulkan_ps4_fg_"))
    check(len(names) == 7, f"7 shader files ({', '.join(names)})")
    for n in names:
        for k, v in pat.findall(open(os.path.join(SHADERS, n)).read()):
            if k in found and abs(found[k][0] - float(v)) > 1e-9:
                check(False, f"{k} differs between shaders ({found[k][1]} vs {n})")
            found[k] = (float(v), n)
    for k, v in want.items():
        if k not in found:
            check(False, f"FG_{k} not in any shader")
        else:
            check(abs(found[k][0] - v) < 1e-9, f"FG_{k} = {found[k][0]:g} ({found[k][1]})")
    for k in found:
        if k not in want:
            check(False, f"FG_{k} in {found[k][1]} is not a reference constant")


def run_port(cases):
    print("C++ port of the shaders vs the reference:")
    port = os.path.join(tempfile.gettempdir(), "flow_port")
    src = os.path.join(HERE, "flow_port.cpp")
    for cxx in ("clang++", "g++"):
        subprocess.run([cxx, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Wshadow", "-Werror", src, "-o", port + "_" + cxx],
                       check=True)
    for case in cases:
        port_case(port, case)


def port_case(port, case):
    hh, ff, ref, out = case["H"], case["F"], case["ref"], case["out"]
    s = ref["s"]
    with tempfile.TemporaryDirectory() as d:
        for nm, img in (("h", hh), ("f", ff)):
            rgba = np.concatenate([np.round(img * 255).astype(np.uint8), np.full(img.shape[:2] + (1,), 255, np.uint8)],
                                  axis=-1)
            rgba.tofile(os.path.join(d, nm + ".rgba"))
        for cxx in ("clang++", "g++"):
            subprocess.run([port + "_" + cxx, str(s["W"]), str(s["H"]), os.path.join(d, "h.rgba"), os.path.join(d, "f.rgba"),
                            os.path.join(d, "out")], check=True)

            def load(name, shape, dtype="<f4"):
                return np.fromfile(os.path.join(d, "out." + name), dtype=dtype).reshape(shape).astype(np.float64)

            got = dict(l0h=load("l0h", (s["H0"], s["W0"])), l0f=load("l0f", (s["H0"], s["W0"])),
                       l1h=load("l1h", (s["H1"], s["W1"])), coarse=load("coarse", (s["CH"], s["CW"], 4)),
                       field=load("field", (s["RH"], s["RW"], 4)), med=load("med", (s["RH"], s["RW"], 4)),
                       out=load("final", (s["RH"], s["RW"], 4)), glob=load("glob", (4,)))
            img = np.fromfile(os.path.join(d, "out.rgba"), dtype=np.uint8).reshape(s["H"], s["W"], 4)[..., :3] / 255.0
            print(f" {case['name']} [{cxx}]")
            check(np.abs(got["l0h"] - ref["l0h"]).max() < 1e-5, f"luma L0 max diff {np.abs(got['l0h'] - ref['l0h']).max():.2g}")
            check(np.abs(got["l1h"] - ref["l1h"]).max() < 1e-5, "luma L1")
            check(np.array_equal(got["coarse"], ref["coarse"]), "coarse field identical")
            fd = np.abs(got["field"] - ref["field"]).max(axis=-1)
            check(float((fd > 1e-3).mean()) < 0.005, f"refine field: {100 * (fd > 1e-3).mean():.2f}% blocks differ (< 0.5%)")
            od = np.abs(got["out"] - ref["out"]).max(axis=-1)
            check(float((od > 1e-3).mean()) < 0.01, f"final field: {100 * (od > 1e-3).mean():.2f}% blocks differ (< 1%)")
            check(got["glob"][0] == ref["glob"][0] and abs(got["glob"][1] - ref["glob"][1]) < 1e-4 and
                  abs(got["glob"][3] - ref["glob"][3]) < 2e-3, "scene cut statistics")
            diff = np.abs(img - out)
            check(float(diff.max()) <= 2.5 / 255.0 or float((diff > 2.5 / 255).mean()) < 0.002,
                  f"generated picture: max diff {diff.max() * 255:.1f}/255, "
                  f"{100 * (diff > 2.5 / 255).mean():.3f}% of values over 2/255")


def dump_roundtrip(case):
    """A dump laid out as ps4_frame_gen_flow.cpp writes it (64-byte header, 16-byte aligned float32
    images) from the reference's own images: flow_ref.py reads it back and finds no difference."""
    print("dump file format (smooth-frames-dump):")
    r, s = case["ref"], case["ref"]["s"]
    out = bytearray(64)
    out[0:4] = R.DUMP_MAGIC
    out[4:48] = np.array([s["W"], s["H"], s["W0"], s["H0"], s["W1"], s["H1"], s["CW"], s["CH"], s["RW"], s["RH"], 60],
                         dtype="<i4").tobytes()
    glob = np.array(r["glob"], dtype=np.float64)
    for name in ("l0h", "l0f", "l1h", "l1f", "coarse", "field", "cost", "med", "out"):
        while len(out) % 16:
            out.append(0)
        out += np.ascontiguousarray(r[name], dtype="<f4").tobytes()
    while len(out) % 16:
        out.append(0)
    out += glob.astype("<f4").tobytes()
    with tempfile.TemporaryDirectory() as d:
        path = os.path.join(d, "smooth-dump-1.bin")
        open(path, "wb").write(bytes(out))
        check(R.compare_dump(path), "a dump of the reference's own images matches the reference")


def main():
    quick = "--quick" in sys.argv
    case = run_reference(quick)
    shader_constants()
    dump_roundtrip(case[0])
    if "--no-port" not in sys.argv:
        run_port(case)
    print("all flow checks passed" if not FAILS else f"FAILED: {len(FAILS)} checks")
    sys.exit(1 if FAILS else 0)


if __name__ == "__main__":
    main()
