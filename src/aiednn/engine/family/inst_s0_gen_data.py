#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Data of the shape-parameterised 3x3 stride-2 in-place conv test (inst_s0_test.cc / inst_s0_kernel.cc) for ONE YOLO
engine layer. Same output format as inst_s2_gen_data.py; the only change is that the weights are padded with zero
input channels up to a multiple of 8 (CI 3 -> 8 for layer 0), which leaves the integer result unchanged.

usage: inst_s0_gen_data.py <layer index> <out dir> [<layers dir>]

The layer's tensors come from <layers dir>/layerNNN.npz (default: the g2 reference layers). Writes into <out dir>
(flat, next to the test; generated, never committed):
  inst_data.h    inst_in_rows   image 0 input, CHW int8 (CI x HI x WI) as hex, 2048 B per string
                 inst_ref_rows  golden outputs, CHW int8 (CO x HO x WO): image 0 then image 1 (rows per image = CO*HO*WO/2048)
                 inst_w         [CO/8][9 * CI/8 * 64] packed weights, [tap][cb][k][n] per output plane block
  inst_params.h  INST_LAYER, INST_CI, INST_CO, INST_HI, INST_WI, INST_HO, INST_WO, INST_S, INST_S1, INST_ZP,
                 inst_B[CO], inst_M[CO], inst_lut[256]
Image 1 is image 0 rolled by (3, 12) along (h, w), offset by -1, clipped to int8 (as the test derives it on the board).
The integer formula is checked against out_chw of image 0 before anything is written.
"""
import os
import sys

import numpy as np

LAYERS = os.environ.get("AIEHLC_SCRATCH", "/tmp") + "/g2/ref/layers"
ROWB = 2048


def rsr(t, s):
    """Round half up arithmetic shift (t + 2^(s-1)) >> s."""
    return (t + (1 << (s - 1))) >> s


def c_array(name, ctype, arr):
    flat = np.asarray(arr).ravel()
    body = []
    for i in range(0, flat.size, 24):
        body.append("    " + ", ".join(str(int(v)) for v in flat[i:i + 24]) + ",")
    return f"alignas(64) static const {ctype} {name}[{flat.size}] = {{\n" + "\n".join(body) + "\n};\n"


def rows_array(name, rows):
    body = ",\n".join('    "' + r + '"' for r in rows)
    return f"static const char *const {name}[{len(rows)}] = {{\n{body}\n}};\n"


def hex_rows(arr):
    flat = np.asarray(arr, np.int8).ravel().view(np.uint8)
    assert flat.size % ROWB == 0
    return [flat[i:i + ROWB].tobytes().hex() for i in range(0, flat.size, ROWB)]


def conv_s2(x, W, B, M, S, S1, zx, lut):
    """Exact 3x3 stride-2 conv, pad 1 with the zero point zx: out (h, w) reads padded (2h + dy, 2w + dx). Returns CHW."""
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
    v = lut[pv + 128] if lut is not None else pv
    return v.reshape(Cout, Ho, Wo)


def pack_weights(W):
    """[CO][CI][3][3] -> [CO/8][9 * CI/8 * 64] as [tap = 3 dy + dx][cb][k][n] per output block (k = input channel in
    the block, n = output channel)."""
    Cout, Cin = W.shape[0], W.shape[1]
    OB, CB = Cout // 8, Cin // 8
    Wr = np.asarray(W, np.int8).reshape(OB, 8, CB, 8, 3, 3)  # [ob][n][cb][k][dy][dx]
    t = Wr.transpose(0, 4, 5, 2, 3, 1)                      # [ob][dy][dx][cb][k][n]
    return np.ascontiguousarray(t.reshape(OB, 9 * CB * 64)).astype(np.int8)


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    layer, out_dir = int(sys.argv[1]), sys.argv[2]
    layers = sys.argv[3] if len(sys.argv) > 3 else LAYERS
    d = np.load(os.path.join(layers, "layer%03d.npz" % layer))
    assert int(d["layer_index"]) == layer and str(d["kind"]) == "conv"
    assert int(d["k"]) == 3 and int(d["s"]) == 2 and int(d["groups"]) == 1 and int(d["add"]) == 0
    assert int(d["has_act"]) == 1 and str(d["act"]) == "silu", "only SiLU conv layers"
    W = d["weight"].astype(np.int64)
    CO, CI = W.shape[0], W.shape[1]
    x0 = d["in_chw"].astype(np.int64)
    HI, WI = x0.shape[1], x0.shape[2]
    want0 = d["out_chw"].astype(np.int64)
    HO, WO = want0.shape[1], want0.shape[2]
    B = d["bias_B"].astype(np.int64)
    M = d["mult_M"].astype(np.int64)
    lut = d["silu_lut"].astype(np.int64)
    S, S1 = int(d["shift_S"]), int(d["shift_S1"])
    zx = int(d["in_zp"])
    got0 = conv_s2(x0, W, B, M, S, S1, zx, lut)
    mism = int((got0 != want0).sum())
    print(f"inst_s0_gen_data: layer {layer} ({d['name']}): CI={CI} CO={CO} HI={HI} WI={WI} HO={HO} WO={WO} "
          f"S={S} S1={S1} zp={zx}; formula vs out_chw (image 0): {mism} differ")
    assert mism == 0, "the integer formula does not reproduce the layer"
    xs1 = np.clip(np.roll(x0, (3, 12), axis=(1, 2)) - 1, -128, 127)
    got1 = conv_s2(xs1, W, B, M, S, S1, zx, lut)
    rows = hex_rows(x0) + hex_rows(np.stack([got0, got1]))
    assert len(hex_rows(x0)) * ROWB == CI * HI * WI
    CIp = (CI + 7) // 8 * 8
    W8 = np.zeros((CO, CIp, 3, 3), np.int8)
    W8[:, :CI] = W.astype(np.int8)
    pw = pack_weights(W8)
    os.makedirs(out_dir, exist_ok=True)
    tag = f"generated by inst_s2_gen_data.py for engine layer {layer} from {os.path.basename(layers)}/layer{layer:03d}.npz"
    with open(os.path.join(out_dir, "inst_data.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#include <stdint.h>\n")
        f.write("/* image 0 input (rows 0..n-1), then golden image 0 and image 1 (CHW int8), hex, 2048 B per string */\n")
        n_in = CI * HI * WI // ROWB
        f.write(rows_array("inst_in_rows", rows[:n_in]))
        f.write(rows_array("inst_ref_rows", rows[n_in:]))
        f.write(c_array("inst_w", "int8_t", pw))
    with open(os.path.join(out_dir, "inst_params.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#ifndef INST_S2_PARAMS_H\n#define INST_S2_PARAMS_H\n#include <stdint.h>\n")
        f.write(f"#define INST_LAYER {layer}\n#define INST_CI {CI}\n#define INST_CO {CO}\n")
        f.write(f"#define INST_HI {HI}\n#define INST_WI {WI}\n#define INST_HO {HO}\n#define INST_WO {WO}\n")
        f.write(f"#define INST_S {S}\n#define INST_S1 {S1}\n#define INST_ZP ({zx})\n")
        f.write(c_array("inst_B", "int32_t", B))
        f.write(c_array("inst_M", "int16_t", M))
        f.write(c_array("inst_lut", "int8_t", lut))
        f.write("#endif\n")
    print(f"inst_s0_gen_data: wrote {out_dir}/inst_data.h and inst_params.h ({len(rows)} data rows)")


if __name__ == "__main__":
    main()
