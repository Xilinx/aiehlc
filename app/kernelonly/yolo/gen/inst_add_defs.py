#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Prints the aiehlc --define flags of inst_add_kernel.cc for one layer.

usage: inst_add_defs.py <layer> [KEY=VAL ...] [<layers dir>]   (KEY=VAL: extra defines, e.g. ADD_ROWB=2)
Geometry comes from the layer's npz shapes (the same numbers inst_add_gen_data.py writes into inst_add_params.h).
"""
import os
import sys

import numpy as np

layer = int(sys.argv[1])
extra = [a for a in sys.argv[2:] if "=" in a]
rest = [a for a in sys.argv[2:] if "=" not in a]
layers = rest[0] if rest else os.environ.get("AIEHLC_SCRATCH", "/tmp") + "/g2/ref/layers"
d = np.load(os.path.join(layers, "layer%03d.npz" % layer))
CO, NR2, WPAD, _ = d["out_p8"].shape
NR = NR2 - 2
W = NR  # all five add layers are square (20x20, 160x160); the P8 row must pad W + 2 to WPAD
assert ((W + 2 + 7) // 8) * 8 == WPAD, "not a square layer: the P8 row width does not match"
pitch = WPAD * 8
plane = (NR + 2) * pitch
defs = {"ADD_NR": NR, "ADD_W": W, "ADD_CO": CO, "ADD_IPX": W * 8, "ADD_PITCH": pitch,
        "ADD_PLANE": plane, "ADD_BASE": pitch + 8}
for kv in extra:
    k, v = kv.split("=", 1)
    defs[k] = v
print(" ".join(f"--define {k}={v}" for k, v in defs.items()))
