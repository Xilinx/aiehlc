#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Geometry of a stride-1 1x1 conv layer for the instance-generic 1x1 families, read from the layer file itself.

    geometry(d)                  -> (CB, CO, NR, W, ACT)       a layer without a fused add (inst_cv, inst_w, inst_wp)
    geometry(d, allow_add=True)  -> (CB, CO, NR, W, ACT, ADD)  with or without one (inst_wa, the INSTW_PRE conv leg)

d is the open layerNNN.npz (or a dict of its arrays). CB / CO are the input / output 8-channel planes, NR the rows,
W the pixels per row, ACT 1 when the layer has the SiLU table, ADD 1 when it has the fused residual add. The arrays
hold the tensors, so their shapes are the geometry: no table beside the layer files is needed.
default_layers() is the layer directory a data script uses when it is given none.

usage: inst_geom.py <layerNNN.npz> [--any]     prints CB CO NR W ACT [ADD] on one line
"""
import os
import sys

import numpy as np


def default_layers():
    """The layer directory when a script gets none: NET_NPZ_DIR, else $AIEHLC_SCRATCH/g2/ref/layers."""
    return os.environ.get("NET_NPZ_DIR") or os.environ.get("AIEHLC_SCRATCH", "/tmp") + "/g2/ref/layers"


def geometry(d, allow_add=False):
    """See the module text. A layer that is not a stride-1 1x1 conv of whole 8-channel planes is an error."""
    layer = int(d["layer_index"])
    kind, k, s, add = str(d["kind"]), int(d["k"]), int(d["s"]), int(d["add"])
    cin, h, w = (int(v) for v in d["in_chw"].shape)
    cout, ho, wo = (int(v) for v in d["out_chw"].shape)
    assert kind == "conv" and k == 1 and s == 1 and (h, w) == (ho, wo), \
        f"layer {layer} is not a stride-1 1x1 conv: {kind} k{k} s{s} {h}x{w} -> {ho}x{wo}"
    assert allow_add or not add, f"layer {layer} has a fused add"
    assert cin % 8 == 0 and cout % 8 == 0, f"layer {layer}: {cin} -> {cout} channels are not whole 8-channel planes"
    g = (cin // 8, cout // 8, h, w, int(d["has_act"]))
    return g + (add,) if allow_add else g


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    print(*geometry(np.load(sys.argv[1]), allow_add="--any" in sys.argv[2:]))
