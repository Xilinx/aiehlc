#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Output-channel split of a 3x3 stride-1 layer for net_gen2.py (the "h<k>" legs).

The 3x3 kernels (inst_c3_kernel.cc, inst_c3q_kernel.cc) take OPC = CO / MESH output planes per mesh column and only
OPC 1, 2 or 4 compile (the #error there). A layer with more planes per column (layer 94: 32 planes, OPC 8) runs as K
launches, each over 1/K of its output channels with its own fused add: part h takes output planes h*CO/K .. (h+1)*CO/K-1
(channels 8 x those), the weight / bias / multiplier rows of those channels, the matching out_p8 / add_p8 planes and
out_chw / add_chw channels, and add_blk 0 (the addend is block 0 of the part's own array). Everything else of the npz
is copied unchanged, so the part is the same layer for the generator (its layer index and kind are kept).

A layer whose channels the kernels cannot take as they are is given to the generators as a padded COPY of its layer
file (view): the kernels work on whole 8-channel planes, the 3x3 kernels on 1, 2 or 4 output planes per mesh column.
  input channels    not a multiple of 8 (85): zero weight columns up to the planes of in_p8 (the engine's P8 buffer
                    already has them), 1x1 and 3x3; 3x3: up to a multiple of 4 planes, the extra planes of the
                    input image at the border value (in_planes)
  output channels   3x3 only (the 1x1 family pads by INST_CO_PAD): zero-weight, zero-bias channels up to 4, 8, 16 or a
                    multiple of 16 planes (8 -> 32, 16 -> 32, 85 -> 128 channels). The pad channels of the golden
                    (out_p8) hold the value the layer's own integer formula gives for a zero accumulator (and, with a
                    fused add, an addend at its zero point): one constant, computed here, checked again by the family's
                    data generator, which compares its formula with out_p8 on every plane before it writes anything.
  fused add         the addend is given as block 0 of its own array (add_blk 0), as for an output-channel part.
The layer's own channels are never changed: the copy's real planes are the layer file's, so a member that passes on
the copy reproduces the layer bit for bit and writes PAD planes behind it (out_planes_real in the copy says how
many are the layer's own).

usage (as a module): c3_parts(layer, npz_dir) -> K ; write_part_npz(layer, npz_dir, h, K, out_dir) -> path
                     view(layer, npz_dir, out_dir) -> the directory to generate from (npz_dir when nothing changes)
"""
import os
import sys

import numpy as np

MESH = 4
MAX_OPC = 4                  # the largest OPC the 3x3 kernels take (1, 2 or 4 planes per mesh column)
CHANNEL_KEYS = ("weight", "bias_B", "mult_M", "out_chw", "add_chw")   # axis 0 = output channels
PLANE_KEYS = ("out_p8", "add_p8")                                    # axis 0 = output planes (8 channels each)


def _layer(layer, npz_dir):
    return np.load(os.path.join(npz_dir, "layer%03d.npz" % layer))


def c3_parts(layer, npz_dir):
    """K = the number of output-channel parts the layer needs: 1 unless it is a stride-1 3x3 conv whose planes per
    mesh column exceed MAX_OPC. K is the smallest power of two that brings CO / K / MESH within MAX_OPC."""
    dl = _layer(layer, npz_dir)
    if str(dl["kind"]) != "conv" or int(dl["k"]) != 3 or int(dl["s"]) != 1:
        return 1
    co = dl["weight"].shape[0] // 8
    k = 1
    while (co // k) // MESH > MAX_OPC:
        k *= 2
    if co % k or (co // k) % MESH or (co // k) // MESH not in (1, 2, 4):
        sys.exit(f"net_split: layer {layer}: {co} output planes cannot split into parts of OPC 1, 2 or 4 per mesh column")
    return k


def write_part_npz(layer, npz_dir, h, k, out_dir):
    """Writes <out_dir>/layer<NNN>.npz: output-channel part h of K (see the module doc). Returns its path."""
    dl = _layer(layer, npz_dir)
    if not 0 <= h < k:
        sys.exit(f"net_split: layer {layer}: part {h} of {k} does not exist")
    cout = dl["weight"].shape[0]
    c0, c1 = h * cout // k, (h + 1) * cout // k
    p0, p1 = c0 // 8, c1 // 8
    out = {}
    for name in dl.files:
        arr = dl[name]
        if name in CHANNEL_KEYS:
            arr = arr[c0:c1]
        elif name in PLANE_KEYS:
            arr = arr[p0:p1]
        elif name == "add_blk":
            arr = np.int64(0)
        out[name] = arr
    os.makedirs(out_dir, exist_ok=True)
    path = os.path.join(out_dir, "layer%03d.npz" % layer)
    np.savez(path, **out)
    return path


# ---- the padded copy of a layer file -----------------------------------------------------------------------------
def pad_planes(co):
    """The output planes a 3x3 layer of `co` planes runs with: 4, 8 or 16 (1, 2 or 4 per mesh column), above that a
    power-of-two multiple of 16 (the parts of c3_parts)."""
    t = MESH
    while t < co:
        t *= 2
    return t


def in_planes(cb, k):
    """The input planes a layer of `cb` planes (the planes of its P8 buffer) runs with. The 3x3 kernels read the
    input [planes][rows][pitch] in NQ equal groups of planes, and the compiler splits that tensor's first axis over
    the 4 mesh rows before the dataflow plan replaces the split (2 planes: a slice of 0 planes, "offset 0 is
    out-of-bounds"): the planes are padded up to a multiple of 4 (8 / 16 channels: 4 planes, 85 channels: 12).
    The pad planes have zero weights and hold the border value."""
    return -(-cb // MESH) * MESH if k == 3 else cb


def _rsr(t, s):
    return (t + (1 << (s - 1))) >> s


def pad_value(dl):
    """The stored value of a zero-weight, zero-bias output channel: the layer's formula on a zero accumulator, with
    the addend at its zero point when the layer has the fused add (inst_c3_gen_data.formula)."""
    s, s1 = int(dl["shift_S"]), int(dl["shift_S1"])
    t1 = max(-32768, min(32767, _rsr(0, s1)))
    p = max(-128, min(127, _rsr(t1 * int(dl["mult_M"][-1]), s - s1)))
    v = int(dl["silu_lut"][p + 128]) if int(dl["has_act"]) else p
    if int(dl["add"]):
        v = _rsr(v * int(dl["add_Av"]) + int(dl["add_zp"]) * int(dl["add_Aa"]) + int(dl["add_C"]), int(dl["add_SH"]))
        v = max(-128, min(127, v))
    return v


def _pad0(arr, n, value):
    """`arr` extended along axis 0 to n entries of `value`."""
    if arr.shape[0] >= n:
        return arr
    pad = np.full((n - arr.shape[0],) + arr.shape[1:], value, arr.dtype)
    return np.concatenate([arr, pad])


def view_arrays(dl):
    """The arrays of the padded copy of an open layer file, or None when the layer is taken as it is."""
    if str(dl["kind"]) != "conv" or int(dl["s"]) != 1 or int(dl["k"]) not in (1, 3) or int(dl["groups"]) != 1:
        return None
    k, add = int(dl["k"]), int(dl["add"])
    cout, cin = dl["weight"].shape[:2]
    cin_p = in_planes(dl["in_p8"].shape[0], k) * 8
    co_real = -(-cout // 8)
    cout_p = pad_planes(co_real) * 8 if k == 3 else cout
    # (an output-channel part gets add_blk 0 from write_part_npz: no copy for that alone)
    reblk = (k == 3 and bool(add) and "add_blk" in dl.files and int(dl["add_blk"]) != 0
             and cout_p // 8 // MESH <= MAX_OPC)
    if cin_p == cin and cout_p == cout and not reblk:
        return None
    out = {name: dl[name] for name in dl.files}
    w = dl["weight"]
    if cin_p != cin:
        wide = np.zeros((cout, cin_p) + w.shape[2:], w.dtype)
        wide[:, :cin] = w
        w = wide
        out["in_chw"] = _pad0(dl["in_chw"], cin_p, int(dl["in_zp"]))
        out["in_p8"] = _pad0(dl["in_p8"], cin_p // 8, dl["in_p8"][0, 0, 0, 0])   # a pad plane: all border value
    if cout_p != cout:
        v = pad_value(dl)
        planes = cout_p // 8
        out["bias_B"] = _pad0(dl["bias_B"], cout_p, 0)
        out["mult_M"] = _pad0(dl["mult_M"], cout_p, dl["mult_M"][-1])
        w = _pad0(w, cout_p, 0)
        out["out_chw"] = _pad0(dl["out_chw"], cout_p, v)
        nr, wpx = dl["out_chw"].shape[1:]
        o = _pad0(dl["out_p8"], planes, dl["out_p8"][0, 0, 0, 0])
        o[co_real:, 1:nr + 1, 1:wpx + 1, :] = v
        out["out_p8"] = o
        if add:
            az = dl["add_p8"][0, 0, 0, 0]
            out["add_p8"] = _pad0(dl["add_p8"], planes, az)
            out["add_p8"][co_real:, 1:nr + 1, 1:wpx + 1, :] = int(dl["add_zp"])
            out["add_chw"] = _pad0(dl["add_chw"], cout_p, int(dl["add_zp"]))
        out["out_planes_real"] = np.int64(co_real)
        out["pad_value"] = np.int64(v)
    out["weight"] = w
    if reblk:
        out["add_blk"] = np.int64(0)
    return out


def view(layer, npz_dir, out_dir):
    """The directory the generators read layer `layer` from: npz_dir, or <out_dir>/npz_view with the padded copy
    (see the module text). yolo26m has no such layer."""
    path = os.path.join(npz_dir, "layer%03d.npz" % layer)
    if not os.path.exists(path):
        return npz_dir
    arrays = view_arrays(np.load(path))
    if arrays is None:
        return npz_dir
    vdir = os.path.join(os.path.abspath(out_dir), "npz_view")
    os.makedirs(vdir, exist_ok=True)
    np.savez(os.path.join(vdir, "layer%03d.npz" % layer), **arrays)
    return vdir
