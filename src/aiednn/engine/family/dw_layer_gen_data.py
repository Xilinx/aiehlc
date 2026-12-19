#!/usr/bin/env python3
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Data headers of the in-place depthwise test (p8dw_s1_test.cc) for ONE YOLO engine layer, from its npz.

usage: python3 dw_layer_gen_data.py <layer> [outdir] [reference dir]
  reference dir defaults to $AIEHLC_SCRATCH/g2/ref/layers (layerNNN.npz, written by ref_layers.py).
  outdir defaults to this directory. The layer must be a depthwise 3 x 3 stride-1 layer with the P8 geometry
  of its input in_p8 [CB][H+2][W+8][8] (the test checks the shape against its own defines).

Writes (flat, next to the test, generated, never committed):
  dwg_data.h    dwg_xs  [4][CB*(H+2)*(W+8)*8]  the four distinct inputs (padded interior, P8 plane order)
                dwg_ref [4][CB*H*W*8]          the golden interiors of each (P8 plane order, [plane][H][W])
  dwg_params.h  DW1_S, DW1_S1 (the requantize shifts of the layer), dwg_wc [CB][9][8], dwg_B int32, dwg_M int16,
                dwg_lut int8 (SiLU table, index p + 128), DW_ZP_IN / DW_ZP_OUT (buffer zero points)
Image 0 is the layer's own input. Images 1..3 are the interior rolled by (dy, dx) and offset by d (the same rule
as dwg_gen_data.py, clipped to int8); the border is kept. The numpy formula is first checked on the layer's own
out_p8 (interior): it must give 0 differences, else nothing is written.

Environment: DW_PRE_ADD=1  the conv leg of an add layer: the golden is the value before the add.
             DW_ADD=1      the layer with its fused residual add in one launch (p8dw_u_kernel.cc DW_ADD=1): the golden is
                           out = sat8(rsr(v Av + a Aa + C, SH)); also written: dwg_as [4][CB*(H+2)*(W+8)*8] (the addend
                           of each image, P8 plane order as the engine buffer; image 0 = the layer's add_p8, the others
                           rolled / offset copies), DW_AV / DW_AA / DW_AC / DW_ASH, DW_D_ADD 1, DW_D_NOACT.
             DW_GEOM=1     the geometry of the layer as literals in dwg_params.h (DWL_*, see geom_defines) for the
                           kernel p8dw_g_kernel.cc, which takes every size and aie_layout stride from them: any
                           multiple of 4 channel blocks, any map of H x W px (non-square too).
