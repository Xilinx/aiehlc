#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Coverage of a network by the single-member generator: every layer through `run_gen.sh gen <N> <out>/L<NNN>`.

usage: gen_coverage.py <outdir> [--layers A..B | A,B,C] [--jobs 4] [--net FILE.net.json] [--run-gen SCRIPT]

Writes <outdir>/coverage.tsv and <outdir>/coverage.md: layer, name, class, shape, family, rule, the result and the
error (the whole generator output is <outdir>/L<NNN>.log). A layer that is not run is not in the table. A 3x3 layer
with more than 4 output planes per mesh column is generated as its output-channel legs (L<NNN>h0, h1 ...; family
"<family> xK legs"). A layer served by a template that registers itself by a description file
(src/aiednn/engine/gen/template_registry.py) is reported as "<family> (registered: scan)". Results:

  GEN OK     the generator wrote the member (the family's data generator reproduced the layer's integer formula from
             the layer file) AND the member's kernel and test pass the C preprocessor with the member's build
             defines: no #error of the family's geometry guards. Not a compile, not a board run.
  GEN FAIL   the generator refused the layer; the error is its last message.
  PP FAIL    the generator wrote the member, but the kernel or test stops at an #error (the geometry is outside
             what the family's kernel is written for); the error is that #error.
  NOT LAYER  the member was written and preprocesses, but the family's test makes its own data for a fixed geometry
             (FIXED_DATA): the member is not this layer.
Needs YE_NET and NET_NPZ_DIR (see ../run_gen.sh) and a C++ preprocessor (CXX, default g++).
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import net_json  # noqa: E402
import net_plan_rules  # noqa: E402
import template_registry  # noqa: E402


RESULTS = ("GEN OK", "GEN FAIL", "PP FAIL", "NOT LAYER")


def layer_list(text, n):
    if not text:
        return list(range(n))
    m = re.fullmatch(r"(\d+)\.\.(\d+)", text)
    return list(range(int(m.group(1)), int(m.group(2)) + 1)) if m else [int(v) for v in text.split(",")]


def error_line(text):
    """The line of a failed generator run that says why: the last assert / error / exit message."""
    lines = [ln.strip() for ln in text.splitlines() if ln.strip()]
    for ln in reversed(lines):
        if re.search(r"AssertionError|error:|Error|net_split:|inst_\w+:|refus", ln):
            return ln
    return lines[-1] if lines else "no output"


# families whose test makes its own data: (channels, rows, px) of the tensor the test is written for
FIXED_DATA = {"p8up": (512, 20, 20), "p8up67": (512, 40, 40)}


def preprocess(d):
    """The first #error of the member's kernel / test under its build defines ('' when there is none)."""
    with open(os.path.join(d, "build.env")) as fh:
        env = [ln.split(None, 1) for ln in fh.read().splitlines() if ln.strip()]
    defs = ["-D" + v for k, v in env if k == "DEFINE"]
    test = next(v for k, v in env if k == "TEST")
    srcs = [test] + sorted(f for f in os.listdir(d) if f.endswith("kernel.cc"))
    for src in srcs:  # -M -MG: headers of the tool chain that are not here are skipped, the #if logic still runs
        p = subprocess.run([os.environ.get("CXX", "g++"), "-std=c++20", "-E", "-M", "-MG", "-x", "c++", "-I", d]
                           + defs + [os.path.join(d, src)], capture_output=True, text=True)
        m = re.search(r"([^/\s:]+:\d+):\d+: error: #error (.*)", p.stderr)
        if m:
            return f"{m.group(1)}: #error {m.group(2)}"
    return ""


