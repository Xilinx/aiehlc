#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Recipes of the yolo26m engine layers: the generated kernel, define set, data generator and launch count of the
run that passed on the board, with the measured time and its evidence. The table itself (RECIPES) is read from the
network description file yolo26m.net.json; this module holds the define rules of the kernel families.

usage:
  python3 net_recipes.py --check [--npz-dir DIR] [--ye-net FILE] [--task-dir DIR]
      For every "pass" layer whose passing run has a recorded define set, recompute the set (rule + explicit values)
      and compare it with the record; print one line per layer and the totals.
  python3 net_recipes.py --layer N [--npz-dir DIR]
      Print the define set of layer N (shell words).

Environment (defaults in brackets): NET_NPZ_DIR (the layer npz directory: layerNNN.npz, the engine references),
NET_YE_NET (the engine table ye_net.json: layer names and shapes), NET_TASK_DIR (the S2 task directory where the
recorded define sets are read from: "<tag> defs: --define K=V ..." lines in its *.txt files).
A layer's define set = the family rule applied to its geometry (from the npz) with the layer's explicit values
laid over it. Explicit values are the recorded keys the rule does not reproduce (listed in RECIPES[n]["explicit"]).
"""
import argparse
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401
import net_json  # noqa: E402

REGION = 60416           # core port-buffer region (bytes) with AIEHLC_DM_MIN_STACK=2048
MESH = 4

# ------------------------------------------------------------------ geometry -----------------------------------------
def geometry(layer, npz_dir):
    """Geometry of a conv layer from its engine reference npz: cb, co (8-channel planes), nr, w, act, k, s, add."""
    import numpy as np
    z = np.load(os.path.join(npz_dir, f"layer{layer:03d}.npz"), allow_pickle=True)

    def val(key, default=0):
        if key not in z.files:
            return default
        a = z[key]
        return a.item() if a.ndim == 0 else a

    cin, h, w = (int(v) for v in z["in_chw"].shape)     # the arrays hold the tensors: their shapes are the geometry
    cout, ho, wo = (int(v) for v in z["out_chw"].shape)
    return dict(cin=cin, cout=cout, cb=cin // 8, co=cout // 8, nr=h, w=w, ho=ho, wo=wo,
                act=int(val("has_act")), k=int(val("k", 1)), s=int(val("s", 1)), add=int(val("add")))


def _pitch(w):
    return 8 * (-(-(w + 2) // 8) * 8)

# ------------------------------------------------------------------ inst_cv (1x1 narrow) ------------------------------
def _cv_common(g):
    pitch = _pitch(g["w"])
    d = {"INST_CB": g["cb"], "INST_CO": g["co"], "INST_NR": g["nr"], "INST_W": g["w"], "INST_ACT": g["act"],
         "INST_IPX": 8 * g["w"], "INST_PITCH": pitch, "INST_PLANE": (g["nr"] + 2) * pitch, "INST_BASE": pitch + 8,
         "INST_MESH": MESH, "INST_COL0": 7, "INST_ROW0": 0, "INST_ROW1": 6, "INST_N": 20, "INST_PASSES": 4,
         "INST_ROT_STEP": 7, "INST_GAP": 4096, "RING_W": 1}
    return d


def _cv_rowb_sweep(d, split, xd):
    cb, ipx, nr, co = d["INST_CB"], d["INST_IPX"], d["INST_NR"], d["INST_CO"]
    opc = -(-co // 4)
    gs = min(4, opc)
    wp = -(-opc // gs) * gs
    best = None
    for r in range(1, nr // 4 + 1):
        if (nr // 4) % r:
            continue
        if xd * (cb // split) * ipx + cb * wp * 64 + 2 * r * wp * ipx <= REGION:
            best = r
    return best


def rule_cv_sweep(g, over):
    """sweepcv/defs_sw.py: SPLIT 1 (then 2, 4) and XD 2 (then 1) chosen first, ROWB the largest fitting divisor."""
    d = _cv_common(g)
    split, xd, rb = 1, 2, _cv_rowb_sweep(d, 1, 2)
    for sp, x in ((2, 2), (4, 2)):
        if rb is None:
            split, xd, rb = sp, x, _cv_rowb_sweep(d, sp, x)
    d.update({"INST_XD": xd, "INST_SPLIT": split, "INST_ROWB": rb, "RING_X": 4})
    d.update(over)
    return d


def rule_cv_rowb2(g, over):
    """rowb2/defs_i2.py: SPLIT 1, XD 2, RING_X from a per-layer table, ROWB the largest fitting divisor."""
    d = _cv_common(g)
    d.update({"INST_SPLIT": 1, "INST_XD": 2, "RING_X": {59: 2, 30: 2, 13: 4, 35: 5, 79: 2}.get(over.get("_LAYER"), 4)})
    opc = -(-d["INST_CO"] // 4)
    gs = min(4, opc)
    wp = -(-opc // gs) * gs
    best = None
    for r in range(1, d["INST_NR"] // 4 + 1):
        if (d["INST_NR"] // 4) % r == 0 and d["INST_XD"] * d["INST_CB"] * d["INST_IPX"] \
                + d["INST_CB"] * wp * 64 + 2 * r * wp * d["INST_IPX"] <= REGION:
            best = r
    d["INST_ROWB"] = best
    d.update({k: v for k, v in over.items() if not k.startswith("_")})
    return d


def rule_cv_pad(g, over):
    """sweep3/defs_pad.py: the sweepcv rule on a padded plane count (INST_CO = pad planes)."""
    g2 = dict(g)
    g2["co"] = over.get("_CO_PAD", g["co"])
    d = _cv_common(g2)
    d.update({"INST_XD": 2, "INST_SPLIT": 1, "INST_ROWB": _cv_rowb_sweep(d, 1, 2), "RING_X": 4})
    d.update({k: v for k, v in over.items() if not k.startswith("_")})
    return d

# ------------------------------------------------------------------ inst_w (wide 1x1) ----------------------------------
WIDE_COMMON = {"INSTW_MESH": 4, "INSTW_COL0": 7, "INSTW_ROW0": 0, "INSTW_ROW1": 6, "INSTW_N": 20,
               "INSTW_PASSES": 4, "INSTW_ROT_STEP": 7, "INSTW_GAP": 4096}


def _wide_base(g):
    """instw/defs.py (= instw2/defs.py): geometry, buffer positions, XD, WD, the 16 KB ROWB and the ring knobs."""
    cb, co, nr, w = g["cb"], g["co"], g["nr"], g["w"]
    pitch = _pitch(w)
    d = {"INSTW_CB": cb, "INSTW_CO": co, "INSTW_NR": nr, "INSTW_W": w, "INSTW_ACT": g["act"],
         "INSTW_IPX": 8 * w, "INSTW_PITCH": pitch, "INSTW_PLANE": (nr + 2) * pitch, "INSTW_BASE": pitch + 8}
    rows, opc = nr // MESH, co // MESH
    nx = cb // (6144 // pitch)
    d["INSTW_XD"] = min(nx + 1, 4)
    d["INSTW_WD"] = 4 if cb <= 64 else 2
    rowb = rows
    while rowb > 1 and (rows % rowb or 2 * rowb * opc * 8 * w > 16384):
        rowb -= 1
    d["INSTW_ROWB"] = rowb
    d["INSTW_RING_X"] = 1
    d["INSTW_RING_W"] = 1
    d.update(WIDE_COMMON)
    return d


def rule_w(g, over):
    """instw/defs.py: the 16 KB output-block rule (no Q form)."""
    d = _wide_base(g)
    d.update({k: v for k, v in over.items() if not k.startswith("_")})
    return d


def _wide_region_rowb(d, qform, wp_fixed):
    """wq/defs_w2.py rowb_rule: largest divisor of the rows whose port buffers fit the 60416 B region."""
    cb, pitch, nr, co, ipx, w = d["INSTW_CB"], d["INSTW_PITCH"], d["INSTW_NR"], d["INSTW_CO"], d["INSTW_IPX"], d["INSTW_W"]
    rows, opc = nr // MESH, co // MESH
    xp = 6144 // pitch
    xch = min(xp, cb) * pitch
    xd, wd = int(d["INSTW_XD"]), int(d["INSTW_WD"])
    wblk = xp * 64 if qform else cb * 64
    nt = (w + 7) // 8
    fixed = opc * nt * 256 if qform else 0
    best = None
    for r in range(1, rows + 1):
        if rows % r == 0 and xd * xch + wd * wblk + 2 * r * opc * ipx + fixed + wp_fixed <= REGION:
            best = r
    return best


def rule_w_rowb2(g, over):
    """wq/defs_w2.py (rowb2 rule, Q-aware): QFORM 1 sets XD = WD = 2; ROWB from the region rule."""
    d = _wide_base(g)
    qform = int(over.get("INSTW_QFORM", 0))
    if qform:
        d["INSTW_QFORM"] = 1
        d["INSTW_XD"], d["INSTW_WD"] = 2, 2
    for k in ("INSTW_XD", "INSTW_WD"):
        if k in over:
            d[k] = over[k]
    d["INSTW_ROWB"] = _wide_region_rowb(d, qform, 0)
    d.update({k: v for k, v in over.items() if not k.startswith("_")})
    return d


def rule_wp(g, over):
    """psplit/defs_p.py: one pass of CO = 8 output planes per launch (NPASS = output planes / 8), Q form, XD = WD = 2,
    ROWB from the region rule with the pass fixed part (accumulators, prefix, bias/multiplier patterns)."""
    d = _wide_base(g)
    cof = g["co"]
    co = int(over.get("_CO_PASS", 8))
    d.update({"INSTW_CO": co, "INSTW_NPASS": cof // co, "INSTW_QFORM": 1, "INSTW_XD": 2, "INSTW_WD": 2})
    rows, opc = g["nr"] // MESH, co // MESH
    d["INSTW_CO"] = co
    pitch, ipx, w, cb = d["INSTW_PITCH"], d["INSTW_IPX"], g["w"], g["cb"]
    xp = 6144 // pitch
    xch = min(xp, cb) * pitch
    nt = (w + 7) // 8
    fixed = opc * nt * 256 + opc * 48 + 256 + 64 * 16 + 512
    best = None
    for r in range(1, rows + 1):
        if rows % r == 0 and 2 * xch + 2 * xp * 64 + 2 * r * opc * ipx + fixed <= REGION:
            best = r
    d["INSTW_ROWB"] = best if best else rows
    d.update({k: v for k, v in over.items() if not k.startswith("_")})
    return d


# ------------------------------------------------------------------ inst_c3 (3x3 stride 1) -----------------------------
def rule_c3(g, over):
    """c3add/defs.py: the 3x3 stride-1 kernel. Its env knobs (WSTREAM, NQ, ADD, BAND2, ROWB) are explicit keys here."""
    cb, co, nr, w = g["cb"], g["co"], g["nr"], g["w"]
    nrow = nr // MESH
    opc = co // MESH
    ipx, wpad = 8 * w, _pitch(w)
    wstream = int(over.get("INST3_WSTREAM", 0))
    add = int(over.get("INST3_ADD", g["add"]))
    cbs_nh = int(over["INST3_NQ"]) if "INST3_NQ" in over else (2 if 9 * cb * 64 > 8192 else 1)
    rowb = max(r for r in range(1, nrow + 1) if nrow % r == 0 and 2 * r * opc * ipx <= 16384)
    rowb = int(over.get("INST3_ROWB", rowb))
    iters = nrow // rowb
    d = {"INST3_CB": cb, "INST3_CO": co, "INST3_NR": nr, "INST3_W": w, "INST3_ACT": g["act"],
         "INST3_XR": nr + 2, "INST3_IPX": ipx, "INST3_IPX2": 8 * (w + 2), "INST3_PITCH": wpad,
         "INST3_PLANE": (nr + 2) * wpad, "INST3_BASE": wpad + 8, "INST3_ROWB": rowb,
         "INST3_MESH": MESH, "INST3_COL0": 7, "INST3_ROW0": 0, "INST3_ROW1": 6, "INST3_N": min(20, 64 // iters),
         "INST3_PASSES": 4, "INST3_ROT_STEP": 7, "INST3_GAP": 4096, "RING_W": 1,
         "INST3_NQ": cbs_nh, "INST3_ADD": add, "INST3_BAND2": int(over.get("INST3_BAND2", 0)),
         "INST3_WSTREAM": wstream}
    if wstream:
        d["INST3_WRF"] = 1
        d["INST3_WCF"] = nrow * opc * cbs_nh * 9 * (cb // cbs_nh) * 64
    else:
        d["INST3_WRF"] = 2 * opc
        d["INST3_WCF"] = 9 * (cb // 2) * 64
    d["RING_X"] = max(r for r in range(1, 8) if (nrow + 2) % r == 0)
    brow = cb * 8 * (w + 2) + 128
    d["INST3_FULLBAND"] = int((nrow + 2) * brow <= 12288)
    d.update({k: v for k, v in over.items() if not k.startswith("_")})
    return d


def rule_s2(g, over):
    """inst_s2_gen_data.py / insts2/defs.py: the stride-2 kernel's run knobs; the geometry is in inst_params.h."""
    d = {"INST_S2_N": 20, "INST_S2_COL0": 7}
    d.update({k: v for k, v in over.items() if not k.startswith("_")})
    return d


