#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Data of the pass-split wide 1x1 conv test (inst_wp_test.cc / inst_wp_kernel.cc) for ONE YOLO engine layer.

usage: inst_wp_gen_data.py <layer index> <out dir> [<layers dir>]
env:   INSTW_QFORM=1   Q form weight order (default 0); INSTW_CO_PASS=8  output planes per pass (8 = 64 channels)

Writes into <out dir> (flat, next to the test; generated, never committed):
  inst_wp_data.h     inst_wp_w    [NPASS][MESH][PSZ + ROWS * OPC * CB * 64] pass-major; per column: the parameter
                                  block (B int32 x OPC*8, M int16 x OPC*8, SiLU table) then, for every row r of the band,
                                  the packed weights of the column's OPC output planes of this pass (block (r, j) =
                                  output plane p*CO + pm*OPC + j; Q form: (r, input chunk, plane) order)
                     inst_wp_x    [CB][NR+2][WPAD][8]  the P8 input (zero-point borders)
                     inst_wp_ref  [COF][NR+2][WPAD][8] the expected P8 output, all COF output planes
  inst_wp_params.h   INSTW_S, INSTW_S1, INSTW_ZP_IN, INSTW_ZP_OUT, INSTW_LAYER, and the data's geometry:
                     INSTW_D_CB / D_CO (pass planes) / D_COF (all planes) / D_NPASS / D_NR / D_W / D_ACT / D_QFORM