def member(run_gen, d, n, shape3, leg=None):
    """One member (a layer, or one output-channel leg of it) into directory d: (result, family, error, text)."""
    shutil.rmtree(d, ignore_errors=True)
    p = subprocess.run(["bash", run_gen, "gen", str(n), d] + (["--leg", leg] if leg else []),
                       capture_output=True, text=True)
    text = p.stdout + p.stderr
    if not (p.returncode == 0 and os.path.exists(os.path.join(d, "build.env"))):
        return "GEN FAIL", "", error_line(text)[:400], text
    with open(os.path.join(d, "build.env")) as fh:
        fam = next((ln.split()[1] for ln in fh if ln.startswith("FAMILY ")), "")
    err = preprocess(d)
    if err:
        return "PP FAIL", fam, err[:400], text
    if fam in FIXED_DATA and FIXED_DATA[fam] != shape3:
        c, h, w = FIXED_DATA[fam]
        return "NOT LAYER", fam, f"the {fam} test makes its own data for {c} channels, {h} x {w} px", text
    return "GEN OK", fam, "", text


def one(run_gen, out, n, shape3):
    """Layer n: (n, result, family, error, legs). A layer the generator runs as K launches over its output channels
    is generated leg by leg (L<NNN>h<k>); it is GEN OK when every leg is."""
    d = os.path.join(out, f"L{n:03d}")
    result, fam, err, text = member(run_gen, d, n, shape3)
    legs = 1
    m = re.search(r"runs as (\d+) launches over its output channels", text)
    if result == "GEN FAIL" and m:
        legs = int(m.group(1))
        for h in range(legs):
            result, fam, err, part = member(run_gen, f"{d}h{h}", n, shape3, f"h{h}")
            text += part
            if result != "GEN OK":
                err = f"leg h{h}: {err}"
                break
    with open(d + ".log", "w") as fh:
        fh.write(text)
    return n, result, fam, err, legs


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("out")
    ap.add_argument("--layers", default="")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--net", default=os.environ.get("NET_DESC_FILE") or os.path.join(HERE, "yolo26n_pose.net.json"))
    ap.add_argument("--run-gen", default=os.path.join(HERE, "..", "run_gen.sh"))
    a = ap.parse_args()
    net = net_json.or_exit(net_json.load, a.net)
    os.environ["NET_DESC_FILE"] = os.path.abspath(a.net)
    os.makedirs(a.out, exist_ok=True)
    todo = layer_list(a.layers, len(net.layers))
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        res = {r[0]: r for r in ex.map(lambda n: one(a.run_gen, a.out, n, tuple(net.layers[n]["geometry"]["in"])),
                                       todo)}
    rows, by = [], {}
    for n in todo:
        L = net.layers[n]
        planned, cls, rec, _, _ = net_plan_rules.planned_family(L)
        _, result, fam, err, legs = res[n]
        g = L["geometry"]
        shape = f"{g['in'][0]}->{g['out'][0]} {g['in'][1]}x{g['in'][2]}"
        scan = " (registered: scan)" if template_registry.is_scanned(fam or planned) else ""
        fam = (fam or planned) + scan + (f" x{legs} legs" if legs > 1 else "")
        rows.append((n, L["name"], cls, shape, fam, str(rec.get("rule")), result, err))
        c = by.setdefault(cls, dict.fromkeys(RESULTS, 0))
        c[result] += 1
    with open(os.path.join(a.out, "coverage.tsv"), "w") as fh:
        fh.write("layer\tname\tclass\tshape\tfamily\trule\tresult\terror\n")
        fh.writelines("\t".join(str(v) for v in r) + "\n" for r in rows)
    with open(os.path.join(a.out, "coverage.md"), "w") as fh:
        fh.write("| layer | name | class | shape | family | rule | result | error |\n" + "|---" * 8 + "|\n")
        fh.writelines("| " + " | ".join(str(v).replace("|", "/") for v in r) + " |\n" for r in rows)
        fh.write("\n| class | " + " | ".join(RESULTS) + " |\n|---|" + "---|" * len(RESULTS) + "\n")
        fh.writelines(f"| {cls} | " + " | ".join(str(by[cls][r]) for r in RESULTS) + " |\n" for cls in sorted(by))
    for cls in sorted(by):
        print(f"{cls:12s} " + "  ".join(f"{r} {by[cls][r]:3d}" for r in RESULTS))
    nok = sum(v["GEN OK"] for v in by.values())
    print(f"gen_coverage: {nok} of {len(rows)} layers GEN OK; table {os.path.join(a.out, 'coverage.md')}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
