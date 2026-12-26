#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
"""Reference of the "Smooth frames" optical-flow-lite interpolator (1.1.0, agent BG).

This is the exact algorithm of the PS4 shaders video_core/host_shaders/vulkan_ps4_fg_*.{comp,frag},
written plainly in numpy. The shaders, this file and the C++ port in flow_port.cpp share the
constants below (flow_test.py checks that the shader files say the same).

    python3 -I flow_test.py                 synthetic tests (reference + C++ port + shader constants)
    python3 -I flow_ref.py dump.bin ...     a PS4 dump (smooth-frames-dump): GPU fields vs this file

Frames: H = real frame k-1 (the history image), F = real frame k. The generated frame is the
picture half-way between them (t = 0.5).

Passes (sizes for 1920x1080):
 1 luma    L0 (480x270): mean luma of each 4x4 pixel block of H and of F
 2 down    L1 (120x68): mean of each 4x4 block of L0 (coordinates clamped)
 3 coarse  per 4x4 block of L1 (30x17 blocks): integer search +-4 L1 px (+-64 px at 1080p), both
           directions (H->F "forward", F->H "backward"); cost = mean abs diff + small motion penalty
 4 refine  per 8x8 block of L0 (60x34 blocks): 6 predictors (own coarse vector, its 4 neighbours,
           zero) x 5x5 around each, both directions, then a parabola fit to half a pixel
 5 median  3x3 median of each vector component (per block)
 6 final   forward/backward consistency + match quality + motion limit (32 px at 1080p) -> one
           vector and a confidence per block; scene cut test over all blocks
 7 warp    per 1080p pixel: the block field bilinearly; H at p - v/2 and F at p + v/2 (bilinear),
           averaged; falls back to the plain 50/50 blend where the confidence is low, the two warped
           colours disagree, or the pixel did not change (HUD); a scene cut shows F.
"""
import struct
import sys

import numpy as np

# ---- shared constants (keep in step with the shaders and flow_port.cpp) ----
LAMBDA_C = 0.002      # coarse: cost per L1 px of motion
LAMBDA_R = 0.0005     # refine: cost per L0 px of motion
COARSE_R = 4          # coarse search radius (L1 px)
REFINE_R = 2          # refine search radius around each predictor (L0 px)
WIN = 19              # refine window margin (L0 px): predictors +-16, +-2 search, +-1 parabola
E0, E1 = 1.0, 3.0     # forward/backward disagreement (L0 px): full confidence .. none
S0, S1 = 0.03, 0.10   # block match error (mean abs luma diff): full .. none
MAX_MOTION = 8.0      # L0 px (= 32 px at 1080p): faster blocks fall back to the blend
CUT_MEAN = 0.08       # scene cut: mean best block error above this ...
CUT_BLOCK = 0.10      # ... or more than CUT_FRAC of the blocks above CUT_BLOCK
CUT_FRAC = 0.5
CUT_UNREL = 0.6       # ... or more than this share of the blocks unreliable (no match both ways)
D0, D1 = 0.04, 0.16   # per pixel: luma difference of the two warped colours: full .. none
Z0, Z1 = 0.004, 0.02  # per pixel: unchanged pixel (HUD, still areas) -> blend: below Z0 fully
LUMA = np.array([0.299, 0.587, 0.114], dtype=np.float64)


