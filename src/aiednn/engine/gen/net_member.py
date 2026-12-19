#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Textual member copy of one instance kernel, for a program with several members of one source (net2).

usage: net_member.py <kernel.cc> <prefix> NAME=value ... -o <out_kernel.cc> [--data <dir>] [--test <test.cc>] [--single-plan]

--single-plan: for a build with this member alone (aiehlc writes aiehlc_plan.h with aiehlc_plan_arrange); without it the
plan names are the per-kernel ones (aiehlc_plan_<kernel>.h, aiehlc_plan_arrange_<kernel>) of a multi-kernel build.

A build has one value per --define, so two members of one source with different geometry cannot share a build.
This writes a copy in which every member-owned name carries the prefix:
  (1) every macro #defined in the kernel, every NAME given on the command line, every name of the data headers
      (<dir>/inst_params.h macros, <dir>/inst_data.h arrays), and the kernel function (layer_inst -> layer_inst_<prefix>)
      get the prefix (whole-identifier replacement, in the kernel, in the data copies and in the test copy);
  (2) the NAME=value pairs are written as `#define <prefix>NAME value` lines at the top of the kernel copy, so the
      copy needs no --define (the aie_layout pragma takes single-token numeric macros: the values are literals);
  (3) the include lines of the stems inst_cv_kernel / inst_params / inst_data are renamed with the prefix too, and the
      plan header / arrange function (aiehlc_plan.h, aiehlc_plan_arrange) become the per-kernel names.
  (4) --shape-data, or the environment AIEDNN_SHAPE_DATA=1 (or a comma list of kernel stems, e.g. inst_c3q_kernel):
      the kernel copy in the shape-data form of src/aiednn/engine/family/shape_data.py -- the layer's values (shifts,
      add constants, parameter table) are read at run time from one object `<prefix>inst_par`, so members of one
      shape are one program text and `aiehlc --single-elf` emits it once for a program of several members. A
      family without rules, or a member the form does not take, keeps the default form (a line says why). Off by
      default: without the switch every output is as before.
Everything else is byte-identical. Refuses (exit 1) when a NAME does not occur in the kernel, or a value is not an
integer. Outputs (next to -o, prefix in the file name): <prefix>inst_cv_kernel.cc (= -o), and with --data
<prefix>inst_data.h, <prefix>inst_params.h; with --test <prefix>inst_cv_test.cc. Test-only names (INST_N, INST_COL0,
...) are not renamed: they stay --define values of the build.
"""
import os
import re
import sys

STEMS = ("inst_cv_kernel", "inst_params", "inst_data")


def die(msg):
    sys.stderr.write(f"net_member.py: error: {msg}\n")
    sys.exit(1)


def words(text):
    return set(re.findall(r"\b[A-Za-z_]\w*\b", text))


def shape_form(kernel, kstem, ktext, params_text, pairs):
    """The kernel text in the shape-data form (family/shape_data.py), the marker to fill in after the renaming and
    the member's parameter header (with the compact table of a member without activation); (ktext, None,
    params_text) when the family has no rules, is not in AIEDNN_SHAPE_DATA's list, or the member is refused."""
    want = os.environ.get("AIEDNN_SHAPE_DATA", "1")
    if want not in ("", "0", "1") and kstem not in want.split(","):
        return ktext, None, params_text
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "family"))
    import shape_data
    if kstem not in shape_data.RULES:
        return ktext, None, params_text
    try:
        ktext, params_text = shape_data.apply(kstem, ktext, params_text, pairs)
        return ktext, shape_data.MARK, params_text
    except shape_data.Refused as e:
        print(f"net_member: {os.path.basename(kernel)}: default form kept ({e})")
        return ktext, None, params_text


