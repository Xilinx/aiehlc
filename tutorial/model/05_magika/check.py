#!/usr/bin/env python3
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Check a stage of the magika tutorial: `pyenv/bin/python -I check.py <stage>` from the tutorial directory.

Prints PASS, or one FAIL line per thing that is wrong; the exit status is 0 only for PASS.
  0 budget          1 fp32 reference     2 int8             3 first ELF
  4 TVM C           5 C stages (PC)      6 scalar kernel    7 vector kernel
  8 cheap launch    9 worker cores      10 4x4, 18K        11 scan
  a the appendix: template discovery
"""
import json
import os
import re
import sys

WORK = os.path.abspath("work")
GOAL = 18000  # files per second, stage 10


def load(name):
    path = os.path.join(WORK, name)
    if not os.path.isfile(path):
        return None, f"{path} is missing (the stage's script did not finish)"
    try:
        with open(path) as f:
            return json.load(f), None
    except ValueError as e:
        return None, f"{path} is not JSON: {e}"


def log(name):
    """The [mk] lines of a console log. The loader's own log lines can land in the middle of a board line."""
    path = os.path.join(WORK, name)
    if not os.path.isfile(path):
        return None, f"{path} is missing (run the stage's commands first)"
    text = open(path, errors="replace").read().replace("\r", "")
    text = re.sub(r"\[\d\d:\d\d:\d\d (?:DEBUG|INFO|WARNING|ERROR)\][^\n]*\n", "", text)
    return [l[l.index("[mk]"):] for l in text.split("\n") if "[mk]" in l], None


def stage_0():
    d, err = load("t0.json")
    if err:
        return [err]
    return [] if d.get("conv_mac") == 508 * 512 * 1280 else [f"conv MAC per file is {d.get('conv_mac')}, not 508 x 512 x 1280"]


def stage_1():
    d, err = load("t1.json")
    if err:
        return [err]
    bad = []
    n = d.get("test_files", 0)
    if n < 40:
        bad.append(f"test set has {n} files, need at least 40")
    if d.get("calib_files", 0) < 40:
        bad.append(f"calibration set has {d.get('calib_files', 0)} files, need at least 40")
    if d.get("ort_agree") != n:
        bad.append(f"numpy vs onnxruntime top-1 {d.get('ort_agree')}/{n}, need all")
    if not d.get("ort_max_dp", 1.0) < 1e-4:
        bad.append(f"numpy vs onnxruntime max |dp| {d.get('ort_max_dp')}, need < 1e-4")
    if d.get("magika_agree") != n:
        bad.append(f"numpy vs magika package top-1 {d.get('magika_agree')}/{n}, need all")
    for fn in ("testset.txt", "calibset.txt", "test_feats.npy", "calib_feats.npy", "test_fp32_labels.npy"):
        if not os.path.isfile(os.path.join(WORK, fn)):
            bad.append(f"work/{fn} is missing")
    return bad


def stage_2():
    d, err = load("t2.json")
    if err:
        return [err]
    q, err = load("quant.json")
    if err:
        return [err]
    bad = []
    n = d.get("test_files", 0)
    if n < 40 or d.get("test_agree", 0) < 0.99 * n:
        bad.append(f"int8 vs fp32 top-1 {d.get('test_agree')}/{n}, need at least 99 %")
    rule = q.get("rule")
    tab = d.get("table", {})
    if rule not in tab or abs(tab[rule]["sx"] - q.get("sx", 0)) > 1e-12:
        bad.append("work/quant.json does not hold the sx of a rule of the calibration table")
    elif tab[rule]["agree"] != max(t["agree"] for t in tab.values()):
        bad.append(f"rule {rule} is not the best of the calibration table")
    return bad


def find(lines, pattern):
    for l in lines:
        m = re.search(pattern, l)
        if m:
            return m
    return None


def all_of(m, what, bad):
    """m: a match of 'a/b'; bad gets a line unless a == b > 0"""
    if not m:
        bad.append(f"no line for: {what}")
    elif m.group(1) != m.group(2) or int(m.group(2)) == 0:
        bad.append(f"{what}: {m.group(1)}/{m.group(2)}, need all")


def stage_3():
    lines, err = log("run_t3.log")
    if err:
        return [err]
    bad = []
    all_of(find(lines, r"RESULT stage 3: hello kernel.*?(\d+)/(\d+) values match"), "hello kernel values equal to the A78", bad)
    return bad


def stage_4():
    bad = []
    for name, pat, what in (("run_t4_x86.log", r"RESULT stage 4 x86: TVM C: top-1 vs fp32 (\d+)/(\d+)", "TVM C on the PC, top-1 vs fp32"),
                            ("run_t4.log", r"RESULT stage 4: TVM C on one A78 core: top-1 vs fp32 (\d+)/(\d+)", "TVM C on the A78, top-1 vs fp32")):
        lines, err = log(name)
        if err:
            bad.append(err)
        else:
            all_of(find(lines, pat), what, bad)
    return bad


def stage_5():
    lines, err = log("run_t5_x86.log")
    if err:
        return [err]
    bad = []
    for pat, what in ((r"prefix: (\d+) of", "int8 activations that differ from Python"), (r"conv: (\d+) of", "max/min values that differ from Python")):
        m = find(lines, pat)
        if not m or m.group(1) != "0":
            bad.append(f"{what}: {m.group(1) if m else 'no line'}, need 0")
    all_of(find(lines, r"labels: \d+/\d+ as Python int8, (\d+)/(\d+) as fp32"), "labels equal to fp32", bad)
    return bad


