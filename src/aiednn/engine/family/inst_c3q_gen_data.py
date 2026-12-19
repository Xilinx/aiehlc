#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Data of the instance-generic 3x3 stride-1 conv test (inst_c3_test.cc / inst_c3_kernel.cc) for ONE YOLO engine layer.

usage: inst_c3_gen_data.py <layer index> <out dir> [<layers dir>]

The geometry and defines come from inst_c3_defs.py (same directory). The layer's tensors from <layers dir>/layerNNN.npz (default: the
g2 reference layers). Writes into <out dir> (flat, next to the test; generated, never committed):
  inst_data.h     inst_w    [CO * 2][9 * CB/2 * 64]  half blocks: row 2 * plane + h, [tap][cb within h][k][n]
                  inst_xs   [N][CB][NR+2][WPAD][8]  N P8 input images (zero-point borders); image i = image 0 with
                                                    its interior rows rotated by ROT_STEP * i
                  inst_refs [N][CO][NR+2][WPAD][8]  the expected P8 output of each image
  inst_params.h   INST_S, INST_S1, INST_ZP_IN, INST_ZP_OUT, INST_LAYER, INST_D_* geometry checks, inst_p [MESH][PSZ]
The integer formula is checked against out_p8 (interior, image 0) before anything is written.
"""
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # inst_c3_defs.py: the geometry and defines
MESH = 4


def rsr(t, s):
    """Round half up arithmetic shift (t + 2^(s-1)) >> s."""
    return (t + (1 << (s - 1))) >> s


def c_array(name, ctype, arr):
    flat = np.asarray(arr).ravel()
    body = []
    for i in range(0, flat.size, 24):
        body.append("    " + ", ".join(str(int(v)) for v in flat[i:i + 24]) + ",")
    return f"alignas(64) static const {ctype} {name}[{flat.size}] = {{\n" + "\n".join(body) + "\n};\n"


def formula(x_p8, W, B, M, lut, S, S1, act, CB, CO, NR, W_, WPAD, add=None):
    """The kernel's integer formula on one P8 image (borders included); returns the interior [CO][NR][W] values.
    add = (addend P8 image, Av, Aa, C, SH): the fused residual add after the activation (engine post_block order)."""
    CI = CB * 8
    xc = x_p8[:, :, :W_ + 2, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(CI, NR + 2, W_ + 2)
    acc = np.zeros((CO * 8, NR * W_), np.int64)
    for dy in range(3):
        for dx in range(3):
            sl = xc[:, dy:dy + NR, dx:dx + W_].reshape(CI, NR * W_)
            acc += W[:, :, dy, dx] @ sl
    a = acc + B[:, None]
    t1 = np.clip(rsr(a, S1), -32768, 32767)
    p = np.clip(rsr(t1 * M[:, None], S - S1), -128, 127)
    v = lut[p + 128] if act else p
    if add is not None:
        ap, Av, Aa, C, SH = add
        at = ap[:, 1:NR + 1, 1:W_ + 1, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(CO * 8, NR * W_)
        v = np.clip(rsr(v * Av + at * Aa + C, SH), -128, 127)
    return v.reshape(CO * 8, NR, W_)


def to_p8(interior, base, NR, W_, WPAD, planes):
    """A P8 image: base (borders and pitch padding) with the interior replaced by values [planes*8][NR][W]."""
    img = base.copy()
    img[:, 1:NR + 1, 1:W_ + 1, :] = interior.reshape(planes, 8, NR, W_).transpose(0, 2, 3, 1)
    return img


def pack_weights(W):
    Cout, Cin = W.shape[0], W.shape[1]
    OB, CB = Cout // 8, Cin // 8
    Wr = np.asarray(W, np.int8).reshape(OB, 8, CB, 8, 3, 3)  # [ob][n][cb][k][dy][dx]
    t = Wr.transpose(0, 4, 5, 2, 3, 1)                      # [ob][dy][dx][cb][k][n]
    return np.ascontiguousarray(t.reshape(OB, 9 * CB * 64)).astype(np.int8)


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    layer = int(sys.argv[1])
    out_dir = sys.argv[2]
    layers = sys.argv[3] if len(sys.argv) > 3 else os.environ.get("NET_NPZ_DIR", "")
    import inst_c3_defs as defs
    CB, CO, NR, W, ACT, _ = defs.geometry(layer, layers)
    d = defs.defs(layer, layers)
    N, ROT = d["INST3_N"], d["INST3_ROT_STEP"]
    dl = np.load(os.path.join(layers, "layer%03d.npz" % layer))
    assert int(dl["layer_index"]) == layer and str(dl["kind"]) == "conv"
    ADD = d["INST3_ADD"]
    NOADD = os.environ.get("INST3_NOADD_GOLD") == "1"  # pre-add golden of an add layer (the conv + SiLU, no addend)
    assert int(dl["k"]) == 3 and int(dl["s"]) == 1 and (NOADD or int(dl["add"]) == ADD) and int(dl["has_act"]) == ACT
    W3 = dl["weight"].astype(np.int64)
    assert W3.shape == (CO * 8, CB * 8, 3, 3), W3.shape
    B = dl["bias_B"].astype(np.int64)
    M = dl["mult_M"].astype(np.int64)
    lut = dl["silu_lut"].astype(np.int64)
    S, S1 = int(dl["shift_S"]), int(dl["shift_S1"])
    x0 = dl["in_p8"]
    ref0 = dl["out_p8"]
    WPAD = d["INST3_PITCH"] // 8
    assert x0.shape == (CB, NR + 2, WPAD, 8), f"input {x0.shape} vs geometry {CB} {NR} {W}"
    assert ref0.shape == (CO, NR + 2, WPAD, 8)
    zin, zout = int(dl["in_zp"]), int(dl["out_zp"])

    # the fused add (ADD): the addend is the raw int8 of the other operand, same P8 geometry, block 0 of its buffer
    if ADD:
        assert int(dl["add_blk"]) == 0 and int(dl["add_wst"]) == int(dl["in_wst"]), "addend at a channel offset"
        a0 = dl["add_p8"]
        assert a0.shape == ref0.shape, (a0.shape, ref0.shape)  # the addend has the OUTPUT geometry (CO planes)
        AVC = (int(dl["add_Av"]), int(dl["add_Aa"]), int(dl["add_C"]), int(dl["add_SH"]))
    else:
        a0, AVC = None, None

    # the integer formula, checked on image 0 before anything is written
    v0 = formula(x0, W3, B, M, lut, S, S1, ACT, CB, CO, NR, W, WPAD,
                 None if not ADD else (a0, *AVC))
    mism = int((v0 != ref0[:, 1:NR + 1, 1:W + 1, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(CO * 8, NR, W)).sum())
    print(f"inst_c3_gen_data: layer {layer} ({dl['name']}): CB={CB} CO={CO} NR={NR} W={W} ACT={ACT} S={S} S1={S1} "
          f"zp_in={zin} zp_out={zout}; formula vs out_p8 interior: {mism} differ")
    assert mism == 0 or NOADD, mism

    xs, refs, ass = [], [], []
    for i in range(N):
        idx = (np.arange(NR) + ROT * i) % NR                      # interior row r of image i = row idx[r] of image 0
        xi = x0.copy()
        xi[:, 1:NR + 1, 1:W + 1, :] = x0[:, 1 + idx, 1:W + 1, :]
        ai = None
        if ADD:
            ai = a0.copy()                                        # the addend rotated with the input (same rows)
            ai[:, 1:NR + 1, 1:W + 1, :] = a0[:, 1 + idx, 1:W + 1, :]
            ass.append(ai)
        vi = formula(xi, W3, B, M, lut, S, S1, ACT, CB, CO, NR, W, WPAD, None if not ADD else (ai, *AVC))
        xs.append(xi)
        refs.append(to_p8(vi, ref0, NR, W, WPAD, CO))
    assert np.array_equal(xs[0], x0)

    # per mesh column pm: the planes pm*OPC .. pm*OPC+OPC-1
    OPC = CO // MESH
    # port rows: (plane, half h of the input channel blocks) -> [tap][cb within h][k][n]; row = 2 * plane + h
    CBH = CB // 2
    wcol = None
    if not d["INST3_WSTREAM"]:                              # resident weights: half blocks (an even plane count)
        wpk = pack_weights(W3).reshape(CO, 9, 2, CBH, 64)   # [plane][tap][h][cbl][k][n]
        wrows = np.ascontiguousarray(wpk.transpose(0, 2, 1, 3, 4)).reshape(CO * 2, 9 * CBH * 64)
        wcol = wrows                                     # row (2 * plane + h) = column pm's block (pm * OPC + p) * 2 + h
    QP = os.environ.get("INST3_QP") == "1"  # Form B (inst_c3q_kernel.cc INST3_QP): the weight stream order changes
    QPL = os.environ.get("INST3_QPL") == "1"  # Form B on the P8 layout (INST3_QPL): the input is the P8 tensor, not dense
    if d["INST3_WSTREAM"]:
        # streamed: the column's stream is, for each row y of the core, the blocks (plane p, half h) of its OPC planes
        NH = d["INST3_NQ"]                                     # weight blocks per plane (defs.py)
        CBS = CB // NH
        BLKB = 9 * CBS * 64
        blk = pack_weights(W3).reshape(CO, 9, NH, CBS, 64)     # [plane][tap][h][cbl][k][n]
        blk = np.ascontiguousarray(blk.transpose(0, 2, 1, 3, 4)).reshape(CO, NH * BLKB)  # [plane][h][tap][cbl][k][n]
        NROW = d["INST3_NR"] // MESH                           # the kernel's rows per core (a row part with INST3_RH)
        if d.get("INST3_WONCE"):                               # one round of the column's blocks (the kernel replays it per row)
            NROW = 1
        wcol = np.zeros((MESH, NROW * OPC * NH * BLKB), np.int8)
        for pm in range(MESH):
            if QP:  # Form B stream order per row: [h][p][block] (the kernel loops h outer, p inner)
                planes = blk[pm * OPC:(pm + 1) * OPC].reshape(OPC, NH, BLKB).transpose(1, 0, 2).reshape(-1)
            else:
                planes = blk[pm * OPC:(pm + 1) * OPC].reshape(-1)  # [p][h][block]
            for y in range(NROW):
                wcol[pm, y * planes.size:(y + 1) * planes.size] = planes
    par = np.zeros((MESH, d_psz(OPC)), np.int8)
    for pm in range(MESH):
        ch = np.arange(pm * OPC * 8, (pm + 1) * OPC * 8)
        par[pm, 0:4 * len(ch)] = B[ch].astype("<i4").view(np.int8)
        par[pm, 4 * len(ch):6 * len(ch)] = M[ch].astype("<i2").view(np.int8)
        if ACT:
            par[pm, 6 * len(ch):6 * len(ch) + 256] = lut.astype(np.int8)

    tag = f"generated by inst_c3_gen_data.py for engine layer {layer} from {os.path.basename(layers)}/layer{layer:03d}.npz"
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, "inst_data.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#include <stdint.h>\n")
        f.write(c_array("inst_w", "int8_t", wcol))
        if (QP and not QPL) or os.environ.get("INST3_DENSE") == "1":  # Form B input: dense rows [NR+2][CB][IPX2] (no pitch padding), each image zero-padded to CB * PLANE bytes
            dense = [np.ascontiguousarray(xi[:, :, :W + 2, :].transpose(1, 0, 2, 3)).reshape(-1) for xi in xs]
            pad = CB * d["INST3_PLANE"] - dense[0].size
            xs_out = np.stack([np.concatenate([di, np.zeros(pad, np.int8)]) for di in dense])
            f.write(c_array("inst_xs", "int8_t", xs_out))
        else:
            f.write(c_array("inst_xs", "int8_t", np.stack(xs)))
        f.write(c_array("inst_refs", "int8_t", np.stack(refs)))
        if ADD:
            f.write(c_array("inst_as", "int8_t", np.stack(ass)))   # N addend P8 images (the rider's buffer)
    with open(os.path.join(out_dir, "inst_params.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#ifndef INST_PARAMS_H\n#define INST_PARAMS_H\n#include <stdint.h>\n")
        f.write(f"#define INST_LAYER {layer}\n#define INST_S {S}\n#define INST_S1 {S1}\n")
        f.write(f"#define INST_ZP_IN ({zin})\n#define INST_ZP_OUT ({zout})\n")
        f.write(f"#define INST3_D_CB {CB}\n#define INST3_D_CO {CO}\n#define INST3_D_NR {NR}\n")
        f.write(f"#define INST3_D_W {W}\n#define INST3_D_ACT {ACT}\n")
        f.write(c_array("inst_p", "int8_t", par))
        if os.environ.get("INST3_RBC") in ("1", "2"):  # the weights as kernel constants: [plane][tap][cb][k][n]
            assert ADD, "INST3_RBC is the fused add with the weights as kernel constants"
            f.write("#define INST3_D_RBC 1\n")
            f.write(c_array("inst_wc", "int8_t", pack_weights(W3)))
        Av, Aa, C, SH = AVC if ADD else (0, 0, 0, 0)
        f.write(f"#define INST_ADD_AV ({Av})\n#define INST_ADD_AA ({Aa})\n#define INST_ADD_C ({C})\n#define INST_ADD_SH ({SH})\n")
        f.write("#endif\n")
    print(f"inst_c3_gen_data: wrote {out_dir}/inst_data.h and inst_params.h; {N} images, {OPC} planes per column")


def d_psz(opc):
    return (opc * 48 + 256 + 63) // 64 * 64


if __name__ == "__main__":
    main()