def main(argv):
    if "-o" not in argv or len(argv) < 4:
        sys.exit(__doc__)
    o = argv.index("-o")
    out_kernel = argv[o + 1]
    data_dir = test = None
    rest = argv[:o] + argv[o + 2:]
    if "--data" in rest:
        i = rest.index("--data")
        data_dir = rest[i + 1]
        del rest[i:i + 2]
    single_plan = "--single-plan" in rest  # one-member build: aiehlc_plan.h / aiehlc_plan_arrange keep their names
    rest = [a for a in rest if a != "--single-plan"]
    shape_data = "--shape-data" in rest or os.environ.get("AIEDNN_SHAPE_DATA", "") not in ("", "0")
    rest = [a for a in rest if a != "--shape-data"]
    if "--test" in rest:
        i = rest.index("--test")
        test = rest[i + 1]
        del rest[i:i + 2]
    if len(rest) < 2:
        sys.exit(__doc__)
    kernel, prefix = rest[0], rest[1]
    pairs = []
    for a in rest[2:]:
        if "=" not in a:
            die(f"expected NAME=value, got {a!r}")
        name, val = a.split("=", 1)
        if not re.fullmatch(r"[A-Za-z_]\w*", name) or not re.fullmatch(r"-?\d+", val):
            die(f"{a!r}: NAME must be an identifier and value an integer literal")
        pairs.append((name, val))
    if not prefix.endswith("_"):
        die("prefix must end with '_' (e.g. L13_)")

    ktext = open(kernel).read()
    kwords = words(ktext)
    for name, _ in pairs:
        if name not in kwords:
            die(f"NAME {name} does not occur in {kernel}")

    kdefs = set(re.findall(r"^\s*#\s*define\s+([A-Za-z_]\w*)", ktext, re.M))
    fn = re.findall(r"__global__\s+void\s+(\w+)\s*\(", ktext)
    if len(fn) != 1:
        die(f"expected one __global__ kernel in {kernel}, found {len(fn)}")
    fn = fn[0]
    rename = {}
    for n in kdefs | {n for n, _ in pairs}:
        rename[n] = prefix + n
    rename[fn] = f"{fn}_{prefix.rstrip('_')}"
    # the kernel's own file stem (inst_cv_kernel, inst_c3_kernel, ...) is renamed too: a test that includes the kernel
    # by its file name then includes the member copy
    kstem = os.path.basename(kernel)[:-3] if kernel.endswith(".cc") else os.path.basename(kernel)
    for s in STEMS + (kstem,):
        rename[s] = prefix + s
    # the kernel's plan header and its arrange function are per kernel (aiehlc_plan_<kernel>.h)
    if not single_plan:
        rename["aiehlc_plan"] = f"aiehlc_plan_{rename[fn]}"
        rename["aiehlc_plan_arrange"] = f"aiehlc_plan_arrange_{rename[fn]}"

    data_texts = {}
    if data_dir:
        for f in ("inst_params.h", "inst_data.h"):
            p = os.path.join(data_dir, f)
            if not os.path.exists(p):
                die(f"missing {p}")
            t = open(p).read()
            data_texts[f] = t
            for n in re.findall(r"^\s*#\s*define\s+([A-Za-z_]\w*)", t, re.M):
                rename.setdefault(n, prefix + n)
            for n in re.findall(r"static const \w+ (\w+)\[", t):
                rename.setdefault(n, prefix + n)

    mark = None
    if shape_data:
        ktext, mark, ptext = shape_form(kernel, kstem, ktext, data_texts.get("inst_params.h", ""), pairs)
        if mark:
            rename["inst_par"] = prefix + "inst_par"
            if "inst_params.h" in data_texts:  # (a member without an activation table: + its compact table)
                data_texts["inst_params.h"] = ptext
                for n in re.findall(r"static const \w+ (\w+)\[", ptext):
                    rename.setdefault(n, prefix + n)

    pat = re.compile(r"\b(" + "|".join(sorted(map(re.escape, rename), key=len, reverse=True)) + r")\b")

    def ren(text):
        return pat.sub(lambda m: rename[m.group(1)], text)

    defs = "".join(f"#define {prefix}{n} {v}\n" for n, v in pairs)
    head = (f"/* net_member.py: member {prefix[:-1]} of {os.path.basename(kernel)}; the NAME=value defines below replace\n"
            f"   the --define values of a single build (generated, do not edit) */\n")
    out_dir = os.path.dirname(os.path.abspath(out_kernel))
    os.makedirs(out_dir, exist_ok=True)
    ktext = ren(ktext)
    if mark:  # the line aiehlc --single-elf looks for (instance data), with the member's final names
        ktext = ktext.replace(mark, f"/* aiehlc instance data of {rename[fn]}, member prefix {prefix} */")
    with open(out_kernel, "w") as f:
        f.write(head + defs + ktext)
    print(f"net_member: {out_kernel}: kernel {fn} -> {rename[fn]}, {len(pairs)} define(s), "
          f"{len(rename)} renamed names")
    if data_dir:
        for fname, t in data_texts.items():
            with open(os.path.join(out_dir, prefix + fname), "w") as f:
                f.write(f"/* net_member.py: {prefix[:-1]} copy of {fname} (generated, do not edit) */\n" + ren(t))
            print(f"net_member: wrote {os.path.join(out_dir, prefix + fname)}")
    if test:
        with open(os.path.join(out_dir, prefix + os.path.basename(test)), "w") as f:  # the test keeps its own name
            f.write(ren(open(test).read()))
        print(f"net_member: wrote {os.path.join(out_dir, prefix + os.path.basename(test))}")


if __name__ == "__main__":
    main(sys.argv[1:])
