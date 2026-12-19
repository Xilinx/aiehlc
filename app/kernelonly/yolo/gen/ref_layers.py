#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The layer files of yolo26m: a standalone exact integer reference of every engine layer, written as layerNNN.npz.

usage: ref_layers.py --net <engine net dir> --out <layer dir> [--layers A..B | A,B,C]

<engine net dir> is the output of yolo_engine.py (ye_net.json, ye_net.h, ye_gold.bin, qm.pkl); default $YE_NET, else
$AIEHLC_SCRATCH/ye_r2. <layer dir> gets layer000.npz .. layer122.npz (the generators' NET_NPZ_DIR; default
$NET_NPZ_DIR, else $AIEHLC_SCRATCH/g2/ref/layers) and ref_layers.json (the per-layer result). Needs numpy, torch
(the integer model yolo_quant.run_int is the reference) and a C compiler (cc, for the FNV-1a helper ref_fnv.c).

Every layer is computed by the numpy functions of this file from its input tensor and constants only, and compared
with (a) the integer model's tensor (0 differing values) and (b) the engine's golden hash ye_hash[layer][0] of
ye_net.h (FNV-1a 64 over the output region in the order eng/host.cc hashes it). A layer file is written only for an
exact layer; the exit status is 0 only when every layer is exact. ref_verify.py re-checks the files from their own
arrays, without the model.

A layer file holds: kind, name, act, layer_index, add; the input and output as (C, H, W) tensors (in_chw, out_chw)
and in the engine's P8 layout (in_p8, out_p8: [8-channel plane][H + 2][row pitch][8], zero-point borders) with their
buffer position (in_blk, in_wst, in_buf_z, out_blk, out_wst, out_buf_z), scales and zero points; for a conv /
depthwise layer weight, bias_B, mult_M, shift_S, shift_S1, silu_lut, has_act, groups, k, s; with a fused add the
addend (add_chw, add_p8) and add_Av / add_Aa / add_C / add_SH; for attention attn_*; the hashes out_fnv1a and
ye_hash_out. A part of an output-channel split (name "<conv>.partN") holds its own channels only.

The formula functions take numpy arrays and plain constants only (the formulas of yolo_quant.py run_int / conv_int /
attn_int, written out again); the driver below them is the only part that uses the model.

Conventions
-----------
int64 everywhere. rsr(t, s) = (t + 2^(s-1)) >> s  (arithmetic, round half up); s <= 0 is a left shift.
Tensors are (C, H, W). A conv uses zero point zx for its padding; pad = k // 2 on each side.

