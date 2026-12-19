###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""int8 quantization of a yolo_graph.Graph and its integer reference model.

The integer reference (run_int) IS the engine's semantics: every formula below
is what the AIE kernel computes, bit for bit, so its outputs are the golden
the board is checked against. Torch float64 is used only as an exact integer
calculator (all conv sums < 2^53).

Tensors: int8 q, real = s * (q - z). Per-tensor (s, z) from calibration.
Tensors joined by concat / slice / maxpool / upsample share one (s, z) (a
union-find group) so those ops move bytes only. Tensors feeding attention
matmuls (qkv) are symmetric (z = 0).

conv (groups 1 or depthwise), weights per-output-channel symmetric int8:
    acc  = sum w * x  over the zero-point-padded input       (int32)
    p    = sat8((acc + B[co]) * M[co] + 2^(S-1) >> S)          M int16, S per layer
    two-stage (default, YQ_REQ16=0 turns it off): t = sat16((acc + B[co]) + 2^(S1-1) >> S1),
           p = sat8(t * M[co] + 2^(S-S1-1) >> (S-S1)); S1 per layer from the calibration
           images (32 x the largest |acc + B| fits int16, YQ_REQ16_MARGIN) -- an int16 x int16 multiply on the
           core instead of int32 x int16. One t LSB is M[co] * 2^(S1-S) output LSB (the "step" of a
           channel): the first rounding moves p by up to half a step. A layer whose per-channel weight
           scales are far apart (BN-folded weights with near-dead channels: HRNet) gets a step of
           hundreds of output LSB from that rule, so a layer with a step above YQ_REQ16_STEP (1) is
           re-planned (req16_replan): weight scales within 64x of the largest, and the smallest S1 with
           32767 steps >= 129 on every channel (a saturated t then gives a saturated p, no calibration
           range involved); its largest step is 0.5 output LSB at most
    v    = LUT[p + 128]  (silu)   or   v = p  (no activation)
    fused add (addend a):  out = sat8(v*Av + a*Aa + C + 2^(SH-1) >> SH)   Av, Aa int16
B folds the bias, -z_x * sum(w) and the pre-activation zero point.

attn (per head, q k v int8 symmetric slices of qkv):
    S = q . k (int32), d = rowmax(S) - S
    e = LUT_E[min(255, d * Me + 2^(Se-1) >> Se)]   uint8, LUT_E[i] = round(255 exp(-i/32))
    den = sum_j e,  num_c = sum_j e_j v_jc,  r = 2^30 // den
    w = num * r + 2^(29-F) >> (30-F)   (F = 8 fraction bits, fits int16)
    out = sat8(w * Mg + 2^(Sg+F-1) >> (Sg+F)),  z_out = 0
