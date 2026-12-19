#!/usr/bin/env python3
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Geometry and define set of the k x k stride-1 max pool kernel (p8mp_kernel.cc) for one engine layer.

usage: p8mp_defs.py <layer> <layers dir>      -> one line of --define K=V tokens (the family's defs_script)

Everything comes from the layer file layerNNN.npz (in_p8 / out_p8 shapes, in_chw, k, s, in_blk, out_blk); the plane
count of the buffers comes from the buffer table $YE_NET/ye_net.json when there is one (the standalone test then
checks the other planes of a concat buffer too), else the buffers are the layer's own planes.

The P8 layout: a buffer is [planes][rows + 2][wst px][8 ch], one plane = (rows + 2) * wst * 8 bytes, the interior
starts at row 1, px 1. The kernel's layouts are relative to the layer's FIRST input / output plane (the caller
passes the plane pointers; the SPPF pools read and write planes of one buffer).

The 16 cores of the 4 x 4 mesh: core L = pm * 4 + pn owns the PPC = CB / 16 planes L * PPC .. of all rows; the
planes of a mesh row are broadcast along the row. A layer whose planes are not a multiple of 16 is refused (the
row-band form with halo rows is not written).

Environment knobs (trials): P8MP_DEPTH, P8MP_RING.
"""
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # python -I drops the script directory
from p8up2_defs import GeoError, buffer_planes  # noqa: E402

PORT_BYTES = 32768  # port buffers per core
COMMON = {"MP_COL0": 7, "MP_N": 20, "MP_PASSES": 4}


def geometry(layer, npz_path, env=os.environ):
    """The define set (kernel literals + the test's) of one max pool layer; GeoError when the family cannot serve it."""
    d = np.load(npz_path)
    if str(d["kind"]) != "pool":
        raise GeoError(f"layer {layer}: kind {str(d['kind'])!r} is not a max pool")
    cb, h2, wst, _ = d["in_p8"].shape
    h, w, k = h2 - 2, int(d["in_chw"].shape[2]), int(d["k"])
    if tuple(d["out_p8"].shape) != tuple(d["in_p8"].shape) or int(d["s"]) != 1 or k % 2 != 1:
        raise GeoError(f"layer {layer}: not a stride-1 pool with an odd window and the input's geometry")
    if cb % 16:
        raise GeoError(f"layer {layer}: {cb} planes are not a multiple of the 16 cores (the row-band form of the "
                       f"pool is not written)")
    if k // 2 > 7:
        raise GeoError(f"layer {layer}: window {k} is over the row buffer's 7-pixel margin")
    ppc, row, pitch = cb // 16, w * 8, wst * 8
    plane, block = h2 * pitch, cb // 16 * h * w * 8
    if env.get("P8MP_DEPTH"):
        depth = int(env["P8MP_DEPTH"])
    else:
        fit = [x for x in (3, 2, 1) if (x + 2) * block <= PORT_BYTES]
        if not fit:
            raise GeoError(f"layer {layer}: a core's {ppc} plane(s) of {h} x {w} px ({block} B) do not fit the port "
                           f"buffers ({PORT_BYTES} B for one input and two output blocks)")
        depth = fit[0]
    xbp, zbp = buffer_planes(layer, d)
    kd = {"MP_K": k, "MP_CB": cb, "MP_H": h, "MP_W": w, "MP_PPC": ppc, "MP_ROW": row, "MP_PITCH": pitch,
          "MP_PLANE": plane, "MP_CSTR": ppc * plane, "MP_OFF": pitch + 8, "MP_LAYOUT": 1 if ppc == 1 else 0}
    if depth != 3:
        kd["MP_DEPTH"] = depth
    if env.get("P8MP_RING"):
        kd["MP_RING"] = int(env["P8MP_RING"])
    same = 0
    path = os.path.join(os.environ.get("YE_NET", ""), "ye_net.json")
    if os.environ.get("YE_NET") and os.path.exists(path):
        import json
        t = json.load(open(path))["layers"]
        same = int(layer < len(t) and t[layer]["in_buf"] == t[layer]["out_buf"])
    else:  # no buffer table: one buffer when the output planes follow the input planes (the SPPF form)
        same = int(int(d["out_blk"]) >= int(d["in_blk"]) + cb and int(d["in_buf_z"]) == int(d["out_buf_z"]))
        if same:
            xbp = zbp = max(xbp, zbp)
    t = {"P8MPT_LAYER": layer, "P8MPT_ZP": int(d["in_zp"]), "P8MPT_XZ": int(d["in_buf_z"]),
         "P8MPT_ZZ": int(d["out_buf_z"]), "P8MPT_XBP": xbp, "P8MPT_ZBP": zbp, "P8MPT_SAME": same,
         "P8MPT_IN_PLANE": int(d["in_blk"]), "P8MPT_OUT_PLANE": int(d["out_blk"])}
    return kd, t, d


def main(argv):
    if len(argv) < 2:
        sys.exit(__doc__)
    layer = int(argv[0])
    try:
        k, _t, _d = geometry(layer, os.path.join(argv[1], "layer%03d.npz" % layer))
    except GeoError as e:
        sys.exit(f"p8mp_defs.py: {e}")
    print(" ".join(f"--define {a}={b}" for a, b in {**COMMON, **k}.items()))


if __name__ == "__main__":
    main(sys.argv[1:])
