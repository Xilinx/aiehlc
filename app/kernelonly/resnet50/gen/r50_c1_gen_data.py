#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Data and defines of ONE output-channel part of a 1x1 conv (stride 1 or 2) or of a 3x3 conv (stride 1 or 2) without
the add (R50C_K 3: the padded image is the x port) of int8 ResNet-50: the r50_c1 family
(net_r50_c1.py, r50_c1_kernel.cc).

usage: r50_c1_gen_data.py <layer index> <part> <out dir> [<layers dir>]        (R50_N: images per launch group)

Reads layerNNN.npz (net_r50.py --write-npz; schema of net_r18.py) and writes, flat into <out dir> (generated, never
committed):
  inst_data.h    inst_w [MESH][WCF] (the column's weight blocks, as the kernel walks them), inst_xs / inst_refs /
                 inst_as [N images]: the input, golden output and addend P8 images of the part's planes. Image i is
                 image 0 with its interior rows rotated; its golden is the exact integer formula.
  inst_params.h  inst_p [MESH][PSZ] (per plane: int32 bias[8], then the q31 records), the add constants, R50C_D_*
  defs.txt       the --define line of the part: geometry (net_r50_c1.plan) and the image layout of the layer file
The exact formula is checked against the layer file's output (TVM's tensor) and the two-stage requantize constants
against the exact requantize before anything is written. Negative controls (R50C_NEG, the member must then FAIL):
`part` = the parameter records of another part, `wblk` = one weight byte changed, `nomask` (emulation only).
"""
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
import inst_c3_gen_data as base  # noqa: E402  (c_array)
import r18_c3_gen_data as rg     # noqa: E402  (requant_exact, qmul, check_decode: the q31 records)
import net_r50_c1 as c1          # noqa: E402

MESH = 4


def chw(img, h, w):
    """The interior of a P8 image [planes][rows][pitch px][8] as int64 [C][h][w]."""
    return img[:, 1:h + 1, 1:w + 1, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(img.shape[0] * 8, h, w)


def to_p8(v, like, h, w):
    img = like.copy()
    img[:, 1:h + 1, 1:w + 1, :] = v.reshape(like.shape[0], 8, h, w).transpose(0, 2, 3, 1)
    return img


def formula(x_p8, W, dl, h, w, add_p8=None, s=1):
    """The layer's exact integer formula on one P8 image: (stored int8 interior [CO * 8][h][w], accumulators).
    Stride s: the input tensor is s h x s w and output (r, c) reads input (s r, s c)."""
    if W.ndim == 4:  # 3x3, pad 1: the padded image (its border cells hold the input zero point); stride s reads
        # the padded rows s r + dy and px s c + dx
        hi, wi = s * h + 2, s * w + 2
        xp = x_p8[:, 0:hi, 0:wi, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(x_p8.shape[0] * 8, hi, wi)
        a = sum(W[:, :, dy, dx] @ xp[:, dy:dy + s * h:s, dx:dx + s * w:s].reshape(xp.shape[0], h * w)
                for dy in range(3) for dx in range(3)) + dl["bias_q"].astype(np.int64)[:, None]
    else:
        x = chw(x_p8, s * h, s * w)[:, ::s, ::s]
        a = (W @ x.reshape(x.shape[0], h * w)) + dl["bias_q"].astype(np.int64)[:, None]
    v = rg.requant_exact(a, dl["mult_q31"].astype(np.int64), dl["shift_q31"].astype(np.int64), int(dl["c0"]))
    if add_p8 is not None:
        szp, sl, sM, ss, rzr, rl, rM, rs = (int(t) for t in dl["cmb"])
        res = chw(add_p8, h, w).reshape(-1, h * w) + 128
        v = np.clip(rg.qmul(v - szp, sl, sM, ss) + rg.qmul(res - rzr, rl, rM, rs), 0, 255)
    return (v - 128).reshape(-1, h, w), a


B1_FIXED = 16  # stage-1 shift of every record (R50C_B1): equal to the 2^16 split's shift, see decode_b16


def decode_b16(mult, shift, c0):
    """requant_q31.h constants of one 8-channel block with the stage-1 shift fixed at 16 (r18_c3_gen_data.decode_q31
    lets it follow the block). The micro-kernel then shifts by four values only -- 16 (twice), 0, a, B2 -- which is
    the number of shift registers of the core: the requantize loop of r50_c1_kernel.cc keeps them all loaded.
    The common shift is one bit shorter (a = min S - 2) so that p1 = 2^(16 - b1) fits 16 bits (b1 >= 2)."""
    S = shift.astype(np.int64) + 31 - 16
    a = int(S.min()) - 2
    assert a >= 0, "requant shift too small for the two-stage form with B1 = 16"
    b = S - a
    b1 = np.minimum(b, 14)
    b2 = b - b1
    B1, B2 = B1_FIXED, int(b2.max())
    ml = ((mult & 0xFFFF) ^ 0x8000) - 0x8000
    mh = (mult - ml) >> 16
    assert np.all(np.abs(mh) < 32768) and np.all(b1 >= 2)
    r1 = np.where(b2 >= 1, 0, np.int64(1) << (B1 - 1))
    r2 = np.where(b2 >= 1, np.int64(1) << max(B2 - 1, 0), 0) + ((np.int64(c0) - 128) << B2)
    return dict(ml=ml, mh=mh, p1=np.int64(1) << (B1 - b1), p2=np.int64(1) << (B2 - b2), r1=r1, r2=r2, a=a, B1=B1, B2=B2)


def staged_sat(a, k):
    """requant_q31_s8_32 in numpy WITH the int32 saturation of its two intermediate vectors (rg.staged has none)."""
    col = lambda v: v[:, None]
    sat = lambda v: np.clip(v, -(1 << 31), (1 << 31) - 1)
    q = sat((a * col(k["mh"]) + ((a * col(k["ml"])) >> 16)) >> k["a"])
    q2 = sat((q * col(k["p1"]) + col(k["r1"])) >> k["B1"])
    return np.clip((q2 * col(k["p2"]) + col(k["r2"])) >> k["B2"], -128, 127)


def records_b16(a, dl, co):
    """The B1 = 16 records of co planes, checked against the exact requantize on the layer's own accumulators and on
    random ones of 26 bits (the intermediate saturation is modelled; wider accumulators are not claimed)."""
    rng = np.random.default_rng(1)
    mult, shift, c0 = dl["mult_q31"].astype(np.int64), dl["shift_q31"].astype(np.int64), int(dl["c0"])
    recs, bad = [], 0
    for p in range(co):
        ch = slice(8 * p, 8 * p + 8)
        k = decode_b16(mult[ch], shift[ch], c0)
        test = np.concatenate([a[ch], rng.integers(-(1 << 25), 1 << 25, (8, 20000))], axis=1)
        bad += int((staged_sat(test, k) != rg.requant_exact(test, mult[ch], shift[ch], c0) - 128).sum())
        recs.append(rg.q31_record(k))
    assert bad == 0, f"decode_b16: {bad} values differ from the exact requantize"
    return recs


def add_consts(cmb):
    """The fused add on 16-bit lanes (r50_c1_kernel.cc R50C_ADD1): per operand y (the stored int8, value - 128) with
    x = y + c, c = 128 - zp, M = mh 2^16 + ml (ml signed 16 bit):
        Q = (x M 2^l + 2^(s-1)) >> s = (x mh + ((x ml + 2^(s-1-l)) >> 16)) >> (s - l - 16)
    as t = (K1 + y ml) >> 16 with K1 = 2^(s-1-l) + c ml, then Q = (KP + y mh + t) >> k with KP = c mh; the s side's
    KP also carries the - 128 of the stored sum. Returns the INST_ADD_* constants after proving, for all 256 x 256
    pairs of stored bytes, that the kernel's arithmetic (int16 results, acc32 sums) equals the q31 formula."""
    szp, sl, sM, ss, rzr, rl, rM, rs = (int(t) for t in cmb)
    y = np.arange(-128, 128, dtype=np.int64)
    out, q = {}, []
    for tag, zp, l, M, s, off in (("S", szp, sl, sM, ss, 128), ("R", rzr, rl, rM, rs, 0)):
        ml = ((M & 0xFFFF) ^ 0x8000) - 0x8000
        mh = (M - ml) >> 16
        k, c = s - l - 16, 128 - zp
        assert 0 <= k <= 31 and s - 1 - l >= 0 and -32768 <= mh <= 32767, "add constants outside the 16-bit form"
        k1, kp = (1 << (s - 1 - l)) + c * ml, c * mh - (off << k)
        a1 = k1 + y * ml
        t = a1 >> 16
        a2 = kp + y * mh + t
        for v in (k1, kp, a1, a2):
            assert np.all(np.abs(v) < (1 << 31)), "add: an accumulator leaves 32 bits"
        qv = a2 >> k
        assert np.all(np.abs(t) < 32768) and np.all(np.abs(qv) < 16384), "add: a 16-bit lane overflows"
        assert np.array_equal(qv, rg.qmul(y + 128 - zp, l, M, s) - off), "add: the 16-bit form differs from qmul"
        out.update({f"{tag}ML": ml, f"{tag}MH": mh, f"{tag}K1": k1, f"{tag}KP": kp, f"{tag}SH": k})
        q.append(qv)
    got = np.clip(q[0][:, None] + q[1][None, :], -128, 127)   # [v][res] stored bytes
    want = np.clip(rg.qmul(y[:, None] + 128 - szp, sl, sM, ss) + rg.qmul(y[None, :] + 128 - rzr, rl, rM, rs), 0, 255) - 128
    assert np.array_equal(got, want), "add: the 16-bit form differs from the q31 add"
    return out


