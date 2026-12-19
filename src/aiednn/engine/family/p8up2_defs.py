#!/usr/bin/env python3
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Geometry and define set of the nearest x2 upsample kernel (p8up2_kernel.cc) for one engine layer.

usage: p8up2_defs.py <layer> <layers dir>      -> one line of --define K=V tokens (the family's defs_script)

Everything comes from the layer file layerNNN.npz (in_p8 / out_p8 shapes, in_chw, in_blk, out_blk); the plane count
of the two buffers comes from the buffer table $YE_NET/ye_net.json when there is one (the standalone test then
checks the partner planes of a concat buffer too), else the buffers are the layer's own planes.

The P8 layout: a buffer is [planes][rows + 2][wst px][8 ch], one plane = (rows + 2) * wst * 8 bytes, the interior
starts at row 1, px 1. The kernel's layouts are relative to the layer's FIRST plane (the caller passes the plane
pointer), so the plane offset inside a concat buffer is the caller's (test: P8UP2T_IN_PLANE / _OUT_PLANE).

The 16 cores of the 4 x 4 mesh (core (pm, pn); pn = the mesh column, one shim) share the layer in one of three
ways, chosen from the plane count CB and the input rows H:
  mode 0  CB = 16 * PPC:  core (pm, pn) owns planes PPC * (4 pn + pm) + i, all rows               (RB = H)
  mode 1  CB = 4 * PPC:   a column owns planes PPC * pn + i, its core pm the rows pm * RB ..      (RB = H / 4)
  mode 2  any CB:         every core has all planes (PPC = CB), core (pm, pn) the rows (4 pn + pm) * RB ..
                                                                                                  (RB = H / 16)
so a mesh column always owns one contiguous region of the tensor. A core takes its RB input rows of PPC planes in
GL loads and writes GS blocks of 2 * RB / GS output rows (GS divides GL). What a column's shim reads for one image
(its four cores' loads, load by load) must be ONE walk of at most 3 address dimensions (a shim BD has 3):
  GL = 1   one load per core; mode 0 with several planes per core takes them plane after plane (UP2_PM 1: the
           column walks planes x rows x bytes), every other case row after row (rows x planes x bytes)
  GL = RB  one input row of the core's planes per load (mode 0: the column walks rows x planes x bytes; modes
           1 / 2: only with one plane per core)
GL = GS = 1 is taken when the port buffers (input depth DX, output depth 2) fit PORT_BYTES: one output block per
core and image keeps the image iteration of a launch group in the shim BDs. Otherwise GL = RB and GS is the smallest
divisor of RB whose blocks fit.

Environment knobs (trials): P8UP2_GL, P8UP2_GS, P8UP2_DX, P8UP2_RING, P8UP2_MODE.
"""
import json
import os
import sys

import numpy as np

PORT_BYTES = 30720  # port buffers per core (the limit is 32 KB; the rest is margin for the 64-byte rounding)
COMMON = {"UP2_COL0": 7, "UP2_N": 20, "UP2_PASSES": 4}


class GeoError(ValueError):
    """A layer the family does not serve; the text says why."""


def buffer_planes(layer, d):
    """(input buffer planes, output buffer planes): the buffer table of $YE_NET, else the layer's own planes."""
    own = (int(d["in_blk"]) + d["in_p8"].shape[0], int(d["out_blk"]) + d["out_p8"].shape[0])
    path = os.path.join(os.environ.get("YE_NET", ""), "ye_net.json")
    if not os.environ.get("YE_NET") or not os.path.exists(path):
        return own
    t = json.load(open(path))
    if layer >= len(t["layers"]):
        return own
    r = t["layers"][layer]
    if (r["in_blk"], r["out_blk"]) != (int(d["in_blk"]), int(d["out_blk"])):
        raise GeoError(f"layer {layer}: the buffer table {path} and the layer file disagree on the plane offsets")
    xb, zb = t["bufs"][r["in_buf"]]["CB"], t["bufs"][r["out_buf"]]["CB"]
    if xb < own[0] or zb < own[1]:
        raise GeoError(f"layer {layer}: the buffer table {path} has fewer planes than the layer uses")
    return xb, zb


def split(cb, h, mode=None):
    """(mode, PPC, RB) of CB planes with H input rows on the 16 cores (see the module text)."""
    cand = []
    if cb % 16 == 0:
        cand.append((0, cb // 16, h))
    if cb % 4 == 0 and h % 4 == 0:
        cand.append((1, cb // 4, h // 4))
    if h % 16 == 0:
        cand.append((2, cb, h // 16))
    if mode is not None:
        cand = [c for c in cand if c[0] == mode]
    if not cand:
        raise GeoError(f"{cb} planes x {h} rows do not split over the 16 cores: planes a multiple of 16, or planes "
                       f"and rows multiples of 4, or rows a multiple of 16")
    return cand[0]


def geometry(layer, npz_path, env=os.environ):
    """The define set (kernel literals + the test's) of one upsample layer; GeoError when the family cannot serve it."""
    d = np.load(npz_path)
    if str(d["kind"]) != "up":
        raise GeoError(f"layer {layer}: kind {str(d['kind'])!r} is not an upsample")
    cb, h2, wst, _ = d["in_p8"].shape
    co, oh2, owst, _ = d["out_p8"].shape
    h, w = h2 - 2, int(d["in_chw"].shape[2])
    if (co, oh2 - 2, int(d["out_chw"].shape[2])) != (cb, 2 * h, 2 * w) or int(d["out_chw"].shape[1]) != 2 * h:
        raise GeoError(f"layer {layer}: not a x2 upsample of {cb} planes {h} x {w}")
    mode, ppc, rb = split(cb, h, int(env["P8UP2_MODE"]) if env.get("P8UP2_MODE") else None)
    irow, ipitch, opitch = w * 8, wst * 8, owst * 8
    ipl, opl = h2 * ipitch, oh2 * opitch
    dx, do = int(env.get("P8UP2_DX", 2)), 2  # an output window is always ping-pong on the core (aiehlc refuses 1)
    row_ok = mode == 0 or ppc == 1  # one input row per load: the column's walk stays within 3 address dimensions
    if env.get("P8UP2_GL"):
        gl = int(env["P8UP2_GL"])
        gs = int(env.get("P8UP2_GS", 1))
        if gl not in (1, rb) or gl % gs or (gl != 1 and not row_ok):
            raise GeoError(f"layer {layer}: P8UP2_GL {gl} / P8UP2_GS {gs}: GL is 1 or the {rb} input rows of a core "
                           f"(the latter in mode 0 or with one plane per core), GS divides GL")
    elif (dx + 4 * do) * rb * ppc * irow <= PORT_BYTES:
        gl = gs = 1
    else:
        fit = [g for g in range(1, rb + 1) if rb % g == 0 and (dx + 4 * do * (rb // g)) * ppc * irow <= PORT_BYTES]
        if not row_ok or not fit:
            raise GeoError(f"layer {layer}: a core's {ppc} plane(s) x {rb} input rows do not fit the port buffers "
                           f"({PORT_BYTES} B at depths {dx} / {do}) in a form the shim can walk (mode {mode})")
        gl, gs = rb, fit[0]
    if gs > 64:
        raise GeoError(f"layer {layer}: {gs} output blocks per core and image (a BD iterates at most 64)")
    pm = int(mode == 0 and ppc > 1 and rb > 1 and gl == 1)
    # byte strides of the two mesh axes: pm (dim 0 of the layouts) and pn (dim 1)
    if mode == 0:
        xs, zs = (ppc * ipl, 4 * ppc * ipl), (ppc * opl, 4 * ppc * opl)
    elif mode == 1:
        xs, zs = (rb * ipitch, ppc * ipl), (2 * rb * opitch, ppc * opl)
    else:
        xs, zs = (rb * ipitch, 4 * rb * ipitch), (2 * rb * opitch, 8 * rb * opitch)
    xbp, zbp = buffer_planes(layer, d)
    k = {"UP2_CB": cb, "UP2_H": h, "UP2_W": w, "UP2_MODE": mode, "UP2_PPC": ppc, "UP2_RB": rb, "UP2_OR": 2 * rb,
         "UP2_GL": gl, "UP2_GS": gs, "UP2_PM": pm, "UP2_IROW": irow, "UP2_OROW": 2 * irow, "UP2_IPITCH": ipitch, "UP2_OPITCH": opitch,
         "UP2_IPL": ipl, "UP2_OPL": opl, "UP2_XOFF": ipitch + 8, "UP2_ZOFF": opitch + 8,
         "UP2_XMS": xs[0], "UP2_XNS": xs[1], "UP2_ZMS": zs[0], "UP2_ZNS": zs[1],
         # which layout line: a dim of one element is left out (0: all dims, rows before planes; 1: PPC = 1;
         # 2: RB = 1; 3: both; 4: all dims, planes before rows = UP2_PM)
         "UP2_LAYOUT": 4 if pm else (1 if ppc == 1 else 0) + (2 if rb == 1 else 0)}
    for name, key, dflt in (("UP2_DX", "P8UP2_DX", 2), ("UP2_RING", "P8UP2_RING", 1)):
        if int(env.get(key, dflt)) != dflt:
            k[name] = int(env[key])
    t = {"P8UP2T_LAYER": layer, "P8UP2T_ZP": int(d["in_zp"]), "P8UP2T_XZ": int(d["in_buf_z"]),
         "P8UP2T_ZZ": int(d["out_buf_z"]), "P8UP2T_XBP": xbp, "P8UP2T_ZBP": zbp,
         "P8UP2T_IN_PLANE": int(d["in_blk"]), "P8UP2T_OUT_PLANE": int(d["out_blk"])}
    return k, t, d


def main(argv):
    if len(argv) < 2:
        sys.exit(__doc__)
    layer = int(argv[0])
    try:
        k, _t, _d = geometry(layer, os.path.join(argv[1], "layer%03d.npz" % layer))
    except GeoError as e:
        sys.exit(f"p8up2_defs.py: {e}")
    print(" ".join(f"--define {a}={b}" for a, b in {**COMMON, **k}.items()))


if __name__ == "__main__":
    main(sys.argv[1:])
