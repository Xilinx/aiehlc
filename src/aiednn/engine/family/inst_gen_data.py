#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Data of the instance-generic 1x1 conv test (inst_cv_test.cc / inst_cv_kernel.cc) for ONE YOLO engine layer.

usage: inst_gen_data.py <layer index> <out dir> [<layers dir>]

The geometry (CB, CO, NR, W, ACT) and the layer's tensors come from <layers dir>/layerNNN.npz (inst_geom.py reads
the geometry off the tensors; default directory: NET_NPZ_DIR, else $AIEHLC_SCRATCH/g2/ref/layers; the files are
written by app/kernelonly/yolo/gen/ref_layers.py). Writes into <out dir>
(flat, next to the test; generated, never committed):
  inst_data.h     inst_w   [MESH][WBLK]      the weights of each mesh column, packed in the kernel's order
                  inst_x   [CB][NR+2][WPAD][8]  the P8 input of image 0 (zero-point borders)
                  inst_ref [CO][NR+2][WPAD][8]  the expected P8 output
  inst_params.h   INST_S, INST_S1, INST_ZP_IN, INST_ZP_OUT, INST_LAYER
                  INST_D_CB / CO / NR / W / ACT the geometry the data was made for (the kernel checks its defines)
                  inst_p  [MESH][PSZ]          per column: B int32, M int16, SiLU table (or zeros), pad
