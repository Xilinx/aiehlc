#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""HRNet-W32 as a network description file of the generated-kernel flow, and a probe of the existing kernel families.

usage:
  hrnet_net_json.py write --npz-dir <layer dir> --ye-net <engine net dir>/ye_net.json --out <file.net.json>
  hrnet_net_json.py probe --npz-dir <layer dir> --desc <file.net.json> --out <dir> [--all] [--json FILE]

write   The `description` section is made by src/aiednn/engine/gen/net_export_json.py (unchanged) from the layer
        files (hrnet_ref_layers.py / ref_layers.py) and the engine's buffer table. net_export_json.py itself cannot
        start a new network: it takes the `plan` section from an existing description of the same layer count. The
        plan written here is a CANDIDATE table, one recipe per layer from candidate() below (operator, kernel size,
        stride, fused add, channel count -> an existing family and define rule). No candidate has been compiled or
        run: every recipe carries note "candidate: generated on x86 only, never built or run", and its status is
        "pass" only because net_gen2.family_of refuses any other status.
probe   Runs the single-member generator (net_gen2.py --layers N --single, x86 Python only, no AIE compiler) on
        the first layer of every layer class (or on every layer with --all) with NET_DESC_FILE = the description,
        and records whether the family's data generator and define rule accept the layer. A family's data generator
        proves its integer formula against the layer file before it writes anything, so "accepted" means: the
        family's arithmetic reproduces the layer and its define rule gave a define set. It does NOT mean the member
        compiles, fits a core's memory or runs.