RULES = {"cv_sweep": rule_cv_sweep, "cv_rowb2": rule_cv_rowb2, "cv_pad": rule_cv_pad, "w": rule_w,
         "w_rowb2": rule_w_rowb2, "wp": rule_wp, "c3": rule_c3, "s2": rule_s2}


# ------------------------------------------------------------------ the table ------------------------------------------
# RECIPES[n]: status ("pass" | "open"); for a pass layer: family (kernel stem), rule (key of RULES, or None),
# explicit (define values laid over the rule), env, gen (data generator), launches, us (per image, the run's own
# PERF SUMMARY), n (images per group), log (board log name), log_line, record ("<file>:<line>" of the define set),
# record_kind ("full" | "knob" | "none"), best_any_n20 (fastest N=20 PASS run of the layer, recorded or not) and note;
# for an open layer: open_reason.
# The recipe table {layer: recipe} is data: the "plan" section of the network description file beside this module
# (yolo26m.net.json; format: doc/plan/gennet_generalize.md section 7), with the layer's name / shape / add from its
# "description" section. net_desc.py --net <name> replaces the content for another network.
RECIPES = net_json.or_exit(lambda: net_json.default().recipes())


def defines_for(layer, npz_dir, recipes=None):
    """The define set of a pass layer: its family rule on the layer's geometry with the explicit values laid over."""
    ent = (recipes or RECIPES)[layer]
    if ent["status"] not in ("pass", "new"):  # "new": planned by rule (net_plan_rules.py), no board result yet
        raise ValueError(f"layer {layer} is open: {ent['open_reason']}")
    rule = RULES.get(ent["rule"]) if ent["rule"] else None
    over = dict(ent["explicit"], _LAYER=layer)
    if rule is None:
        return {k: v for k, v in over.items() if not k.startswith("_")}
    return rule(geometry(layer, npz_dir), over)


