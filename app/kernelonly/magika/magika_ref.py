#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Host reference for the magika standard_v3_3 port (magika_conv.cc).

Subcommands (run with `python3 -I`):
  gather   pick a test set and a disjoint calibration set of real files (read-only)
  check    fp32 numpy reference vs onnxruntime (and vs the magika package on a few files)
  quant    calibrate the int8 activation scale on the calibration set, emulate the
           int8 conv path on the test set, report top-1 agreement with fp32
  export   write magika_data.h (test-set features + model parameters) for the board app
  agree    compare the board's labels (parsed from its log) with the fp32 / int8 references

The model (graph read from model.onnx):
  bytes[2048] -> one-hot(257) x Emb[257,64] + b -> GELU(tanh) -> reshape (512 pos, 256 ch)
  -> LayerNorm over the 512 POSITIONS per channel (gamma/beta per position, eps 1e-6,
     var = E[x^2] - E[x]^2 clamped at 0)
  -> Conv1D k=5, 256 -> 512 ch, 508 outputs -> + b -> GELU(tanh) -> max over the 508 positions
  -> LayerNorm over the 512 features -> Dense 512 -> 214 -> softmax.

int8 path (what the AIE computes): x_q = clamp(round(x / sx), -127, 127) (one activation
scale sx for the whole tensor, calibrated), W_q[o] = round(W[o] / sw[o]) with a per-output-
channel scale sw[o] = max|W[o]| / 127, acc[p, o] = sum x_q * W_q (int32). The AIE returns,
per file and channel, max_p acc and min_p acc. Because GELU(tanh) is quasi-convex
(decreasing then increasing) and acc -> acc * sx * sw[o] + b[o] is increasing,
  max_p GELU(z_p) = max(GELU(z(max acc)), GELU(z(min acc)))   exactly,