The integer formula is checked against out_p8 (interior) before anything is written.
"""
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # inst_geom.py: the geometry of a layer (python -I)
import inst_geom  # noqa: E402

MESH = 4    # mesh columns (pm)


def rsr(t, s):
    """Round half up arithmetic shift (t + 2^(s-1)) >> s."""
    return (t + (1 << (s - 1))) >> s


def c_array(name, ctype, arr):
    flat = np.asarray(arr).ravel()
    body = []
    for i in range(0, flat.size, 32):
        body.append("    " + ", ".join(str(int(v)) for v in flat[i:i + 32]) + ",")
    return f"alignas(64) static const {ctype} {name}[{flat.size}] = {{\n" + "\n".join(body) + "\n};\n"


def geometry_plan(CB, CO, NR, W):
    """The kernel's window arithmetic (mirrors inst_cv_kernel.cc)."""
    OPC = -(-CO // MESH)
    GS = min(4, OPC)  # planes per accumulator group (the kernel's INST_GS)
    NG = -(-OPC // GS)
    WP = NG * GS
    assert (CO - WP) % (MESH - 1) == 0, f"CO={CO}: window step (CO - WP) / (MESH - 1) is not an integer"
    STEP = (CO - WP) // (MESH - 1)
    WB = [STEP * pm for pm in range(MESH)]
    WPAD = -(-(W + 2) // 8) * 8
    WBLK = CB * WP * 64
    PSZ = -(-(WP * 48 + 256) // 64) * 64
    return dict(OPC=OPC, GS=GS, NG=NG, WP=WP, WB=WB, WPAD=WPAD, WBLK=WBLK, PSZ=PSZ)


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    layer = int(sys.argv[1])
    out_dir = sys.argv[2]
    layers = sys.argv[3] if len(sys.argv) > 3 else inst_geom.default_layers()
    d = np.load(os.path.join(layers, "layer%03d.npz" % layer))
    assert int(d["layer_index"]) == layer and str(d["kind"]) == "conv"
    assert int(d["k"]) == 1 and int(d["s"]) == 1 and int(d["add"]) == 0, \
        "this kernel is the plain 1x1 conv (stride 1, no fused add)"
    # INST_CO_PAD=<planes>: the output planes padded up to this count (zero-weight, zero-bias planes appended after the
    # layer's own planes; the layer's own Cout may be < 8, the engine pads it to one 8-channel plane). Unset = as before.
    co_pad = int(os.environ.get("INST_CO_PAD", "0") or 0)
    if co_pad:
        CB = int(d["in_chw"].shape[0]) // 8
        NR, W = int(d["in_chw"].shape[1]), int(d["in_chw"].shape[2])
        ACT = int(d["has_act"])
        CO = co_pad
    else:
        CB, CO, NR, W, ACT = inst_geom.geometry(d)
    CI = CB * 8
    cout = int(d["weight"].shape[0])            # the layer's real output channels (4 for the 4-channel heads)
    CO_REAL = -(-cout // 8)                     # the layer's own output planes
    assert CO_REAL <= CO and int(d["out_p8"].shape[0]) == CO_REAL
    R = CO_REAL * 8                             # the rows the formula checks (real planes, 8 channels each)
    W2 = np.zeros((CO * 8, CI), np.int64)
    W2[:cout] = d["weight"].astype(np.int64).reshape(cout, CI)
    B = np.zeros(CO * 8, np.int64)
    B[:cout] = d["bias_B"].astype(np.int64)
    M = np.full(CO * 8, int(d["mult_M"][-1]), np.int64)  # pad rows: a copy of a real multiplier (valid, unused at bias 0)
    M[:cout] = d["mult_M"].astype(np.int64)
    lut = d["silu_lut"].astype(np.int64)
    S, S1 = int(d["shift_S"]), int(d["shift_S1"])
    x = d["in_p8"]
    ref_real = d["out_p8"]
    g = geometry_plan(CB, CO, NR, W)
    assert x.shape == (CB, NR + 2, g["WPAD"], 8), f"input {x.shape} vs geometry {CB} {NR} {W}"
    assert ref_real.shape == (CO_REAL, NR + 2, g["WPAD"], 8), f"output {ref_real.shape} vs CO {CO_REAL}"

    # the integer formula, checked on the interior before anything is written
    xi = x[:, 1:NR + 1, 1:W + 1, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(CI, NR * W)
    a = W2 @ xi + B[:, None]
    t1 = np.clip(rsr(a, S1), -32768, 32767)
    p = np.clip(rsr(t1 * M[:, None], S - S1), -128, 127)
    v = lut[p + 128] if ACT else p
    refi = ref_real[:, 1:NR + 1, 1:W + 1, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(R, NR * W)
    mism = int((v[:R] != refi).sum())
    print(f"inst_gen_data: layer {layer} ({d['name']}): CB={CB} CO={CO} (real {CO_REAL}) NR={NR} W={W} ACT={ACT} "
          f"S={S} S1={S1} zp_in={int(d['in_zp'])} zp_out={int(d['out_zp'])}; formula vs out_p8 interior: {mism} differ")
    assert mism == 0
    # pad planes: zero weight and zero bias give one constant at every pixel; computed by the formula, not assumed
    pad_v = v[R:]
    if pad_v.size:
        pad_val = int(pad_v.flat[0])
        assert (pad_v == pad_val).all(), "pad planes do not give one constant"
    else:
        pad_val = 0
    print(f"inst_gen_data: pad planes {CO_REAL}..{CO - 1}: formula value {pad_val} (output zero point {int(d['out_zp'])})")
    ref = np.zeros((CO, NR + 2, g["WPAD"], 8), np.int8)
    ref[:CO_REAL] = ref_real
    ref[CO_REAL:] = int(d["out_zp"])            # border as the real planes (zero-point border)
    ref[CO_REAL:, 1:NR + 1, 1:W + 1, :] = pad_val

    # per mesh column pm: the window planes WB[pm] + p, p < WP, packed as wpk[p][cb][k][n] = W[(plane 8 + n)][cb 8 + k]
    wq = W2.reshape(CO, 8, CB, 8)                                          # [plane][n][cb][k]
    wpk = np.ascontiguousarray(wq.transpose(0, 2, 3, 1)).astype(np.int8)  # [plane][cb][k][n]
    wcol = np.stack([wpk[g["WB"][pm]:g["WB"][pm] + g["WP"]].reshape(-1) for pm in range(MESH)])
    assert wcol.shape == (MESH, g["WBLK"])
    par = np.zeros((MESH, g["PSZ"]), np.int8)
    for pm in range(MESH):
        ch = np.arange(g["WB"][pm] * 8, (g["WB"][pm] + g["WP"]) * 8)   # the window's channels
        par[pm, 0:4 * len(ch)] = B[ch].astype("<i4").view(np.int8)
        par[pm, 4 * len(ch):6 * len(ch)] = M[ch].astype("<i2").view(np.int8)
        if ACT:
            par[pm, 6 * len(ch):6 * len(ch) + 256] = lut.astype(np.int8)

    tag = f"generated by inst_gen_data.py for engine layer {layer} from {os.path.basename(layers)}/layer{layer:03d}.npz"
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, "inst_data.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#include <stdint.h>\n")
        f.write(c_array("inst_w", "int8_t", wcol))
        f.write(c_array("inst_x", "int8_t", x))
        f.write(c_array("inst_ref", "int8_t", ref))
    with open(os.path.join(out_dir, "inst_params.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#ifndef INST_PARAMS_H\n#define INST_PARAMS_H\n#include <stdint.h>\n")
        f.write(f"#define INST_LAYER {layer}\n#define INST_S {S}\n#define INST_S1 {S1}\n")
        f.write(f"#define INST_ZP_IN ({int(d['in_zp'])})\n#define INST_ZP_OUT ({int(d['out_zp'])})\n")
        f.write(f"#define INST_D_CB {CB}\n#define INST_D_CO {CO}\n#define INST_D_NR {NR}\n")
        f.write(f"#define INST_D_W {W}\n#define INST_D_ACT {ACT}\n")
        f.write(f"#define INST_CO_REAL {CO_REAL}\n#define INST_PAD_VAL ({pad_val})\n")
        f.write(c_array("inst_p", "int8_t", par))
        f.write("#endif\n")
    print(f"inst_gen_data: wrote {out_dir}/inst_data.h and inst_params.h; window {g['WP']} planes, "
          f"bases {g['WB']}, {g['NG']} group(s)")


if __name__ == "__main__":
    main()
