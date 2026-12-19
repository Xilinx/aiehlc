#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Data of the wide instance-generic 1x1 conv test (inst_w_test.cc / inst_w_kernel.cc) for ONE YOLO engine layer.

usage: inst_w_gen_data.py <layer index> <out dir> [<layers dir>]

The geometry (CB, CO, NR, W, ACT) is read off the layer's tensors (inst_geom.py); the layer's tensors come
from <layers dir>/layerNNN.npz (default: the g2 reference layers). Writes into <out dir> (flat, next to the test;
generated, never committed):
  inst_w_data.h     inst_w   [MESH][ROWS * OPC * CB * 64]  per column, block (r, j) = the packed weights of output
                             plane OPC pm + j (the same block for every row r of the band): kernel order
                    inst_x   [CB][NR+2][WPAD][8]  the P8 input of image 0 (zero-point borders)
                    inst_ref [CO][NR+2][WPAD][8]  the expected P8 output
  inst_w_params.h   INSTW_S, INSTW_S1, INSTW_ZP_IN, INSTW_ZP_OUT, INSTW_LAYER
                    INSTW_D_CB / CO / NR / W / ACT the geometry the data was made for (the test checks the defines)
                    inst_p  [MESH][PSZ]  per column: B int32, M int16 (OPC planes each), SiLU table (or zeros)
