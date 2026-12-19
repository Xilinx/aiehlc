#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Data of the stand-alone fused residual add (inst_add_test.cc / inst_add_kernel.cc) for ONE YOLO engine layer.

usage: inst_add_gen_data.py <layer> <out dir> [<layers dir>]

The layer has a fused add (npz add == 1). Its conv runs without the add: v is the conv's int8 output after the
requantize and the activation (engine order). The add is out = sat8(rsr(v Av + a Aa + C, SH)).
Writes (flat, into <out dir>; generated, never committed):
  inst_add_data.h     inst_add_v   [CO][NR+2][WPAD][8]  v of image 0 (border 0; the kernel reads the interior only)
                      inst_add_a   the addend P8 (the layer's add_p8)
                      inst_add_ref the expected output P8 (the layer's out_p8)
  inst_add_params.h   ADD_AV, ADD_AA, ADD_AC, ADD_SH, ADD_D_NR, ADD_D_W, ADD_D_CO, ADD_LAYER
The conv formula is checked on the interior before anything is written: sat8(rsr(v Av + a Aa + C, SH)) must equal
out_p8 interior with 0 differences. Kinds: 1x1 conv (k 1, groups 1), 3x3 conv (k 3, groups 1), depthwise 3x3
(k 3, groups = channels). Geometry is read from the npz shapes.
"""
import os
import sys

import numpy as np


def rsr(t, s):
    """Round half up arithmetic shift (t + 2^(s-1)) >> s."""
    return (t + (1 << (s - 1))) >> s


def conv_acc(d, x, W, CO, NR, W_):
    """Integer accumulator (before the bias) of the layer's conv on the P8 input x (borders included): [CO*8][NR*W_]."""
    k, groups = int(d["k"]), int(d["groups"])
    if k == 1:
        CI = x.shape[0] * 8
        xi = x[:, 1:NR + 1, 1:W_ + 1, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(CI, NR * W_)
        return W.astype(np.int64).reshape(CO * 8, CI) @ xi
    xc = x.astype(np.int64).transpose(0, 3, 1, 2)                       # [C][NR+2][WPAD][8 ...] -> [C8][rows][px]
    xc = xc.reshape(x.shape[0] * 8, NR + 2, x.shape[2])
    if groups == 1:
        acc = np.zeros((CO * 8, NR * W_), np.int64)
        for dy in range(3):
            for dx in range(3):
                sl = xc[:, dy:dy + NR, dx:dx + W_].reshape(x.shape[0] * 8, NR * W_)
                acc += W[:, :, dy, dx].astype(np.int64) @ sl
        return acc
    Wt = W.astype(np.int64).reshape(CO * 8, 9)                          # depthwise: one 3x3 filter per channel
    acc = np.zeros((CO * 8, NR, W_), np.int64)
    for dy in range(3):
        for dx in range(3):
            acc += Wt[:, dy * 3 + dx][:, None, None] * xc[:, dy:dy + NR, dx:dx + W_]
    return acc.reshape(CO * 8, NR * W_)


def c_array(name, ctype, arr):
    flat = np.asarray(arr).ravel()
    body = []
    for i in range(0, flat.size, 32):
        body.append("    " + ", ".join(str(int(v)) for v in flat[i:i + 32]) + ",")
    return f"alignas(64) static const {ctype} {name}[{flat.size}] = {{\n" + "\n".join(body) + "\n};\n"


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    layer = int(sys.argv[1])
    out_dir = sys.argv[2]
    layers = sys.argv[3] if len(sys.argv) > 3 else os.environ.get("AIEHLC_SCRATCH", "/tmp") + "/g2/ref/layers"
    d = np.load(os.path.join(layers, "layer%03d.npz" % layer))
    assert int(d["layer_index"]) == layer and int(d["add"]) == 1, f"layer {layer} has no fused add"
    ref = d["out_p8"]
    addp = d["add_p8"]
    CO, NR2, WPAD, _ = ref.shape
    NR, W = NR2 - 2, WPAD
    W = NR  # all five add layers are square (20x20, 160x160); the P8 row must pad W + 2 to WPAD
    assert ((W + 2 + 7) // 8) * 8 == WPAD, "not a square layer: the P8 row width does not match"
    assert addp.shape == ref.shape
    x = d["in_p8"]
    S, S1 = int(d["shift_S"]), int(d["shift_S1"])
    B = d["bias_B"].astype(np.int64)
    M = d["mult_M"].astype(np.int64)
    lut = d["silu_lut"].astype(np.int64)
    ACT = int(d["has_act"])
    AV, AA, AC, ASH = int(d["add_Av"]), int(d["add_Aa"]), int(d["add_C"]), int(d["add_SH"])
    assert max(AV, AA) < 32768 and min(AV, AA) > -32768, "Av / Aa must fit int16"

    acc = conv_acc(d, x, d["weight"], CO, NR, W) + B[:, None]
    t1 = np.clip(rsr(acc, S1), -32768, 32767)
    p = np.clip(rsr(t1 * M[:, None], S - S1), -128, 127)
    v = lut[p + 128] if ACT else p                                       # the conv output: requantize, SiLU
    ad = addp[:, 1:NR + 1, 1:W + 1, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(CO * 8, NR * W)
    out = np.clip(rsr(v * AV + ad * AA + AC, ASH), -128, 127)
    refi = ref[:, 1:NR + 1, 1:W + 1, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(CO * 8, NR * W)
    mism = int((out != refi).sum())
    print(f"inst_add_gen_data: layer {layer} ({d['name']}): CO={CO} NR={NR} W={W} ACT={ACT} Av={AV} Aa={AA} C={AC} "
          f"SH={ASH}; formula vs out_p8 interior: {mism} differ; max|v Av + a Aa + C| = "
          f"{int(np.abs(v * AV + ad * AA + AC).max())}")
    assert mism == 0, "the add formula does not reproduce the layer output"

    vp8 = np.zeros(ref.shape, np.int8)
    vp8[:, 1:NR + 1, 1:W + 1, :] = v.reshape(CO, 8, NR, W).transpose(0, 2, 3, 1).astype(np.int8)
    os.makedirs(out_dir, exist_ok=True)
    tag = f"generated by inst_add_gen_data.py for engine layer {layer} from {os.path.basename(layers)}/layer{layer:03d}.npz"
    with open(os.path.join(out_dir, "inst_add_data.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#include <stdint.h>\n")
        f.write(c_array("inst_add_v", "int8_t", vp8))
        f.write(c_array("inst_add_a", "int8_t", addp))
        f.write(c_array("inst_add_ref", "int8_t", ref))
    with open(os.path.join(out_dir, "inst_add_params.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#ifndef INST_ADD_PARAMS_H\n#define INST_ADD_PARAMS_H\n#include <stdint.h>\n")
        f.write(f"#define ADD_LAYER {layer}\n#define ADD_AV {AV}\n#define ADD_AA {AA}\n#define ADD_AC ({AC})\n")
        f.write(f"#define ADD_SH {ASH}\n#define ADD_D_NR {NR}\n#define ADD_D_W {W}\n#define ADD_D_CO {CO}\n")
        f.write("#endif\n")
    print(f"inst_add_gen_data: wrote {out_dir}/inst_add_data.h and inst_add_params.h")


if __name__ == "__main__":
    main()