Formulas
--------
conv (groups G; depthwise: G = C):
    acc[o,h,w] = sum_{c in group, dy, dx} W[o, c', dy, dx] * xpad[c, h*s+dy, w*s+dx]
    a          = acc + B[o]                                      (B folds bias, -zx*sum W, zp/m)
    two-stage (S1 given):  t1 = clip(rsr(a, S1), -32768, 32767);  p = clip(rsr(t1 * M[o], S - S1), -128, 127)
    one-stage (no S1):     p  = clip(rsr(a * M[o], S), -128, 127)
    v = lut[p + 128]  (SiLU)   or   v = p  (no activation)
    fused residual add (addend a_t, raw values):
        out = clip(rsr(v * Av + a_t * Aa + C, SH), -128, 127)
pool (clipped window k, stride 1): out = max over the window clipped to the tensor (pad value -128 is neutral).
up   (2x nearest): out[c, 2h+i, 2w+j] = x[c, h, w].
attention (per head, q/k/v int8 slices of qkv; channel layout [q all heads][k all heads][v all heads]):
    S[i,j] = q_i . k_j,  dd = rowmax(S) - S,  idx = min(rsr(dd * Me, Se), 255)
    e = LUT_E[idx],  den = sum_j e,  num = sum_j e_j v_j,  r = 2^30 // den
    w = rsr(num * r, 30 - F),   out = clip(rsr(w * Mg, Sg + F), -128, 127),  F = 8
"""
import argparse
import ctypes
import json
import os
import pickle
import re
import subprocess
import sys
import tempfile
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ATT_F = 8
ATT_STEP = 1.0 / 32


def rsr(t, s):
    t = np.asarray(t, np.int64)
    s = int(s)
    if s <= 0:
        return t << (-s)
    return (t + (1 << (s - 1))) >> s


def clip8(t):
    return np.clip(t, -128, 127)


def silu_lut(sp, zp, sv, zv):
    """LUT over p = -128..127 (index p + 128): y = sp (p - zp); v = clip(round(silu(y) / sv) + zv)."""
    p = np.arange(-128, 128, dtype=np.float64)
    y = sp * (p - zp)
    y = y / (1.0 + np.exp(-y))
    return np.clip(np.round(y / sv) + zv, -128, 127).astype(np.int64)


def attn_lut_e():
    """LUT_E[i] = round(255 exp(-i * ATT_STEP)), i = 0..255."""
    return np.round(255 * np.exp(-np.arange(256) * ATT_STEP)).astype(np.int64)


# ---------------------------------------------------------------------------------------------------
def _conv_acc(x, W, k, s, zx, groups):
    """Exact int64 accumulator of a (grouped) conv with 'same' zero-point padding (pad = k // 2)."""
    x = np.asarray(x, np.int64)
    W = np.asarray(W, np.int64)
    Cin, H, Wd = x.shape
    Cout = W.shape[0]
    cg, og = Cin // groups, Cout // groups
    assert W.shape == (Cout, cg, k, k), (W.shape, (Cout, cg, k, k))
    p = k // 2
    xp = np.full((Cin, H + 2 * p, Wd + 2 * p), zx, np.int64)
    xp[:, p:p + H, p:p + Wd] = x
    Ho = (H + 2 * p - k) // s + 1
    Wo = (Wd + 2 * p - k) // s + 1
    xg = xp.reshape(groups, cg, H + 2 * p, Wd + 2 * p)
    Wg = W.reshape(groups, og, cg, k, k)
    acc = np.zeros((groups, og, Ho, Wo), np.int64)
    for dy in range(k):
        for dx in range(k):
            sl = np.ascontiguousarray(xg[:, :, dy:dy + s * Ho:s, dx:dx + s * Wo:s])  # (G, cg, Ho, Wo)
            acc += np.matmul(Wg[:, :, :, dy, dx], sl.reshape(groups, cg, Ho * Wo)).reshape(groups, og, Ho, Wo)
    return acc.reshape(Cout, Ho, Wo)


def _epilogue(acc, B, M, S, S1, lut, add):
    """Requantize (two-stage when S1 is given), SiLU LUT or identity, fused residual add."""
    B = np.asarray(B, np.int64)[:, None, None]
    M = np.asarray(M, np.int64)[:, None, None]
    a = acc + B
    if S1 is not None:
        t1 = np.clip(rsr(a, S1), -32768, 32767)
        p = clip8(rsr(t1 * M, int(S) - int(S1)))
    else:
        p = clip8(rsr(a * M, int(S)))
    v = np.asarray(lut, np.int64)[p + 128] if lut is not None else p
    if add is not None:
        at = np.asarray(add["a"], np.int64)
        v = clip8(rsr(v * int(add["Av"]) + at * int(add["Aa"]) + int(add["C"]), int(add["SH"])))
    return v


def conv_k1(x, W, B, M, S, S1, zx, lut=None, add=None):
    """1x1 conv, stride 1, groups 1. W (Cout, Cin). Returns int64 (Cout, H, W)."""
    W = np.asarray(W, np.int64)
    assert W.shape[2:] == (1, 1)
    return _epilogue(_conv_acc(x, W, 1, 1, zx, 1), B, M, S, S1, lut, add)


def conv_k3_s1(x, W, B, M, S, S1, zx, lut=None, add=None):
    """3x3 conv, stride 1, pad 1 (zx), groups 1. W (Cout, Cin, 3, 3)."""
    return _epilogue(_conv_acc(x, W, 3, 1, zx, 1), B, M, S, S1, lut, add)


def conv_k3_s2(x, W, B, M, S, S1, zx, lut=None, add=None):
    """3x3 conv, stride 2, pad 1 (zx), groups 1. Output (Cout, ceil-style (H+2-3)//2+1)."""
    return _epilogue(_conv_acc(x, W, 3, 2, zx, 1), B, M, S, S1, lut, add)


def depthwise_k3(x, W, B, M, S, S1, zx, s=1, lut=None, add=None):
    """Depthwise 3x3 (groups = C). W (C, 1, 3, 3), stride s in {1, 2}."""
    C = np.asarray(x).shape[0]
    return _epilogue(_conv_acc(x, W, 3, s, zx, C), B, M, S, S1, lut, add)


def upsample2x(x):
    """Nearest 2x in both spatial dims."""
    x = np.asarray(x, np.int64)
    return np.repeat(np.repeat(x, 2, axis=1), 2, axis=2)


def maxpool_clip(x, k):
    """Max over a k x k window, stride 1, pad k // 2 with the window clipped to the tensor.
    The pad value -128 is neutral because every value is >= -128."""
    x = np.asarray(x, np.int64)
    C, H, Wd = x.shape
    r = k // 2
    xp = np.full((C, H + 2 * r, Wd + 2 * r), -128, np.int64)
    xp[:, r:r + H, r:r + Wd] = x
    out = np.full((C, H, Wd), -128, np.int64)
    for dy in range(k):
        for dx in range(k):
            out = np.maximum(out, xp[:, dy:dy + H, dx:dx + Wd])
    return out


def attention(qkv, nh, kd, hd, Me, Se, lut_e, Mg, Sg):
    """Multi-head attention on int8 symmetric q/k/v (zero point 0). qkv (3*nh*kd... ) -> (nh*hd, H, W)."""
    qkv = np.asarray(qkv, np.int64)
    C, H, Wd = qkv.shape
    N = H * Wd
    x = qkv.reshape(C, N)
    lut_e = np.asarray(lut_e, np.int64)
    outs = []
    for h in range(nh):
        q = x[h * kd:(h + 1) * kd]
        k = x[nh * kd + h * kd:nh * kd + (h + 1) * kd]
        v = x[2 * nh * kd + h * hd:2 * nh * kd + (h + 1) * hd]
        Sm = q.T @ k  # (Nq, Nk) exact int64
        dd = Sm.max(1, keepdims=True) - Sm
        idx = np.minimum(rsr(dd * int(Me), int(Se)), 255)
        e = lut_e[idx]
        den = e.sum(1)
        num = e @ v.T
        r = (1 << 30) // den
        w = rsr(num * r[:, None], 30 - ATT_F)
        o = clip8(rsr(w * int(Mg), int(Sg) + ATT_F))
        outs.append(o.T)
    return np.concatenate(outs, 0).reshape(nh * hd, H, Wd)




# ===================================================================================================
# Driver (the only part that uses the model): inputs from the integer model, golden hashes from
# ye_net.h, comparison, and per-layer npz files for the exact layers.
# ===================================================================================================
_LIB = None


def fnv_lib():
    """The FNV-1a helper (ref_fnv.c), compiled into a temporary directory and loaded once."""
    global _LIB
    if _LIB is None:
        with tempfile.TemporaryDirectory(prefix="ref_fnv_") as tmp:
            so = os.path.join(tmp, "libref_fnv.so")
            subprocess.check_call([os.environ.get("CC", "cc"), "-O2", "-shared", "-fPIC", "-o", so,
                                   os.path.join(HERE, "ref_fnv.c")])
            _LIB = ctypes.CDLL(so)
        _LIB.fnv1a.restype = ctypes.c_uint64
        _LIB.fnv1a.argtypes = [ctypes.c_char_p, ctypes.c_size_t]
    return _LIB


def fnv1a(b):
    return int(fnv_lib().fnv1a(b, len(b)))


def p8_from_chw(t, cb, H, W, wst, z, lane_pad=None):
    """(C, H, W) -> engine P8 (CB, H+2, wst, 8): interior [1:H+1, 1:W+1], border z, lanes >= C = 0
    (or lane_pad for the padded lanes of the last block when given)."""
    t = np.asarray(t, np.int64)
    C = t.shape[0]
    pad = np.zeros((cb * 8, H, W), np.int64)
    pad[:C] = t
    out = np.full((cb, H + 2, wst, 8), z, np.int64)
    out[:, 1:H + 1, 1:W + 1, :] = pad.reshape(cb, 8, H, W).transpose(0, 2, 3, 1)
    if lane_pad is not None and C % 8:
        out[cb - 1, 1:H + 1, 1:W + 1, C % 8:] = lane_pad
    return out


def interior_bytes(p8, cb, H, W):
    """Engine hash region (eng/host.cc hash_region order): blocks, rows, px, lanes; int8 bytes."""
    return np.ascontiguousarray(p8[:cb, 1:H + 1, 1:W + 1, :]).astype(np.int8).tobytes()


def load_hashes(ye_dir):
    src = open(os.path.join(ye_dir, "ye_net.h")).read()
    blk = src[src.index("ye_hash[YE_NLAYERS][3]"):]
    blk = blk[: blk.index("};")]
    hv = [int(m, 16) for m in re.findall(r"0x([0-9a-fA-F]+)ULL", blk)]
    return np.array(hv, np.uint64).reshape(-1, 3)


class Model:
    """The engine net and the integer model of one engine net directory, with every tensor of the reference image."""

    def __init__(self, ye_dir):
        sys.path.insert(0, os.path.join(HERE, ".."))  # app/kernelonly/yolo: the modules qm.pkl was pickled from
        import torch
        import yolo_plan  # buffer placement: only to locate addends
        import yolo_quant as yq  # the integer model: the reference only

        self.net = json.load(open(os.path.join(ye_dir, "ye_net.json")))
        self.bufs = self.net["bufs"]
        self.hv = load_hashes(ye_dir)
        assert self.hv.shape[0] == len(self.net["layers"]) and not self.hv[:, 1:].any()
        gold = np.fromfile(os.path.join(ye_dir, "ye_gold.bin"), np.int8)
        ib0 = self.bufs[0]
        assert ib0["name"] == "img1" and ib0["gold_off"] == 0
        img8 = gold[: ib0["bytes"]].reshape(ib0["CB"], ib0["H"] + 2, ib0["wst"], 8)
        img_q = img8[0, 1:ib0["H"] + 1, 1:ib0["W"] + 1, :3].transpose(2, 0, 1).astype(np.int64).copy()
        with open(os.path.join(ye_dir, "qm.pkl"), "rb") as f:
            self.qm = pickle.load(f)
        g = self.qm.g
        self.prod = {op["out"]: op for op in g.ops}
        self.opmap = {}
        for op in g.ops:
            nm = op.get("name", op["out"])
            assert nm not in self.opmap, f"duplicate graph name {nm}"
            self.opmap[nm] = op
        self.place, _ = yolo_plan.assign_buffers(self.qm)
        self.bufd = {b["name"]: b for b in self.bufs}
        t0 = time.time()
        self.T = yq.run_int(self.qm, torch.from_numpy(img_q))
        print(f"integer model run_int: {time.time() - t0:.1f} s", flush=True)

    def tensor(self, t):
        v = self.T[t]
        return np.asarray(v.numpy() if hasattr(v, "numpy") else v, np.int64)


def layer_source(mdl, ye):
    """Where engine layer `ye` sits in the graph: dict(op, src, fin, c0, c1, addop, a_t).
    src / fin are the input / output tensor names, [c0, c1) the output channels of a split part, addop / a_t the
    fused add and its addend tensor (None without one)."""
    name, kind = ye["name"], ye["kind"]
    # output-channel split (yolo_plan.split_cout): "<base>.partN" computes channels [c0, c1) of <base>
    m_part = re.match(r"(.*)\.part(\d+)$", name)
    base = m_part.group(1) if m_part else name
    op = mdl.opmap[base]
    c0 = 0
    if m_part:
        pn = int(m_part.group(2))
        for L2 in mdl.net["layers"]:
            m2 = re.match(r"(.*)\.part(\d+)$", L2["name"])
            if m2 and m2.group(1) == base and int(m2.group(2)) < pn:
                c0 += L2["out_shape"][0]
    c1 = c0 + ye["out_shape"][0]
    addop = None
    a_t = None
    if kind == "pool":
        src = op["ins"][0]
        while mdl.prod.get(src, {}).get("op") == "maxpool":
            src = mdl.prod[src]["ins"][0]
        fin = op["out"]
    elif kind in ("conv", "dw"):
        assert op["op"] == "conv", (name, op["op"])
        src = op["ins"][0]
        if op["out"] in mdl.qm.fused:
            addop, a_t = mdl.qm.fused[op["out"]]
            fin = addop["out"]
        else:
            fin = op["out"]
    else:  # up, attn
        src = op["ins"][0]
        fin = op["out"]
    return dict(op=op, src=src, fin=fin, c0=c0, c1=c1, addop=addop, a_t=a_t)


def conv_layer(mdl, ye, s, x, zx):
    """A conv / depthwise layer from its constants: (output, constants of the layer file, lut_ok)."""
    qm, op, c0, c1 = mdl.qm, s["op"], s["c0"], s["c1"]
    consts = {}
    lut = None
    add = None
    d = qm.prep[op["out"]]
    k, st = op["k"], op["s"]
    W = np.asarray(d["wq"], np.int64)[c0:c1]
    B = np.asarray(d["B"], np.int64)[c0:c1]
    M = np.asarray(d["M"], np.int64)[c0:c1]
    S = int(d["S"])
    S1 = int(d["S1"]) if "S1" in d else None
    if op["act"] == "silu":
        sp, zp, sv, zv = float(d["sp"]), int(d["zp"]), float(d["sv"]), int(d["zv"])
        lut = silu_lut(sp, zp, sv, zv)
        lut_ok = np.array_equal(lut, np.asarray(d["lut"], np.int64))
        consts.update(act_scale_sp=sp, act_zp=zp)
    else:
        lut_ok = True
    if s["addop"] is not None:
        a_t = s["a_t"]
        av_ = mdl.tensor(a_t)[c0:c1]
        add = dict(a=av_, Av=int(d["Av"]), Aa=int(d["Aa"]), C=int(d["C"]), SH=int(d["SH"]))
        ap, ap_blk = mdl.place[a_t]
        ap_blk += c0 // 8
        add_buf = mdl.bufd.get(ap.name)
        add_wst, add_z = (add_buf["wst"], add_buf["z"]) if add_buf else (ap.wst, ap.z)
        consts.update(add_buf_z=add_z, add_blk=ap_blk, add_wst=add_wst, add_chw=av_,
                      add_Av=add["Av"], add_Aa=add["Aa"], add_C=add["C"], add_SH=add["SH"])
        consts["add_scale"], consts["add_zp"] = (float(qm.q[a_t][0]), int(qm.q[a_t][1]))
    if ye["kind"] == "dw":
        C = x.shape[0]
        assert op["groups"] == C and W.shape == (C, 1, k, k)
        mine = depthwise_k3(x, W, B, M, S, S1, zx, s=st, lut=lut, add=add)
    elif k == 1 and st == 1:
        mine = conv_k1(x, W, B, M, S, S1, zx, lut=lut, add=add)
    elif k == 3 and st == 1:
        mine = conv_k3_s1(x, W, B, M, S, S1, zx, lut=lut, add=add)
    elif k == 3 and st == 2:
        mine = conv_k3_s2(x, W, B, M, S, S1, zx, lut=lut, add=add)
    else:
        raise ValueError(f"no kernel for conv k{k} s{st}")
    consts.update(weight=W.astype(np.int8), bias_B=B.astype(np.int32), mult_M=M.astype(np.int16),
                  shift_S=np.int64(S), shift_S1=np.int64(S1 if S1 is not None else -1),
                  silu_lut=(lut if lut is not None else np.zeros(256, np.int64)).astype(np.int8),
                  has_act=np.int64(lut is not None), groups=np.int64(op["groups"]),
                  k=np.int64(k), s=np.int64(st))
    consts["lut_check"] = np.int64(lut_ok)
    return mine, consts, lut_ok


def other_layer(mdl, ye, s, x):
    """A pool / upsample / attention layer: (output, constants of the layer file, lut_ok)."""
    kind, op = ye["kind"], s["op"]
    consts = {}
    lut_ok = True
    if kind == "pool":
        mine = maxpool_clip(x, int(ye["k"]))
        consts.update(k=np.int64(ye["k"]), s=np.int64(1))
    elif kind == "up":
        mine = upsample2x(x)
        consts.update(k=np.int64(1), s=np.int64(1))
    elif kind == "attn":
        d = mdl.qm.prep[op["out"]]
        lut_ok = bool(np.array_equal(attn_lut_e(), np.asarray(d["lut_e"], np.int64)))
        mine = attention(x, op["heads"], op["kd"], op["hd"], d["Me"], d["Se"], d["lut_e"], d["Mg"], d["Sg"])
        consts.update(attn_heads=np.int64(op["heads"]), attn_kd=np.int64(op["kd"]), attn_hd=np.int64(op["hd"]),
                      attn_Me=np.int64(d["Me"]), attn_Se=np.int64(d["Se"]), attn_Mg=np.int64(d["Mg"]),
                      attn_Sg=np.int64(d["Sg"]), attn_lut_e=np.asarray(d["lut_e"], np.int64),
                      k=np.int64(0), s=np.int64(1))
    else:
        raise ValueError(kind)
    return mine, consts, lut_ok


def layer_file(mdl, i, ye, s, x, mine, p8o, consts, got, want):
    """The arrays of layerNNN.npz, in the order they are stored."""
    qm, op, src, fin = mdl.qm, s["op"], s["src"], s["fin"]
    ibuf, obuf = mdl.bufs[ye["in_buf"]], mdl.bufs[ye["out_buf"]]
    zx = int(qm.q[src][1])
    cbi = (x.shape[0] + 7) // 8
    Hi, Wi = x.shape[1], x.shape[2]
    save = dict(
        kind=np.array(ye["kind"]), name=np.array(ye["name"]), act=np.array(op.get("act") or ""),
        layer_index=np.int64(i), add=np.int64(int(s["addop"] is not None)),
        in_p8=p8_from_chw(x, cbi, Hi, Wi, ibuf["wst"], ibuf["z"]).astype(np.int8),
        in_buf_z=np.int64(zx), in_blk=np.int64(ye["in_blk"]), in_wst=np.int64(ibuf["wst"]),
        in_chw=x.astype(np.int8), in_scale=np.float64(qm.q[src][0]), in_zp=np.int64(zx),
        out_scale=np.float64(qm.q[fin][0]), out_zp=np.int64(qm.q[fin][1]),
        out_p8=p8o.astype(np.int8), out_blk=np.int64(ye["out_blk"]), out_wst=np.int64(obuf["wst"]),
        out_buf_z=np.int64(obuf["z"]), out_chw=mine.astype(np.int8),
        out_fnv1a=np.uint64(got), ye_hash_out=np.uint64(want),
    )
    save.update({kk: vv for kk, vv in consts.items() if kk != "add_chw"})
    if "add_chw" in consts:
        a = consts["add_chw"]
        save["add_p8"] = p8_from_chw(a, (a.shape[0] + 7) // 8, a.shape[1], a.shape[2],
                                     consts["add_wst"], consts["add_buf_z"]).astype(np.int8)
        save["add_chw"] = a.astype(np.int8)
    return save


def one_layer(mdl, i, out_dir):
    """Compute engine layer i, compare it with the integer model and the engine's golden hash, write its file when
    it is exact. Returns the result record."""
    qm = mdl.qm
    ye = mdl.net["layers"][i]
    name, kind = ye["name"], ye["kind"]
    s = layer_source(mdl, ye)
    op, src, fin, c0, c1 = s["op"], s["src"], s["fin"], s["c0"], s["c1"]
    x = mdl.tensor(src)
    ref = mdl.tensor(fin)[c0:c1]
    zx = int(qm.q[src][1])
    ibuf = mdl.bufs[ye["in_buf"]]
    obuf = mdl.bufs[ye["out_buf"]]
    assert ibuf["z"] == zx, (name, ibuf["z"], zx)
    pin, pin_blk = mdl.place[src]
    pout, pout_blk = mdl.place[fin]
    place_ok = (pin.name == ibuf["name"] and pin_blk == ye["in_blk"] and pout.name == obuf["name"]
                and pout_blk + c0 // 8 == ye["out_blk"])
    if kind in ("conv", "dw"):
        mine, consts, lut_ok = conv_layer(mdl, ye, s, x, zx)
    else:
        mine, consts, lut_ok = other_layer(mdl, ye, s, x)
    assert mine.shape == ref.shape, (name, mine.shape, ref.shape)
    nd = int(np.count_nonzero(mine != ref))

    # hash: the engine's output region (block, row, px, lane)
    C, Ho, Wo = mine.shape
    cbo = (C + 7) // 8
    lane_pad = None
    if kind == "conv" and op["act"] == "silu" and C % 8:
        lane_pad = int(qm.prep[op["out"]]["lut"][128])
    p8o = p8_from_chw(mine, cbo, Ho, Wo, obuf["wst"], obuf["z"], lane_pad)
    got = fnv1a(interior_bytes(p8o, cbo, Ho, Wo))
    want = int(mdl.hv[i, 0])
    hok = got == want

    add_flag = int(s["addop"] is not None)
    extra = "" if place_ok else " [PLACEMENT NOT AS ENGINE]"
    if not lut_ok:
        extra += " [LUT/CONST MISMATCH vs the model]"
    print(f"layer {i} {name} {kind} k{ye['k']} s{ye['s']} add={add_flag}: values {nd} differ, "
          f"hash {'PASS' if hok else 'FAIL'}{extra}", flush=True)
    exact = nd == 0 and hok
    if exact:
        arrays = layer_file(mdl, i, ye, s, x, mine, p8o, consts, got, want)
        np.savez(os.path.join(out_dir, f"layer{i:03d}.npz"), **arrays)
    return dict(i=i, name=name, kind=kind, k=int(ye["k"]), s=int(ye["s"]), add=add_flag,
                act=op.get("act") or "", groups=int(op.get("groups", 1)), ndiff=nd, hash_ok=bool(hok),
                place_ok=bool(place_ok), lut_ok=bool(lut_ok), exact=bool(exact), in_shape=list(x.shape),
                out_shape=list(mine.shape))


def layer_list(text, n):
    """"A..B" or "A,B,C" -> the layer indices; empty: all n layers."""
    if not text:
        return list(range(n))
    m = re.fullmatch(r"(\d+)\.\.(\d+)", text)
    if m:
        return list(range(int(m.group(1)), int(m.group(2)) + 1))
    return [int(v) for v in text.split(",")]


def main():
    scratch = os.environ.get("AIEHLC_SCRATCH", "/tmp")
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--net", default=os.environ.get("YE_NET") or scratch + "/ye_r2",
                    help="engine net directory, the output of yolo_engine.py (default $YE_NET, else "
                         "$AIEHLC_SCRATCH/ye_r2)")
    ap.add_argument("--out", default=os.environ.get("NET_NPZ_DIR") or scratch + "/g2/ref/layers",
                    help="directory of the layer files (default $NET_NPZ_DIR, else $AIEHLC_SCRATCH/g2/ref/layers)")
    ap.add_argument("--layers", default="", help="A..B or A,B,C: only these layers (default: all)")
    a = ap.parse_args()
    for f in ("ye_net.json", "ye_net.h", "ye_gold.bin", "qm.pkl"):
        if not os.path.exists(os.path.join(a.net, f)):
            sys.exit(f"ref_layers.py: no {f} in {a.net} (the output directory of yolo_engine.py)")
    fnv_lib()
    os.makedirs(a.out, exist_ok=True)
    mdl = Model(a.net)
    todo = layer_list(a.layers, len(mdl.net["layers"]))
    results = [one_layer(mdl, i, a.out) for i in todo]
    n_exact = sum(r["exact"] for r in results)
    with open(os.path.join(a.out, "ref_layers.json"), "w") as f:
        json.dump(results, f, indent=1)
    print(f"SUMMARY: {n_exact} of {len(results)} layers exact; layer files in {a.out}")
    return 0 if n_exact == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