"""
import os

import numpy as np
import torch
import torch.nn.functional as F

ATT_F = 8
ATT_STEP = 1.0 / 32  # exp table index step (in units of the logit)


def sat8(t):
    return torch.clamp(t, -128, 127)


def rshift_round(t, s):
    """(t + 2^(s-1)) >> s on int64 (floor shift = arithmetic shift): AIE srs, rounding positive_inf."""
    if s <= 0:
        return t << (-s)
    return (t + (1 << (s - 1))) >> s


def mult_shift(m, bits=15, smax=48):
    """Real multipliers m (array) -> int16 M (|M| < 2^bits) and one shift S with M/2^S ~ m."""
    m = np.asarray(m, np.float64)
    mx = np.abs(m).max()
    S = int(np.floor(np.log2((2**bits - 1) / mx))) if mx > 0 else 0
    S = min(S, smax)
    M = np.round(m * 2.0**S).astype(np.int64)
    assert np.abs(M).max() < 2**bits, (mx, S)
    return M, S


class UF:
    def __init__(self):
        self.p = {}

    def find(self, a):
        self.p.setdefault(a, a)
        while self.p[a] != a:
            self.p[a] = self.p[self.p[a]]
            a = self.p[a]
        return a

    def union(self, a, b):
        self.p[self.find(a)] = self.find(b)


ACT = "silu"  # "hswish": the activation as an integer HardSwish (no 256-entry gather on the core)


def hswish_int(p, sp, zp, sv, zv):
    """HardSwish y * clamp(y + 3, 0, 6) / 6 of y = sp (p - zp), exactly as int16 vector ops
    compute it: t = p - zp; g = clamp(t + c3, 0, c6); v = sat8(rsr(t g M, S) + zv) with
    c3 = round(3 / sp), c6 = round(6 / sp), M 2^-S ~ sp^2 / (6 sv). Returned as the
    256-entry table over p = -128..127 (the same function the core would compute)."""
    p = np.asarray(p, np.int64)
    t = p - int(zp)
    c3, c6 = int(round(3 / sp)), int(round(6 / sp))
    g = np.clip(t + c3, 0, c6)
    M, S = mult_shift(sp * sp / (6 * sv))
    return np.clip(rshift_round(t * g * int(M), int(S)) + int(zv), -128, 127).astype(np.int64)


def qsilu_int(p, sp, zp, sv, zv, F=16):
    """SiLU with a quadratic sigmoid, y * clamp(1/2 + y/4 - y|y|/32, 0, 1) of y = sp (p - zp)
    (exact at 0, saturating at |y| = 4, |err| ~0.02), as integer vector ops: t = p - zp;
    tc = clamp(t, -c4, c4), c4 = round(4 / sp); num = clamp(16 2^F + A tc - B tc|tc|, 0, 32 2^F) with A = round(8 sp 2^F), B = round(sp^2 2^F);
    v = sat8(rsr(t num M, S) + zv), M 2^-S ~ sp / (32 2^F sv)."""
    p = np.asarray(p, np.int64)
    t = p - int(zp)
    A, B = int(round(8 * sp * 2**F)), int(round(sp * sp * 2**F))
    c4 = int(round(4 / sp))
    tc = np.clip(t, -c4, c4)  # the quadratic turns back past |y| = 4: clamp its input, not its output
    num = np.clip(16 * 2**F + A * tc - B * tc * np.abs(tc), 0, 32 * 2**F)
    M, S = mult_shift(sp / (32 * 2**F * sv))
    return np.clip(rshift_round(t * num * int(M), int(S)) + int(zv), -128, 127).astype(np.int64)


def qsilu_consts(sp, zp, sv, zv):
    """Integer constants of the on-core qsilu (see qsilu_core): every intermediate fits the
    int16 / int32 vector lanes it lives in."""
    F = int(min(16, np.floor(np.log2(32767 / (8 * sp)))))  # A = 8 sp 2^F < 2^15
    A, B4 = int(round(8 * sp * 2**F)), int(round(4 * sp * sp * 2**F))
    c4 = int(min(round(4 / sp), 255))
    nmax = 32 * 2**F
    # v = t num sp / (32 2^F sv): num * M2 >> s2 = n2 (int16), then t n2 >> S3
    m = sp / (32 * 2**F * sv)
    S3 = 15
    m2 = m * 2**S3  # n2 = num m2 must fit int16 for num <= nmax
    M2, s2 = mult_shift(m2 * 2.0**0)  # M2 2^-s2 ~ m2
    while nmax * int(M2) / 2.0**int(s2) >= 32767:  # keep n2 in int16: give S3 fewer bits
        S3 -= 1
        M2, s2 = mult_shift(m * 2**S3)
    return dict(zp=int(zp), zv=int(zv), F=F, A=A, B4=B4, c4=c4, base=16 * 2**F, nmax=nmax, M2=int(M2), s2=int(s2),
                S3=S3)


def qsilu_core(p, k):
    """The on-core qsilu, step for step (int16 lanes unless noted; rsr = round-half-up shift):
    t = p - zp; tc = clamp(t, -c4, c4); q = rsr(tc |tc|, 2); num = clamp(base + A tc - B4 q,
    0, nmax) (int32); n2 = rsr(num M2, s2) (int16); v = sat8(rsr(t n2 + (zv << S3), S3))."""
    p = np.asarray(p, np.int64)
    t = p - k["zp"]
    tc = np.clip(t, -k["c4"], k["c4"])
    q = rshift_round(tc * np.abs(tc), 2)
    num = np.clip(k["base"] + k["A"] * tc - k["B4"] * q, 0, k["nmax"])
    n2 = rshift_round(num * k["M2"], k["s2"])
    assert np.abs(n2).max() < 32768 and np.abs(t).max() < 32768
    return np.clip(rshift_round(t * n2 + (k["zv"] << k["S3"]), k["S3"]), -128, 127).astype(np.int64)


def qsilu3_consts(sp, zp, sv, zv):
    """qsilu with every vector lane int16: the output scale K = (sp / sv) 2^S3 is folded into
    the sigmoid polynomial, n = K s(y) comes straight out of the accumulator as int16."""
    S3 = int(min(15, np.floor(np.log2(32767 * sv / sp))))
    K = int(round(sp / sv * 2**S3))
    a, b = K * sp / 4, K * sp * sp / 8  # n = K/2 + a tc - b q, q = tc |tc| / 4
    sh = int(np.floor(np.log2(32767 / max(a, b))))
    return dict(zp=int(zp), zv=int(zv), c4=int(min(round(4 / sp), 255)), S3=S3, K=K, sh=sh,
                A=int(round(a * 2**sh)), B=int(round(b * 2**sh)), base=int(round(K / 2 * 2**sh)))


def qsilu3_core(p, k):
    """t = p - zp; tc = clamp(t, -c4, c4); q = rsr(tc |tc|, 2); n = clamp(rsr(base + A tc - B q, sh),
    0, K) (int16); v = sat8(rsr(t n + (zv << S3), S3))."""
    p = np.asarray(p, np.int64)
    t = p - k["zp"]
    tc = np.clip(t, -k["c4"], k["c4"])
    q = rshift_round(tc * np.abs(tc), 2)
    n = np.clip(np.clip(rshift_round(k["base"] + k["A"] * tc - k["B"] * q, k["sh"]), -32768, 32767), 0, k["K"])
    return np.clip(rshift_round(t * n + (k["zv"] << k["S3"]), k["S3"]), -128, 127).astype(np.int64)


CALIB_MODE = "minmax"  # "avgminmax": each tensor's range = the per-image extremes averaged (outliers count once)


def calibrate(g, imgs, run_float, mode=None):
    """Per tensor min/max, and per conv the pre-activation min/max, over the images.
    mode "minmax": the global extremes; "avgminmax": the mean of each image's extremes (a ReLU
    output's minimum is 0 in every image, so it stays exactly 0 -- the zero-point ReLU holds)."""
    mode = mode or CALIB_MODE
    lo, hi, plo, phi = {}, {}, {}, {}

    def upd(dl, dh, k, t):
        a, b = float(t.min()), float(t.max())
        dl.setdefault(k, []).append(a)
        dh.setdefault(k, []).append(b)

    for img in imgs:

        def hook(op, T):
            upd(lo, hi, op["out"], T[op["out"]])
            if op["op"] == "conv":
                x = T[op["ins"][0]]
                pre = F.conv2d(x, torch.from_numpy(op["w"]), torch.from_numpy(op["b"]), op["s"], op["k"] // 2, 1, op["groups"])
                upd(plo, phi, op["out"], pre)

        T = run_float(g, img, hook)
        upd(lo, hi, g.inputs[0], T[g.inputs[0]])
    red_lo, red_hi = (min, max) if mode == "minmax" else (lambda v: float(np.mean(v)),) * 2
    return ({k: red_lo(v) for k, v in lo.items()}, {k: red_hi(v) for k, v in hi.items()},
            {k: red_lo(v) for k, v in plo.items()}, {k: red_hi(v) for k, v in phi.items()})


def qparams(lo, hi, sym=False):
    lo, hi = min(lo, 0.0), max(hi, 0.0)
    if sym:
        s = max(abs(lo), abs(hi)) / 127.0
        return (s if s > 0 else 1.0), 0
    s = (hi - lo) / 255.0
    s = s if s > 0 else 1.0
    z = int(np.round(-128 - lo / s))
    return s, int(np.clip(z, -128, 127))


def fuse_adds(g):
    """Mark each add as fused into the conv producing one operand (the residual
    branch end); returns {conv_out: (add_op, addend)}, add outputs then alias."""
    prod = {op["out"]: op for op in g.ops}
    uses = {}
    for op in g.ops:
        for i in op["ins"]:
            uses[i] = uses.get(i, 0) + 1
    pos = {id(op): i for i, op in enumerate(g.ops)}
    fused = {}
    for op in g.ops:
        if op["op"] != "add":
            continue
        a, b = op["ins"]
        # the operand that is a conv output used only by this add, produced last
        cand = [t for t in (b, a) if prod.get(t, {}).get("op") == "conv" and uses[t] == 1]
        assert cand, f"add {op['out']} has no fusable conv operand"
        c = max(cand, key=lambda t: pos[id(prod[t])])  # (not list.index: it compares the ops' weight arrays)
        other = a if c == b else b
        fused[c] = (op, other)
        op["fused_into"] = c
    return fused


class QModel:
    def __init__(self, g, calib, sym_tensors=()):
        lo, hi, plo, phi = calib
        self.g = g
        self.fused = fuse_adds(g)
        uf = UF()
        for op in g.ops:
            if op["op"] in ("slice", "maxpool", "upsample"):
                uf.union(op["out"], op["ins"][0])
            elif op["op"] == "concat":
                for i in op["ins"]:
                    uf.union(op["out"], i)
        self.uf = uf
        groups = {}
        for t in g.shapes:
            r = uf.find(t)
            groups.setdefault(r, []).append(t)
        sym = set()
        for op in g.ops:
            if op["op"] == "attn":
                sym.add(uf.find(op["ins"][0]))
                sym.add(uf.find(op["out"]))
        self.q = {}
        for r, ts in groups.items():
            l = min(lo[t] for t in ts if t in lo)
            h = max(hi[t] for t in ts if t in hi)
            sp = qparams(l, h, sym=r in sym)
            for t in ts:
                self.q[t] = sp
        self.prep = {}
        for op in g.ops:
            if op["op"] == "conv":
                self.prep[op["out"]] = self._prep_conv(op, plo[op["out"]], phi[op["out"]])
            elif op["op"] == "attn":
                self.prep[op["out"]] = self._prep_attn(op)

    def _prep_conv(self, op, plo, phi, spread=4096):
        sx, zx = self.q[op["ins"][0]]
        w = op["w"]
        co = w.shape[0]
        sw = np.abs(w.reshape(co, -1)).max(1) / 127.0
        # floor near-dead channels (BN-folded weights ~0, bias not): their
        # weights quantize to ~0 and the bias -- kept within int32 -- carries them
        # (spread: the largest ratio between two channels' scales; req16_replan narrows it)
        sw = np.maximum(sw, max(sw.max(), 1e-12) / spread)
        sw = np.maximum(sw, np.abs(op["b"]) / (sx * 2.0**28))
        out = op["out"]
        sv, zv = self.q[out]  # fused: the conv's own value v (pre-add) keeps its own domain
        if op["act"] == "silu":
            sp, zp = qparams(plo, phi)
        else:
            sp, zp = sv, zv
        # B carries zp / m with m = sx sw / sp: a near-dead channel (tiny sw) would push it past
        # int32 (HRNet's BN-folded weights) -- floor sw so |zp / m| < 2^29
        sw = np.maximum(sw, abs(zp) * sp / (sx * 2.0**29))
        if POW2:  # experiment: one weight scale per layer with sx * sw / sp = 2^k (requant = a shift)
            k = np.ceil(np.log2(sx * sw.max() / sp))
            sw = np.full_like(sw, 2.0**k * sp / sx)
        wq = np.clip(np.round(w / sw[:, None, None, None]), -127, 127).astype(np.int64)
        m = sx * sw / sp
        M, S = mult_shift(m)
        # B: bias + -zx * sum(w) + zp / m   (so p = round((acc + B) * m))
        B = np.round(op["b"] / (sx * sw)) - zx * wq.reshape(co, -1).sum(1) + np.round(zp / m)
        B = B.astype(np.int64)
        assert np.abs(B).max() < 2**31
        d = dict(wq=wq, B=B, M=M, S=S, sp=sp, zp=zp, sv=sv, zv=zv)
        if op["act"] == "silu":
            p = np.arange(-128, 128)
            if ACT == "hswish":
                d["lut"] = hswish_int(p, sp, zp, sv, zv)
            elif ACT == "qsilu":
                d["lut"] = qsilu_int(p, sp, zp, sv, zv)
            elif ACT == "qsilu2":
                d["lut"] = qsilu_core(p, qsilu_consts(sp, zp, sv, zv))
            elif ACT == "qsilu3":
                d["lut"] = qsilu3_core(p, qsilu3_consts(sp, zp, sv, zv))
            else:
                y = sp * (p - zp)
                y = y / (1 + np.exp(-y))
                d["lut"] = np.clip(np.round(y / sv) + zv, -128, 127).astype(np.int64)
        if out in self.fused:
            addop, a = self.fused[out]
            so, zo = self.q[addop["out"]]
            sa, za = self.q[a]
            (Av, Aa), SH = mult_shift([sv / so, sa / so])
            C = int(np.round((zo - zv * sv / so - za * sa / so) * 2.0**SH))
            d.update(add=a, Av=int(Av), Aa=int(Aa), C=C, SH=SH, final=addop["out"])
        return d

    def _prep_attn(self, op):
        sq, zq = self.q[op["ins"][0]]
        so, zo = self.q[op["out"]]
        assert zq == 0 and zo == 0
        (Me,), Se = mult_shift([sq * sq * op["scale"] / ATT_STEP])
        lut_e = np.round(255 * np.exp(-np.arange(256) * ATT_STEP)).astype(np.int64)
        (Mg,), Sg = mult_shift([sq / so])
        return dict(Me=int(Me), Se=Se, lut_e=lut_e, Mg=int(Mg), Sg=Sg)


REQ16 = os.environ.get("YQ_REQ16", "1") != "0"
REQ16_MARGIN = int(os.environ.get("YQ_REQ16_MARGIN", "32"))
# a layer whose largest step (output LSB per LSB of the first stage) exceeds this is re-planned; 0: never
REQ16_STEP = float(os.environ.get("YQ_REQ16_STEP", "1"))
REQ16_SPREAD = 64  # channel weight scales of a re-planned layer: within this factor of the largest
# YQ_POW2=1 (experiment, default off): per-layer power-of-two weight scale, so the per-channel
# requant multiply becomes one shift -- for measuring the accuracy cost (yolo_eval.py)
POW2 = os.environ.get("YQ_POW2", "0") != "0"  # headroom over the calibration max (coco128 x32: mAP50-95 -0.1 pt)
_AMAX = None  # conv out -> largest |acc + B| seen (set_req16's recording run)


def req16_step(d):
    """The largest first-stage step of a conv layer: output LSB per LSB of t (0 without S1)."""
    return float(np.abs(d["M"]).max()) * 2.0 ** (d["S1"] - int(d["S"])) if "S1" in d else 0.0


def req16_exact_s1(d):
    """The smallest S1 >= 0 with 32767 steps >= 129 output LSB on every channel with M != 0: sat16 of the
    first stage then implies sat8 of the second, whatever |acc + B| is."""
    m = np.abs(d["M"])
    mmin = int(m[m > 0].min()) if (m > 0).any() else 1
    s1 = 0
    while mmin * 32767 < 129 << (int(d["S"]) - s1) and s1 < int(d["S"]):
        s1 += 1
    return s1


def req16_replan(qm, calib):
    """Layers whose calibration-range S1 gives a step above REQ16_STEP: prepared again with the channel
    scales within REQ16_SPREAD of the largest, S1 from req16_exact_s1. Returns [(out, old step, new step)]."""
    _, _, plo, phi = calib
    done = []
    for op in qm.g.ops:
        out = op["out"]
        if op["op"] != "conv" or req16_step(qm.prep[out]) <= REQ16_STEP:
            continue
        old = req16_step(qm.prep[out])
        d = qm._prep_conv(op, plo[out], phi[out], spread=REQ16_SPREAD)
        d["S1"] = req16_exact_s1(d)
        qm.prep[out] = d
        done.append((out, old, req16_step(d)))
    return done


def set_req16(qm, imgs, calib=None):
    """Per conv layer S1: the smallest shift with REQ16_MARGIN x max |acc + B| over imgs inside int16;
    with calib (calibrate()'s result) the layers that rule makes coarse are re-planned (req16_replan)."""
    global _AMAX
    _AMAX = {}
    try:
        for img in imgs:
            run_int(qm, quant_input(qm, img))
    finally:
        amax, _AMAX = _AMAX, None
    for out, a in amax.items():
        d = qm.prep[out]
        s1 = 0
        while (REQ16_MARGIN * a) >> s1 > 32767:
            s1 += 1
        d["S1"] = min(s1, int(d["S"]))
    if calib is not None and REQ16_STEP > 0:
        done = req16_replan(qm, calib)
        if done:
            print(f"two-stage requantize: {len(done)} of {len(amax)} conv layers re-planned (step > {REQ16_STEP:g} "
                  f"output LSB, largest {max(o for _, o, _ in done):.1f} -> {max(n for _, _, n in done):.3f}; "
                  "YQ_REQ16_STEP=0 keeps the calibration-range S1)")


def build_qmodel(g, imgs, run_float):
    calib = calibrate(g, imgs, run_float)
    qm = QModel(g, calib)
    if REQ16:
        set_req16(qm, imgs, calib)
    return qm


def quant_check(qm, img, run_float):
    """Integer model against the float graph on one image: per graph output the correlation of the
    dequantized integer tensor with the float one. Returns (smallest correlation, its tensor, all)."""
    g = qm.g
    Fl = run_float(g, img)
    Ti = run_int(qm, quant_input(qm, img))
    corr = {}
    for t in g.outputs:
        s, z = qm.q[t]
        f, q = np.asarray(Fl[t], np.float64).reshape(-1), (Ti[t].numpy().reshape(-1) - z) * s
        corr[t] = float(np.corrcoef(f, q)[0, 1]) if f.std() > 0 and q.std() > 0 else 0.0
    worst = min(corr, key=corr.get)
    return corr[worst], worst, corr


# ---- integer reference -------------------------------------------------------


def quant_input(qm, img):
    s, z = qm.q[qm.g.inputs[0]]
    return torch.clamp(torch.round(torch.from_numpy(np.asarray(img)) / s) + z, -128, 127).to(torch.int64)


def run_int(qm, img_q, hook=None):
    """img_q: int64 (3, H, W). Returns dict tensor -> int64 (C, H, W) (fused add
    outputs are the conv's final output; the conv's pre-add v is not kept)."""
    g = qm.g
    T = {g.inputs[0]: img_q}
    for op in g.ops:
        o = op["op"]
        if o == "add":
            T[op["out"]] = T[op["fused_into"]]
            continue
        xs = [T[i] for i in op["ins"]]
        if o == "conv":
            T[op["out"]] = conv_int(qm, op, xs[0], T)
        elif o == "slice":
            T[op["out"]] = xs[0][op["c0"] : op["c1"]]
        elif o == "concat":
            T[op["out"]] = torch.cat(xs, 0)
        elif o == "maxpool":
            T[op["out"]] = F.max_pool2d(xs[0][None].double(), 5, 1, 2)[0].to(torch.int64)
        elif o == "upsample":
            T[op["out"]] = xs[0].repeat_interleave(2, 1).repeat_interleave(2, 2)
        elif o == "attn":
            T[op["out"]] = attn_int(qm, op, xs[0])
        if hook:
            hook(op, T)
    return T


def conv_int(qm, op, x, T):
    d = qm.prep[op["out"]]
    zx = qm.q[op["ins"][0]][1]
    k = op["k"]
    xp = F.pad(x[None].double(), (k // 2,) * 4, value=float(zx))
    acc = F.conv2d(xp, torch.from_numpy(d["wq"]).double(), None, op["s"], 0, 1, op["groups"])[0].to(torch.int64)
    B = torch.from_numpy(d["B"])[:, None, None]
    M = torch.from_numpy(d["M"])[:, None, None]
    if _AMAX is not None:
        _AMAX[op["out"]] = max(_AMAX.get(op["out"], 0), int((acc + B).abs().max()))
    if "S1" in d:
        t = torch.clamp(rshift_round(acc + B, d["S1"]), -32768, 32767)
        p = sat8(rshift_round(t * M, d["S"] - d["S1"]))
    else:
        p = sat8(rshift_round((acc + B) * M, d["S"]))
    v = torch.from_numpy(d["lut"])[p + 128] if op["act"] == "silu" else p
    if "add" in d:
        a = T[d["add"]]
        v = sat8(rshift_round(v * d["Av"] + a * d["Aa"] + d["C"], d["SH"]))
    return v


def attn_int(qm, op, qkv):
    d = qm.prep[op["out"]]
    nh, kd, hd = op["heads"], op["kd"], op["hd"]
    C, H, W = qkv.shape
    N = H * W
    x = qkv.reshape(C, N)  # [q all heads][k all heads][v all heads] (yolo_graph permutes qkv)
    outs = []
    for h in range(nh):
        q = x[h * kd : (h + 1) * kd]
        k = x[nh * kd + h * kd : nh * kd + (h + 1) * kd]
        v = x[2 * nh * kd + h * hd : 2 * nh * kd + (h + 1) * hd]
        S = (q.T.double() @ k.double()).to(torch.int64)  # [Nq, Nk]
        dd = S.max(1, keepdim=True).values - S
        idx = torch.clamp(rshift_round(dd * d["Me"], d["Se"]), max=255)
        e = torch.from_numpy(d["lut_e"])[idx]  # [Nq, Nk]
        den = e.sum(1)  # [Nq]
        num = (e.double() @ v.T.double()).to(torch.int64)  # [Nq, hd]
        r = (1 << 30) // den
        w = rshift_round(num * r[:, None], 30 - ATT_F)
        o = sat8(rshift_round(w * d["Mg"], d["Sg"] + ATT_F))
        outs.append(o.T)  # [hd, N]
    return torch.cat(outs, 0).reshape(nh * hd, H, W)


def dequant(qm, t, name):
    s, z = qm.q[name]
    return (t.double() - z) * s
