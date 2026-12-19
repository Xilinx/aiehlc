#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Data of the wide 3x3 stride-2 layer test (inst_s2q_test.cc / inst_s2q_kernel.cc): a yolo26m engine layer
(512 or 256 -> 256 channels, stride 2, SiLU, no add), in the engine's P8 layout. Default: layer 21 (model.5.part0).

usage: [S2Q_LAYER=<n>] inst_s2q_gen_data.py [<out dir>] [<layers dir>]

Writes inst_s2q_data.h and inst_s2q_params.h into <out dir> (default: this script's directory; generated, never
committed):
  inst_s2q_data.h    s2q_in_rows[2][...]   the layer input, P8: CB planes x [HI][PWI][8] int8 (zero-point border),
                                           image 0 and image 1 (image 1 = image 0 rolled by (3, 12), offset by -1)
                     s2q_ref_rows[2][...]  golden output, P8: 32 planes x [HO+2][PWO][8] (zero-point border)
                     s2q_w_rows[...]       weights, [4 columns][CB][8 ob][9 taps][8 k][8 n] int8
  inst_s2q_params.h  the geometry (#ifndef defaults; the kernel and test take them), S2Q_S, S2Q_S1 (requantize
                     shifts), S2Q_ZP_IN, S2Q_ZP_OUT, S2Q_PSZ, inst_s2q_p[4][S2Q_PSZ]: per column bias int32 [64],
                     multiplier int16 [64], SiLU table int8 [256]
