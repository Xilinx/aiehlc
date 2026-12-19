# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""T2: int8 conv. Calibrate the activation scale sx, then compare int8 with fp32 on the test set."""
import json
import os
import sys

os.environ.setdefault("OPENBLAS_NUM_THREADS", "4")  # more BLAS threads than that only get in each other's way here
import numpy as np  # noqa: E402

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "T1_fp32_reference"))
import T1_model as mk  # noqa: E402

WORK = os.path.abspath("work")
MODEL_DIR = os.path.join(WORK, "model")


def quant_weights(P):
    W = mk.conv_weights(P)                                    # (512, 1280)
    sw = np.abs(W).max(axis=1) / 127.0
    Wq = np.clip(np.round(W / sw[:, None]), -127, 127).astype(np.int8)
    return Wq, sw.astype(np.float32)


def quant_x(x, sx):
    # times 1 / sx, not divided by sx: the C code of the later sections does the same, a multiply is much cheaper
    return np.clip(np.round(x * np.float32(1.0 / sx)), -127, 127).astype(np.int8)


def conv_int8(xq, Wq):
    """acc[p, o] = sum_k xq_window[p, k] * Wq[o, k], int32 (508, 512). This is the AIE's job."""
    # float64 is exact here: |acc| <= 1280 * 127 * 127 < 2^53
    return (mk.windows(xq).astype(np.float64) @ Wq.astype(np.float64).T).astype(np.int32)


def forward_int8(P, feat, sx, Wq, sw):
    acc = conv_int8(quant_x(mk.prefix(P, feat), sx), Wq)
    z = acc.astype(np.float32) * (np.float32(sx) * sw) + P["conv_b"]
    return mk.tail(P, mk.gelu(z).max(axis=0))


def main():
    P = mk.load_params(MODEL_DIR)
    Wq, sw = quant_weights(P)
    Fc = np.load(os.path.join(WORK, "calib_feats.npy"))
    F = np.load(os.path.join(WORK, "test_feats.npy"))

    xs = np.concatenate([np.abs(mk.prefix(P, f)).ravel() for f in Fc])
    cands = {"max": float(xs.max())}
    for q in (99.9, 99.99, 99.999):
        cands[f"p{q}"] = float(np.percentile(xs, q))
    refc = np.array([mk.forward_fp32(P, f).argmax() for f in Fc])
    table, best = {}, None
    for rule, v in cands.items():
        sx = v / 127.0
        lab = np.array([forward_int8(P, f, sx, Wq, sw).argmax() for f in Fc])
        n = int((lab == refc).sum())
        table[rule] = {"abs_x": v, "sx": sx, "agree": n}
        print(f"  {rule:8s} |x| = {v:8.4f}  sx = {sx:.7f}  agrees with fp32 on {n}/{len(Fc)} calibration files")
        if best is None or n > best[1]:
            best = (rule, n, sx)
    rule, _, sx = best
    print(f"chosen: {rule}, sx = {sx:.7f}")
    json.dump({"sx": sx, "rule": rule, "calib_files": len(Fc)}, open(os.path.join(WORK, "quant.json"), "w"))

    ref = np.load(os.path.join(WORK, "test_fp32_labels.npy"))
    q = np.array([forward_int8(P, f, sx, Wq, sw).argmax() for f in F])
    n = int((q == ref).sum())
    print(f"TEST int8 vs fp32 top-1: {n}/{len(F)} = {100.0 * n / len(F):.2f}%")
    json.dump({"table": table, "test_files": len(F), "test_agree": n}, open(os.path.join(WORK, "t2.json"), "w"))


if __name__ == "__main__":
    main()