so bias + GELU + max-pool reduce to the per-channel max / min of the int32 accumulator.
"""
import argparse
import json
import os
import random
import re
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
MODEL_DIR = os.environ.get("MAGIKA_MODEL_DIR", os.path.join(os.path.dirname(os.path.abspath(__file__)), "model"))
WORK = os.environ.get("MAGIKA_WORK", os.path.join(MODEL_DIR, "work"))
# an aiehlc checkout: a source of C / C++ / Markdown / Makefile calibration files (magika_ref.py gather)
AIEHLC = os.environ.get("AIEHLC_DIR") or os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../.."))

BEG, END, BLOCK, PAD = 1024, 1024, 4096, 256
NPOS, NCH, NOUT, KT, NVALID = 512, 256, 512, 5, 508


# ----------------------------------------------------------------------------
# features: magika's _extract_features_from_seekable (v0.6.3), standard_v3_3 config
# ----------------------------------------------------------------------------
def features(path):
    size = os.path.getsize(path)
    n = min(BLOCK, size)
    with open(path, "rb") as f:
        beg = f.read(n)
        f.seek(size - n)
        end = f.read(n)
    beg = beg.lstrip()[:BEG]
    end = end.rstrip()
    end = end[len(end) - END:] if len(end) > END else end
    b = list(beg) + [PAD] * (BEG - len(beg))
    e = [PAD] * (END - len(end)) + list(end)
    return np.array(b + e, dtype=np.int32)


# ----------------------------------------------------------------------------
# model parameters from the ONNX graph
# ----------------------------------------------------------------------------
def load_params():
    import onnx
    from onnx import numpy_helper
    m = onnx.load(os.path.join(MODEL_DIR, "model.onnx"))
    I = {i.name: numpy_helper.to_array(i) for i in m.graph.initializer}
    pre = "jax2tf_get_logits_/pjit_get_logits_/MagikaV2/"
    P = dict(
        emb=I["jax2tf_get_logits_/Const:0"].astype(np.float32),                        # (257, 64)
        emb_b=I[pre + "Dense_0/Reshape:0"].reshape(64).astype(np.float32),
        ln0_g=I[pre + "LayerNorm_0/Reshape_2:0"].reshape(512).astype(np.float32),     # per position
        ln0_b=I[pre + "LayerNorm_0/Reshape_3:0"].reshape(512).astype(np.float32),
        conv_w=I[pre + "Conv_0/transpose_3:0"].reshape(512, 256, 5).astype(np.float32),  # (o, c, t)
        conv_b=I["const_fold_opt__209"].reshape(512).astype(np.float32),
        ln1_g=I[pre + "LayerNorm_1/Reshape_2:0"].reshape(512).astype(np.float32),
        ln1_b=I[pre + "LayerNorm_1/Reshape_3:0"].reshape(512).astype(np.float32),
        dense_w=I["jax2tf_get_logits_/Const_24:0"].astype(np.float32),                # (512, 214)
        dense_b=I[pre + "Dense_1/Reshape:0"].reshape(214).astype(np.float32),
    )
    cfg = json.load(open(os.path.join(MODEL_DIR, "config.min.json")))
    P["labels"] = cfg["target_labels_space"]
    return P


def gelu(x):
    x = x.astype(np.float32)
    return np.float32(0.5) * x * (np.float32(1.0) + np.tanh(np.float32(0.7978846) * (x + np.float32(0.044715) * x * x * x)))


def prefix(P, feat):
    """bytes -> embedding -> GELU -> LayerNorm_0: (512 positions, 256 channels) float32."""
    e = gelu(P["emb"][feat] + P["emb_b"])          # (2048, 64)
    x = e.reshape(NPOS, NCH)                        # position p = tokens 4p..4p+3
    mean = x.mean(axis=0, dtype=np.float32)
    var = np.maximum((x * x).mean(axis=0, dtype=np.float32) - mean * mean, 0)
    rstd = np.float32(1.0) / np.sqrt(var + np.float32(1e-6))
    return ((x - mean) * rstd * P["ln0_g"][:, None] + P["ln0_b"][:, None]).astype(np.float32)


def tail(P, h):
    """max-pooled features (512,) -> LayerNorm_1 -> Dense -> softmax."""
    mean = h.mean(dtype=np.float32)
    var = max((h * h).mean(dtype=np.float32) - mean * mean, 0)
    y = (h - mean) / np.sqrt(var + np.float32(1e-6)) * P["ln1_g"] + P["ln1_b"]
    logits = y @ P["dense_w"] + P["dense_b"]
    p = np.exp(logits - logits.max())
    return p / p.sum()


def conv_fp32(P, x):
    """x (512, 256) -> conv + bias, (508, 512)."""
    win = np.stack([x[t:t + NVALID] for t in range(KT)], axis=1)  # (508, 5, 256)
    W = P["conv_w"].transpose(0, 2, 1).reshape(NOUT, KT * NCH)    # (o, t*256 + c)
    return win.reshape(NVALID, -1) @ W.T + P["conv_b"]


def forward_fp32(P, feat):
    z = conv_fp32(P, prefix(P, feat))
    return tail(P, gelu(z).max(axis=0))


# ----------------------------------------------------------------------------
# int8 path
# ----------------------------------------------------------------------------
def quant_weights(P):
    W = P["conv_w"].transpose(0, 2, 1).reshape(NOUT, KT * NCH)    # (o, k = t*256 + c)
    sw = np.abs(W).max(axis=1) / 127.0
    Wq = np.clip(np.round(W / sw[:, None]), -127, 127).astype(np.int8)
    return Wq, sw.astype(np.float32)


def quant_x(x, sx):
    return np.clip(np.round(x / np.float32(sx)), -127, 127).astype(np.int8)


def conv_int8_maxmin(xq, Wq):
    """The AIE's job: acc[p, o] = sum_k xwin_q[p, k] * Wq[o, k]; returns (max_p, min_p) int32 per o."""
    win = np.stack([xq[t:t + NVALID] for t in range(KT)], axis=1).reshape(NVALID, -1).astype(np.float64)
    # float64 BLAS is exact here: |acc| <= 1280 * 127 * 127 < 2^53
    acc = (win @ Wq.astype(np.float64).T).astype(np.int32)         # (508, 512) int32
    return acc.max(axis=0), acc.min(axis=0)


def tail_from_maxmin(P, amax, amin, sx, sw):
    s = np.float32(sx) * sw
    zmax = amax.astype(np.float32) * s + P["conv_b"]
    zmin = amin.astype(np.float32) * s + P["conv_b"]
    return tail(P, np.maximum(gelu(zmax), gelu(zmin)))


def forward_int8(P, feat, sx, Wq, sw):
    amax, amin = conv_int8_maxmin(quant_x(prefix(P, feat), sx), Wq)
    return tail_from_maxmin(P, amax, amin, sx, sw)


# ----------------------------------------------------------------------------
# fixed-point prefix (what the AIE core computes from the raw byte ids; magika_host.h mirrors it)
# ----------------------------------------------------------------------------
QZ, QG = 10, 10  # z = LayerNorm_0 output x 2^QZ (int16); G = gamma / sx x 2^QG (int16)


