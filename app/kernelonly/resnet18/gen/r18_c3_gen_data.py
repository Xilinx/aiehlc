#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Data of the ResNet-18 form of the 3x3 stride-1 band kernel (r18_c3_derive.py of inst_c3_kernel.cc) for ONE layer.

usage: r18_c3_gen_data.py <layer index> <out dir> [<layers dir>]

The counterpart of inst_c3_gen_data.py: same geometry and define module (inst_c3_defs.py), same weight packing,
same image / golden arrays; the layer's arithmetic is TVM's (npz key rq = "q31", written by net_r18.py):
  v   = clamp(((acc + bias) * mult[c] + 2^(30 + shift[c])) >> (31 + shift[c]) + c0, 0, 255)
  out = clamp(Q(v - szp, sl, sM, ss) + Q(res - rzr, rl, rM, rs), 0, 255)       with a fused residual add
  Q(y, l, M, s) = ((y << l) * M + 2^(s - 1)) >> s;   every tensor is stored as int8 (value - 128)
Writes into <out dir> (flat; generated, never committed):
  inst_data.h     inst_w, inst_xs, inst_refs, inst_as (addend images, with the add): as inst_c3_gen_data.py
  inst_params.h   INST_LAYER, INST_ZP_IN / OUT, INST3_D_* checks, INST_CMB_* (the add's scalars),
                  inst_p [MESH][PSZ]: per mesh column the bias int32 [8 OPC], 16 OPC unused bytes, then one
                  requant_q31.h record of 144 B per plane (decode_q31)
The exact formula is checked against out_p8 (image 0), and the decoded two-stage constants against the exact
formula, before anything is written.
"""
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
import inst_c3_gen_data as base  # noqa: E402  (c_array, to_p8, pack_weights: the yolo generator's own packers)

MESH = 4
Q31_REC = 144


def qmul(x, l, M, s):
    return ((x.astype(np.int64) << l) * M + (np.int64(1) << (s - 1))) >> s


def requant_exact(a, mult, shift, c0):
    """a: int64 [C, ...] accumulators with the bias; returns uint8-range values (clamped)."""
    sh = (shift + 31).reshape(-1, *([1] * (a.ndim - 1)))
    m = mult.reshape(sh.shape)
    return np.clip(((a * m + (np.int64(1) << (sh - 1))) >> sh) + c0, 0, 255)


def decode_q31(mult, shift, c0):
    """The constants of requant_q31.h for one 8-channel block: dict of per-channel arrays and the scalars a, B1, B2.
    mult = mh 2^16 + ml (ml signed 16 bit); S = shift + 15 is the shift left after the 2^16 split; a = min S - 1 is
    common, the rest b = S - a goes into stage 1 (b1 <= 14, power of two p1) and stage 2 (b2, p2). The -128 of the
    int8 store and c0 sit in r2."""
    S = shift.astype(np.int64) + 31 - 16
    a = int(S.min()) - 1
    assert a >= 0, "requant shift too small for the two-stage form"
    b = S - a
    b1 = np.minimum(b, 14)
    b2 = b - b1
    B1, B2 = int(max(1, b1.max())), int(b2.max())
    ml = ((mult & 0xFFFF) ^ 0x8000) - 0x8000
    mh = (mult - ml) >> 16
    assert np.all(np.abs(mh) < 32768)
    r1 = np.where(b2 >= 1, 0, np.int64(1) << (B1 - 1))
    r2 = np.where(b2 >= 1, np.int64(1) << max(B2 - 1, 0), 0) + ((np.int64(c0) - 128) << B2)
    return dict(ml=ml, mh=mh, p1=np.int64(1) << (B1 - b1), p2=np.int64(1) << (B2 - b2), r1=r1, r2=r2, a=a, B1=B1, B2=B2)


def staged(a, k):
    """requant_q31_s8_32 in numpy (floor shifts): a int64 [8, n] -> stored int8 values."""
    col = lambda v: v[:, None]
    p = a * col(k["mh"]) + ((a * col(k["ml"])) >> 16)
    q = p >> k["a"]
    q2 = (q * col(k["p1"]) + col(k["r1"])) >> k["B1"]
    return np.clip((q2 * col(k["p2"]) + col(k["r2"])) >> k["B2"], -128, 127)


def q31_record(k):
    rec = np.zeros(Q31_REC, np.int8)
    rec[0:32] = k["r1"].astype("<i4").view(np.int8)
    rec[32:64] = k["r2"].astype("<i4").view(np.int8)
    for i, n in enumerate(("ml", "mh", "p1", "p2")):
        rec[64 + 16 * i:80 + 16 * i] = k[n].astype("<i2").view(np.int8)
    rec[128:140] = np.array([k["a"], k["B1"], k["B2"]], "<i4").view(np.int8)
    return rec


def formula(x_p8, W, dl, CB, CO, NR, W_, add_p8=None):
    """The layer's exact integer formula on one P8 image; returns the stored int8 interior [CO * 8][NR][W]."""
    CI = CB * 8
    xc = x_p8[:, :NR + 2, :W_ + 2, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(CI, NR + 2, W_ + 2)
    acc = np.zeros((CO * 8, NR * W_), np.int64)
    for dy in range(3):
        for dx in range(3):
            acc += W[:, :, dy, dx] @ xc[:, dy:dy + NR, dx:dx + W_].reshape(CI, NR * W_)
    a = acc + dl["bias_q"].astype(np.int64)[:, None]
    v = requant_exact(a, dl["mult_q31"].astype(np.int64), dl["shift_q31"].astype(np.int64), int(dl["c0"]))
    if add_p8 is not None:
        szp, sl, sM, ss, rzr, rl, rM, rs = (int(t) for t in dl["cmb"])
        res = add_p8[:, 1:NR + 1, 1:W_ + 1, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(CO * 8, NR * W_) + 128
        v = np.clip(qmul(v - szp, sl, sM, ss) + qmul(res - rzr, rl, rM, rs), 0, 255)
    return (v - 128).reshape(CO * 8, NR, W_), a


def check_decode(a, dl, CO):
    """The decoded constants against the exact formula: on the layer's own accumulators and on random ones."""
    rng = np.random.default_rng(1)
    mult, shift, c0 = dl["mult_q31"].astype(np.int64), dl["shift_q31"].astype(np.int64), int(dl["c0"])
    recs, bad = [], 0
    for p in range(CO):
        ch = slice(8 * p, 8 * p + 8)
        k = decode_q31(mult[ch], shift[ch], c0)
        test = np.concatenate([a[ch], rng.integers(-(1 << 25), 1 << 25, (8, 20000)),
                               rng.integers(-(1 << 31), 1 << 31, (8, 20000))], axis=1)
        bad += int((staged(test, k) != requant_exact(test, mult[ch], shift[ch], c0) - 128).sum())
        recs.append(q31_record(k))
    assert bad == 0, f"decode_q31: {bad} values differ from the exact requantize"
    return recs


def weight_stream(W3, d, CB, CO, NR):
    """inst_w as inst_c3_gen_data.py lays it out (resident half blocks, or the streamed blocks per output row)."""
    OPC, CBH = CO // MESH, CB // 2
    if os.environ.get("INST3_WS") == "1":  # r18_c3w_kernel.cc: one block per mesh row [CB][3 kh][3 kw][OPC][8 ci][8 co]
        assert OPC in (2, 4) and not d["INST3_WSTREAM"]
        blk = np.asarray(W3, np.int64).astype(np.int8).reshape(MESH, OPC, 8, CB, 8, 3, 3)  # [pm][ct][n][cb][k][kh][kw]
        return np.ascontiguousarray(blk.transpose(0, 3, 5, 6, 1, 4, 2)).reshape(MESH, CB * 9 * 64 * OPC)
    if not d["INST3_WSTREAM"]:
        wpk = base.pack_weights(W3).reshape(CO, 9, 2, CBH, 64)
        return np.ascontiguousarray(wpk.transpose(0, 2, 1, 3, 4)).reshape(CO * 2, 9 * CBH * 64)
    NH = d["INST3_NQ"]
    CBS = CB // NH
    BLKB = 9 * CBS * 64
    blk = base.pack_weights(W3).reshape(CO, 9, NH, CBS, 64)
    blk = np.ascontiguousarray(blk.transpose(0, 2, 1, 3, 4)).reshape(CO, NH * BLKB)
    NROW = NR // MESH
    wcol = np.zeros((MESH, NROW * OPC * NH * BLKB), np.int8)
    for pm in range(MESH):
        planes = blk[pm * OPC:(pm + 1) * OPC].reshape(-1)
        for y in range(NROW):
            wcol[pm, y * planes.size:(y + 1) * planes.size] = planes
    return wcol


def psz(opc):
    return (opc * 48 + max(256, opc * Q31_REC) + 63) // 64 * 64


def write_params(path, tag, layer, dl, geo, par, ADD):
    CB, CO, NR, W = geo
    cmb = [int(t) for t in dl["cmb"]] if ADD else [0] * 8
    with open(path, "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#ifndef INST_PARAMS_H\n#define INST_PARAMS_H\n#include <stdint.h>\n")
        f.write(f"#define INST_LAYER {layer}\n#define INST_ZP_IN ({int(dl['in_zp'])})\n#define INST_ZP_OUT ({int(dl['out_zp'])})\n")
        f.write(f"#define INST3_D_CB {CB}\n#define INST3_D_CO {CO}\n#define INST3_D_NR {NR}\n")
        f.write(f"#define INST3_D_W {W}\n#define INST3_D_ACT 0\n#define INST3_D_Q31 1\n")
        for n, v in zip(("SZP", "SL", "SM", "SS", "RZR", "RL", "RM", "RS"), cmb):
            f.write(f"#define INST_CMB_{n} ({v})\n")
        f.write(base.c_array("inst_p", "int8_t", par))
        f.write("#endif\n")


def data_images(n):
    """Test images written to inst_data.h: N (the launch group), or R18_DATA_IMAGES when set (>= 1). A whole-network
    program (net_gen4) reads image 0 of a member's data only (header_check) and removes the rest, so its generation
    sets 1: the N-image goldens were most of the generate time (2026-12-12, kit M3)."""
    k = int(os.environ.get("R18_DATA_IMAGES") or 0)
    return min(n, k) if k > 0 else n


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    layer, out_dir = int(sys.argv[1]), sys.argv[2]
    layers = sys.argv[3] if len(sys.argv) > 3 else os.environ.get("NET_NPZ_DIR", "")
    import inst_c3_defs as defs
    CB, CO, NR, W, ACT, _ = defs.geometry(layer, layers)
    d = defs.defs(layer, layers)
    N, ROT, ADD = d["INST3_N"], d["INST3_ROT_STEP"], d["INST3_ADD"]
    dl = np.load(os.path.join(layers, "layer%03d.npz" % layer))
    assert int(dl["layer_index"]) == layer and str(dl["kind"]) == "conv" and str(dl["rq"]) == "q31", "not a q31 conv layer"
    assert int(dl["k"]) == 3 and int(dl["s"]) == 1 and int(dl["add"]) == ADD and ACT == 0
    W3 = dl["weight"].astype(np.int64)
    assert W3.shape == (CO * 8, CB * 8, 3, 3), W3.shape
    x0, ref0 = dl["in_p8"], dl["out_p8"]
    WPAD = d["INST3_PITCH"] // 8
    # planes of NR + 2 rows, or taller where the network's layout says so (net_r18_layout: the extra rows are border)
    assert x0.shape == (CB, NR + 2, WPAD, 8), "the input planes must have NR + 2 rows (INST3_PLANE)"
    assert ref0.shape[0] == CO and ref0.shape[1] >= NR + 2 and ref0.shape[2:] == (WPAD, 8)
    a0 = dl["add_p8"] if ADD else None
    if ADD:
        # add_p8 holds the addend planes themselves; add_blk (their plane block in the producer's buffer: > 0
        # behind a fused downsample) is the chain's pointer and does not change this member
        assert a0.shape == (CO, NR + 2, WPAD, 8)

    v0, acc0 = formula(x0, W3, dl, CB, CO, NR, W, a0)
    want = ref0[:, 1:NR + 1, 1:W + 1, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(CO * 8, NR, W)
    mism = int((v0 != want).sum())
    recs = check_decode(acc0, dl, CO)
    print(f"r18_c3_gen_data: layer {layer} ({dl['name']}): CB={CB} CO={CO} NR={NR} W={W} ADD={ADD}; exact formula vs "
          f"out_p8 interior: {mism} differ; two-stage constants vs exact: 0 differ")
    assert mism == 0

    xs, refs, ass = [], [], []
    for i in range(data_images(N)):
        idx = (np.arange(NR) + ROT * i) % NR
        xi = x0.copy()
        xi[:, 1:NR + 1, 1:W + 1, :] = x0[:, 1 + idx, 1:W + 1, :]
        ai = None
        if ADD:
            ai = a0.copy()
            ai[:, 1:NR + 1, 1:W + 1, :] = a0[:, 1 + idx, 1:W + 1, :]
            ass.append(ai)
        vi, _ = formula(xi, W3, dl, CB, CO, NR, W, ai)
        xs.append(xi)
        refs.append(base.to_p8(vi, ref0, NR, W, WPAD, CO))
    OPC = CO // MESH
    par = np.zeros((MESH, psz(OPC)), np.int8)
    B = dl["bias_q"].astype(np.int64)
    for pm in range(MESH):
        ch = np.arange(pm * OPC * 8, (pm + 1) * OPC * 8)
        par[pm, 0:4 * len(ch)] = B[ch].astype("<i4").view(np.int8)
        for p in range(OPC):
            o = OPC * 48 + p * Q31_REC
            par[pm, o:o + Q31_REC] = recs[pm * OPC + p]

    tag = f"generated by r18_c3_gen_data.py for layer {layer} from {os.path.basename(layers)}/layer{layer:03d}.npz"
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, "inst_data.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#include <stdint.h>\n")
        f.write(base.c_array("inst_w", "int8_t", weight_stream(W3, d, CB, CO, NR)))
        f.write(base.c_array("inst_xs", "int8_t", np.stack(xs)))
        f.write(base.c_array("inst_refs", "int8_t", np.stack(refs)))
        if ADD:
            f.write(base.c_array("inst_as", "int8_t", np.stack(ass)))
    write_params(os.path.join(out_dir, "inst_params.h"), tag, layer, dl, (CB, CO, NR, W), par, ADD)
    print(f"r18_c3_gen_data: wrote {out_dir}/inst_data.h and inst_params.h; {N} images, {OPC} planes per column, "
          f"{ref0.shape[1]} rows per output plane")


if __name__ == "__main__":
    main()