# ------------------------------------------------------------------ recorded define sets ------------------------------
def read_record(rel, line, task_dir):
    """The "<tag> defs: --define K=V ..." line `line` of the record file `rel` (relative to the S2 task directory)."""
    path = os.path.join(task_dir, rel)
    with open(path, errors="replace") as fh:
        text = fh.read().split("\n")[line - 1]
    m = re.match(r"^([A-Za-z0-9_]+) defs: (.*)$", text.strip())
    if not m:
        raise ValueError(f"{path}:{line} is not a define record")
    out = {}
    for k, v in re.findall(r"--define (\w+)=(\S+)", m.group(2)):
        out[k] = int(v) if re.fullmatch(r"-?\d+", v) else v
    return out


def check(npz_dir, task_dir):
    """Compare every pass layer's recomputed define set with its recorded one: {layer: (verdict, detail)}."""
    results = {}
    for n in range(len(RECIPES)):
        ent = RECIPES[n]
        if ent["status"] != "pass":
            continue
        verdict, detail = "NO-RECORD", ""
        if ent["record_kind"] == "full" and ent["record"]:
            rel, line = ent["record"].rsplit(":", 1)
            try:
                rec = read_record(rel, int(line), task_dir)
                mine = defines_for(n, npz_dir)
                bad = [k for k in rec if mine.get(k) != rec[k]]
                if ent["rule"] is None:
                    verdict = "NO-RULE"
                else:
                    verdict = "OK" if not bad else "MISMATCH"
                detail = ",".join(bad[:4])
            except (OSError, ValueError) as ex:
                verdict, detail = "UNREADABLE", str(ex)[:80]
        elif ent["record_kind"] == "knob":
            verdict = "KNOB-ONLY"
        results[n] = (verdict, detail)
    return results