The integer formula is checked against out_p8 (interior, whole layer) before anything is written.
"""
import os
import sys

import numpy as np

# inst_geom.py (the geometry of a layer) is a family module: python -I drops the script directory and PYTHONPATH
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "..", "src", "aiednn",
                                "engine", "gen"))
import engine_paths  # noqa: E402,F401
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
    CB, COF, NR, W, ACT = inst_geom.geometry(np.load(os.path.join(layers, "layer%03d.npz" % layer)))
    CO = int(os.environ.get("INSTW_CO_PASS", "8"))           # output planes per pass
    assert COF % CO == 0 and CO % MESH == 0, f"pass planes {CO} must divide the {COF} output planes"
    NPASS = COF // CO
    OPC = CO // MESH                                         # output planes per core in a pass
    ROWS = NR // MESH
    d = np.load(os.path.join(layers, "layer%03d.npz" % layer))
    assert int(d["layer_index"]) == layer and str(d["kind"]) == "conv"
    assert int(d["k"]) == 1 and int(d["s"]) == 1 and int(d["add"]) == 0 and int(d["has_act"]) == ACT, \
        "this kernel is the plain 1x1 conv (stride 1, no fused add)"
    CI = CB * 8
    WPAD = -(-(W + 2) // 8) * 8
    W2 = d["weight"].astype(np.int64).reshape(COF * 8, CI)
    B = d["bias_B"].astype(np.int64)
    M = d["mult_M"].astype(np.int64)
    lut = d["silu_lut"].astype(np.int64)
    S, S1 = int(d["shift_S"]), int(d["shift_S1"])
    x = d["in_p8"]
    ref = d["out_p8"]
    assert x.shape == (CB, NR + 2, WPAD, 8), f"input {x.shape} vs geometry {CB} {NR} {W}"
    assert ref.shape == (COF, NR + 2, WPAD, 8), f"output {ref.shape} vs COF {COF}"

    # the integer formula, checked on the interior of the whole layer before anything is written
    xi = x[:, 1:NR + 1, 1:W + 1, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(CI, NR * W)
    a = W2 @ xi + B[:, None]
    t1 = np.clip(rsr(a, S1), -32768, 32767)
    p = np.clip(rsr(t1 * M[:, None], S - S1), -128, 127)
    v = lut[p + 128] if ACT else p
    refi = ref[:, 1:NR + 1, 1:W + 1, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(COF * 8, NR * W)
    mism = int((v != refi).sum())
    print(f"inst_wp_gen_data: layer {layer} ({d['name']}): CB={CB} COF={COF} NR={NR} W={W} ACT={ACT} S={S} S1={S1} "
          f"zp_in={int(d['in_zp'])} zp_out={int(d['out_zp'])}; formula vs out_p8 interior: {mism} differ")
    assert mism == 0

    qform = int(os.environ.get("INSTW_QFORM", "0"))
    XP = 6144 // (8 * WPAD)
    assert CB % XP == 0 or not qform, "Q form: CB must be a multiple of the chunk planes"
    NXQ = CB // XP if qform else 1
    # weights packed per output plane as wpk[plane][cb][k][n] = W[plane 8 + n][cb 8 + k] (one 64 B mmul operand per cb)
    wq = W2.reshape(COF, 8, CB, 8)                                          # [plane][n][cb][k]
    wpk = np.ascontiguousarray(wq.transpose(0, 2, 3, 1)).astype(np.int8)   # [plane][cb][k][n]
    blk = CB * 64
    PSZ = -(-(OPC * 48 + 256) // 64) * 64
    PWIN = XP * 64 if qform else blk                                  # one window: the parameter block is padded to it
    STREAM = PWIN + ROWS * OPC * blk
    wall = np.zeros((NPASS, MESH, STREAM), np.int8)
    for ps in range(NPASS):
        for pm in range(MESH):
            base = ps * CO + pm * OPC                                        # first output plane of the column
            planes = wpk[base:base + OPC].reshape(OPC, blk)                  # block j = plane base + j
            if qform:
                order = planes.reshape(OPC, NXQ, XP * 64).transpose(1, 0, 2).reshape(-1)
            else:
                order = planes.reshape(-1)
            for r in range(ROWS):
                wall[ps, pm, PWIN + r * OPC * blk:PWIN + (r + 1) * OPC * blk] = order
            # the parameter block of the column: B (int32) and M (int16) of its OPC planes, then the SiLU table
            ch = np.arange(base * 8, (base + OPC) * 8)
            wall[ps, pm, 0:4 * len(ch)] = B[ch].astype("<i4").view(np.int8)
            wall[ps, pm, 4 * len(ch):6 * len(ch)] = M[ch].astype("<i2").view(np.int8)
            if ACT:
                wall[ps, pm, 6 * len(ch):6 * len(ch) + 256] = lut.astype(np.int8)

    tag = f"generated by inst_wp_gen_data.py for engine layer {layer} from {os.path.basename(layers)}/layer{layer:03d}.npz"
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, "inst_wp_data.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#include <stdint.h>\n")
        f.write(c_array("inst_wp_w", "int8_t", wall))
        f.write(c_array("inst_wp_x", "int8_t", x))
        f.write(c_array("inst_wp_ref", "int8_t", ref))
    with open(os.path.join(out_dir, "inst_wp_params.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#ifndef INST_WP_PARAMS_H\n#define INST_WP_PARAMS_H\n#include <stdint.h>\n")
        f.write(f"#define INSTW_LAYER {layer}\n#define INSTW_S {S}\n#define INSTW_S1 {S1}\n")
        f.write(f"#define INSTW_ZP_IN ({int(d['in_zp'])})\n#define INSTW_ZP_OUT ({int(d['out_zp'])})\n")
        f.write(f"#define INSTW_D_CB {CB}\n#define INSTW_D_CO {CO}\n#define INSTW_D_COF {COF}\n#define INSTW_D_NPASS {NPASS}\n")
        f.write(f"#define INSTW_D_NR {NR}\n#define INSTW_D_W {W}\n#define INSTW_D_ACT {ACT}\n#define INSTW_D_QFORM {qform}\n")
        f.write("#endif\n")
    print(f"inst_wp_gen_data: wrote {out_dir}/inst_wp_data.h and inst_wp_params.h; {NPASS} passes of {CO} planes "
          f"({OPC} per core), stream {STREAM} B per column")


if __name__ == "__main__":
    main()
