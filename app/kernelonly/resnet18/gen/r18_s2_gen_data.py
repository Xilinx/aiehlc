#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Data of the ResNet-18 stride-2 kernel (r18_s2_kernel.cc / r18_s2_test.cc) for ONE layer: a 3x3 stride-2 conv,
or a 1x1 stride-2 downsample run as a 3x3 with its weights on the centre tap, or (the layer file of the 3x3 conv
carries ds_weight / ds_bias_q / ds_mult_q31 / ds_shift_q31 / ds_c0: net_r18.py with R18_FUSE_DS=1) both FUSED in
one member: weights [..][OPC / 4][four planes x 9 taps x 64 B, four downsample planes x 64 B], parameters and
golden for 2 x OPC planes per column, the output image = the conv's planes followed by the downsample's.

usage: r18_s2_gen_data.py <layer index> <out dir> [<layers dir>]        (layers dir: else $NET_NPZ_DIR)

Reads layerNNN.npz (net_r18.py --write-npz; rq = "q31") and writes into <out dir> (generated, never committed):
  r18_s2_data.h     r18_s2_w    [4 columns][CB][OPC][9 taps][8 k][8 n] int8 (fused: see below; R2S_NPB > 0: each
                                column starts with its parameter record, NPB weight blocks long)
                    r18_s2_xs   [2][XIMG]     the input images: per plane the layer's P8 plane (= in_p8), then the extra rows
                    r18_s2_refs [2][ZIMG]     the golden output images: every byte the launch must leave
  r18_s2_params.h   the R2S_* geometry (#ifndef defaults), R2S_PSZ, r18_s2_p [4][PSZ]: per mesh column the bias
                    int32 [8 OPC], then one requant_q31.h record (144 B) per output plane
  r18_s2_defs.txt   the geometry as --define flags (the kernel analysis and the layout pragmas need literals)
Image 0 is TVM's own tensor of the layer, image 1 the same rolled by (3, 5) px and offset by -1. The goldens are
gen_engine.py's integer model (conv + requant) on the layer's REAL kernel size and stride; image 0 is checked
against the layer's out_chw (= TVM's dump) and the two-stage constants of requant_q31.h against the exact form
before anything is written.
"""
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
import gen_engine as ge  # noqa: E402  the integer model (reference)
import inst_c3_gen_data as base  # noqa: E402  c_array
import net_r18_s2 as s2  # noqa: E402  geometry of the family
import r18_c3_gen_data as rq  # noqa: E402  decode_q31 / check_decode / q31 record

MESH = 4
POISON = 0x55


def model(x, W, d):
    """gen_engine's integer model of the layer on one int8 CHW image: (stored int8 output CHW, accumulators)."""
    k = W.shape[2]
    xin = np.pad(x, ((0, 0), (1, 1), (1, 1)), constant_values=int(d["in_zp"])) if k == 3 else x
    acc = ge.conv(xin, W, 2, d["bias_q"].astype(np.int64), K=k)
    L = dict(mult=d["mult_q31"].astype(np.int64), shift=d["shift_q31"].astype(np.int64))
    v = ge.requant(acc[None], L, int(d["c0"]))[0]
    assert int(np.abs(acc).max()) < 2 ** 31, "accumulator + bias exceeds int32"
    return (v - 128).astype(np.int8), acc