def fixed_consts(P, sx):
    """Integer tables: Tq[257][64] int8 (post-GELU embedding rows, offset by the midpoint -- LayerNorm is
    invariant to it), E = the LayerNorm eps in Tq units x 512^2, G / B per position."""
    T = gelu(P["emb"] + P["emb_b"]).astype(np.float64)
    mid = (T.max() + T.min()) / 2
    sT = (T.max() - T.min()) / 254.0
    Tq = np.clip(np.round((T - mid) / sT), -127, 127).astype(np.int8)
    E = max(1, int(round(1e-6 / sT ** 2 * 512 * 512)))
    G = np.round(P["ln0_g"].astype(np.float64) / sx * 2 ** QG).astype(np.int64)
    B = np.round(P["ln0_b"].astype(np.float64) / sx * 2 ** (QZ + QG)).astype(np.int64)
    assert np.abs(G).max() < 32768 and np.abs(B).max() < 2 ** 28
    return dict(Tq=Tq, E=E, G=G, B=B, sT=sT, mid=mid)


# rsqrt table: RS_TAB[k] = round(2^19 / sqrt(k + 64)), k = 0..192 (the knots of 2^31 / sqrt(w), w = (k + 64) 2^24)
RS_TAB = [int(round(2 ** 19 / ((k + 64) ** 0.5))) for k in range(193)]


def _rnd(v, n):
    return (v + (1 << (n - 1))) >> n  # shift right by n, round half up (the AIE srs)


