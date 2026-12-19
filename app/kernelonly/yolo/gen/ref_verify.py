#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Re-check the yolo26m layer files layerNNN.npz from their own arrays (no model, no torch).

usage: ref_verify.py [<layer dir>]        default $NET_NPZ_DIR, else $AIEHLC_SCRATCH/g2/ref/layers

For every file: recompute the output from in_chw and the constants with the formula functions of ref_layers.py,
compare it with out_chw, rebuild the P8 output and check its FNV-1a against the stored hash and the engine's golden
(ye_hash_out). Then a mutation test on layer 59: one weight changed by 1 and the shift S changed by 1 must each
change the output. Exit status 0 when every file is exact and both mutations are seen.
"""
import glob
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ref_layers as R  # noqa: E402


def recompute(z):
    """The output (C, H, W) of the layer file z (an open npz or a dict of its arrays) from its own arrays."""
    kind = str(z["kind"])
    x = z["in_chw"].astype(np.int64)
    if kind in ("conv", "dw"):
        lut = z["silu_lut"].astype(np.int64) if int(z["has_act"]) else None
        add = None
        if int(z["add"]):
            add = dict(a=z["add_chw"].astype(np.int64), Av=int(z["add_Av"]), Aa=int(z["add_Aa"]),
                       C=int(z["add_C"]), SH=int(z["add_SH"]))
        S1 = int(z["shift_S1"]) if int(z["shift_S1"]) >= 0 else None
        args = (x, z["weight"].astype(np.int64), z["bias_B"].astype(np.int64), z["mult_M"].astype(np.int64),
                int(z["shift_S"]), S1, int(z["in_buf_z"]))
        if kind == "dw":
            return R.depthwise_k3(*args, s=int(z["s"]), lut=lut, add=add)
        k, s = int(z["k"]), int(z["s"])
        fn = {(1, 1): R.conv_k1, (3, 1): R.conv_k3_s1, (3, 2): R.conv_k3_s2}[(k, s)]
        return fn(*args, lut=lut, add=add)
    if kind == "pool":
        return R.maxpool_clip(x, int(z["k"]))
    if kind == "up":
        return R.upsample2x(x)
    if kind == "attn":
        return R.attention(x, int(z["attn_heads"]), int(z["attn_kd"]), int(z["attn_hd"]), int(z["attn_Me"]),
                           int(z["attn_Se"]), z["attn_lut_e"], int(z["attn_Mg"]), int(z["attn_Sg"]))
    raise ValueError(kind)


def check(path):
    """(exact, differing values, hash ok) of one layer file."""
    z = np.load(path)
    mine = recompute(z)
    nd = int(np.count_nonzero(mine != z["out_chw"].astype(np.int64)))
    C, H, W = mine.shape
    cb = (C + 7) // 8
    p8 = R.p8_from_chw(mine, cb, H, W, int(z["out_wst"]), int(z["out_buf_z"]))
    if C % 8 and str(z["kind"]) == "conv" and str(z["act"]) == "silu":
        p8[cb - 1, 1:H + 1, 1:W + 1, C % 8:] = int(z["silu_lut"][128])
    fh = R.fnv1a(R.interior_bytes(p8, cb, H, W))
    hash_ok = fh == int(z["ye_hash_out"]) and fh == int(z["out_fnv1a"])
    return nd == 0 and hash_ok, nd, hash_ok


def mutation(f59):
    """Layer 59 with one weight +-1 and with S + 1: the number of output values each changes."""
    out = np.load(f59)["out_chw"]
    z = dict(np.load(f59))
    w = z["weight"].copy()
    v0 = int(w.reshape(-1)[0])
    w.reshape(-1)[0] = np.int8(v0 + 1 if v0 < 127 else v0 - 1)
    z["weight"] = w
    nw = int(np.count_nonzero(recompute(z) != out))
    z = dict(np.load(f59))
    z["shift_S"] = np.int64(int(z["shift_S"]) + 1)
    ns = int(np.count_nonzero(recompute(z) != out))
    return nw, ns


def main():
    default = os.environ.get("NET_NPZ_DIR") or os.environ.get("AIEHLC_SCRATCH", "/tmp") + "/g2/ref/layers"
    layers = sys.argv[1] if len(sys.argv) > 1 else default
    files = sorted(glob.glob(os.path.join(layers, "layer*.npz")))
    if not files:
        sys.exit(f"ref_verify.py: no layer*.npz in {layers}")
    bad = []
    for f in files:
        ok, nd, hok = check(f)
        if not ok:
            bad.append((os.path.basename(f), nd, hok))
    print(f"npz files: {len(files)}; recomputed exact: {len(files) - len(bad)}; failing: {bad}")
    seen = True
    f59 = os.path.join(layers, "layer059.npz")
    if os.path.exists(f59):
        nw, ns = mutation(f59)
        print(f"mutation (one weight +-1): values differing = {nw}")
        print(f"mutation (shift S+1): values differing = {ns}")
        seen = nw > 0 and ns > 0
    return 0 if not bad and seen else 1


if __name__ == "__main__":
    sys.exit(main())