def sizes(w, h):
    w0, h0 = (w + 3) // 4, (h + 3) // 4
    w1, h1 = (w0 + 3) // 4, (h0 + 3) // 4
    return dict(W=w, H=h, W0=w0, H0=h0, W1=w1, H1=h1, CW=(w1 + 3) // 4, CH=(h1 + 3) // 4, RW=(w0 + 7) // 8,
                RH=(h0 + 7) // 8)


def ramp(x, a, b):
    """1 at x <= a, 0 at x >= b, linear between."""
    return np.clip(1.0 - (x - a) / (b - a), 0.0, 1.0)


def luma_l0(img, s):
    """img: HxWx3 float in 0..1 -> L0 (H0 x W0): mean luma of 4x4 blocks (edge pixels repeated)."""
    y = img[..., :3] @ LUMA
    ys = np.clip(np.arange(s["H0"] * 4), 0, s["H"] - 1)
    xs = np.clip(np.arange(s["W0"] * 4), 0, s["W"] - 1)
    y = y[np.ix_(ys, xs)]
    return y.reshape(s["H0"], 4, s["W0"], 4).mean(axis=(1, 3))


def down_l1(l0, s):
    ys = np.clip(np.arange(s["H1"] * 4), 0, s["H0"] - 1)
    xs = np.clip(np.arange(s["W1"] * 4), 0, s["W0"] - 1)
    return l0[np.ix_(ys, xs)].reshape(s["H1"], 4, s["W1"], 4).mean(axis=(1, 3))


def _sad(a, b, ax, ay, vx, vy):
    """Mean abs diff of A at (ax, ay) (raw coordinates, clamped) vs B at (ax+vx, ay+vy) (clamped).
    ax, ay: arrays of the block's pixel coordinates, broadcast against the candidate vectors."""
    hgt, wid = a.shape
    pa = a[np.clip(ay, 0, hgt - 1), np.clip(ax, 0, wid - 1)]
    pb = b[np.clip(ay + vy, 0, hgt - 1), np.clip(ax + vx, 0, wid - 1)]
    return np.abs(pa - pb).mean(axis=-1)


def coarse(l1h, l1f, s):
    """-> CH x CW x 4: (forward x, y, backward x, y) in L1 px (integers)."""
    out = np.zeros((s["CH"], s["CW"], 4))
    r = COARSE_R
    d = np.arange(-r, r + 1)
    dy, dx = np.meshgrid(d, d, indexing="ij")  # candidate order: dy outer, dx inner
    dx, dy = dx.ravel(), dy.ravel()
    j, i = np.meshgrid(np.arange(4), np.arange(4), indexing="ij")
    i, j = i.ravel(), j.ravel()
    for by in range(s["CH"]):
        for bx in range(s["CW"]):
            ax = (4 * bx + i)[None, :]
            ay = (4 * by + j)[None, :]
            for k, (a, b) in enumerate(((l1h, l1f), (l1f, l1h))):
                cost = _sad(a, b, ax, ay, dx[:, None], dy[:, None]) + LAMBDA_C * (np.abs(dx) + np.abs(dy))
                c = int(np.argmin(cost))  # first minimum: the shader's scan order
                out[by, bx, 2 * k] = dx[c]
                out[by, bx, 2 * k + 1] = dy[c]
    return out


def _parabola(cm, c0, cp):
    den = cm - 2.0 * c0 + cp
    if den > 1e-6:
        return float(np.clip(0.5 * (cm - cp) / den, -0.5, 0.5))
    return 0.0


def refine(l0h, l0f, cf, s):
    """-> (field RH x RW x 4 (forward xy, backward xy, L0 px), cost RH x RW x 4 (best mean abs diff fwd, bwd))."""
    field = np.zeros((s["RH"], s["RW"], 4))
    cost_out = np.zeros((s["RH"], s["RW"], 4))
    j, i = np.meshgrid(np.arange(8), np.arange(8), indexing="ij")
    i, j = i.ravel(), j.ravel()
    side = 2 * REFINE_R + 1
    e = np.arange(side * side)
    ex, ey = e % side - REFINE_R, e // side - REFINE_R
    for ry in range(s["RH"]):
        for rx in range(s["RW"]):
            cbx, cby = rx >> 1, ry >> 1
            nb = [(cbx, cby), (max(cbx - 1, 0), cby), (min(cbx + 1, s["CW"] - 1), cby), (cbx, max(cby - 1, 0)),
                  (cbx, min(cby + 1, s["CH"] - 1))]
            ax = (8 * rx + i)[None, :]
            ay = (8 * ry + j)[None, :]
            for k, (a, b) in enumerate(((l0h, l0f), (l0f, l0h))):
                preds = [(4 * int(cf[y, x, 2 * k]), 4 * int(cf[y, x, 2 * k + 1])) for x, y in nb] + [(0, 0)]
                vx = np.array([p[0] + ex[n] for p in preds for n in range(side * side)])
                vy = np.array([p[1] + ey[n] for p in preds for n in range(side * side)])
                vx = np.clip(vx, -(WIN - 1), WIN - 1)
                vy = np.clip(vy, -(WIN - 1), WIN - 1)
                sad = _sad(a, b, ax, ay, vx[:, None], vy[:, None])
                c = int(np.argmin(sad + LAMBDA_R * (np.abs(vx) + np.abs(vy))))
                bx, by = int(vx[c]), int(vy[c])
                c0 = sad[c]
                sub = _sad(a, b, ax, ay, np.array([bx - 1, bx + 1, bx, bx])[:, None],
                           np.array([by, by, by - 1, by + 1])[:, None])
                field[ry, rx, 2 * k] = bx + _parabola(sub[0], c0, sub[1])
                field[ry, rx, 2 * k + 1] = by + _parabola(sub[2], c0, sub[3])
                cost_out[ry, rx, k] = c0
    return field, cost_out


def median(field, s):
    rh, rw = s["RH"], s["RW"]
    ys = np.clip(np.arange(rh)[:, None] + np.array([-1, 0, 1])[None, :], 0, rh - 1)
    xs = np.clip(np.arange(rw)[:, None] + np.array([-1, 0, 1])[None, :], 0, rw - 1)
    stack = np.stack([field[ys[:, a]][:, xs[:, b]] for a in range(3) for b in range(3)], axis=0)
    return np.sort(stack, axis=0)[4]


def final(med, cost, s):
    """-> (out RH x RW x 4: (vx, vy, confidence, 0) in L0 px, glob (cut, mean error, high share, unreliable share))."""
    rh, rw = s["RH"], s["RW"]
    out = np.zeros((rh, rw, 4))
    unreliable = 0
    for by in range(rh):
        for bx in range(rw):
            p = np.array([8.0 * bx + 4.0, 8.0 * by + 4.0])
            vf, vb = med[by, bx, 0:2], med[by, bx, 2:4]
            conf, raw = [], []
            for v, other, err in ((vf, 2, cost[by, bx, 0]), (vb, 0, cost[by, bx, 1])):
                q = p + v
                qx = int(np.clip(np.floor(q[0] / 8.0), 0, rw - 1))
                qy = int(np.clip(np.floor(q[1] / 8.0), 0, rh - 1))
                e = np.hypot(*(v + med[qy, qx, other:other + 2]))
                c = float(ramp(e, E0, E1) * ramp(err, S0, S1))
                raw.append(c)
                conf.append(0.0 if np.hypot(*v) > MAX_MOTION else c)
            cf, cb = conf
            if max(raw) < 0.05:
                unreliable += 1
            if cf + cb <= 1e-4:
                v, c = np.zeros(2), 0.0
            elif np.hypot(*(vf + vb)) <= E1:
                v, c = (cf * vf - cb * vb) / (cf + cb), max(cf, cb)
            else:
                v, c = (vf if cf >= cb else -vb), max(cf, cb)
            out[by, bx, :2] = v
            out[by, bx, 2] = c
    best = np.minimum(cost[..., 0], cost[..., 1])
    mean = float(best.mean())
    frac = float((best > CUT_BLOCK).mean())
    unrel = unreliable / float(rh * rw)
    cut = mean > CUT_MEAN or frac > CUT_FRAC or unrel > CUT_UNREL
    return out, (1.0 if cut else 0.0, mean, frac, unrel)


def bilinear(img, px, py):
    """Bilinear sample at continuous pixel positions (texel centres at +0.5), edges clamped."""
    hgt, wid = img.shape[:2]
    tx, ty = px - 0.5, py - 0.5
    x0, y0 = np.floor(tx), np.floor(ty)
    fx, fy = (tx - x0)[..., None], (ty - y0)[..., None]
    x0, y0 = x0.astype(np.int64), y0.astype(np.int64)
    xa, xb = np.clip(x0, 0, wid - 1), np.clip(x0 + 1, 0, wid - 1)
    ya, yb = np.clip(y0, 0, hgt - 1), np.clip(y0 + 1, 0, hgt - 1)
    top = img[ya, xa] * (1 - fx) + img[ya, xb] * fx
    bot = img[yb, xa] * (1 - fx) + img[yb, xb] * fx
    return top * (1 - fy) + bot * fy


def field_at(out, s, px, py):
    """The block field at full-resolution pixel centres px, py (bilinear between block centres)."""
    gx, gy = px / 32.0 - 0.5, py / 32.0 - 0.5
    x0, y0 = np.floor(gx), np.floor(gy)
    fx, fy = (gx - x0)[..., None], (gy - y0)[..., None]
    x0, y0 = x0.astype(np.int64), y0.astype(np.int64)
    xa, xb = np.clip(x0, 0, s["RW"] - 1), np.clip(x0 + 1, 0, s["RW"] - 1)
    ya, yb = np.clip(y0, 0, s["RH"] - 1), np.clip(y0 + 1, 0, s["RH"] - 1)
    top = out[ya, xa] * (1 - fx) + out[ya, xb] * fx
    bot = out[yb, xa] * (1 - fx) + out[yb, xb] * fx
    return top * (1 - fy) + bot * fy


def warp(h, f, out, glob, s):
    """h, f: HxWx3 float 0..1 -> generated frame (float 0..1, before 8-bit rounding)."""
    if glob[0] > 0.5:
        return f.copy()
    py, px = np.mgrid[0:s["H"], 0:s["W"]].astype(np.float64) + 0.5
    fld = field_at(out, s, px, py)
    vx, vy, conf = 4.0 * fld[..., 0], 4.0 * fld[..., 1], fld[..., 2]
    ch = bilinear(h, px - 0.5 * vx, py - 0.5 * vy)
    cf = bilinear(f, px + 0.5 * vx, py + 0.5 * vy)
    warped = 0.5 * (ch + cf)
    blend = 0.5 * (h + f)
    d = np.abs(ch @ LUMA - cf @ LUMA)
    still = np.abs(h @ LUMA - f @ LUMA)
    pc = conf * ramp(d, D0, D1) * (1.0 - ramp(still, Z0, Z1))
    return blend + pc[..., None] * (warped - blend)


def flow(h, f):
    """All compute passes. h, f: HxWx3 float 0..1. Returns a dict of every intermediate."""
    s = sizes(h.shape[1], h.shape[0])
    r = dict(s=s)
    r["l0h"], r["l0f"] = luma_l0(h, s), luma_l0(f, s)
    r["l1h"], r["l1f"] = down_l1(r["l0h"], s), down_l1(r["l0f"], s)
    r["coarse"] = coarse(r["l1h"], r["l1f"], s)
    r["field"], r["cost"] = refine(r["l0h"], r["l0f"], r["coarse"], s)
    r["med"] = median(r["field"], s)
    r["out"], r["glob"] = final(r["med"], r["cost"], s)
    return r


def flow_from_l0(l0h, l0f, s):
    r = dict(s=s, l0h=l0h, l0f=l0f)
    r["l1h"], r["l1f"] = down_l1(l0h, s), down_l1(l0f, s)
    r["coarse"] = coarse(r["l1h"], r["l1f"], s)
    r["field"], r["cost"] = refine(l0h, l0f, r["coarse"], s)
    r["med"] = median(r["field"], s)
    r["out"], r["glob"] = final(r["med"], r["cost"], s)
    return r


def interpolate(h, f):
    r = flow(h, f)
    return warp(h, f, r["out"], r["glob"], r["s"]), r


# ---- PS4 dumps (smooth-frames-dump, vk_present_manager.cpp PS4FlowDump) ----
DUMP_MAGIC = b"FGD1"


def read_dump(path):
    """Header: 'FGD1', 11 int32 (W H W0 H0 W1 H1 CW CH RW RH generated#), then float32 images in
    this order, each at a 16-byte aligned offset from byte 64: l0h l0f (H0xW0), l1h l1f (H1xW1), coarse
    (CHxCWx4), field cost med out (RHxRWx4), glob (4)."""
    data = open(path, "rb").read()
    if data[:4] != DUMP_MAGIC:
        raise ValueError(f"{path}: not a smooth-frames dump")
    vals = struct.unpack_from("<11i", data, 4)
    s = dict(zip(("W", "H", "W0", "H0", "W1", "H1", "CW", "CH", "RW", "RH"), vals[:10]))
    off = 64
    r = dict(s=s, n=vals[10])

    def take(name, shape):
        nonlocal off
        off = (off + 15) & ~15  # every image starts on a 16-byte boundary (Vulkan copy alignment)
        count = int(np.prod(shape))
        r[name] = np.frombuffer(data, dtype="<f4", count=count, offset=off).astype(np.float64).reshape(shape)
        off += 4 * count

    take("l0h", (s["H0"], s["W0"]))
    take("l0f", (s["H0"], s["W0"]))
    take("l1h", (s["H1"], s["W1"]))
    take("l1f", (s["H1"], s["W1"]))
    take("coarse", (s["CH"], s["CW"], 4))
    for name in ("field", "cost", "med", "out"):
        take(name, (s["RH"], s["RW"], 4))
    take("glob", (4,))
    return r


def compare_dump(path):
    g = read_dump(path)
    s = g["s"]
    ref = flow_from_l0(g["l0h"], g["l0f"], s)
    print(f"{path}: {s['W']}x{s['H']}, generated frame #{g['n']}, GPU scene cut {g['glob'][0]:.0f} "
          f"(mean error {g['glob'][1]:.4f}, high {g['glob'][2]:.2f}, unreliable {g['glob'][3]:.2f}), reference cut "
          f"{ref['glob'][0]:.0f} ({ref['glob'][1]:.4f}, {ref['glob'][2]:.2f}, {ref['glob'][3]:.2f})")
    ok = True
    for name, tol in (("l1h", 1e-4), ("l1f", 1e-4), ("coarse", 0.5), ("field", 0.05), ("med", 0.05), ("out", 0.05)):
        diff = np.abs(g[name] - ref[name])
        if diff.ndim == 3:
            diff = diff.max(axis=-1)
        bad = float((diff > tol).mean())
        print(f"  {name:6s} max diff {diff.max():.4g}, blocks/pixels off {100 * bad:.2f}%")
        ok = ok and bad < 0.02
    mv = np.hypot(g["out"][..., 0], g["out"][..., 1]) * 4.0
    print(f"  GPU field: mean motion {mv.mean():.1f} px (1080p), mean confidence {g['out'][..., 2].mean():.2f}, "
          f"blocks over 32 px {100 * (mv > 32).mean():.1f}%")
    return ok


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(2)
    good = all([compare_dump(p) for p in sys.argv[1:]])
    print("dumps match the reference" if good else "MISMATCH")
    sys.exit(0 if good else 1)
