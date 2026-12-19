#!/usr/bin/env python3
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Geometry, knobs and define set of the ONE-LAUNCH wide 1x1 kernel (inst_wv_kernel.cc) for one YOLO engine layer.

usage: inst_wv_defs.py <layer> <layers dir>         -> one line of --define K=V tokens (the family's defs_script)
       inst_wv_defs.py <layer> <layers dir> --fit   -> the core's data-memory estimate, one line per buffer

The geometry comes from the layer's npz (weight shape, in_chw, out_chw, k, s, has_act, add, groups); the layers dir is
the argument or the env NET_NPZ_DIR. All output planes are computed in one launch: CO = COF planes, OPC = CO / 4 planes
per core, and the image's rows are split over the mesh rows (ROWS = NR / 4 per core).

Knobs. DEFAULT is the non-Q full-row form that passes on the board (layer 76): QFORM 0, XROW 1, XD 1, WD 2, XCAP 6144,
ROWB 1, RING_X 1, RING_W 1, RESW 0. PER_LAYER lists what a layer needs to fit the core's data memory. Environment
variables override both (the generator reads the same function, so the two never disagree):
  INSTW_QFORM INSTW_XROW INSTW_XD INSTW_WD INSTW_XCAP INSTW_ROWB INSTW_RING_X INSTW_RING_W INSTW_RESW
  INSTW_XREL=1    non-Q: release the input row before the SiLU table pass (the next row loads under it)
  INSTW_LUTB=1    the table's second array in another memory bank (DMb 0x7F400); 2: and its unused stack copy dropped
  INSTW_XINT=1    input blocks of the interior bytes only (IPX per plane instead of PITCH; W a multiple of 8)
  INSTW_LUTP=n    the SiLU table pass per n planes, under the next weight block's load (non-Q)
  INSTW_XROW=0 with INSTW_XD = NX + n (at most 4): n chunks of the next row load under the compute
  INSTW_WONCE=1   the column's weights once in the stream, held in the MemTile and replayed per row (as the engine)
  INSTW_CO_PASS   planes per launch (default: all COF planes)
  INSTW_DDR_LEAN=1  (the generators' --ddr-lean) fewer bytes through DDR per image, default off. (1) No weight byte
                  crosses DDR after the first launch: a layer whose stream of ROWS weight copies is larger than a
                  column's MemTile keeps (WKEEP bytes; it is then rung from DDR for every row of every image) takes
                  the one held round of INSTW_WONCE instead. (2) The input rows without their pad columns
                  (INSTW_XINT) wherever W is a multiple of 8. Layers whose stream is kept already, RESW layers and
                  a typed INSTW_WONCE / INSTW_XINT are left alone.
  INSTW_FIT_CHECK=0   do not refuse a layer whose estimate is above the data memory (LIMIT)
"""
import os
import sys

import numpy as np

MESH = 4
LIMIT = 65536 - 3072          # core data memory left for the stack and the port buffers: the build keeps 3072 B more
STACK = 2048                  # the build's stack (AIEHLC_DM_MIN_STACK=2048)
WKEEP = 491520                # a column's MemTile keeps a weight stream up to this size (kernel INSTW_WKEEP)
COMMON = {"INSTW_MESH": MESH, "INSTW_COL0": 7, "INSTW_ROW0": 0, "INSTW_ROW1": 6, "INSTW_N": 20, "INSTW_PASSES": 4,
          "INSTW_ROT_STEP": 7, "INSTW_GAP": 4096}
DEFAULT = {"QFORM": 0, "RESW": 0, "XROW": 1, "XD": 1, "WD": 2, "XCAP": 6144, "ROWB": 1, "RING_X": 1, "RING_W": 1, "ZH": 1,
           "XREL": 0, "LUTB": 0, "XINT": 0, "LUTP": 0, "WONCE": 0}  # opt-in speed knobs of the kernel (emitted only when set)
# the Q form (partial sums in accs, chunks of the row) where the whole non-Q row does not fit the data memory:
PER_LAYER = {
    # s1audit (2026-12-08, palmyra-25, GOLDEN PASS x2 each unless noted; us per image, before -> after):
    #   10: XREL (the next input row loads under the SiLU table pass) 808.9 -> 658.1 (engine 673.4)
    #   12: XD 2 (two row buffers fit: the next row loads under the compute) 253.3 -> 195.0 / 194.9 (engine 183.5);
    #       ROWB 2 + XREL at XD 1: 203.1; 105 / 110: twins of 12 (one GOLDEN run each, timing by twin)
    #   23: ROWB 2 + XREL 253.3 -> 229.3 / 229.1 (engine 136.1)
    #   76: XREL + LUTB 347.2 -> 319.1 / 319.1 (engine 245.3)
    #   20: two launches of 32 planes + XREL 661.0 -> 615.1 / 613.9; 31 / 66: XREL 346.9 -> 314.7 / 315.0
    # ring (2026-12-08, palmyra-25, runtime 61c9afe4fc68, GOLDEN PASS x2 each): RING_X 2 = the input row through a MemTile
    # ring of TWO blocks. It pays where the weights also come from DDR for every row (no WONCE) and the row has one core
    # buffer or chunks at depth NX + 1: with a ring of one block the row's refill waited behind the weight traffic.
    #   20: 408.4 -> 388.6 / 388.5 (stamps: x wait 0.5 k of 356 k cycles left)     76: 242.8 -> 224.6 / 224.9 (ring 3: 226.7 / 226.1)
    #   10: with the --single table knob 658.1 -> 562.3 / 562.7 (pass step); the knob moved here from net_gen2 SINGLE_KNOBS
    # NOT a lever (measured, not set): 12 (XD 2: the next row already loads under the compute) 169.6 -> 171.4 / 171.3;
    #   31 (WONCE: the shim carries only x; stamps: x wait 10.9 k of 158 k with ring 1 AND ring 2 = the MemTile-to-core
    #   transfer after the release, the go-lock gap grows 23 k -> 27 k) 189.4 -> 192.9 / 192.8.
    10: {"RING_W": 3, "XREL": 1, "RING_X": 2},  # 24 x 32 planes, 160 rows: 321 w chunks per column, ring 3 (107 starts); inst_w 944
    # wvx (2026-12-08, palmyra-25, GOLDEN PASS x2 each; us per image before -> after, engine):
    #   XINT = input blocks of the interior bytes only (9 % / 17 % fewer bytes at 80 / 40 px): it makes the room below.
    #   12 / 105 / 110: XINT + XD 2 + LUTB 2: 195.0 -> 169.7 / 169.6, 169.7 / 169.6, 169.6 / 169.5 (engine ~183)
    #   23: XINT + XD 2 (two interior rows fit exactly) + the table pass per plane pair: 229.3 -> 206.3 / 205.6
    #       (engine 136.1; LUTB 2 on top: 205.9, no gain; the weight stream per row is the limit)
    #   76: XINT + the row as 3 chunks at depth 4 (one chunk of the next row loads under the compute) + XREL:
    #       (LUTB 1 as before) 319.1 -> 242.8 / 242.8 (engine 245.3). ROWB 2 instead: 303.0 / 301.9; WD 3 + LUTB 2 on
    #       top: 245.6 / 245.4 (worse)
    #   20: ONE launch of all 64 planes (XINT makes the 20 KB of z fit; LUTB 2 keeps the stack at 1344 B):
    #       614.5 (two launches) -> 408.2 / 408.6 (engine 436.9)
    #   31 / 66: XINT + XREL + a third weight buffer + LUTB 2 (stack 1216 B): 315 -> 291.3 / 292.4, 291.4 / 291.2
    #       (engine ~224); 78 / 88: twins of them (same geometry and knobs), not built
    #   92 (no entry): chunks at depth 3 measured 202.7 / 202.5 against 204.1: not kept
    # wrow (2026-12-08, palmyra-25, GOLDEN PASS x2 each; us per image before -> after, engine):
    #   WONCE = the column's weights ONCE in the stream, held in the MemTile and replayed per row (what the engine does;
    #   before, ROWS copies came from DDR through a depth-1 MemTile ring for every row). Set INSTW_WONCE=0 to go back.
    #   92: WONCE 204.1 -> 136.6 / 136.5; + the row as 2 chunks at depth 3 + XREL: 126.1 / 126.1 (engine 98.0);
    #       the Q form (XCAP 12288 = 2 chunks, XD 2) with WONCE: 125.2 / 125.2; + WD 4 (four 4 KB weight slots):
    #       120.2 / 120.2 = the entry; RING_W 3 without WONCE: 151.7 / 152.1
    #   23: WONCE 206.0 -> 144.7 / 144.6; + LUTB 2 (the table pass is on the critical path now): 134.2 / 134.1 (engine 136.1)
    #   31 / 66: WONCE 291.5 -> 189.4 / 189.4, 189.4 / 189.5 (engine ~224); 78 / 88: twins (same geometry and knobs)
    #   58: WONCE 342.4 -> 320.4 / 320.5; + XINT + 4 chunks of 32 interior planes (XCAP 12288; half the partial-sum
    #       round trips of 8 chunks): 256.7 / 256.7 (engine 287.2)
    #   68: WONCE 683.5 -> 661.4 / 661.2 (engine 607.4; 4 chunks do not fit: x 2 x 20 KB + accs 20 KB + z 10 KB)
    #   (RING_W in the entries of 58 / 68 is unused with WONCE: the weights are held, not ringed)
    92: {"QFORM": 1, "XROW": 0, "XCAP": 12288, "XD": 2, "WD": 4, "WONCE": 1},
    12: {"XINT": 1, "XD": 2, "LUTB": 2},
    105: {"XINT": 1, "XD": 2, "LUTB": 2},
    110: {"XINT": 1, "XD": 2, "LUTB": 2},
    23: {"XINT": 1, "XD": 2, "XREL": 1, "LUTP": 2, "LUTB": 2, "WONCE": 1},
    76: {"XINT": 1, "XROW": 0, "XCAP": 11264, "XD": 4, "XREL": 1, "LUTB": 1, "RING_X": 2},
    20: {"XINT": 1, "XREL": 1, "RING_W": 3, "LUTB": 2, "RING_X": 2},   # 321 w chunks per column: ring 3 (107 starts)
    58: {"QFORM": 1, "XROW": 0, "XD": 2, "RING_W": 7, "LUTB": 1, "XINT": 1, "XCAP": 12288, "WONCE": 1},   # LUTB: 349.2 -> 342.4 / 342.5 (engine 287.2)
      # Cin 1024: a 49 KB row; Q: 48 KB; 1281 w chunks: ring 7 (183 starts)
    # 31, 66, 78, 88: the non-Q whole row (the static parameter copy fits; the Q form of 31 has no DMA channel left)
    31: {"XINT": 1, "XREL": 1, "WD": 3, "LUTB": 2, "WONCE": 1}, 66: {"XINT": 1, "XREL": 1, "WD": 3, "LUTB": 2, "WONCE": 1},
    78: {"XINT": 1, "XREL": 1, "WD": 3, "LUTB": 2, "WONCE": 1}, 88: {"XINT": 1, "XREL": 1, "WD": 3, "LUTB": 2, "WONCE": 1},
    # 106 (512 -> 256, 40 px; the --single CLI only: net_gen2 SINGLE_FAMILY): layer 23's knobs. 89.1 / 89.1 us (inst_w Q
    # form 86.2), 72.1 / 72.0 with the decoupled chunk pump of net_gen2 SINGLE_ENV (engine 75.9), GOLDEN PASS x2 each
    106: {"XINT": 1, "XD": 2, "XREL": 1, "LUTP": 2, "LUTB": 2, "WONCE": 1},
    68: {"QFORM": 1, "XROW": 0, "XD": 2, "XCAP": 11264, "RING_W": 7, "LUTB": 1, "WONCE": 1},   # LUTB: 708.9 -> 683.9 / 683.2 (engine 607.4)
     # 58 KB; 1281 w chunks: ring 7 (NOT built: 3 failed builds, ring 1 / 2 / 3)
}


def fail(msg):
    sys.exit("inst_wv_defs: " + msg)


def npz_path(layer, layers):
    return os.path.join(layers, "layer%03d.npz" % layer)


def geometry(layer, layers):
    """CB (input planes), CO (output planes), NR, W, ACT (SiLU) of a stride-1 1x1 conv without add, from its npz."""
    d = np.load(npz_path(layer, layers))
    if int(d["layer_index"]) != layer or str(d["kind"]) != "conv":
        fail(f"layer {layer}: {npz_path(layer, layers)} is not that conv")
    if not (int(d["k"]) == 1 and int(d["s"]) == 1 and int(d["add"]) == 0 and int(d["groups"]) == 1):
        fail(f"layer {layer} is not a stride-1 1x1 conv without add or groups")
    cin, nr, w = d["in_chw"].shape
    cout = d["out_chw"].shape[0]
    if cin % 8 or cout % 8 or tuple(d["out_chw"].shape[1:]) != (nr, w):
        fail(f"layer {layer}: channels {cin} -> {cout} must be multiples of 8, the same rows and px in and out")
    return {"LAYER": layer, "NAME": str(d["name"]), "CB": cin // 8, "CO": cout // 8, "NR": nr, "W": w,
            "ACT": int(d["has_act"])}


def knobs(layer, layers, g=None):
    """The resolved knobs of one layer: DEFAULT, then PER_LAYER, then the INSTW_* environment variables."""
    g = g or geometry(layer, layers)
    k = dict(DEFAULT)
    k.update(PER_LAYER.get(layer, {}))
    for name in DEFAULT:
        if os.environ.get("INSTW_" + name):
            k[name] = int(os.environ["INSTW_" + name])
    k["CO"] = int(os.environ.get("INSTW_CO_PASS", k.get("CO", g["CO"])))
    if os.environ.get("INSTW_DDR_LEAN") == "1":
        # measured as members of a network program (yolo26m, B 64, palmyra, 2026-12-10; hash-exact, us per image):
        #   XINT   68: 661.5 -> 653.9, 0.66 MB of input per image less; 10 (with WONCE): 554.0 -> 553.2, 0.25 MB less
        #   WONCE  76: 221.9 -> 199.5, 1.98 MB of weights per image less; 20: 380.3 -> 363.0, 3.94 MB less;
        #          10: 555.5 -> 554.0, 1.97 MB less
        if not k["XINT"] and g["W"] % 8 == 0 and not os.environ.get("INSTW_XINT"):
            k["XINT"] = 1
        if ddr_lean_wonce(g, k):
            k["WONCE"] = 1
    return k


def ddr_lean_wonce(g, k):
    """True when the layer's weights would cross DDR for every image (the column's stream of ROWS copies is not
    kept in the MemTile) and the one held round (WONCE) is not chosen yet."""
    if k["WONCE"] or k["RESW"] or os.environ.get("INSTW_WONCE"):
        return False
    return derived(g, k)["WTOT"] > WKEEP


def derived(g, k):
    """The kernel's #define arithmetic (inst_wv_kernel.cc) and the core's data memory, in bytes."""
    layer, cb, co, nr, w = g["LAYER"], g["CB"], k["CO"], g["NR"], g["W"]
    if co % MESH or nr % MESH or co > g["CO"]:
        fail(f"layer {layer}: planes {co} must split over the mesh and be at most {g['CO']}; rows {nr} too")
    wpad = -(-(w + 2) // 8) * 8
    pitch, ipx = 8 * wpad, 8 * w
    opc, rows, nt = co // MESH, nr // MESH, (w + 7) // 8
    xp = k["XCAP"] // pitch
    if xp < 1 or cb % xp:
        fail(f"layer {layer}: Cin/8 = {cb} is not a multiple of the chunk planes {xp} (XCAP {k['XCAP']} / PITCH {pitch})")
    xw = ipx if k.get("XINT") else pitch         # bytes of one plane in an input block
    if k.get("XINT") and w % 8:
        fail(f"layer {layer}: XINT needs W a multiple of 8 (W {w})")
    nx, xch, wblk = cb // xp, xp * xw, cb * 64
    psz = (opc * 48 + 256 + 63) // 64 * 64      # bias (int32 x 8 per plane), multiplier (int16), SiLU table
    qform, resw = k["QFORM"], k["RESW"]
    wqb = xp * 64                                # Q form: one weight block; one port window holds it and the params
    if qform and psz > wqb:
        fail(f"layer {layer}: the parameter block ({psz} B) is larger than one Q weight block ({wqb} B): raise XCAP")
    pwin = wqb if qform else wblk                # the port has one window size
    if not qform and psz > pwin:
        fail(f"layer {layer}: the parameter block ({psz} B) is larger than one weight block ({pwin} B)")
    xrow = 0 if qform else k["XROW"]             # the Q form loads chunks; XROW is the non-Q whole row
    if not qform and not xrow and k["XD"] < nx:
        fail(f"layer {layer}: the non-Q chunks of a row need XD >= {nx} (got {k['XD']}); use XROW=1 or the Q form")
    per_row = opc * nx * wqb if qform else opc * wblk
    wonce = k.get("WONCE", 0)
    wtot = pwin + (per_row if resw or wonce else rows * per_row)  # the column's whole stream (kernel INSTW_WTOT)
    mem = {"stack": STACK,
           "params copy": 0 if resw else psz,
           "w ports": wtot if resw else k["WD"] * pwin,
           "x": k["XD"] * cb * xw if xrow else k["XD"] * xch,
           "z": 2 * k["ROWB"] * (opc // k["ZH"]) * ipx,
           "accsA/B": opc * nt * 256 if qform else 0}
    # the w port of a column: the parameter block, then one chunk per (row, [chunk,] plane). The MemTile ring must divide
    # the chunk count and a channel start repeats at most 256 times (DataflowPlan refuses otherwise)
    chunks = 1 + rows * opc * (nx if qform else 1)
    ring = k["RING_W"]
    if not wonce and (chunks % ring or chunks // ring > 256):   # WONCE: one held round, no ring
        fail(f"layer {layer}: the w stream has {chunks} chunks per column: RING_W {ring} must divide it and give <= 256 starts")
    total = sum(mem.values())
    if total > LIMIT and os.environ.get("INSTW_FIT_CHECK", "1") != "0":
        fail(f"layer {layer} needs {total} B of core data memory (> {LIMIT}): " +
             ", ".join(f"{a} {b}" for a, b in mem.items()) + "; use the Q form or a smaller XCAP / WD (or INSTW_FIT_CHECK=0)")
    return {"PWIN": pwin, "WQB": wqb, "PSZ": psz, "WBLK": wblk, "XP": xp, "NX": nx, "XCH": xch, "PITCH": pitch,
            "IPX": ipx, "OPC": opc, "ROWS": rows, "NT": nt, "WTOT": wtot, "MEM": mem, "MEM_TOTAL": total,
            "XROW": xrow, "QFORM": qform, "RESW": resw, "CO": co, "ZH": k["ZH"]}


def defines(layer, layers):
    g = geometry(layer, layers)
    g["LAYER"] = layer
    k = knobs(layer, layers, g)
    dv = derived(g, k)
    d = {"INSTW_CB": g["CB"], "INSTW_CO": k["CO"], "INSTW_NR": g["NR"], "INSTW_W": g["W"], "INSTW_ACT": g["ACT"],
         "INSTW_IPX": dv["IPX"], "INSTW_PITCH": dv["PITCH"], "INSTW_PLANE": (g["NR"] + 2) * dv["PITCH"],
         "INSTW_BASE": dv["PITCH"] + 8, "INSTW_XD": k["XD"], "INSTW_WD": k["WD"], "INSTW_ROWB": k["ROWB"],
         "INSTW_RING_X": k["RING_X"], "INSTW_RING_W": k["RING_W"], "INSTW_XROW": dv["XROW"], "INSTW_XCAP": k["XCAP"],
         "INSTW_QFORM": dv["QFORM"], "INSTW_RESW": dv["RESW"], "INSTW_ZH": dv["ZH"]}
    d.update(COMMON)
    for name in ("XREL", "LUTB", "XINT", "LUTP", "WONCE"):  # only when set: a layer without them keeps its define set
        if k.get(name):
            d["INSTW_" + name] = k[name]
    return d, g, k, dv


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    layer, layers = int(sys.argv[1]), sys.argv[2]
    d, g, k, dv = defines(layer, layers)
    if "--fit" in sys.argv[3:]:
        print(f"layer {layer} ({g['NAME']}): CB={g['CB']} CO={k['CO']} OPC={dv['OPC']} ROWS={dv['ROWS']} NX={dv['NX']} "
              f"QFORM={dv['QFORM']} XROW={dv['XROW']} XD={k['XD']} WD={k['WD']} total {dv['MEM_TOTAL']} B of {LIMIT}: "
              + ", ".join(f"{a} {b}" for a, b in dv["MEM"].items()))
    else:
        print(" ".join(f"--define {n}={v}" for n, v in d.items()))