Pitch rule (the engine's P8 buffers): px pitch = roundup8(W + 2) for an interior row of W px.
The integer formula is checked against out_chw of image 0 before anything is written.
"""
import os
import sys

import numpy as np

LAYERS = os.environ.get("AIEHLC_SCRATCH", "/tmp") + "/g2/ref/layers"
LAYER = int(os.environ.get("S2Q_LAYER", "21"))
ROWB = 2048
MESH = 4
OPC = 64          # output channels per mesh column
PSZ = 640         # per column: bias int32 [64] (256 B), multiplier int16 [64] (128 B), SiLU table (256 B)
XBASE_L21 = 3694592  # layer 21 keeps its engine position of the input (planes 64.. of buffer 17); others at 0


def rsr(t, s):
    """Round half up arithmetic shift (t + 2^(s-1)) >> s."""
    return (t + (1 << (s - 1))) >> s


def pitch(w):
    """px pitch of a P8 interior row of w px: roundup8(w + 2) (the engine's buffers)."""
    return -(-(w + 2) // 8) * 8


def conv_s2(x, W, B, M, S, S1, zx, lut):
    """Exact 3x3 stride-2 conv, pad 1 with zx (the input zero point): out (h, w) reads padded (2h + dy, 2w + dx).
    Returns CHW int8 values (SiLU applied through lut). Same integer formula as inst_s2_gen_data.conv_s2."""
    Cin, H, Wd = x.shape
    Cout = W.shape[0]
    Ho, Wo = (H + 2 - 3) // 2 + 1, (Wd + 2 - 3) // 2 + 1
    p = np.full((Cin, H + 2, Wd + 2), zx, np.int64)
    p[:, 1:H + 1, 1:Wd + 1] = x
    acc = np.zeros((Cout, Ho * Wo), np.int64)
    for dy in range(3):
        for dx in range(3):
            sl = p[:, dy:dy + 2 * Ho:2, dx:dx + 2 * Wo:2].reshape(Cin, Ho * Wo)
            acc += W[:, :, dy, dx] @ sl
    a = acc + B[:, None]
    assert int(np.abs(a).max()) < 2 ** 31, "accumulator + bias exceeds int32"
    t1 = np.clip(rsr(a, S1), -32768, 32767)
    pv = np.clip(rsr(t1 * M[:, None], S - S1), -128, 127)
    v = lut[pv + 128]
    return v.reshape(Cout, Ho, Wo)


def p8_in(x, zx):
    """CHW [C][H][W] -> P8 [C/8 planes][H+2][pitch(W)][8]: plane cb = channels 8 cb .. 8 cb + 7, zero-point border."""
    C, H, W = x.shape
    out = np.full((C // 8, H + 2, pitch(W), 8), zx, np.int8)
    xi = x.reshape(C // 8, 8, H, W).transpose(0, 2, 3, 1)  # [cb][h][w][k]
    out[:, 1:H + 1, 1:W + 1, :] = xi
    return out


def p8_out(y, zy):
    """CHW [256][H][W] -> P8 [32 planes][H+2][pitch(W)][8], zero-point border."""
    C, H, W = y.shape
    out = np.full((C // 8, H + 2, pitch(W), 8), zy, np.int8)
    yi = y.reshape(C // 8, 8, H, W).transpose(0, 2, 3, 1)
    out[:, 1:H + 1, 1:W + 1, :] = yi
    return out


def hex_rows(arr):
    flat = np.ascontiguousarray(np.asarray(arr, np.int8)).ravel().view(np.uint8)
    assert flat.size % ROWB == 0
    return [flat[i:i + ROWB].tobytes().hex() for i in range(0, flat.size, ROWB)]


def rows_array(name, rows):
    body = ",\n".join('    "' + r + '"' for r in rows)
    return f"static const char *const {name}[{len(rows)}] = {{\n{body}\n}};\n"


def c_array(name, ctype, arr):
    flat = np.asarray(arr).ravel()
    body = []
    for i in range(0, flat.size, 32):
        body.append("    " + ", ".join(str(int(v)) for v in flat[i:i + 32]) + ",")
    return f"alignas(64) static const {ctype} {name}[{flat.size}] = {{\n" + "\n".join(body) + "\n};\n"


def main():
    out_dir = sys.argv[1] if len(sys.argv) > 1 else os.path.dirname(os.path.abspath(__file__))
    layers = sys.argv[2] if len(sys.argv) > 2 else LAYERS
    d = np.load(os.path.join(layers, "layer%03d.npz" % LAYER))
    assert int(d["layer_index"]) == LAYER and str(d["kind"]) == "conv"
    assert int(d["k"]) == 3 and int(d["s"]) == 2 and int(d["groups"]) == 1 and int(d["add"]) == 0
    assert int(d["has_act"]) == 1 and str(d["act"]) == "silu"
    W = d["weight"].astype(np.int64)
    CO, CI = W.shape[0], W.shape[1]
    assert CO == 256 and CI in (256, 512)
    CB = CI // 8
    x0 = d["in_chw"].astype(np.int64)
    want0 = d["out_chw"].astype(np.int64)
    _, H, Wi = x0.shape
    HO, WO = want0.shape[1], want0.shape[2]
    PWI, PWO = pitch(Wi), pitch(WO)
    HI, RPI = H + 2, 8 * PWI
    RPO = 8 * PWO
    PLI = HI * RPI
    PLO = (HO + 2) * RPO
    B = d["bias_B"].astype(np.int64)
    M = d["mult_M"].astype(np.int64)
    lut = d["silu_lut"].astype(np.int64)
    S, S1 = int(d["shift_S"]), int(d["shift_S1"])
    zx, zy = int(d["in_zp"]), int(d["out_zp"])
    got0 = conv_s2(x0, W, B, M, S, S1, zx, lut)
    mism = int((got0 != want0).sum())
    print(f"inst_s2q_gen_data: layer {LAYER} ({d['name']}): CI={CI} CO={CO} {H}x{Wi} -> {HO}x{WO} S={S} S1={S1} "
          f"zp_in={zx} zp_out={zy}; formula vs out_chw (image 0): {mism} differ")
    assert mism == 0, "the integer formula does not reproduce the layer"
    # image 1: image 0 rolled by (3, 12) along (h, w), offset by -1, clipped to int8 (as inst_s2)
    x1 = np.clip(np.roll(x0, (3, 12), axis=(1, 2)) - 1, -128, 127)
    got1 = conv_s2(x1, W, B, M, S, S1, zx, lut)
    # the layer's own padded input / output (P8, zero-point border) must equal the ones we build here
    in_p8 = np.asarray(d["in_p8"], np.int8)
    assert in_p8.shape == (CB, HI, PWI, 8), f"in_p8 shape {in_p8.shape}"
    assert np.array_equal(in_p8, p8_in(np.asarray(x0, np.int8), zx)), "in_p8 != p8_in(in_chw)"
    assert np.array_equal(np.asarray(d["out_p8"], np.int8), p8_out(np.asarray(want0, np.int8), zy)), "out_p8 mismatch"
    in_rows = hex_rows(p8_in(np.asarray(x0, np.int8), zx)) + hex_rows(p8_in(np.asarray(x1, np.int8), zx))
    ref_rows = hex_rows(p8_out(got0.astype(np.int8), zy)) + hex_rows(p8_out(got1.astype(np.int8), zy))
    # weights: [col][cb][ob][tap][k][n] = W[64 col + 8 ob + n][8 cb + k][dy][dx], tap = 3 dy + dx
    w5 = W.reshape(MESH, 8, 8, CB, 8, 3, 3)                       # [pm][ob][n][cb][k][dy][dx]
    wp = np.ascontiguousarray(w5.transpose(0, 3, 1, 5, 6, 4, 2)).astype(np.int8)  # [pm][cb][ob][dy][dx][k][n]
    assert wp.size == MESH * CB * 4608
    G = int(os.environ.get("S2Q_G", "1"))  # kernel knob S2Q_G: the stream order is [group][plane][g][tap][k][n]
    if G > 1:
        assert CB % G == 0, f"S2Q_G={G} does not divide CB={CB}"
        GH = int(os.environ.get("S2Q_GH", "1"))  # kernel knob S2Q_GH: [group of G x GH][plane][h][g][tap][k][n]
        assert CB % (G * GH) == 0, f"S2Q_G x S2Q_GH = {G * GH} does not divide CB={CB}"
        wp = np.ascontiguousarray(wp.reshape(MESH, CB // (G * GH), GH, G, 8, 576).transpose(0, 1, 4, 2, 3, 5))
    w_rows = hex_rows(wp)
    # per column parameters: bias int32 [64], multiplier int16 [64] (channel of lane group ob, n = 8 ob + n), SiLU table
    par = np.zeros((MESH, PSZ), np.int8)
    for pm in range(MESH):
        par[pm, 0:256] = B[OPC * pm:OPC * pm + OPC].astype("<i4").view(np.int8)
        par[pm, 256:384] = M[OPC * pm:OPC * pm + OPC].astype("<i2").view(np.int8)
        par[pm, 384:640] = lut.astype(np.int8)
    xbase = XBASE_L21 if CI == 512 else 0  # the 512-channel layers keep the engine input position of layer 21
    os.makedirs(out_dir, exist_ok=True)
    tag = f"generated by inst_s2q_gen_data.py for engine layer {LAYER} from {os.path.basename(layers)}/layer{LAYER:03d}.npz"
    with open(os.path.join(out_dir, "inst_s2q_data.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#include <stdint.h>\n")
        f.write("/* P8 input (2 images, 2048 B per string), P8 golden output (2 images), weights (hex) */\n")
        f.write(rows_array("s2q_in_rows", in_rows))
        f.write(f"#define S2Q_IN_ROWS_PER_IMAGE {len(in_rows) // 2}\n")
        f.write(rows_array("s2q_ref_rows", ref_rows))
        f.write(f"#define S2Q_REF_ROWS_PER_IMAGE {len(ref_rows) // 2}\n")
        f.write(rows_array("s2q_w_rows", w_rows))
    with open(os.path.join(out_dir, "inst_s2q_params.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#ifndef INST_S2Q_PARAMS_H\n#define INST_S2Q_PARAMS_H\n#include <stdint.h>\n")
        f.write(f"#define S2Q_LAYER {LAYER}\n#define S2Q_S {S}\n#define S2Q_S1 {S1}\n")
        f.write(f"#define S2Q_ZP_IN ({zx})\n#define S2Q_ZP_OUT ({zy})\n#define S2Q_PSZ {PSZ}\n")
        for name, val in [("S2Q_CB", CB), ("S2Q_HO", HO), ("S2Q_WO", WO), ("S2Q_HI", HI), ("S2Q_RPI", RPI),
                          ("S2Q_RPO", RPO), ("S2Q_OWB", 8 * WO), ("S2Q_PLI", PLI), ("S2Q_PLO", PLO),
                          ("S2Q_XBASE", xbase), ("S2Q_ZBASE", RPO + 8)]:
            f.write(f"#ifndef {name}\n#define {name} {val}\n#endif\n")
        f.write(c_array("inst_s2q_p", "int8_t", par))
        f.write("#endif\n")
    geom = [("S2Q_CB", CB), ("S2Q_HO", HO), ("S2Q_WO", WO), ("S2Q_HI", HI), ("S2Q_RPI", RPI), ("S2Q_RPO", RPO),
            ("S2Q_OWB", 8 * WO), ("S2Q_PLI", PLI), ("S2Q_PLO", PLO), ("S2Q_XBASE", xbase), ("S2Q_ZBASE", RPO + 8)]
    # the same geometry as build defines: the kernel-analysis trace compiles the kernel body without the params header
    with open(os.path.join(out_dir, "inst_s2q_defs.txt"), "w") as f:
        f.write(" ".join(f"--define {k}={v}" for k, v in geom + ([("S2Q_G", G)] if G > 1 else [])
                         + ([("S2Q_GH", int(os.environ.get("S2Q_GH", "1")))] if G > 1 and int(os.environ.get("S2Q_GH", "1")) > 1 else [])  # GH needs S2Q_XP
                         + ([("S2Q_XP", int(os.environ["S2Q_XP"]))] if G > 1 and os.environ.get("S2Q_XP", "0") != "0" else [])
                         # kernel-only knobs (no change of the data): the odd-px rows as separate trimmed statics
                         + ([("S2Q_ODT", int(os.environ["S2Q_ODT"]))] if G > 1 and os.environ.get("S2Q_ODT", "0") != "0" else [])
                         # the pass form (every weight block serves all the core's rows): same weight order as the G form
                         + ([("S2Q_RPP", int(os.environ["S2Q_RPP"]))] if os.environ.get("S2Q_RPP", "0") != "0" else [])) + "\n")
    print(f"inst_s2q_gen_data: wrote {out_dir}/inst_s2q_data.h and inst_s2q_params.h: CB={CB} HO={HO} WO={WO} "
          f"HI={HI} RPI={RPI} RPO={RPO} XBASE={xbase} (input {len(in_rows) // 2} rows/image, output "
          f"{len(ref_rows) // 2} rows/image, weights {len(w_rows)} rows)")


if __name__ == "__main__":
    main()