"""
import os
import sys

import numpy as np

DISTINCT = 4


def rsr(t, s):
    """Round half up arithmetic shift (t + 2^(s-1)) >> s."""
    return (t + (1 << (s - 1))) >> s


def c_array(name, ctype, arr):
    flat = np.asarray(arr).ravel()
    body = []
    for i in range(0, flat.size, 32):
        body.append("    " + ", ".join(str(int(v)) for v in flat[i:i + 32]) + ",")
    return f"alignas(64) static const {ctype} {name}[{flat.size}] = {{\n" + "\n".join(body) + "\n};\n"


def geom_defines(CB, H, Wd, WPX):
    """The DWL_* literals of p8dw_g_kernel.cc for a layer of CB channel blocks, H x Wd px, WPX P8 px per padded row.
    The layer runs on a mesh of DWL_MR x 4 cores, DWL_MR = 4, 2 or 1 mesh rows (the largest that divides CB / 4):
    core (pm, pn) takes the DWL_BPC = CB / (4 DWL_MR) whole planes from block DWL_BPC (DWL_MR pn + pm) -- for
    DWL_MR 4 the split of p8dw_u_kernel.cc. DWL_LA / DWL_LB are the byte steps of pm / pn in the P8 buffer."""
    assert Wd % 4 == 0 and (Wd >= 16 or Wd == 8), f"W={Wd}: rows of 8 px or of a multiple of 4 px from 16 px on"
    assert CB % 4 == 0, f"CB={CB}: a multiple of 4 channel blocks (one mesh row of 4 cores)"
    mr = 4 if CB % 16 == 0 else 2 if CB % 8 == 0 else 1
    bpc = CB // (4 * mr)
    row = WPX * 8
    pl = (H + 2) * row
    g = [("CB", CB), ("H", H), ("HP", H + 2), ("W", Wd), ("WPX", WPX), ("MR", mr), ("BPC", bpc), ("ROW", row),
         ("PL", pl), ("OBLK", Wd * 8), ("ZBASE", row + 8), ("LA", bpc * pl), ("LB", mr * bpc * pl),
         ("A_NP", mr * bpc)]  # the addend row of a mesh column: the planes of its DWL_MR cores
    return "".join(f"#define DWL_{k} {v}\n" for k, v in g)


def interior_formula(xp, H, Wd, W, B, M, lut, S, S1):
    """xp [C][H+2][Wd+2] (channel-major, C = CB*8) -> [C][H][Wd] requantized and SiLU'd."""
    C = xp.shape[0]
    acc = np.zeros((C, H, Wd), np.int64)
    for dy in range(3):
        for dx in range(3):
            acc += W[:, dy * 3 + dx][:, None, None] * xp[:, dy:dy + H, dx:dx + Wd]
    a = acc + B[:, None, None]
    t1 = np.clip(rsr(a, S1), -32768, 32767)
    p = np.clip(rsr(t1 * M[:, None, None], S - S1), -128, 127)
    return lut[p + 128]


