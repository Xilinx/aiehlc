#!/usr/bin/env python3
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""at_gen_data.py OUTDIR -- data of the YOLO engine attention layer 51 (at78) for the kernel-only kernel at_kernel.cc.

Reads layer051.npz of the layer directory ($NET_NPZ_DIR, else $AIEHLC_SCRATCH/g2/ref/layers) and writes, flat into
OUTDIR (the app source dir):
  at_params.h  constants (Me, Se, Dmax, Mg, Sg) and the exp table at_lut (int8, index p + 128)
  at_data.h    the layer input (in_chw, [512][20][20]) and the expected output (out_chw, [256][20][20])

Before anything is written the numpy re-implementation of the core's steps (kernel_steps, copied from
attncore/gen_data.py) is checked against the npz output (0 differences) and against the exact integer formula.
The 20 test images are rolls of the input along its rows: image i = np.roll(input, 3 i mod 20, axis 1). The
attention has no positional term, so its output is equivariant to a token permutation: this script checks
kernel_steps(image i) == np.roll(out, 3 i mod 20, axis 1) for every image, so the C test computes each
image's expected output from the one stored output (the same rule as w1_test.cc).
Run as: python3 -I at_gen_data.py <outdir>

AT_GEOM=1 (environment): any attention layer the kernel at_g_kernel.cc takes (1 to 4 heads, key dim 32, head dim 64,
H and W multiples of 4, also non-square): the shape check of layer 51 is replaced by those rules, the images roll by
3 i mod H rows, and at_params.h also gets the geometry literals ATL_* (geom_defines) that the kernel takes its sizes
and aie_layout strides from; AT_P8_WPX is the P8 px per padded row of the layer file (in_p8).
"""
import os
import sys

import numpy as np

# the layer directory: NET_NPZ_DIR (net_gen2 passes its --npz-dir), else the scratch default
REF = os.environ.get("NET_NPZ_DIR") or os.environ.get("AIEHLC_SCRATCH", "/tmp") + "/g2/ref/layers"
LAYER = 51
NIMG = 20
ATT_F = 8


def rsr(t, s):
    """(t + 2^(s-1)) >> s, arithmetic, round half up; s <= 0 is a left shift."""
    t = np.asarray(t, np.int64)
    s = int(s)
    if s <= 0:
        return t << (-s)
    return (t + (1 << (s - 1))) >> s


def sat(t, lo, hi):
    return np.clip(t, lo, hi)


def dmax_of(Me, Se):
    """Largest dd the core needs; past it the exp index already saturates at 255."""
    dm = -((-(255 * (1 << Se) - (1 << (Se - 1)))) // Me)  # ceil
    assert dm <= 32767 and dm * Me + (1 << (Se - 1)) < 2 ** 31, (dm, Me, Se)
    return dm


def exact_formula(qkv, nh, kd, hd, Me, Se, lute, Mg, Sg):
    """ref_layers.attention (the exact integer formula), copied so the check does not depend on the core steps."""
    C, H, W = qkv.shape
    N = H * W
    x = qkv.reshape(C, N).astype(np.int64)
    lute = np.asarray(lute, np.int64)
    outs = []
    for h in range(nh):
        q = x[h * kd:(h + 1) * kd]
        k = x[nh * kd + h * kd:nh * kd + (h + 1) * kd]
        v = x[2 * nh * kd + h * hd:2 * nh * kd + (h + 1) * hd]
        Sm = q.T @ k
        dd = Sm.max(1, keepdims=True) - Sm
        idx = np.minimum(rsr(dd * Me, Se), 255)
        e = lute[idx]
        den = e.sum(1)
        num = e @ v.T
        r = (1 << 30) // den
        w = rsr(num * r[:, None], 30 - ATT_F)
        o = sat(rsr(w * Mg, Sg + ATT_F), -128, 127)
        outs.append(o.T)
    return np.concatenate(outs, 0).reshape(nh * hd, H, W)


def kernel_steps(qkv, nh, kd, hd, Me, Se, lut_pm, Mg, Sg):
    """The core's steps in the integer order of at_kernel.cc (lut_pm[p + 128] = e(p) - 128, p = idx - 128)."""
    C, H, W = qkv.shape
    N = H * W
    x = qkv.reshape(C, N).astype(np.int64)
    Dm = dmax_of(Me, Se)
    out = np.zeros((nh * hd, N), np.int64)
    for h in range(nh):
        Q = x[h * kd:(h + 1) * kd]
        K = x[nh * kd + h * kd:nh * kd + (h + 1) * kd]
        V = x[2 * nh * kd + h * hd:2 * nh * kd + (h + 1) * hd]
        S = Q.T @ K
        rowmax = S.max(1, keepdims=True)
        dd = sat(np.minimum(rowmax - S, Dm), -32768, 32767)
        t = np.minimum(sat(rsr(dd * Me, Se), -32768, 32767), 255)
        p = t - 128
        e = lut_pm[p + 128]
        den = e.sum(1) + 128 * N
        r = (1 << 30) // den
        vs = 128 * V.sum(1)
        num = e @ V.T + vs[None, :]
        w = sat(rsr(num * r[:, None], 30 - ATT_F), -2 ** 31, 2 ** 31 - 1)
        w = sat(w, -32768, 32767)
        o = sat(rsr(w * Mg, Sg + ATT_F), -128, 127)
        out[h * hd:(h + 1) * hd] = o.T
    return out.reshape(nh * hd, H, W)


