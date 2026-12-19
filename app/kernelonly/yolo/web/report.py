###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Collect the yolo engine's deploy + optimization record into one JSON report.

    python report.py [--work worklocal/yolo26] [--out report.json]

Sources (nothing is invented here -- every number comes from a file):
  runs     <work>/runs.json: [{name, model, gen, log, batch, note}] -- a generated
           net (ye_net.json, ye_plan.txt) and the board log of its run
  layers   per run: plan (ye_net.json) x measured "YE time layer" lines (board log)
  history  git log of app/kernelonly/yolo (the step-by-step record)
  docs     doc/design/yolo26n_optimization.md, yolo_fused_engine.md, yolo_aie_engine.md
           (rendered by the page as text)
"""
import argparse
import json
import math
import os
import re
import subprocess

PEAK_DOC = 16 * 256 * 1e9 * 2  # ops/s: the repo documents' 16 x 256 MAC/cycle x 1 GHz
PEAK_HW = 16 * 512 * 1e9 * 2  # ops/s: AIE2PS mmul<8,8,8> int8 retires 512 MAC/cycle/core (measured)
HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", ".."))

TIME_RE = re.compile(r"YE time layer +(\d+) .*? ([\d.]+) us .*?host arm +([\d.]+) sync +([\d.]+) \| busy +([\d.]+) "
                     r"compute +([\d.]+)")


def layer_macs(L):
    if L["kind"] not in ("conv", "dw"):
        return 0
    co, ho, wo = L["out_shape"]
    ci = L["in_shape"][0] if L["kind"] == "conv" else 1
    return co * ho * wo * ci * L["k"] ** 2


def ddr_bytes(L):
    """Bytes the layer's plan moves through DDR per image (reads incl. halo, writes, addend)."""
    p = L.get("plan")
    if not p:
        return 0
    if L["kind"] == "attn":
        rd = p["G"] * p["SLOT"] * 4
    elif p["sched"] == "chunk":
        rd = 4 * p["G"] * p["ROWS_IN"] * p["CBI"] * p["RINPX"] * 8
    else:
        rd = 4 * p["ROWS_IN"] * p["CBI"] * p["RINPX"] * 8
    out = math.prod(L["out_shape"])
    return rd + out * (2 if "add_buf" in L else 1)


def board_summary(txt):
    m = re.search(r"PERF SUMMARY yolo26 best ([\d.]+) ms per image", txt)
    chained = re.search(r"YE chained: (PASS|FAIL)", txt)
    iso = re.search(r"YE isolated: (PASS|FAIL)", txt)
    return dict(ms=float(m.group(1)) if m else None, chained=chained.group(1) if chained else None,
                isolated=iso.group(1) if iso else None, verdict="PASS" if "YE PASS" in txt else "FAIL",
                hash_fail=txt.count("HASH layer"))


def load_run(work, r):
    J = json.load(open(os.path.join(work, r["gen"], "ye_net.json")))
    txt = open(os.path.join(work, r["log"]), errors="replace").read()
    t = {int(m.group(1)): [float(x) for x in m.groups()[1:]] for m in TIME_RE.finditer(txt)}
    layers, macs, ddr = [], 0, 0
    for i, L in enumerate(J["layers"]):
        p = L.get("plan", {})
        mac = layer_macs(L)
        macs += mac
        ddr += ddr_bytes(L)
        wall, arm, sync, busy, comp = t.get(i, [None] * 5)
        layers.append(dict(i=i, name=L["name"], kind=L["kind"], k=L.get("k"), s=L.get("s"), inp=L["in_shape"],
                           out=L["out_shape"], mac=mac, ddr=ddr_bytes(L), wall=wall, busy=busy, compute=comp,
                           plan={k: p.get(k) for k in ("spatial", "sched", "KS", "CQ", "Q", "R", "G", "P", "RPP",
                                                       "WRES")} if p else None))
    s = board_summary(txt)
    ops = 2 * macs
    if s["ms"]:
        s["tops"] = ops / (s["ms"] * 1e-3) / 1e12
        s["pct_doc"] = 100 * ops / (s["ms"] * 1e-3) / PEAK_DOC
        s["pct_hw"] = 100 * ops / (s["ms"] * 1e-3) / PEAK_HW
    s.update(name=r["name"], model=r["model"], batch=r.get("batch"), note=r.get("note", ""), gmac=macs / 1e9,
             ddr_mb=ddr / 1e6, layers_total=len(layers),
             wall_sum=sum(x["wall"] or 0 for x in layers) / 1e3, busy_sum=sum(x["busy"] or 0 for x in layers) / 1e3,
             compute_sum=sum(x["compute"] or 0 for x in layers) / 1e3)
    by_kind = {}
    for x in layers:
        key = x["kind"] if x["kind"] != "conv" else f"conv k{x['k']}s{x['s']}"
        d = by_kind.setdefault(key, dict(n=0, wall=0.0, busy=0.0, mac=0))
        d["n"] += 1
        d["wall"] += (x["wall"] or 0) / 1e3
        d["busy"] += (x["busy"] or 0) / 1e3
        d["mac"] += x["mac"]
    s["by_kind"] = by_kind
    return dict(summary=s, layers=layers)


def git_history():
    try:
        out = subprocess.run(["git", "-C", REPO, "log", "--date=short", "--format=%h%x1f%ad%x1f%s%x1f%b%x1e", "--",
                              "app/kernelonly/yolo", "src/aietensorop/yoloengine"],   # + its path before the move
                             capture_output=True, text=True, timeout=30).stdout
    except Exception:
        return []
    hist = []
    for rec in out.split("\x1e"):
        f = rec.strip().split("\x1f")
        if len(f) >= 3:
            body = f[3].strip() if len(f) > 3 else ""
            body = "\n".join(l for l in body.splitlines() if not l.startswith("Co-Authored-By"))
            hist.append(dict(hash=f[0], date=f[1], subject=f[2], body=body.strip()))
    return hist


def build(work):
    runs = json.load(open(os.path.join(work, "runs.json")))
    rep = dict(peak_doc_tops=PEAK_DOC / 1e12, peak_hw_tops=PEAK_HW / 1e12, runs=[], history=git_history())
    for r in runs:
        try:
            rep["runs"].append(load_run(work, r))
        except FileNotFoundError as e:
            rep["runs"].append(dict(summary=dict(name=r["name"], model=r["model"], error=str(e)), layers=[]))
    docs = [os.path.join(REPO, "doc", "design", n)
            for n in ("yolo26n_optimization.md", "yolo_fused_engine.md", "yolo_aie_engine.md")]
    rep["design_md"] = "\n\n".join(open(d).read() for d in docs if os.path.exists(d))
    return rep


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", default=os.path.join(REPO, "worklocal", "yolo26"))
    ap.add_argument("--out", default=None)
    a = ap.parse_args()
    rep = build(a.work)
    s = json.dumps(rep, indent=1, default=float)
    if a.out:
        open(a.out, "w").write(s)
    else:
        print(s[:2000])


if __name__ == "__main__":
    main()