The integer formula is checked against out_p8 (interior) before anything is written.
"""
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # inst_geom.py: the geometry of a layer (python -I)
import inst_geom  # noqa: E402

MESH = 4    # mesh columns (pm) and mesh rows (pn)


def rsr(t, s):
    """Round half up arithmetic shift (t + 2^(s-1)) >> s."""
    return (t + (1 << (s - 1))) >> s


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
    layers = sys.argv[3] if len(sys.argv) > 3 else inst_geom.default_layers()
    d = np.load(os.path.join(layers, "layer%03d.npz" % layer))
    assert int(d["layer_index"]) == layer and str(d["kind"]) == "conv"
    if os.environ.get("INSTW_PRE", "0") == "1":
        CB, CO, NR, W, ACT = inst_geom.geometry(d, allow_add=True)[:5]  # the layer has the add; this leg leaves it out
    else:
        CB, CO, NR, W, ACT = inst_geom.geometry(d)
    # INSTW_PRE=1 (env): the conv leg of a two-launch layer (the fused add runs as its own inst_add launch). The golden
    # is then v, the requantized (and SiLU) value BEFORE the add, i.e. exactly the input of inst_add_gen_data.py's v.
    PRE = os.environ.get("INSTW_PRE", "0") == "1"
    assert int(d["k"]) == 1 and int(d["s"]) == 1 and (PRE or int(d["add"]) == 0) and int(d["has_act"]) == ACT, \
        "this kernel is the plain 1x1 conv (stride 1, no fused add)"
    CI = CB * 8
    OPC = CO // MESH
    ROWS = NR // MESH
    WPAD = -(-(W + 2) // 8) * 8
    W2 = d["weight"].astype(np.int64).reshape(CO * 8, CI)
    B = d["bias_B"].astype(np.int64)
    M = d["mult_M"].astype(np.int64)
    lut = d["silu_lut"].astype(np.int64)
    S, S1 = int(d["shift_S"]), int(d["shift_S1"])
    x = d["in_p8"]
    ref = d["out_p8"]
    assert x.shape == (CB, NR + 2, WPAD, 8), f"input {x.shape} vs geometry {CB} {NR} {W}"
    assert ref.shape == (CO, NR + 2, WPAD, 8), f"output {ref.shape} vs CO {CO}"

    # the integer formula, checked on the interior before anything is written
    xi = x[:, 1:NR + 1, 1:W + 1, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(CI, NR * W)
    a = W2 @ xi + B[:, None]
    t1 = np.clip(rsr(a, S1), -32768, 32767)
    p = np.clip(rsr(t1 * M[:, None], S - S1), -128, 127)
    v = lut[p + 128] if ACT else p
    refi = ref[:, 1:NR + 1, 1:W + 1, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(CO * 8, NR * W)
    mism = int((v != refi).sum())
    print(f"inst_w_gen_data: layer {layer} ({d['name']}): CB={CB} CO={CO} NR={NR} W={W} ACT={ACT} S={S} S1={S1} "
          f"zp_in={int(d['in_zp'])} zp_out={int(d['out_zp'])}; formula vs out_p8 interior: {mism} differ")
    if PRE:
        # the add of this layer, as inst_add_gen_data.py applies it: sat8(rsr(v Av + a Aa + C, SH)) must give out_p8
        AV, AA, AC, ASH = int(d["add_Av"]), int(d["add_Aa"]), int(d["add_C"]), int(d["add_SH"])
        ad = d["add_p8"][:, 1:NR + 1, 1:W + 1, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(CO * 8, NR * W)
        mism_add = int((np.clip(rsr(v * AV + ad * AA + AC, ASH), -128, 127) != refi).sum())
        print(f"inst_w_gen_data: INSTW_PRE=1: sat8(rsr(v Av + a Aa + C, SH)) vs out_p8 interior: {mism_add} differ")
        assert mism_add == 0, "v is not the add leg's input for this layer"
        ref = ref.copy()
        ref[:, 1:NR + 1, 1:W + 1, :] = v.reshape(CO, 8, NR, W).transpose(0, 2, 3, 1).astype(ref.dtype)
        print("inst_w_gen_data: INSTW_PRE=1: golden = v (before the add); border kept from out_p8")
    else:
        assert mism == 0

    # weights, packed per output plane as wpk[plane][cb][k][n] = W[plane 8 + n][cb 8 + k] (one 64 B mmul operand per cb)
    wq = W2.reshape(CO, 8, CB, 8)                                          # [plane][n][cb][k]
    wpk = np.ascontiguousarray(wq.transpose(0, 2, 3, 1)).astype(np.int8)  # [plane][cb][k][n]
    blk = CB * 64
    # INSTW_QFORM=1 (env): the Q form streams the weights per row as (input chunk q, output plane j) blocks of XP * 64 B,
    # q outer, j inner (inst_w_kernel.cc, instw_qstep); the default is one CB * 64 B block per (row, plane)
    qform = int(os.environ.get("INSTW_QFORM", "0"))
    XP = 6144 // (8 * WPAD)
    assert CB % XP == 0 or not qform, "Q form: CB must be a multiple of the chunk planes"
    NXQ = CB // XP if qform else 1
    WR = 1 if os.environ.get("INSTW_WONCE", "0") == "1" else ROWS   # INSTW_WONCE: the column's blocks once (replayed per row)
    wcol = np.zeros((MESH, WR * OPC * blk), np.int8)
    for pm in range(MESH):
        planes = wpk[OPC * pm:OPC * pm + OPC].reshape(OPC, blk)            # block j = plane OPC pm + j
        if qform:
            order = planes.reshape(OPC, NXQ, XP * 64).transpose(1, 0, 2).reshape(-1)   # (q, j) order
        else:
            order = planes.reshape(-1)
        for r in range(WR):
            wcol[pm, r * OPC * blk:(r + 1) * OPC * blk] = order
    # the per column parameter block: B (int32) and M (int16) of the OPC planes, then the SiLU table
    PSZ = -(-(OPC * 48 + 256) // 64) * 64
    par = np.zeros((MESH, PSZ), np.int8)
    for pm in range(MESH):
        ch = np.arange(OPC * pm * 8, (OPC * pm + OPC) * 8)
        par[pm, 0:4 * len(ch)] = B[ch].astype("<i4").view(np.int8)
        par[pm, 4 * len(ch):6 * len(ch)] = M[ch].astype("<i2").view(np.int8)
        if ACT:
            par[pm, 6 * len(ch):6 * len(ch) + 256] = lut.astype(np.int8)

    tag = f"generated by inst_w_gen_data.py for engine layer {layer} from {os.path.basename(layers)}/layer{layer:03d}.npz"
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, "inst_w_data.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#include <stdint.h>\n")
        f.write(c_array("inst_w", "int8_t", wcol))
        f.write(c_array("inst_x", "int8_t", x))
        f.write(c_array("inst_ref", "int8_t", ref))
    with open(os.path.join(out_dir, "inst_w_params.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#ifndef INST_W_PARAMS_H\n#define INST_W_PARAMS_H\n#include <stdint.h>\n")
        f.write(f"#define INSTW_LAYER {layer}\n#define INSTW_S {S}\n#define INSTW_S1 {S1}\n")
        f.write(f"#define INSTW_ZP_IN ({int(d['in_zp'])})\n#define INSTW_ZP_OUT ({int(d['out_zp'])})\n")
        f.write(f"#define INSTW_D_CB {CB}\n#define INSTW_D_CO {CO}\n#define INSTW_D_NR {NR}\n")
        f.write(f"#define INSTW_D_W {W}\n#define INSTW_D_ACT {ACT}\n#define INSTW_D_QFORM {qform}\n")
        f.write(c_array("inst_p", "int8_t", par))
        f.write("#endif\n")
    print(f"inst_w_gen_data: wrote {out_dir}/inst_w_data.h and inst_w_params.h; {OPC} planes per column, "
          f"{ROWS} rows per band, {ROWS * OPC} weight blocks of {blk} B per column")


if __name__ == "__main__":
    main()