def board(step, mesh=None):
    lines, err = log(f"run_t{step}.log")
    if err:
        return None, [err]
    bad = []
    if not find(lines, rf"END stage {step}\b"):
        bad.append(f"the run did not reach its end (no '[mk] END stage {step}' line)")
    m = find(lines, rf"RESULT stage {step} mesh (\d+x\d+): bit-exact files (\d+)/(\d+) vs the A78 int8 reference \((\d+) values differ\); (\d+) values differ from Python")
    if not m:
        bad.append("no bit-exact RESULT line")
    else:
        if mesh and m.group(1) != mesh:
            bad.append(f"mesh is {m.group(1)}, this stage needs {mesh}: bash build.sh {step} {mesh.replace('x', ' ')}")
        if m.group(2) != m.group(3) or m.group(4) != "0":
            bad.append(f"AIE vs the A78 int8 reference: {m.group(2)}/{m.group(3)} files bit-exact, {m.group(4)} values differ; need all, 0")
        if m.group(5) != "0":
            bad.append(f"AIE vs Python: {m.group(5)} values differ, need 0")
    all_of(find(lines, rf"RESULT stage {step} mesh \S+ top-1 vs fp32 (\d+)/(\d+)"), "top-1 vs fp32", bad)
    return lines, bad


def stage_6():
    return board(6)[1]


def stage_7():
    return board(7)[1]


def stage_8():
    return board(8)[1]


def e2e(lines, step, bad):
    best = 0
    for l in lines:
        m = re.search(rf"E2E stage {step} mesh \S+ (\d+) host core\(s\).*?: (\d+) files/s.*labels vs fp32 (\d+)/(\d+)", l)
        if m:
            if m.group(3) != m.group(4):
                bad.append(f"end to end with {m.group(1)} host core(s): labels vs fp32 {m.group(3)}/{m.group(4)}, need all")
            best = max(best, int(m.group(2)))
    if not best:
        bad.append("no complete E2E line")
    return best


def stage_9():
    lines, bad = board(9)
    if lines:
        e2e(lines, 9, bad)
    return bad


def stage_10():
    lines, bad = board(10, "4x4")
    if lines:
        fps = e2e(lines, 10, bad)
        if fps and fps < GOAL:
            bad.append(f"end to end {fps} files/s, the goal is {GOAL}")
        m = find(lines, r"prefix of the cores vs the reference prefix: (\d+) of")
        if not m or m.group(1) != "0":
            bad.append(f"prefix of the cores vs the reference prefix: {m.group(1) if m else 'no line'} values differ, need 0")
    return bad


def stage_11():
    lines, bad = board(11, "4x4")
    d, err = load("t11.json")
    if err:
        return bad + [err]
    if d.get("scanned") != d.get("files") or not d.get("files"):
        bad.append(f"the board log has labels for {d.get('scanned')} of {d.get('files')} files")
    if d.get("agree", 0) < 0.9 * d.get("files", 0):
        bad.append(f"board vs magika package: {d.get('agree')}/{d.get('files')} labels equal, need at least 90 %")
    return bad


def stage_12():
    d, err = load("t12.json")  # written by T12_client.py
    if err:
        return [err]
    bad = []
    if not d.get("files") or d.get("agree") != d.get("files"):
        bad.append(f"labels over TCP equal to fp32: {d.get('agree')}/{d.get('files')}, need all")
    log = os.path.join(WORK, "run_t12.log")
    if not os.path.isfile(log):
        return bad + ["work/run_t12.log is missing: bash T12_deploy_network/T12_run.sh"]
    text = open(log, errors="replace").read().replace("\r", "")
    if not re.search(r"\[mk\] NET listening on \S+ port \d+", text):
        bad.append("the board log has no '[mk] NET listening' line")
    m = re.search(r"\[mk\] RESULT stage 12 mesh \S+ (\d+) requests, (\d+) files served over TCP", text)
    if not m:
        bad.append("the board log has no RESULT line of stage 12")
    elif int(m.group(1)) != d.get("requests"):
        bad.append(f"the board served {m.group(1)} requests, the client sent {d.get('requests')}")
    if "reply NOT sent" in text:
        bad.append("the board could not send a reply")
    return bad


def stage_a():
    net, err = load(os.path.join("net", "magika.net.json"))
    if err:
        return [err]
    d, err = load("a_match.json")
    if err:
        return [err]
    bad = []
    layers = net.get("description", {}).get("layers", [])
    recipes = net.get("plan", {}).get("recipes", {})
    if not layers:
        bad.append("the network description has no layer")
    for L in layers:
        if not recipes.get(str(L["index"]), {}).get("family"):
            bad.append(f"layer {L['index']} of the description has no planned family")
    if len(d.get("layers", [])) != len(layers):
        bad.append(f"work/a_match.json has {len(d.get('layers', []))} layers, the description {len(layers)}")
    for L in d.get("layers", []):
        if not L.get("templates"):
            bad.append(f"layer {L.get('layer')} (class {L.get('class')}) is served by no template")
    f, err = load("a_find.json")  # B5: the runtime API
    if err:
        return bad + [err]
    if not f.get("candidates"):
        bad.append("the runtime found no implementation for the conv")
    for name, n in f.get("differ", {}).items():
        if n != 0:
            bad.append(f"runtime implementation {name}: {n} values differ from the conv of T20")
    return bad


def main():
    stages = {str(i): globals()[f"stage_{i}"] for i in range(13)}
    stages["a"] = stage_a
    if len(sys.argv) != 2 or sys.argv[1] not in stages:
        sys.exit("usage: check.py <stage 0..12 | a>")
    bad = stages[sys.argv[1]]()
    for b in bad:
        print("FAIL", b)
    if bad:
        sys.exit(1)
    print(f"PASS stage {sys.argv[1]}")


if __name__ == "__main__":
    main()
