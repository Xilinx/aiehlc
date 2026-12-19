###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Fit the planner's cost model to measured per-layer board times.

    python calib_cost.py <ye_dir>:<times.txt> [...]
times.txt: "<layer> ... <us>" lines (host.cc's YE time, awk'd to layer + total).
Features per conv layer (per core, per image): issued MAC cycles, K-loop entries
(pair visits), accumulator spills, DDR bytes in/out, weight-stream bytes per
column, plus a constant. Non-negative least squares; prints the coefficients
and the fit error so yolo_engine.estimate can use them.
"""
import json
import sys

import numpy as np
from scipy.optimize import nnls


def features(L):
    p = L["plan"]
    k, s = L["k"], L["s"]
    co, ho, wo = L["out_shape"]
    rows, mbe, P, Q, CQ = p["ROWS"], p["MBe"], p["P"], p["Q"], p["CQ"]
    pairs = rows * P * Q * (mbe // 2)  # conv_row pair visits per core
    mac_cyc = pairs * 4 * CQ * k * k  # 4 mmul<8,8,8> (512 MACs, 1 cycle) per input block per tap
    spills = pairs * (1 if Q > 1 else 0)
    if p["sched"] == "ring":
        in_b = p["ROWS_IN"] * p["CBI"] * p["RINPX"] * 8
    else:
        in_b = p["G"] * p["ROWS_IN"] * p["CBI"] * p["RINPX"] * 8
    out_b = rows * p["CBO"] * p["NPX"] * 8
    w_b = P * Q * p["chunk"] * (1 if p["WRES"] else p["G"])
    k3 = 1.0 if k == 3 else 0.0
    return [1.0, mac_cyc * (1 - k3), mac_cyc * k3 * (s == 1), mac_cyc * k3 * (s == 2), pairs, spills, in_b * 4,
            out_b * 4, w_b]


NAMES = ["fixed", "mac1x1", "mac3x3s1", "mac3x3s2", "pair", "spill", "ddr_in", "ddr_out", "wstream"]


def main():
    X, y = [], []
    for arg in sys.argv[1:]:
        d, tf = arg.split(":")
        J = json.load(open(f"{d}/ye_net.json"))
        for line in open(tf):
            f = line.split()
            i, t = int(f[0]), float(f[-1])
            L = J["layers"][i]
            if "plan" not in L:
                continue
            X.append(features(L))
            y.append(t * 1e3)  # ns
    X, y = np.array(X), np.array(y)
    c, _ = nnls(X / y[:, None], np.ones(len(y)))  # relative error fit
    pred = X @ c
    err = np.abs(pred - y) / y
    print("coefficients (ns per unit):")
    for n, v in zip(NAMES, c):
        print(f"  {n:9s} {v:.4g}")
    print(f"layers {len(y)}  median rel err {np.median(err)*100:.1f}%  90th {np.percentile(err, 90)*100:.1f}%  "
          f"sum meas {y.sum()/1e6:.2f} ms pred {pred.sum()/1e6:.2f} ms")
    json.dump(dict(zip(NAMES, c.tolist())), open("cost_coef.json", "w"), indent=1)


if __name__ == "__main__":
    main()