def pack_x(X, CB, HP, WPX):
    """P8 [CB][HP][WPX][8] -> the test's layout [CB/2 * HP][2 * WPX * 8] (block 2q + i in row q * HP + R, half i)."""
    return np.ascontiguousarray(X.reshape(CB // 2, 2, HP, WPX * 8).transpose(0, 2, 1, 3)).reshape(CB // 2 * HP, 2 * WPX * 8)


def pack_ref(Y, CB, H, Wd):
    """[CB][H][Wd][8] -> [CB/2 * H][2 * Wd * 8]."""
    return np.ascontiguousarray(Y.reshape(CB // 2, 2, H, Wd * 8).transpose(0, 2, 1, 3)).reshape(CB // 2 * H, 2 * Wd * 8)


def to_chw(p8, H, Wd):
    """P8 [CB][H+2][Wd+2 px slot][8] (interior at rows 1..H, px 1..Wd) -> channel-major padded [CB*8][H+2][Wd+2]."""
    CB = p8.shape[0]
    return np.ascontiguousarray(p8[:, :, :Wd + 2, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(CB * 8, H + 2, Wd + 2))


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    layer = int(sys.argv[1])
    outdir = sys.argv[2] if len(sys.argv) > 2 else os.path.dirname(os.path.abspath(__file__))
    refdir = sys.argv[3] if len(sys.argv) > 3 else os.environ.get("AIEHLC_SCRATCH", "/tmp") + "/g2/ref/layers"
    d = np.load(os.path.join(refdir, "layer%03d.npz" % layer))
    assert int(d["layer_index"]) == layer and str(d["kind"]) == "dw", "not a depthwise layer"
    PRE_ADD = os.environ.get("DW_PRE_ADD") == "1"  # the conv leg of an add layer (sweepB, layer 98): golden = v, before the add
    ADD = os.environ.get("DW_ADD") == "1"          # the layer with its fused add in one launch: golden = after the add
    assert not (ADD and PRE_ADD), "DW_ADD and DW_PRE_ADD exclude each other"
    assert not ADD or int(d["add"]) == 1, "DW_ADD=1: the layer has no fused add"
    assert int(d["k"]) == 3 and int(d["s"]) == 1 and (PRE_ADD or ADD or int(d["add"]) == 0), "this test is the plain dw3x3 s1 (no add)"
    S, S1 = int(d["shift_S"]), int(d["shift_S1"])
    x0 = np.asarray(d["in_p8"], np.int64)      # [CB][H+2][W+8][8]
    y0 = np.asarray(d["out_p8"], np.int64)
    CB, HP, WPX, _ = x0.shape
    H = HP - 2
    Wd = int(d["in_chw"].shape[2])  # interior width (the P8 slot is WPX = Wd + 8 px)
    C = CB * 8
    W = np.asarray(d["weight"], np.int64).reshape(C, 9)
    B = np.asarray(d["bias_B"], np.int64)
    M = np.asarray(d["mult_M"], np.int64)
    lut = np.asarray(d["silu_lut"], np.int64)
    assert int(d["has_act"]) == 1 or PRE_ADD or ADD, "this test expects the SiLU table"
    if (PRE_ADD or ADD) and int(d["has_act"]) == 0:  # no activation (layer 98): the identity table, so lut[p + 128] = p
        lut = np.arange(256, dtype=np.int64) - 128
    # the packed layout is the P8 plane order: [CB][H+2][WPX][8]; the interior is rows 1..H, px 1..Wd
    yint = y0[:, 1:H + 1, 1:Wd + 1, :].transpose(0, 3, 1, 2).reshape(C, H, Wd)
    v0 = interior_formula(to_chw(x0, H, Wd), H, Wd, W, B, M, lut, S, S1)
    if ADD:
        AV, AA, AC, ASH = int(d["add_Av"]), int(d["add_Aa"]), int(d["add_C"]), int(d["add_SH"])
        assert max(abs(AV), abs(AA)) < 32768, "Av / Aa must fit int16"
        a0 = np.asarray(d["add_p8"], np.int64)  # [CB][H+2][WPX][8], the geometry of the output
        assert a0.shape == y0.shape == x0.shape

        def add_of(v, ap8):
            """v [C][H][Wd] and the addend P8 -> the layer output [C][H][Wd]."""
            ai = ap8[:, 1:H + 1, 1:Wd + 1, :].transpose(0, 3, 1, 2).reshape(C, H, Wd)
            return np.clip(rsr(v * AV + ai * AA + AC, ASH), -128, 127)

        v0 = add_of(v0, a0)
    mism = int((v0 != yint).sum())
    print(f"dw_layer_gen_data: layer {layer} ({d['name']}): CB={CB} H={H} W={Wd} S={S} S1={S1} "
          f"zp_in={int(d['in_zp'])} zp_out={int(d['out_zp'])}; formula vs out_p8 interior: {mism} differ")
    assert mism == 0 or PRE_ADD, "numpy formula does not reproduce the layer"
    if ADD:
        print(f"  fused add: Av={AV} Aa={AA} C={AC} SH={ASH} NOACT={1 - int(d['has_act'])}")

    def pad_of(chw):
        """channel-major interior [C][H][Wd] -> P8 [CB][H+2][WPX][8] with the layer's own border (kept from x0)."""
        out = x0.copy()
        out[:, 1:H + 1, 1:Wd + 1, :] = chw.reshape(CB, 8, H, Wd).transpose(0, 2, 3, 1)
        return out

    xs, refs, adds = [], [], []
    for j in range(DISTINCT):
        X = x0.copy()
        if j:
            dy, dx = (5 * j) % H, (9 * j + 1) % Wd
            dd = (j * 5) % 13 - 6
            inter = x0[:, 1:H + 1, 1:Wd + 1, :].transpose(0, 3, 1, 2).reshape(C, H, Wd)
            rolled = np.clip(np.roll(inter, (dy, dx), axis=(1, 2)) + dd, -128, 127)
            X = pad_of(rolled)
        Xc = to_chw(X, H, Wd)
        Y = interior_formula(Xc, H, Wd, W, B, M, lut, S, S1)
        if ADD:  # the addend of image j: the layer's own (j = 0), else its interior rolled the other way and offset
            A = a0.copy()
            if j:
                ai = a0[:, 1:H + 1, 1:Wd + 1, :].transpose(0, 3, 1, 2).reshape(C, H, Wd)
                ar = np.clip(np.roll(ai, ((7 * j) % H, (3 * j + 2) % Wd), axis=(1, 2)) - ((j * 7) % 11 - 5), -128, 127)
                A[:, 1:H + 1, 1:Wd + 1, :] = ar.reshape(CB, 8, H, Wd).transpose(0, 2, 3, 1)
            Y = add_of(Y, A)
            adds.append(A.ravel())
        assert Y.min() >= -128 and Y.max() <= 127
        Yp = Y.reshape(CB, 8, H, Wd).transpose(0, 2, 3, 1)  # [CB][H][Wd][8]
        xs.append(pack_x(X, CB, HP, WPX).ravel())
        refs.append(pack_ref(Yp, CB, H, Wd).ravel())
        print(f"  image {j}: out range [{int(Y.min())}, {int(Y.max())}]")
    xs = np.stack(xs).astype(np.int8)
    refs = np.stack(refs).astype(np.int8)
    wc = np.ascontiguousarray(W.reshape(CB, 8, 9).transpose(0, 2, 1)).astype(np.int8).reshape(CB * 72)
    with open(os.path.join(outdir, "dwg_params.h"), "w") as f:
        f.write(f"/* generated by dw_layer_gen_data.py from layer{layer:03d}.npz -- do not edit */\n")
        f.write("#include <stdint.h>\n")
        f.write(f"#define DW1_S {S}\n#define DW1_S1 {S1}\n")
        f.write(f"#define DW_ZP_IN ({int(d['in_zp'])})\n#define DW_ZP_OUT ({int(d['out_zp'])})\n")
        if os.environ.get("DW_GEOM") == "1":
            f.write(f"/* geometry literals of p8dw_g_kernel.cc (DW_CB {CB}, DW_H {H}) */\n" + geom_defines(CB, H, Wd, WPX)
                    + f"#define DWL_LAYER {layer}\n")
        f.write("/* dwg_wc [CB][9 tap][8 ch] int8 */\n")
        f.write(c_array("dwg_wc", "int8_t", wc))
        f.write(c_array("dwg_B", "int32_t", B.astype("<i4")))
        f.write(c_array("dwg_M", "int16_t", M.astype("<i2")))
        f.write(c_array("dwg_lut", "int8_t", lut.astype(np.int8)))
        if ADD:
            f.write(f"#define DW_D_ADD 1\n#define DW_D_NOACT {1 - int(d['has_act'])}\n")
            f.write(f"#define DW_AV {AV}\n#define DW_AA {AA}\n#define DW_AC ({AC})\n#define DW_ASH {ASH}\n")
    with open(os.path.join(outdir, "dwg_data.h"), "w") as f:
        f.write(f"/* generated by dw_layer_gen_data.py from layer{layer:03d}.npz -- do not edit */\n")
        f.write("#include <stdint.h>\n")
        f.write(f"/* {DISTINCT} distinct input images, each as the packed P8 layout [{CB // 2 * HP}][{2 * WPX * 8}] */\n")
        f.write(c_array("dwg_xs", "int8_t", xs))
        f.write(f"/* golden output of each image, each as [{CB // 2 * H}][{2 * Wd * 8}] */\n")
        f.write(c_array("dwg_ref", "int8_t", refs))
        if ADD:
            f.write(f"/* addend of each image, each as the engine's P8 buffer [{CB}][{HP}][{WPX}][8] */\n")
            f.write(c_array("dwg_as", "int8_t", np.stack(adds).astype(np.int8)))
    print("dw_layer_gen_data: wrote dwg_data.h, dwg_params.h in", outdir)


if __name__ == "__main__":
    main()