The candidate table is deliberately small and literal; the planner (plan step G3) replaces it.
"""
import argparse
import collections
import json
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, "..", "..", "..", ".."))
GEN = os.path.join(REPO, "src", "aiednn", "engine", "gen")
sys.path.insert(0, GEN)
import net_export_json  # noqa: E402
import net_json  # noqa: E402

NOTE = "candidate: generated on x86 only, never built or run"
ENV = {"AIEHLC_DM_MIN_STACK": "2048", "AIEHLC_PLAN_INPLACE": "1"}


def candidate(L):
    """(recipe, {net_gen2 table: value}) for one layer of the description: the existing family whose operator form
    matches (the closest yolo26m layer is named in the report, not here)."""
    g = L["geometry"]
    add = any(i.get("role") == "add" for i in L["inputs"])
    cout = g["out"][0]
    rec = {"cls": "", "env": dict(ENV), "explicit": {}, "launches": 1, "n": 20, "status": "pass", "note": NOTE}
    tabs = {}
    if L["op"] == "upsample":
        rec.update(cls="up", family="p8up", rule=None, env={})
    elif g["k"] == 1 and g["s"] == 1 and add:
        rec.update(cls="conv1x1-add", family="inst_w", rule="w")  # net_gen2.family_of turns it into inst_wa
        tabs["OVERRIDES"] = {"INSTW_ADD": 1}
    elif g["k"] == 1 and g["s"] == 1 and cout % 8:
        pad = -(-cout // 8)
        pad += (1 - pad) % 3  # inst_gen_data.geometry_plan: (CO - WP) % (MESH - 1) == 0 with one plane per column
        rec.update(cls="conv1x1-narrow", family="inst_cv", rule="cv_pad", explicit={"_CO_PAD": pad},
                   gen={"env": {"INST_CO_PAD": str(pad)}})
    elif g["k"] == 1 and g["s"] == 1:
        rec.update(cls="conv1x1-narrow", family="inst_cv", rule="cv_sweep")
    elif g["k"] == 3 and g["s"] == 1:
        rec.update(cls="conv3x3-s1", family="inst_c3", rule="c3")
    elif g["k"] == 3 and g["s"] == 2:
        rec.update(cls="conv3x3-s2", family="inst_s2", rule="s2", env={})
    else:
        rec = {"cls": "", "status": "open", "open_reason": f"no candidate family for {L['op']} k{g['k']} s{g['s']}"}
    return rec, tabs


def class_key(L):
    g = L["geometry"]
    add = int(any(i.get("role") == "add" for i in L["inputs"]))
    return f"{L['op']} k{g['k']} s{g['s']} {tuple(g['in'])}->{tuple(g['out'])} add={add}"


def write(a):
    desc = net_export_json.description(a.npz_dir, a.ye_net)
    recipes, tables = {}, {}
    for L in desc["layers"]:
        rec, tabs = candidate(L)
        recipes[str(L["index"])] = rec
        for name, val in tabs.items():
            tables.setdefault(name, {})[str(L["index"])] = val
    doc = {"format": net_json.FORMAT, "name": a.name, "data": net_export_json.data_section(), "description": desc,
           "plan": {"recipes": recipes, "tables": tables, "chain": {}}}
    net_json.dump(doc, a.out)
    fams = collections.Counter(r.get("family", "open") for r in recipes.values())
    print(f"hrnet_net_json: wrote {a.out}: {len(desc['layers'])} layers, {len(desc['tensors'])} tensors; "
          f"candidate families: {dict(fams)}")
    return 0


def last_error(text):
    lines = [t.strip() for t in text.strip().split("\n") if t.strip()]
    for t in reversed(lines):
        if "Error" in t or "error" in t or "assert" in t.lower():
            return t[:400]
    return lines[-1][:400] if lines else ""


def probe(a):
    net = net_json.load(a.desc)
    recipes = net.recipes()
    seen, todo = set(), []
    for L in net.layers:
        key = class_key(L)
        if a.all or key not in seen:
            todo.append((L["index"], key))
        seen.add(key)
    os.makedirs(a.out, exist_ok=True)
    env = dict(os.environ, NET_DESC_FILE=os.path.abspath(a.desc), NET_NPZ_DIR=os.path.abspath(a.npz_dir))
    rows = []
    for n, key in todo:
        out = os.path.join(a.out, f"L{n:03d}")
        shutil.rmtree(out, ignore_errors=True)
        p = subprocess.run([sys.executable, "-I", os.path.join(GEN, "net_gen2.py"), "--layers", str(n), "--single",
                            "--out", out, "--npz-dir", os.path.abspath(a.npz_dir), "--root", REPO],
                           env=env, capture_output=True, text=True)
        ok = p.returncode == 0
        fam = recipes[n].get("family", "open")
        msg = "" if ok else last_error(p.stderr or p.stdout)
        print(f"{'ACCEPT' if ok else 'REJECT'} layer {n} {net.layers[n]['name']} [{key}] family {fam}"
              f"{'' if ok else ': ' + msg}", flush=True)
        rows.append(dict(layer=n, name=net.layers[n]["name"], cls=key, family=fam, accepted=ok, message=msg))
        if not a.keep:
            shutil.rmtree(out, ignore_errors=True)
    print(f"PROBE {sum(r['accepted'] for r in rows)} of {len(rows)} accepted by the generator (x86, not compiled)")
    if a.json:
        with open(a.json, "w") as f:
            json.dump(rows, f, indent=1)
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("cmd", choices=["write", "probe"])
    ap.add_argument("--npz-dir", default=os.environ.get("NET_NPZ_DIR"), help="directory of layerNNN.npz")
    ap.add_argument("--ye-net", help="write: the engine's buffer table ye_net.json")
    ap.add_argument("--name", default="hrnet_w32_128")
    ap.add_argument("--desc", help="probe: the description file")
    ap.add_argument("--out", required=True, help="write: the description file; probe: a work directory")
    ap.add_argument("--all", action="store_true", help="probe every layer, not one per class")
    ap.add_argument("--keep", action="store_true", help="probe: keep the generated member directories")
    ap.add_argument("--json", help="probe: write the result table to this file")
    a = ap.parse_args()
    if not a.npz_dir:
        ap.error("--npz-dir or NET_NPZ_DIR is needed")
    if a.cmd == "write":
        if not a.ye_net:
            ap.error("write needs --ye-net")
        return write(a)
    if not a.desc:
        ap.error("probe needs --desc")
    return probe(a)


if __name__ == "__main__":
    sys.exit(main())