def load_ye_rows(ye_net):
    """Rows of the engine table (ye_net.json): names and in/out shapes, to cross-check RECIPES and the geometry."""
    with open(ye_net) as fh:
        return json.load(fh)["layers"]


def summary(npz_dir, task_dir, ye_net=None):
    """Totals: pass / open, the measured us of the pass layers, the engine us of the same layers, the open list."""
    res = check(npz_dir, task_dir)
    rows = load_ye_rows(ye_net) if ye_net else None
    lines, tot_us, tot_eng, npass = [], 0.0, 0.0, 0
    for n in range(len(RECIPES)):
        ent = RECIPES[n]
        if ent["status"] == "pass":
            npass += 1
            tot_us += ent["us"]
            tot_eng += ent["engine_us"]
            verdict, detail = res.get(n, ("NO-RECORD", ""))
            name_ok = ""
            if rows is not None:
                g = geometry(n, npz_dir)
                ye = rows[n]
                if ye["name"] != ent["layer_name"]:
                    name_ok += " NAME-DIFF"
                if [g["cin"], g["nr"], g["w"]] != list(ye["in_shape"]) or [g["cout"], g["ho"], g["wo"]] != list(ye["out_shape"]):
                    name_ok += " GEOM-DIFF"
            lines.append(f"L{n:03d} {ent['family']:<9} n={ent['n']} P={ent['launches']} us={ent['us']:<8} "
                         f"eng={ent['engine_us']:<7} {verdict}{(' ' + detail) if detail else ''}{name_ok}")
        else:
            lines.append(f"L{n:03d} OPEN {ent['open_reason'][:110]}")
    open_layers = [n for n in range(len(RECIPES)) if RECIPES[n]["status"] != "pass"]
    lines.append(f"TOTAL layers={len(RECIPES)} pass={npass} open={len(open_layers)}")
    lines.append(f"TOTAL pass us={tot_us:.1f} engine us (same layers)={tot_eng:.1f} ratio={tot_us / tot_eng:.3f}")
    verdicts = {}
    for v, _ in res.values():
        verdicts[v] = verdicts.get(v, 0) + 1
    lines.append("CHECK " + " ".join(f"{k}={v}" for k, v in sorted(verdicts.items())))
    lines.append("OPEN " + " ".join(str(n) for n in open_layers))
    return "\n".join(lines)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--check", action="store_true", help="recompute and compare the define sets; print totals")
    ap.add_argument("--layer", type=int, help="print the define set of one pass layer")
    ap.add_argument("--npz-dir", default=os.environ.get("NET_NPZ_DIR"), help="layer npz directory")
    ap.add_argument("--ye-net", default=os.environ.get("NET_YE_NET"), help="engine table ye_net.json")
    ap.add_argument("--task-dir", default=os.environ.get("NET_TASK_DIR"), help="S2 task directory (record files)")
    a = ap.parse_args(argv)
    if not a.npz_dir:
        ap.error("set --npz-dir or NET_NPZ_DIR")
    if a.layer is not None:
        try:
            d = defines_for(a.layer, a.npz_dir)
        except ValueError as ex:
            sys.stderr.write(f"net_recipes.py: {ex}\n")
            return 2
        print(" ".join(f"--define {k}={v}" for k, v in d.items()))
        return 0
    if a.check:
        if not a.task_dir:
            ap.error("--check needs --task-dir or NET_TASK_DIR")
        print(summary(a.npz_dir, a.task_dir, a.ye_net))
        return 0
    ap.print_help()
    return 0


if __name__ == "__main__":
    sys.exit(main())