def rsqrt_fixed(w):
    """R ~ 2^28 / sqrt(w), 15812 <= w < 2^32 (rel. error < 2e-4), integer only and vectorised the way the core runs it:
    W = round(w / 2) normalised into [2^29, 2^31) by 4^s (4 select steps), x = W >> 15, a piecewise-linear guess
    of 2^23 / sqrt(x), two Newton steps, R = round(Y 2^s / 8)."""
    w = np.asarray(w, dtype=np.int64)
    W = (w + 1) >> 1
    s = np.zeros_like(W)
    for sh, b in ((16, 1 << 15), (8, 1 << 23), (4, 1 << 27), (2, 1 << 29)):
        m = W < b
        W = np.where(m, W << sh, W)
        s = s + np.where(m, sh // 2, 0)
    x = W >> 15
    Y = np.where(x < 32768, 65536 - _rnd((x - 16384) * 19195, 14), 46341 - _rnd((x - 32768) * 13573, 15))
    for _ in range(2):
        t = _rnd(x * Y, 16)
        u = _rnd(t * Y, 14)
        Y = _rnd(Y * (196608 - u), 17)
    return _rnd(Y * (np.int64(1) << s), 3)


def ln_stats_fixed(C, feat):
    t = C["Tq"][feat].astype(np.int64).reshape(NPOS, NCH)       # (512, 256): channel c = (i % 4) * 64 + d
    S1 = t.sum(0)
    S2 = (t * t).sum(0)
    M = (S1 + 2) >> 2                                             # 512 x mean / 128... = round(S1 / 4)
    V = 512 * S2 - S1 * S1
    R = rsqrt_fixed(V + C["E"])
    return t, M, R


def r16_shift(R):
    """Per-file shift k: the smallest k >= 0 with round(max R / 2^k) <= 32767 (R16 = int16 multipliers)."""
    Rmax = int(R.max())
    k = 0
    while ((Rmax + ((1 << k) >> 1)) >> k) > 32767:
        k += 1
    return k


def prefix_fixed_q(C, feat):
    """bytes -> int8 conv input x_q (512, 256), integer only (the core's exact steps):
    R16 = round(R / 2^k) (per-file k), MRp = round(M R16 / 128), z = sat16((t R16 - MRp + 2^(8-k)) >> (9-k))
    [= ((128 t - M) R16) >> (16 - k) = LayerNorm_0 x 2^10],
    x = sat8((z G[p] + B[p] + 2^19) >> 20)."""
    t, M, R = ln_stats_fixed(C, feat)
    k = r16_shift(R)
    R16 = (R + ((1 << k) >> 1)) >> k
    MRp = (M * R16 + 64) >> 7                                   # round(M R16 / 128)
    sh = 16 - k                                                 # >= 9 (k <= 7)
    z = np.clip((t * R16 - MRp + (1 << (sh - 8))) >> (sh - 7), -32768, 32767)
    x = (z * C["G"][:, None] + C["B"][:, None] + (1 << (QZ + QG - 1))) >> (QZ + QG)
    return np.clip(x, -128, 127).astype(np.int8)


def host_consts(P, sx):
    """Per position int16 constants of the host (A78) prefix's last step: G2 = round(gamma / sx x 64), B2 = round(2 beta / sx)."""
    G2 = np.round(P["ln0_g"].astype(np.float64) / sx * 64).astype(np.int64)
    B2 = np.round(P["ln0_b"].astype(np.float64) / sx * 2).astype(np.int64)
    assert np.abs(G2).max() < 32768 and np.abs(B2).max() < 32768
    return G2, B2


def prefix_host_q(C, G2, B2, feat):
    """MK_PREFIX_HOST: the A78's NEON prefix. z exactly as prefix_fixed_q, then the NEON-friendly last step
    y = sat16(round(z G2 / 2^15)) (vqrdmulh), y2 = sat16(y + B2), x = sat8((y2 + 1) >> 1) (vqrshrn)."""
    t, M, R = ln_stats_fixed(C, feat)
    k = r16_shift(R)
    R16 = (R + ((1 << k) >> 1)) >> k
    MRp = (M * R16 + 64) >> 7
    sh = 16 - k
    z = np.clip((t * R16 - MRp + (1 << (sh - 8))) >> (sh - 7), -32768, 32767)
    y = np.clip((2 * z * G2[:, None] + (1 << 15)) >> 16, -32768, 32767)
    y2 = np.clip(y + B2[:, None], -32768, 32767)
    return np.clip((y2 + 1) >> 1, -128, 127).astype(np.int8)


def cmd_quanthost(a):
    P = load_params()
    Wq, sw = quant_weights(P)
    sx = json.load(open(os.path.join(WORK, "quant.json")))["sx"]
    C = fixed_consts(P, sx)
    G2, B2 = host_consts(P, sx)
    for fn, cache in (("testset.txt", "test_feats.npy"), ("calibset.txt", "calib_feats.npy")):
        lst, F = feats_of(fn, cache)
        ref = np.stack([forward_fp32(P, f) for f in F]).argmax(1)
        q = np.array([tail_from_maxmin(P, *conv_int8_maxmin(prefix_host_q(C, G2, B2, f), Wq), sx, sw).argmax() for f in F])
        d = [np.abs(prefix_host_q(C, G2, B2, f).astype(int) - prefix_fixed_q(C, f).astype(int)) for f in F[:20]]
        print(f"{fn}: host-prefix (MK_PREFIX_HOST) + int8 conv vs fp32 top-1 {int((q == ref).sum())}/{len(F)}; "
              f"x_q vs the AIE prefix: max |d| {max(x.max() for x in d)}, mean |d| {np.mean([x.mean() for x in d]):.4f}")


def forward_fixed(P, C, feat, sx, Wq, sw):
    amax, amin = conv_int8_maxmin(prefix_fixed_q(C, feat), Wq)
    return tail_from_maxmin(P, amax, amin, sx, sw)


def cmd_quantfx(a):
    P = load_params()
    Wq, sw = quant_weights(P)
    sx = json.load(open(os.path.join(WORK, "quant.json")))["sx"]
    C = fixed_consts(P, sx)
    print(f"fixed prefix: sT={C['sT']:.6f} mid={C['mid']:.4f} E={C['E']} |G|max={np.abs(C['G']).max()} "
          f"|B|max={np.abs(C['B']).max()}")
    for fn, cache in (("calibset.txt", "calib_feats.npy"), ("testset.txt", "test_feats.npy")):
        lst, F = feats_of(fn, cache)
        ref = np.stack([forward_fp32(P, f) for f in F]).argmax(1)
        q = np.stack([forward_fixed(P, C, f, sx, Wq, sw) for f in F]).argmax(1)
        d = [np.abs(prefix_fixed_q(C, f).astype(int) - quant_x(prefix(P, f), sx).astype(int)) for f in F[:20]]
        print(f"{fn}: fixed-point prefix + int8 conv vs fp32 top-1 {int((q == ref).sum())}/{len(F)} = "
              f"{(q == ref).mean() * 100:.2f}%; x_q vs float-prefix x_q (20 files): max |d| "
              f"{max(x.max() for x in d)}, mean |d| {np.mean([x.mean() for x in d]):.4f}")
        for (g, p), r, l in zip(lst, ref, q):
            if r != l:
                print(f"  differs: {g:5s} fp32={P['labels'][r]:12s} fixed={P['labels'][l]:12s} {p}")


# ----------------------------------------------------------------------------
# data set
# ----------------------------------------------------------------------------
GROUPS = [
    # (name, roots, filename regex)
    ("c", ["/usr/share/doc", os.path.join(AIEHLC, "thirdparty/alib"), "/usr/src"], r"\.c$"),
    ("h", ["/usr/include"], r"\.h$"),
    ("cpp", [os.path.join(AIEHLC, "src"), os.path.join(AIEHLC, "example")], r"\.(cc|cpp)$"),
    ("py", ["/usr/lib/python3"], r"\.py$"),
    ("sh", ["/usr/bin", "/usr/sbin", "/etc"], r"\.sh$"),
    ("elf", ["/usr/bin", "/usr/sbin"], None),
    ("so", ["/usr/lib/x86_64-linux-gnu"], r"\.so(\.[0-9]+)*$"),
    ("png", ["/usr/share"], r"\.png$"),
    ("jpg", ["/usr/share", "/usr/lib", "/opt"], r"\.jpe?g$"),
    ("gif", ["/usr/share", "/usr/lib"], r"\.gif$"),
    ("svg", ["/usr/share"], r"\.svg$"),
    ("pdf", ["/usr/share", "/opt"], r"\.pdf$"),
    ("json", ["/usr/share", "/usr/lib"], r"\.json$"),
    ("xml", ["/usr/share"], r"\.xml$"),
    ("html", ["/usr/share"], r"\.html?$"),
    ("md", ["/usr/share", "/usr/lib", os.path.join(AIEHLC, "doc")], r"\.md$"),
    ("rst", ["/usr/share", "/usr/lib"], r"\.rst$"),
    ("gz", ["/usr/share/doc", "/usr/share/man"], r"\.gz$"),
    ("zip", ["/usr/share", "/usr/lib", "/opt"], r"\.(zip|jar)$"),
    ("tar", ["/usr/share", "/usr/lib", "/opt"], r"\.tar$"),
    ("js", ["/usr/share", "/usr/lib"], r"\.js$"),
    ("css", ["/usr/share", "/usr/lib"], r"\.css$"),
    ("go", ["/usr/share", "/usr/lib"], r"\.go$"),
    ("rb", ["/usr/share", "/usr/lib"], r"\.rb$"),
    ("pl", ["/usr/share", "/usr/lib"], r"\.(pl|pm)$"),
    ("lua", ["/usr/share", "/usr/lib"], r"\.lua$"),
    ("tex", ["/usr/share"], r"\.(tex|sty)$"),
    ("ttf", ["/usr/share/fonts"], r"\.(ttf|otf)$"),
    ("yaml", ["/usr/share", "/usr/lib", "/etc"], r"\.ya?ml$"),
    ("ini", ["/usr/share", "/usr/lib", "/etc"], r"\.(ini|conf|cfg)$"),
    ("wav", ["/usr/share", "/usr/lib"], r"\.wav$"),
    ("pyc", ["/usr/lib/python3"], r"\.pyc$"),
    ("csv", ["/usr/share", "/usr/lib", "/opt"], r"\.csv$"),
    ("java", ["/usr/share", "/usr/lib", "/opt"], r"\.java$"),
    ("txt", ["/usr/share/doc", "/usr/share/common-licenses"], r"(\.txt|copyright|LICENSE)$"),
    ("mk", ["/usr/share", "/usr/lib", AIEHLC], r"(Makefile|\.mk|CMakeLists\.txt)$"),
]


def is_elf(p):
    try:
        with open(p, "rb") as f:
            return f.read(4) == b"\x7fELF"
    except OSError:
        return False


def collect(name, roots, rx, limit=400, maxdepth=7):
    out = []
    pat = re.compile(rx) if rx else None
    for root in roots:
        if not os.path.isdir(root):
            continue
        base = root.rstrip("/").count("/")
        for d, dirs, files in os.walk(root, followlinks=False):
            if d.count("/") - base >= maxdepth:
                dirs[:] = []
            for fn in files:
                p = os.path.join(d, fn)
                if pat and not pat.search(fn):
                    continue
                try:
                    if os.path.islink(p) or not os.path.isfile(p):
                        continue
                    sz = os.path.getsize(p)
                except OSError:
                    continue
                if sz < 64 or sz > 200 * 1024 * 1024 or not os.access(p, os.R_OK):
                    continue
                if name in ("elf", "so") and not is_elf(p):
                    continue
                out.append(p)
                if len(out) >= limit:
                    return out
    return out


def cmd_gather(a):
    rnd = random.Random(1234)
    test, calib = [], []
    for name, roots, rx in GROUPS:
        c = sorted(set(collect(name, roots, rx)))
        rnd.shuffle(c)
        nt = min(a.per_group, len(c) // 2 if len(c) < 2 * a.per_group else a.per_group)
        test += [(name, p) for p in c[:nt]]
        calib += [(name, p) for p in c[nt:nt + a.calib_per_group]]
        print(f"{name:6s} found {len(c):4d}  test {nt:3d}  calib {len(c[nt:nt + a.calib_per_group]):3d}")
    os.makedirs(WORK, exist_ok=True)
    for fn, lst in (("testset.txt", test), ("calibset.txt", calib)):
        with open(os.path.join(WORK, fn), "w") as f:
            for g, p in lst:
                f.write(f"{g}\t{p}\n")
    print(f"test {len(test)} files, calib {len(calib)} files -> {WORK}")


def read_list(fn):
    return [l.rstrip("\n").split("\t", 1) for l in open(os.path.join(WORK, fn)) if l.strip()]


def feats_of(fn, cache):
    path = os.path.join(WORK, cache)
    lst = read_list(fn)
    if os.path.exists(path):
        F = np.load(path)
        if len(F) == len(lst):
            return lst, F
    F = np.stack([features(p) for _, p in lst]).astype(np.int32)
    np.save(path, F)
    return lst, F


def ort_probs(F):
    import onnxruntime as ort
    s = ort.InferenceSession(os.path.join(MODEL_DIR, "model.onnx"), providers=["CPUExecutionProvider"])
    return np.concatenate([s.run(None, {"bytes": F[i:i + 1].astype(np.int32)})[0] for i in range(len(F))])


def cmd_check(a):
    P = load_params()
    lst, F = feats_of("testset.txt", "test_feats.npy")
    pr = ort_probs(F)
    ref = np.stack([forward_fp32(P, f) for f in F])
    lo, lr = pr.argmax(1), ref.argmax(1)
    print(f"numpy fp32 vs onnxruntime: top-1 {int((lo == lr).sum())}/{len(F)}, max |dp| {np.abs(pr - ref).max():.2e}")
    np.save(os.path.join(WORK, "test_fp32_probs.npy"), ref)
    # magika's own extraction + labels on a few files
    try:
        from magika import Magika
        from magika.types import Seekable  # noqa: F401
        m = Magika()
        bad = 0
        for (g, p), f, l in list(zip(lst, F, lo))[:: max(1, len(F) // 40)]:
            r = m.identify_path(__import__("pathlib").Path(p))
            ml = str(r.dl.label) if r.dl else "?"
            ok = ml == P["labels"][l]
            bad += not ok
            print(f"  {g:5s} {P['labels'][l]:12s} magika.dl={ml:12s} {'ok' if ok else 'DIFF'}  {p}")
        print(f"magika package dl label vs ours: {bad} differences on the sampled files")
    except Exception as e:  # noqa: BLE001
        print("magika package check skipped:", e)
    # quasi-convexity of GELU(tanh): one sign change of the derivative
    # derivative of 0.5 x (1 + tanh(u)), u = c (x + a x^3), in float64
    xs = np.linspace(-30, 30, 6000001, dtype=np.float64)
    c_, a_ = 0.7978846, 0.044715
    u = c_ * (xs + a_ * xs ** 3)
    d = 0.5 * (1 + np.tanh(u)) + 0.5 * xs * (1 - np.tanh(u) ** 2) * c_ * (1 + 3 * a_ * xs ** 2)
    sd = np.sign(d[np.abs(d) > 1e-12])
    print("GELU(tanh) derivative sign changes on [-30, 30] (|d| > 1e-12):", int((np.diff(sd) != 0).sum()),
          "minimum at x =", float(xs[np.argmin(0.5 * xs * (1 + np.tanh(u)))]))


def calib_x(P, sx_list, Fc, Wq, sw, ref):
    res = {}
    for sx in sx_list:
        lab = np.array([forward_int8(P, f, sx, Wq, sw).argmax() for f in Fc])
        res[sx] = float((lab == ref).mean())
    return res


def cmd_quant(a):
    P = load_params()
    Wq, sw = quant_weights(P)
    lc, Fc = feats_of("calibset.txt", "calib_feats.npy")
    # activation statistics on the calibration set
    xs = np.concatenate([np.abs(prefix(P, f)).ravel() for f in Fc])
    cands = {f"max": xs.max()}
    for q in (99.9, 99.99, 99.999):
        cands[f"p{q}"] = np.percentile(xs, q)
    print("calib |x| stats:", {k: round(float(v), 4) for k, v in cands.items()})
    refc = np.stack([forward_fp32(P, f) for f in Fc]).argmax(1)
    sx_min = max(np.abs(P["ln0_g"]).max() * 2 ** QG / 32767, np.abs(P["ln0_b"]).max() * 2 ** (QZ + QG) / 2 ** 28)
    best = None
    for k, v in cands.items():
        sx = float(v) / 127.0
        if sx < sx_min:
            print(f"  calib {k:8s} sx={sx:.6f}: skipped (below {sx_min:.6f}, the fixed-point prefix's int16 G)")
            continue
        lab = np.array([forward_int8(P, f, sx, Wq, sw).argmax() for f in Fc])
        acc = float((lab == refc).mean())
        print(f"  calib {k:8s} sx={sx:.6f}: top-1 agreement with fp32 on {len(Fc)} calib files = {acc * 100:.2f}%")
        if best is None or acc > best[1]:
            best = (sx, acc, k)
    sx = best[0]
    print(f"chosen activation scale sx = {sx:.8f} ({best[2]} of |x| over {len(Fc)} calibration files)")
    json.dump({"sx": sx, "rule": best[2], "calib_files": len(Fc)}, open(os.path.join(WORK, "quant.json"), "w"))
    # test set
    lst, F = feats_of("testset.txt", "test_feats.npy")
    ref = np.stack([forward_fp32(P, f) for f in F]).argmax(1)
    q = np.stack([forward_int8(P, f, sx, Wq, sw) for f in F]).argmax(1)
    print(f"TEST int8-emulated vs fp32 top-1: {int((q == ref).sum())}/{len(F)} = {(q == ref).mean() * 100:.2f}%")
    for (g, p), r, l in zip(lst, ref, q):
        if r != l:
            print(f"  differs: {g:5s} fp32={P['labels'][r]:12s} int8={P['labels'][l]:12s} {p}")


def c_array(f, ctype, name, arr, per_line=32):
    flat = arr.ravel()
    f.write(f"static const {ctype} {name}[{flat.size}] __attribute__((aligned(64))) = {{\n")
    if flat.dtype.kind == "f":
        items = [repr(float(np.float32(v))) + "f" for v in flat]
    else:
        items = [str(int(v)) for v in flat]
    for i in range(0, len(items), per_line):
        f.write(",".join(items[i:i + per_line]) + ",\n")
    f.write("};\n")


def cmd_export(a):
    P = load_params()
    Wq, sw = quant_weights(P)
    sx = json.load(open(os.path.join(WORK, "quant.json")))["sx"]
    C = fixed_consts(P, sx)
    lst, F = feats_of("testset.txt", "test_feats.npy")
    n = len(F) if a.n <= 0 else min(a.n, len(F))
    lst, F = lst[:n], F[:n]
    ref = np.stack([forward_fp32(P, f) for f in F])
    mm = [conv_int8_maxmin(prefix_fixed_q(C, f), Wq) for f in F]
    qlab = np.array([tail_from_maxmin(P, a_, b_, sx, sw).argmax() for a_, b_ in mm])
    out = a.out
    with open(out, "w") as f:
        f.write("// Generated by magika_ref.py export -- do not edit. magika standard_v3_3 parameters, the\n")
        f.write(f"// fixed-point prefix tables and the test-set features ({n} files). Labels: fp32 reference (onnx\n")
        f.write("// graph in numpy) and the fixed-point prefix + int8 conv path of magika_ref.py.\n")
        f.write("#pragma once\n#include <stdint.h>\n")
        f.write(f"#define MKD_NFILES {n}\n#define MKD_SX {sx!r}f\n#define MKD_E {C['E']}\n")
        c_array(f, "uint16_t", "mkd_feat", F.astype(np.uint16))
        c_array(f, "int8_t", "mkd_tq", C["Tq"])         # (257, 64) post-GELU embedding rows, int8
        c_array(f, "int16_t", "mkd_G", C["G"].astype(np.int16))
        c_array(f, "int32_t", "mkd_B", C["B"].astype(np.int32))
        c_array(f, "uint32_t", "mkd_rstab", np.array(RS_TAB, dtype=np.uint32))
        c_array(f, "int8_t", "mkd_wq", Wq)            # (512, 1280) row o, k = t*256 + c
        c_array(f, "float", "mkd_sw", sw)
        c_array(f, "float", "mkd_conv_b", P["conv_b"])
        c_array(f, "float", "mkd_ln1_g", P["ln1_g"])
        c_array(f, "float", "mkd_ln1_b", P["ln1_b"])
        c_array(f, "float", "mkd_dense_w", P["dense_w"])  # (512, 214)
        c_array(f, "float", "mkd_dense_b", P["dense_b"])
        c_array(f, "int16_t", "mkd_ref_label", ref.argmax(1).astype(np.int16))
        c_array(f, "int16_t", "mkd_q_label", qlab.astype(np.int16))
        c_array(f, "int32_t", "mkd_q_maxmin", np.stack([np.concatenate([a_, b_]) for a_, b_ in mm]).astype(np.int32))
        G2, B2 = host_consts(P, sx)
        c_array(f, "int16_t", "mkd_G2", np.concatenate([G2, np.zeros(8, np.int64)]).astype(np.int16))
        c_array(f, "int16_t", "mkd_B2", np.concatenate([B2, np.zeros(8, np.int64)]).astype(np.int16))
        c_array(f, "int16_t", "mkd_t2", (C["Tq"].astype(np.int64) ** 2).astype(np.int16))  # Tq^2 for the host stats
        Wd = P["dense_w"].astype(np.float64)
        dws = np.abs(Wd).max(0) / 127.0                       # int8 dense of the host tail: per-column scale
        c_array(f, "int8_t", "mkd_dw8", np.clip(np.round(Wd / dws), -127, 127).astype(np.int8))
        c_array(f, "float", "mkd_dws", dws.astype(np.float32))
        hmm = [conv_int8_maxmin(prefix_host_q(C, G2, B2, x), Wq) for x in F]
        hl = np.array([tail_from_maxmin(P, a_, b_, sx, sw).argmax() for a_, b_ in hmm])
        c_array(f, "int16_t", "mkd_hq_label", hl.astype(np.int16))
        c_array(f, "int32_t", "mkd_hq_maxmin", np.stack([np.concatenate([a_, b_]) for a_, b_ in hmm]).astype(np.int32))
        f.write("static const char *const mkd_labels[214] = {" + ",".join(f'"{s}"' for s in P["labels"]) + "};\n")
        f.write("static const char *const mkd_group[MKD_NFILES] = {" + ",".join(f'"{g}"' for g, _ in lst) + "};\n")
    with open(os.path.join(WORK, "export_files.txt"), "w") as f:
        for i, (g, p) in enumerate(lst):
            f.write(f"{i}\t{g}\t{P['labels'][ref[i].argmax()]}\t{p}\n")
    print(f"wrote {out}: {n} files, sx={sx}, E={C['E']}, fixed-point prefix + int8 conv vs fp32 top-1 "
          f"{int((qlab == ref.argmax(1)).sum())}/{n}")


def cmd_agree(a):
    P = load_params()
    rows = [l.rstrip("\n").split("\t") for l in open(os.path.join(WORK, "export_files.txt"))]
    got = {}
    for l in open(a.log, errors="replace"):
        m = re.match(r"\s*\[magika\] file (\d+) label (\S+) ", l)
        if m:
            got[int(m.group(1))] = m.group(2)
    ok = sum(1 for i, g, lab, p in rows if got.get(int(i)) == lab)
    print(f"board labels vs fp32 reference: {ok}/{len(rows)} (parsed {len(got)} board lines)")
    for i, g, lab, p in rows:
        if int(i) in got and got[int(i)] != lab:
            print(f"  differs: file {i} {g} fp32={lab} board={got[int(i)]} {p}")


def main():
    ap = argparse.ArgumentParser()
    sp = ap.add_subparsers(dest="cmd", required=True)
    g = sp.add_parser("gather")
    g.add_argument("--per-group", type=int, default=8)
    g.add_argument("--calib-per-group", type=int, default=12)
    sp.add_parser("check")
    sp.add_parser("quant")
    sp.add_parser("quantfx")
    sp.add_parser("quanthost")
    e = sp.add_parser("export")
    e.add_argument("--out", default=os.path.join(HERE, "magika_data.h"))
    e.add_argument("-n", type=int, default=0)
    ag = sp.add_parser("agree")
    ag.add_argument("log")
    a = ap.parse_args()
    {"gather": cmd_gather, "check": cmd_check, "quant": cmd_quant, "quantfx": cmd_quantfx, "quanthost": cmd_quanthost, "export": cmd_export, "agree": cmd_agree}[a.cmd](a)


if __name__ == "__main__":
    main()