def geom_defines(nh, kd, hd, H, W, WPX):
    """The ATL_* literals of at_g_kernel.cc: heads (= mesh rows), planes, map, tokens and the P8 strides of the engine
    buffers (input planes: Q kd / 8 per head, then K, then V hd / 8 per head; output hd / 8 per head)."""
    assert 1 <= nh <= 4 and kd == 32 and hd == 64, f"heads {nh}, key dim {kd}, head dim {hd}: 1..4 heads, 32, 64"
    assert H % 4 == 0 and W % 4 == 0, f"map {H} x {W}: rows and px multiples of 4"
    kb, vb, n = kd // 8, hd // 8, H * W
    row = WPX * 8
    pl = (H + 2) * row
    nq = (H // 4) * W
    g = [("NH", nh), ("KB", kb), ("VB", vb), ("H", H), ("W", W), ("WPX", WPX), ("N", n), ("NJ", n // 8),
         ("NJ4", (n // 8 + 3) // 4 * 4), ("KBLK", n * 8), ("RQ", H // 4), ("NQ", nq), ("QB", nq * 8), ("ROW", row),
         ("PL", pl), ("OBLK", W * 8), ("CBI", nh * (2 * kb + vb)), ("CBO", nh * vb), ("ZBASE", row + 8),
         ("QS", kb * pl), ("KS", nh * kb * pl), ("VS", vb * pl), ("VBASE", 2 * nh * kb * pl + row + 8)]
    return "".join(f"#define ATL_{k} {v}\n" for k, v in g)


def carray(name, arr, ctype, const=True):
    flat = np.asarray(arr).reshape(-1).astype(np.int64)
    body = []
    for i in range(0, flat.size, 32):
        body.append(",".join(str(int(v)) for v in flat[i:i + 32]))
    qual = "static const " if const else "static "
    return "%s%s %s[%d] = {\n%s\n};\n" % (qual, ctype, name, flat.size, ",\n".join(body))


def main():
    # usage: at_gen_data.py OUTDIR [LAYER]   (LAYER defaults to 51; 97 is the second attention layer, same geometry)
    outdir = sys.argv[1]
    layer = int(sys.argv[2]) if len(sys.argv) > 2 else LAYER
    z = np.load(os.path.join(REF, "layer%03d.npz" % layer))
    assert str(z["kind"]) == "attn", z["kind"]
    name = str(z["name"])
    nh, kd, hd = int(z["attn_heads"]), int(z["attn_kd"]), int(z["attn_hd"])
    Me, Se, Mg, Sg = int(z["attn_Me"]), int(z["attn_Se"]), int(z["attn_Mg"]), int(z["attn_Sg"])
    lute = np.asarray(z["attn_lut_e"], np.int64)
    assert lute.shape == (256,) and lute.min() >= 0 and lute.max() <= 255
    assert Me <= 32767 and Mg <= 32767 and int(z["in_zp"]) == 0 and int(z["out_zp"]) == 0
    qkv = np.asarray(z["in_chw"], np.int64)
    want = np.asarray(z["out_chw"], np.int64)
    C, H, W = qkv.shape
    GEOM = os.environ.get("AT_GEOM") == "1"
    if GEOM:
        assert C == nh * (2 * kd + hd) and want.shape == (nh * hd, H, W), (C, want.shape, nh, kd, hd)
        geom = geom_defines(nh, kd, hd, H, W, int(z["in_p8"].shape[2]))
        assert tuple(z["in_p8"].shape[:2]) == (C // 8, H + 2) and tuple(z["out_p8"].shape[:3]) == (nh * hd // 8, H + 2, z["in_p8"].shape[2])
    else:
        assert (C, nh * hd, kd, hd, H, W) == (512, 256, 32, 64, 20, 20)
    lut_pm = np.array([lute[i] - 128 for i in range(256)], np.int64)

    got_k = kernel_steps(qkv, nh, kd, hd, Me, Se, lut_pm, Mg, Sg)
    got_e = exact_formula(qkv, nh, kd, hd, Me, Se, lute, Mg, Sg)
    dk = int(np.count_nonzero(got_k != want))
    de = int(np.count_nonzero(got_e != want))
    print("layer %d (%s): kernel_steps vs npz %d differ, exact formula vs npz %d differ" % (layer, name, dk, de))
    assert dk == 0 and de == 0, "numpy re-implementation does not match the npz output"

    for i in range(NIMG):
        s = (3 * i) % H
        img = np.roll(qkv, s, axis=1)
        exp_i = np.roll(want, s, axis=1)
        d = int(np.count_nonzero(kernel_steps(img, nh, kd, hd, Me, Se, lut_pm, Mg, Sg) != exp_i))
        assert d == 0, "image %d: kernel_steps differs from the rolled output in %d values" % (i, d)
    print("%d images (rolls by 3 i): kernel_steps == rolled output, 0 differences" % NIMG)

    dm = dmax_of(Me, Se)
    hp = ["// at_params.h -- generated by at_gen_data.py from ref/layers/layer%03d.npz (do not edit)\n" % layer,
          "#include <stdint.h>\n",
          "#define AT_ME %d\n#define AT_SE %d\n#define AT_DMAX %d\n" % (Me, Se, dm),
          "#define AT_MG %d\n#define AT_SG %d\n" % (Mg, Sg),
          "// exp table: at_lut[p + 128] = LUT_E[p + 128] - 128 (int8), p = idx - 128\n",
          carray("at_lut", lut_pm, "int8_t")]
    if GEOM:
        hp.insert(-2, "// geometry literals of at_g_kernel.cc\n" + geom)
    hd_ = ["// at_data.h -- generated by at_gen_data.py from ref/layers/layer%03d.npz (do not edit)\n" % layer,
           "#include <stdint.h>\n",
           "#define AT_LAYER %d\n#define AT_NAME \"%s\"\n" % (layer, name),
           "// layer input, channel-major [512][20][20] (npz in_chw): q 0..127, k 128..255, v 256..511\n",
           carray("at_in", qkv.reshape(-1), "int8_t"),
           "// expected output [256][20][20] (npz out_chw)\n",
           carray("at_out", want.reshape(-1), "int8_t")]
    with open(os.path.join(outdir, "at_params.h"), "w") as f:
        f.write("".join(hp))
    with open(os.path.join(outdir, "at_data.h"), "w") as f:
        f.write("".join(hd_))
    print("wrote", os.path.join(outdir, "at_params.h"), "and at_data.h; Dmax", dm)


if __name__ == "__main__":
    main()
