#!/usr/bin/env python3
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Geometry and define set of the instance-generic 3x3 stride-1 conv (inst_c3_kernel.cc band form and the
inst_c3q_kernel.cc pass form). One module for every user: inst_c3_gen_data.py, inst_c3q_gen_data.py,
inst_c3_test.cc (via the generated defines) and net_gen2.py.

usage: inst_c3_defs.py <layer> <layers dir>          -> one line of --define K=V tokens
       inst_c3_defs.py <layer> <layers dir> --geom   -> CB CO NR W ACT ADD

The layer's geometry comes from its npz (weight shape, out_chw, k, s, has_act, add); the layers dir is the
argument or the env NET_NPZ_DIR. Knobs are environment variables (the same ones the data generators read):
  INST3_WSTREAM (0)  streamed weights          INST3_NQ (auto)   weight blocks per plane
  INST3_ADD (0)      fused residual add         INST3_BAND2 (0)   two static band rows
  INST3_ROWB (auto)  output rows per block      INST3_N (20)      images per launch group (capped at 64 BD iterations)
  INST3_QP (0)       pass form (inst_c3q): sets QP, QPL, QPL3, XS0..XS2 and the pass-form RING_X / XWB
  INST3_CF, INST3_CH2 (unset)  kernel options, emitted only when set
  INST3_PRE (0)      conv leg of an add layer: ADD is emitted as 0 (the golden is the value before the add)
  INST3_NOADD_GOLD (0)  accepted for the pass generator's pre-add golden (no ADD define change)
  INST3_QP + INST3_ADD  pass form with the fused add: emits INST3_RRS / INST3_RSEG (the addend's segment rows)
  INST3_RH (1)       pass form: the image as RH launches of NR / RH rows (NR, XR, XS1, WCF, RRS are the part's; PLANE the image's)
  INST3_BQ (unset)   band form with the pass form's compute (inst_c3q_kernel.cc): emits BQ, XS0, XS1
  INST3_WONCE (unset) pass form: the column's weight blocks once (WCF = OPC x NQ blocks), held in the MemTile and replayed per row
  INST3_SLIM (unset) pass form: less core memory (patterns in registers, the gathered addend row of IPX bytes)
  INST3_DIRZ (unset) pass form: the row is requantized straight into the output block (table and add in place there)
  INST3_RPP (unset)  pass form: output rows per pass (one x block of RPP + 2 padded rows and one weight block serve RPP rows);
                     needs INST3_WONCE, no add, RPP dividing ROWB
  INST3_ADDP (unset) the fused add as a software-pipelined loop: 1 = two 32-lane chains per 64-byte step, 2 = four per 128 bytes
  INST3_LUTB (unset) pass kernel: the SiLU table's second array at DMb 0x7F400 (two memory banks), emitted only when set
  INST3_RBC (unset)  1 / 2: the addend as its own stream, weights as kernel constants (band kernel: WSTREAM 0; pass kernel: NQ 1)
Output tokens: CB CO NR W ACT XR IPX IPX2 PITCH PLANE BASE ROWB MESH COL0 ROW0 ROW1 N PASSES ROT_STEP GAP RING_W
WSTREAM NQ ADD BAND2 WRF WCF RING_X [XWB] FULLBAND [QP QPL QPL3 XS0 XS1 XS2] [CF CH2].
"""
import os
import re
import sys

import numpy as np

MESH = 4
COMMON = {
    "INST3_MESH": MESH, "INST3_COL0": 7, "INST3_ROW0": 0, "INST3_ROW1": 6,
    "INST3_PASSES": 4, "INST3_ROT_STEP": 7, "INST3_GAP": 4096, "RING_W": 1,
}
PORT_BYTES = 16384   # output port buffer bound used to choose ROWB (2 x ROWB x OPC x IPX)
MAX_BD_ITER = 64     # group size x output BD iterations
N_MAX = 20           # the sweep's launch group (the data generator and the test both read INST3_N)


def layers_dir(arg=None):
    d = arg or os.environ.get("NET_NPZ_DIR")
    if not d:
        sys.exit("inst_c3_defs: no layers dir (argument or NET_NPZ_DIR)")
    return d


def geometry(layer, npz_dir):
    """(CB, CO, NR, W, ACT, ADD) of a stride-1 3x3 conv, from the layer's npz (CB/CO in 8-plane units)."""
    dl = np.load(os.path.join(npz_dir, "layer%03d.npz" % layer))
    assert int(dl["layer_index"]) == layer and str(dl["kind"]) == "conv", f"layer {layer}: not a conv"
    assert int(dl["k"]) == 3 and int(dl["s"]) == 1, f"layer {layer} is not a stride-1 3x3 conv"
    cout, cin = dl["weight"].shape[0], dl["weight"].shape[1]
    assert dl["weight"].shape[2:] == (3, 3)
    assert cin % 8 == 0 and cout % 8 == 0
    nr, w = int(dl["out_chw"].shape[1]), int(dl["out_chw"].shape[2])
    assert (cout // 8) % MESH == 0 and nr % MESH == 0, "planes and rows must split over the mesh"
    return cin // 8, cout // 8, nr, w, int(dl["has_act"]), int(dl["add"])


def defs(layer, npz_dir, env=None):
    """The define set (ordered dict) of one layer under the knob environment."""
    env = os.environ if env is None else env
    cb, co, nr, w, act, add_npz = geometry(layer, npz_dir)
    wstream = int(env.get("INST3_WSTREAM", "0"))
    pre = env.get("INST3_PRE") == "1"
    want_add = int(env.get("INST3_ADD", "0"))
    if env.get("INST3_NOADD_GOLD") != "1" and not pre:
        assert add_npz == want_add, f"layer {layer}: npz add={add_npz} but INST3_ADD={want_add}"
    add = 0 if pre else want_add
    qp = env.get("INST3_QP") == "1"
    # rows shorter than one 8-px tile (HRNet 4 x 4 px): the pass kernel's one-tile loop serves them (its tile starts at
    # px 0; a padded row of one 64-byte slot takes its taps by shifting the slot). The band forms load 64 bytes at
    # 8 dx past the row's start: not written for such rows.
    assert w >= 8 or (qp and int(env.get("INST3_QPT", "1")) == 1), \
        f"layer {layer}: rows of {w} px (shorter than one 8-px tile) need the pass form with INST3_QPT 1"
    # row parts (pass form): the image runs as RH launches of NR / RH rows each, in place (the plane stride stays the
    # image's); every row-derived define below is the part's
    rh = int(env.get("INST3_RH", "1"))
    nr_img = nr
    if rh > 1:
        assert qp and nr % (rh * MESH) == 0, f"layer {layer}: INST3_RH={rh} needs the pass form and NR a multiple of {rh * MESH}"
        nr = nr // rh
    opc = co // MESH
    nrow = nr // MESH
    ipx = 8 * w
    wpad = -(-(w + 2) // 8) * 8
    pitch = 8 * wpad
    d = {"INST3_CB": cb, "INST3_CO": co, "INST3_NR": nr, "INST3_W": w, "INST3_ACT": act}
    d.update({"INST3_XR": nr + 2, "INST3_IPX": ipx, "INST3_IPX2": 8 * (w + 2), "INST3_PITCH": pitch,
              "INST3_PLANE": (nr_img + 2) * pitch, "INST3_BASE": pitch + 8})
    # output rows per block: the largest divisor of the core's rows whose double-buffered block fits the bound
    rowb = max(r for r in range(1, nrow + 1) if nrow % r == 0 and 2 * r * opc * ipx <= PORT_BYTES)
    if env.get("INST3_ROWB"):
        rowb = int(env["INST3_ROWB"])
    d["INST3_ROWB"] = rowb
    d.update(COMMON)
    d["INST3_WSTREAM"] = wstream
    cbs_nh = int(env["INST3_NQ"]) if env.get("INST3_NQ") else (2 if 9 * cb * 64 > 8192 else 1)
    d["INST3_NQ"] = cbs_nh
    d["INST3_ADD"] = add
    d["INST3_BAND2"] = int(env.get("INST3_BAND2", "0"))
    if wstream:
        d["INST3_WRF"] = 1
        d["INST3_WCF"] = nrow * opc * cbs_nh * 9 * (cb // cbs_nh) * 64
        if env.get("INST3_WONCE") == "1":  # pass form: one round of the column's blocks, held in the MemTile, replayed per row
            assert qp, "INST3_WONCE needs the pass form (INST3_QP)"
            d["INST3_WCF"] = opc * cbs_nh * 9 * (cb // cbs_nh) * 64
            d["INST3_WONCE"] = 1
    else:
        d["INST3_WRF"] = 2 * opc
        d["INST3_WCF"] = 9 * (cb // 2) * 64
    # MemTile ring of the input: the largest divisor (at most 7) of the core's padded row stream
    d["RING_X"] = max(r for r in range(1, 8) if (nrow + 2) % r == 0)
    if qp:  # pass form (inst_c3q): the x stream is one block per (row, plane-half), the dense row stride is XWB
        assert wstream and not d["INST3_BAND2"], "INST3_QP needs INST3_WSTREAM and no BAND2"
        d["INST3_XWB"] = cb * d["INST3_IPX2"]
        d["RING_X"] = max(r for r in range(1, 8) if (nrow * cbs_nh) % r == 0)
        rpp = int(env.get("INST3_RPP", "1"))
        if rpp > 1:  # RPP output rows per pass: NROW / RPP row groups x NQ passes are the core's x rounds
            assert env.get("INST3_WONCE") == "1" and nrow % rpp == 0 and d["INST3_ROWB"] % rpp == 0, \
                f"layer {layer}: INST3_RPP={rpp} needs INST3_WONCE and RPP dividing ROWB ({d['INST3_ROWB']})"
            d["RING_X"] = max(r for r in range(1, 8) if (nrow // rpp * cbs_nh) % r == 0)
    # the whole band (NROW + 2 padded rows) in local memory when it fits (12 KB), else a shifting 3-row band
    brow = cb * 8 * (w + 2) + 128
    d["INST3_FULLBAND"] = int((nrow + 2) * brow <= 12288)
    iters = nrow // rowb
    # the launch group: N images x output BD iterations per image <= 64
    d["INST3_N"] = min(int(env.get("INST3_N", N_MAX)), MAX_BD_ITER // iters)
    if qp:  # the pass form's own knobs (inst_c3q_kernel.cc); the x port shape is [CB][PLANE] (INST3_QPL)
        d.update({"INST3_QP": 1, "INST3_QPL": 1, "INST3_QPL3": 1, "INST3_XS0": cb,
                  "INST3_XS1": nr + 2, "INST3_XS2": pitch})
    if qp and add:  # pass form with the fused add: the addend row in NQ segments of PITCH / NQ bytes (one per pass)
        # with INST3_RPP the rounds of a core are NQ per group of RPP rows: a segment is RPP rows of the plane / NQ
        rpp_a = int(env.get("INST3_RPP", "1"))
        seg_al = 16 if rpp_a > 1 else 32  # the RPP form copies the segments in 16-byte steps
        assert (rpp_a * pitch) % (seg_al * cbs_nh) == 0 and (nr * cbs_nh) % rpp_a == 0, \
            f"layer {layer}: {rpp_a} row(s) of PITCH {pitch} do not split into {cbs_nh} segments of {seg_al}-B multiples"
        d["INST3_RRS"] = nr * cbs_nh // rpp_a
        d["INST3_RSEG"] = rpp_a * pitch // cbs_nh
    if env.get("INST3_BQ") == "1":  # band form with the pass form's compute (inst_c3q_kernel.cc): whole-pitch band rows
        assert wstream and d["INST3_BAND2"] and not qp and cbs_nh == 1 and w % 40 == 0, "INST3_BQ: WSTREAM 1, BAND2 1, NQ 1, W a multiple of 40"
        d.update({"INST3_BQ": 1, "INST3_XS0": nr + 2, "INST3_XS1": cb * pitch})
    if env.get("INST3_RBC") in ("1", "2"):  # the fused add with its own broadcast addend stream (weights as kernel constants)
        # band kernel: resident weights; pass kernel (INST3_QP): one weight block per plane, the stream defines stay
        assert add and ((qp and cbs_nh == 1) or not wstream), "INST3_RBC needs INST3_ADD=1 and resident weights (INST3_WSTREAM=0), or the pass form with NQ 1"
        d["INST3_RBC"] = int(env["INST3_RBC"])
        if env.get("RING_R"):
            d["RING_R"] = int(env["RING_R"])
    if env.get("INST3_CF"):
        d["INST3_CF"] = int(env["INST3_CF"])
    if env.get("INST3_CH2"):
        d["INST3_CH2"] = int(env["INST3_CH2"])
    # pass form (inst_c3q_kernel.cc): tile accumulator groups (QPT 5) and the aligned shuffle loads (QPSH 1); emitted only
    # when set, so the defaults build the committed kernel text
    if rh > 1:
        d["INST3_RH"] = rh  # a test define (the kernel sees only the part's NR / XR and the image's PLANE)
    if env.get("INST3_QPT") and int(env["INST3_QPT"]) != 1:
        d["INST3_QPT"] = int(env["INST3_QPT"])
    if env.get("INST3_QPSH") and int(env["INST3_QPSH"]) != 0:
        d["INST3_QPSH"] = int(env["INST3_QPSH"])
    if env.get("INST3_SLIM") == "1":  # pass form: patterns built in registers, the gathered addend row of IPX bytes
        assert qp, "INST3_SLIM needs the pass form"
        d["INST3_SLIM"] = 1
    if qp and int(env.get("INST3_RPP", "1")) > 1:
        d["INST3_RPP"] = int(env["INST3_RPP"])
    if env.get("INST3_ADDP") in ("1", "2"):  # the fused add as a software-pipelined loop: 2 (4) chains per 64 (128) byte step
        addp = int(env["INST3_ADDP"])
        assert add and (8 * w) % (64 * addp) == 0, "INST3_ADDP needs the fused add and rows of whole 64 x ADDP byte steps"
        d["INST3_ADDP"] = addp
    if env.get("INST3_LUTB") in ("1", "2"):  # pass kernel: the SiLU table's second array in another memory bank
        d["INST3_LUTB"] = int(env["INST3_LUTB"])
        if env.get("INST3_LUTB_AT"):  # the array's address when 0x7F400 is a port buffer's (a free kilobyte of the link)
            d["INST3_LUTB_AT"] = int(env["INST3_LUTB_AT"], 0)
    if env.get("INST3_DIRZ") == "1":  # pass form: requantize straight into the output block (no row buffer / copy pass)
        assert qp and (w % 8 == 0 or int(env.get("INST3_RPP", "1")) > 1), "INST3_DIRZ needs the pass form and W a multiple of 8 (or INST3_RPP)"
        d["INST3_DIRZ"] = 1
    return d


def main(argv):
    if len(argv) < 2:
        sys.exit(__doc__)
    layer = int(argv[0])
    npz = layers_dir(argv[1])
    if "--geom" in argv[2:]:
        print(*geometry(layer, npz)[:5], geometry(layer, npz)[5])
        return
    print(" ".join(f"--define {k}={v}" for k, v in defs(layer, npz).items()))


if __name__ == "__main__":
    main(sys.argv[1:])