def part_view(dl, h, k):
    cout = dl["weight"].shape[0]
    c0, c1_ = h * cout // k, (h + 1) * cout // k
    d = {n: dl[n] for n in dl.files}
    for n in ("weight", "bias_q", "mult_q31", "shift_q31"):
        d[n] = d[n][c0:c1_]
    for n in ("out_p8", "add_p8"):
        if n in d:
            d[n] = d[n][c0 // 8:c1_ // 8]
    return d


def weights(W, p):
    """inst_w [MESH][WCF]: per column its planes' packed weights [cb][k][n] in blocks of CBS input planes; WHOLD:
    [h][p][BLKB] once, else [g][h][p][BLKB] (NG copies). 3x3: a block is [tap][cbl][k][n]."""
    co, cb, nh, opc = p["CO"], p["CB"], p["NH"], p["OPC"]
    if p["K"] == 3:
        wp = np.asarray(W, np.int8).reshape(co, 8, cb, 8, 9).transpose(0, 4, 2, 3, 1)  # [plane][tap][cb][k][n]
        blk = wp.reshape(MESH, opc, 9, nh, (cb // nh) * 64).transpose(0, 3, 1, 2, 4).reshape(MESH, -1)
        return np.ascontiguousarray(blk if p["WHOLD"] else np.tile(blk, (1, p["NROW"] // p["RPP"])))
    wp = np.asarray(W, np.int8).reshape(co, 8, cb, 8).transpose(0, 2, 3, 1)          # [plane][cb][k][n]
    blk = wp.reshape(MESH, opc, nh, (cb // nh) * 64).transpose(0, 2, 1, 3).reshape(MESH, -1)
    return np.ascontiguousarray(blk if p["WHOLD"] else np.tile(blk, (1, p["NROW"] // p["RPP"])))


def params(dp, recs, opc):
    par = np.zeros((MESH, c1.psz(opc)), np.int8)
    bias = dp["bias_q"].astype(np.int64)
    for pm in range(MESH):
        ch = np.arange(pm * opc * 8, (pm + 1) * opc * 8)
        par[pm, 0:4 * len(ch)] = bias[ch].astype("<i4").view(np.int8)
        for q in range(opc):
            o = opc * 32 + q * c1.Q31_REC
            par[pm, o:o + c1.Q31_REC] = recs[pm * opc + q]
    return par


def defines(p, dp, n):
    pitch, xpitch = p["PITCH"], p["XPITCH"]
    plane = lambda img: img.shape[1] * pitch
    assert dp["in_p8"].shape[2] * 8 == xpitch and dp["out_p8"].shape[2] * 8 == pitch, "row pitch of the P8 images"
    ng = p["NROW"] // p["RPP"]
    cbs = p["CB"] // p["NH"]
    d = {"R50C_CB": p["CB"], "R50C_CO": p["CO"], "R50C_NR": p["NR"], "R50C_IPX": p["IPX"], "R50C_VR": p["VR"],
         "R50C_VW": p["VW"], "R50C_PITCH": pitch, "R50C_BASE": pitch + 8, "R50C_PLANE": dp["in_p8"].shape[1] * xpitch,
         "R50C_S": p["S"], "R50C_XPITCH": xpitch, "R50C_XROW": xpitch if p["K"] == 3 else p["S"] * xpitch,
         "R50C_XBASE": 0 if p["K"] == 3 else xpitch + 8, "R50C_K": p["K"],
         "R50C_XR": 2 * p["NR"] + 1 if p["K"] == 3 and p["S"] == 2 else p["NR"] + p["K"] - 1,
         "R50C_ZPLANE": plane(dp["out_p8"]), "R50C_RPP": p["RPP"], "R50C_NH": p["NH"], "R50C_ROWB": p["ROWB"],
         "R50C_WHOLD": p["WHOLD"], "R50C_ADD": int(dp["add"]),
         "R50C_WCF": p["OPC"] * p["NH"] * p["K"] ** 2 * cbs * 64 * (1 if p["WHOLD"] else ng), "RING_X": 2 if (ng * p["NH"] * p.get("XH", 1)) % 2 == 0 else 1,
         "R50C_B1": B1_FIXED, "R50C_WSTAT": int(p.get("WSTAT", 0)), "R50C_PP": int(p.get("PP", 1)),
         "R50C_XH": int(p.get("XH", 1)),
         "R50C_N": n if os.environ.get("R50C_NOCAP") else c1.group_cap(p, n)}  # R50C_NOCAP: probes of chunked groups
    if d["R50C_ADD"]:
        d.update({"R50C_APLANE": plane(dp["add_p8"]), "R50C_RSEG": p["RPP"] * pitch // p["NH"],
                  "R50C_RRS": MESH * ng * p["NH"]})
    return d


def images(dp, W, d, h, w):
    xs, refs, ass = [], [], []
    add, s = d["R50C_ADD"], d["R50C_S"]
    for i in range(d["R50C_N"]):
        idx = (np.arange(h) + 3 * i) % h
        xi = dp["in_p8"].copy()
        xidx = (np.arange(s * h) + 3 * i) % (s * h)
        xi[:, 1:s * h + 1] = dp["in_p8"][:, 1 + xidx]
        ai = None
        if add:
            ai = dp["add_p8"].copy()
            ai[:, 1:h + 1] = dp["add_p8"][:, 1 + idx]
            ass.append(ai)
        vi, _ = formula(xi, W, dp, h, w, ai, s)
        xs.append(xi)
        refs.append(to_p8(vi, dp["out_p8"], h, w))
    assert d["R50C_N"] < 2 or not np.array_equal(xs[0], xs[1]), "the test images are all the same"
    return xs, refs, ass


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    layer, h_, out_dir = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3]
    layers = sys.argv[4] if len(sys.argv) > 4 else os.environ.get("NET_NPZ_DIR", "")
    neg = os.environ.get("R50C_NEG", "")
    dl = np.load(os.path.join(layers, "layer%03d.npz" % layer))
    assert int(dl["layer_index"]) == layer and str(dl["kind"]) == "conv" and str(dl["rq"]) == "q31", "not a q31 conv layer"
    s = int(dl["s"])
    kk = int(dl["k"])
    assert (kk == 1 and s in (1, 2) and not (s == 2 and int(dl["add"]))) or (kk == 3 and s in (1, 2) and not int(dl["add"])), \
        "r50_c1 takes 1x1 convs, stride 1 or 2, and 3x3 convs, stride 1 or 2, without the add"
    cout, cin = dl["weight"].shape[:2]
    h, w = int(dl["out_chw"].shape[1]), int(dl["out_chw"].shape[2])
    p = c1.plan(cin, cout, h, w, int(dl["add"]), s, kk)
    assert p is not None, "no walk of r50_c1 fits this layer"
    k = p["parts"]
    assert 0 <= h_ < k, f"layer {layer} has the parts 0 .. {k - 1}"
    dp = part_view(dl, h_, k)
    assert dp["out_p8"].shape[1] >= p["NR"] + 2 and (s == 2 or dp["in_p8"].shape[1] >= p["NR"] + 2), "planes shorter than the run"
    assert not (kk == 3 and s == 2) or dp["in_p8"].shape[1] >= 2 * p["NR"] + 1, "3x3 stride 2: the input planes hold 2 NR + 1 rows"
    assert kk == 1 or int(dl["in_zp"]) == -128, "3x3: the border cells of the input image are the padding"
    # stride 2: the run's rows past the tensor (masked) are read past the last plane: they must lie in the image gap
    assert s == 1 or (2 * p["NR"] + 1) * p["XPITCH"] <= dp["in_p8"].shape[1] * p["XPITCH"] + 4096, "stride-2 rows past the gap"
    assert int(dl["out_zp"]) == -128 and int(dl["in_buf_z"]) == -128
    W = dp["weight"].astype(np.int64).reshape((cout // k, cin) + ((3, 3) if kk == 3 else ()))
    a0 = dp["add_p8"] if int(dl["add"]) else None
    v0, acc0 = formula(dp["in_p8"], W, dp, h, w, a0, s)
    mism = int((v0 != chw(dp["out_p8"], h, w)).sum())
    rg.check_decode(acc0, dp, p["CO"])  # the family's own decomposition still holds on this layer
    recs = records_b16(acc0, dp, p["CO"])
    print(f"r50_c1_gen_data: layer {layer} ({dl['name']}) part {h_} of {k}: {cin}->{cout // k} tensor {h}x{w} run "
          f"{p['NR']}x{p['W']} OPC={p['OPC']} RPP={p['RPP']} NH={p['NH']} ROWB={p['ROWB']} WHOLD={p['WHOLD']} "
          f"ADD={int(dl['add'])}; exact formula vs TVM's tensor: {mism} differ; two-stage constants vs exact: 0 differ")
    assert mism == 0
    d = defines(p, dp, int(os.environ.get("R50_N", "2")))
    xs, refs, ass = images(dp, W, d, h, w)
    wst = weights(W, p)
    assert wst.shape == (MESH, d["R50C_WCF"])
    par = params(dp, recs, p["OPC"])
    if neg == "part":
        o = part_view(dl, (h_ + 1) % k, k)
        _, acc_o = formula(o["in_p8"], o["weight"].astype(np.int64).reshape(W.shape), o, h, w, None, s)
        par = params(o, records_b16(acc_o, o, p["CO"]), p["OPC"])
    if neg == "wblk":
        wst[MESH - 1, -59] ^= 0x40
    if neg:
        print(f"r50_c1_gen_data: NEGATIVE CONTROL {neg}: this member must FAIL")
    tag = f"generated by r50_c1_gen_data.py for layer {layer} part {h_} of {k} from {os.path.basename(layers)}/layer{layer:03d}.npz"
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, "inst_data.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#include <stdint.h>\n")
        f.write(base.c_array("inst_w", "int8_t", wst))
        f.write(base.c_array("inst_xs", "int8_t", np.stack(xs)))
        f.write(base.c_array("inst_refs", "int8_t", np.stack(refs)))
        if ass:
            f.write(base.c_array("inst_as", "int8_t", np.stack(ass)))
    cmb = [int(t) for t in dl["cmb"]] if int(dl["add"]) else [0] * 8
    with open(os.path.join(out_dir, "inst_params.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#ifndef INST_PARAMS_H\n#define INST_PARAMS_H\n#include <stdint.h>\n")
        f.write(f"#define INST_LAYER {layer}\n#define INST_ZP_OUT ({int(dl['out_zp'])})\n")
        for n, v in (("CB", p["CB"]), ("CO", p["CO"]), ("NR", p["NR"]), ("IPX", p["IPX"]), ("VR", h), ("VW", w),
                     ("PART", h_), ("PARTS", k)):
            f.write(f"#define R50C_D_{n} {v}\n")
        for n, v in zip(("SZP", "SL", "SM", "SS", "RZR", "RL", "RM", "RS"), cmb):
            f.write(f"#define INST_CMB_{n} ({v})\n")
        if int(dl["add"]):
            for n, v in add_consts(cmb).items():
                f.write(f"#define INST_ADD_{n} ({v})\n")
        f.write(base.c_array("inst_p", "int8_t", par))
        if d["R50C_WSTAT"]:  # the held weights as a table of the kernel (no weight port)
            f.write(base.c_array("inst_wk", "int8_t", wst))
        f.write("#endif\n")
    open(os.path.join(out_dir, "defs.txt"), "w").write(" ".join(f"--define {n}={v}" for n, v in d.items()) + "\n")
    print(f"r50_c1_gen_data: wrote {out_dir}/inst_data.h, inst_params.h, defs.txt; {d['R50C_N']} images")


if __name__ == "__main__":
    main()