def x_image(x, g, zp):
    """int8 [C][H][W] -> the input image [CB][XPR rows][pitch][8]: the P8 plane with the zero-point border, then
    the rows only masked output rows read (any value: 0x33 here, never the zero point)."""
    c, h, w = x.shape
    img = np.full((c // 8, g["XPR"], g["RPI"] // 8, 8), 0x33, np.int8)
    img[:, :h + 2] = zp
    img[:, 1:h + 1, 1:w + 1, :] = x.reshape(c // 8, 8, h, w).transpose(0, 2, 3, 1)
    return img


def z_image(y, g, zp):
    """int8 [C][HO][WO] -> the golden output image (ZIMG bytes): the P8 planes with the zero-point border, then
    the guard. A masked row (>= HO) writes the zero point over its block; wherever that lands outside the planes
    (the guard) the golden holds it, the rest of the guard keeps the test's poison."""
    c, ho, wo = y.shape
    planes = np.full((c // 8, g["ZPR"], g["RPO"] // 8, 8), zp, np.int8)
    planes[:, 1:ho + 1, 1:wo + 1, :] = y.reshape(c // 8, 8, ho, wo).transpose(0, 2, 3, 1)
    img = np.full(g["ZIMG"], POISON, np.int8)
    img[:planes.size] = planes.ravel()
    for p in range(c // 8):
        for row in range(ho, g["HP"]):
            o = g["ZBASE"] + row * g["RPO"] + p * g["PLO"]
            img[o:o + g["OWB"]] = -128
    return img


def pack_weights(W3, cb, opc, Wd=None):
    """[4 columns][CB][OPC][dy][dx][k][n] = W3[8 OPC col + 8 ob + n][8 cb + k][dy][dx]. Wd (the fused 1x1
    downsample [CO][CI]): [4 columns][CB][OPC / 4][four planes x 576 B, then four downsample planes x 64 B]."""
    w5 = W3.reshape(MESH, opc, 8, cb, 8, 3, 3)
    w = np.ascontiguousarray(w5.transpose(0, 3, 1, 5, 6, 4, 2)).astype(np.int8)
    if Wd is None:
        return w
    d = np.ascontiguousarray(Wd.reshape(MESH, opc, 8, cb, 8).transpose(0, 3, 1, 4, 2)).astype(np.int8)
    return np.concatenate([w.reshape(MESH, cb, opc // 4, 2304), d.reshape(MESH, cb, opc // 4, 256)], axis=3)


def ds_view(d):
    """The fused downsample of a layer file as a layer dict of its own (None: the file has none)."""
    if "ds_weight" not in d.files:
        return None
    return dict(in_zp=d["in_zp"], weight=d["ds_weight"], bias_q=d["ds_bias_q"], mult_q31=d["ds_mult_q31"],
                shift_q31=d["ds_shift_q31"], c0=d["ds_c0"])


def model_fused(x, d):
    """The member's output [C or 2 C][HO][WO] (the conv, then the fused downsample when the layer file has one)
    and the accumulators of each part."""
    y, acc = model(x, d["weight"].astype(np.int64), d)
    dd = ds_view(d)
    if dd is None:
        return y, [acc]
    yd, accd = model(x, dd["weight"].astype(np.int64), dd)
    return np.concatenate([y, yd]), [acc, accd]


def params(parts, opc):
    """r18_s2_p [4][PSZ]: bias int32 [8 OPT], then the q31 record of every plane the column stores. parts: one
    (layer dict, accumulators) per tensor of the member (the conv, then the fused downsample): OPT = OPC x parts."""
    opt = opc * len(parts)
    par = np.zeros((MESH, s2.psz(opt)), np.int8)
    for k, (d, acc) in enumerate(parts):
        recs = rq.check_decode(acc, d, MESH * opc)
        B = d["bias_q"].astype(np.int64)
        for pm in range(MESH):
            ch = slice(pm * opc * 8, (pm + 1) * opc * 8)
            par[pm, 32 * opc * k:32 * opc * (k + 1)] = B[ch].astype("<i4").view(np.int8)
            for p in range(opc):
                o = 32 * opt + (k * opc + p) * rq.Q31_REC
                par[pm, o:o + rq.Q31_REC] = recs[pm * opc + p]
    return par


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    layer, out_dir = int(sys.argv[1]), sys.argv[2]
    layers = sys.argv[3] if len(sys.argv) > 3 else os.environ.get("NET_NPZ_DIR", "")
    d = np.load(os.path.join(layers, "layer%03d.npz" % layer))
    assert int(d["layer_index"]) == layer and str(d["kind"]) == "conv" and str(d["rq"]) == "q31", "not a q31 conv layer"
    assert int(d["s"]) == 2 and int(d["k"]) in (1, 3) and int(d["add"]) == 0 and int(d["in_zp"]) == -128
    W = d["weight"].astype(np.int64)
    co, ci, k = W.shape[0], W.shape[1], W.shape[2]
    x0, want0 = d["in_chw"].astype(np.int8), d["out_chw"].astype(np.int8)
    # plane rows as the layer file has them: H + 2, or the network layout's (a file written before it: the minimum)
    xrows, zrows = d["in_p8"].shape[1], d["out_p8"].shape[1]
    dd = ds_view(d)
    assert dd is None or k == 3, "only a 3x3 stride-2 layer takes a fused downsample"
    g = s2.geometry(ci, co, x0.shape[1], x0.shape[2], xrows, zrows, ds=dd is not None)
    if xrows < g["XR"]:
        print(f"r18_s2_gen_data: the layer file's input planes have {xrows} rows, the member walks {g['XR']}: this "
              f"member needs its input buffer with a plane stride of {g['XPR']} rows (net_r18_layout.py)")
    W3 = W
    if k == 1:  # the downsample: a 3x3 whose only non-zero tap is the centre (padded px (2i + 1, 2j + 1) = px (2i, 2j))
        W3 = np.zeros((co, ci, 3, 3), np.int64)
        W3[:, :, 1, 1] = W[:, :, 0, 0]
    x1 = np.clip(np.roll(x0.astype(np.int64), (3, 5), axis=(1, 2)) - 1, -128, 127).astype(np.int8)
    y0, acc0 = model_fused(x0, d)
    y1, acc1 = model_fused(x1, d)
    mism = int((y0 != want0).sum())
    print(f"r18_s2_gen_data: layer {layer} ({d['name']}): k={k} {ci}->{co}, {x0.shape[1]}x{x0.shape[2]} -> "
          f"{g['HO']}x{g['WO']} (rows walked {g['HP']}, {g['OPC']} planes per column); integer model vs out_chw "
          f"(image 0): {mism} differ")
    assert mism == 0, "gen_engine's model does not reproduce the layer's output"
    assert np.array_equal(x_image(x0, g, -128)[:, :x0.shape[1] + 2], d["in_p8"][:, :x0.shape[1] + 2]), \
        "the input planes are not in_p8 + rows"
    assert d["out_p8"].shape[1] in (g["ZPR"], g["HO"] + 2)
    assert np.array_equal(z_image(y0, g, -128)[:d["out_p8"].size], d["out_p8"].ravel()), "the golden planes are not out_p8"
    accs = [np.concatenate([a.reshape(co, -1), b.reshape(co, -1)], axis=1) for a, b in zip(acc0, acc1)]
    par = params(list(zip([d] + ([dd] if dd else []), accs)), g["OPC"])
    names = s2.defines(g)
    wcol = pack_weights(W3, g["CB"], g["OPC"], dd["weight"].astype(np.int64)[:, :, 0, 0] if dd else None)
    if g["NPB"]:  # the parameter record travels as the first NPB weight blocks of each column
        rec = np.zeros((MESH, g["NPB"] * g["WQ"]), np.int8)
        rec[:, :par.shape[1]] = par
        wcol = np.concatenate([rec, wcol.reshape(MESH, -1)], axis=1)
        par = np.zeros((1, 64), np.int8)  # the stand-in table: the kernel never reads it
    tag = f"generated by r18_s2_gen_data.py for layer {layer} from {os.path.basename(layers)}/layer{layer:03d}.npz"
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, "r18_s2_data.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#include <stdint.h>\n")
        f.write(base.c_array("r18_s2_w", "int8_t", wcol))
        f.write(base.c_array("r18_s2_xs", "int8_t", np.stack([x_image(x0, g, -128), x_image(x1, g, -128)])))
        f.write(base.c_array("r18_s2_refs", "int8_t", np.stack([z_image(y0, g, -128), z_image(y1, g, -128)])))
    with open(os.path.join(out_dir, "r18_s2_params.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#ifndef R18_S2_PARAMS_H\n#define R18_S2_PARAMS_H\n#include <stdint.h>\n")
        f.write(f"#define R2S_LAYER {layer}\n#define R2S_K {k}\n#define R2S_PSZ {s2.psz(g['OPT'])}\n#define R2S_ZPLT {g['ZPLT']}\n")
        f.write(f"#define R2S_ZIMG {g['ZIMG']}\n#define R2S_ZPR {g['ZPR']}\n#define R2S_XIMG {g['XIMG']}\n")
        for name in names:
            f.write(f"#ifndef R2S_{name}\n#define R2S_{name} {g[name]}\n#endif\n")
        f.write(base.c_array("r18_s2_p", "int8_t", par))
        f.write("#endif\n")
    with open(os.path.join(out_dir, "r18_s2_defs.txt"), "w") as f:
        f.write(" ".join(f"--define R2S_{n}={g[n]}" for n in names) + "\n")
    print(f"r18_s2_gen_data: wrote {out_dir}/r18_s2_data.h, r18_s2_params.h, r18_s2_defs.txt: "
          + " ".join(f"{n}={g[n]}" for n in names) + f" ZIMG={g['ZIMG']} PSZ={s2.psz(g['OPT'])}")


if __name__ == "__main__":
    main()
