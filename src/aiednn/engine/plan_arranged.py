#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Bytes the plan's DDR arrangement writes per stream against the tensor's bytes.

usage: plan_arranged.py [--strict] <build output dir | aiehlc_plan*.h>...

`aiehlc_plan_arrange(arg, src, dst)` of a generated plan header writes stream `arg` in the order the plan's shim
transfers read. For most streams that is a rearrangement of the tensor. A kept operand whose round is ONE block
that the kernel loads N times per launch is laid as N copies (the plan sees N loads of one block, not a round
replayed): the destination buffer must then hold N x the tensor, and the header exports no size. This script reads
every `if (arg == N) { /* opN: A x B x E B ... */` block, sums what its copy loops write and prints each stream;
a stream whose arrangement is not the tensor's size is marked. --strict: exit code 1 when one is marked (a host
that sizes its buffers by the tensor is overrun; a generator sizes them with its layer class, e.g.
conv3x3_pass.PassLayer.w_ddr_bytes()). Skill planarrangecopies.
"""
import glob
import os
import re
import sys

BLOCK = re.compile(r"if \(arg == (\d+)\) \{ /\* op\d+: ([^*]*?) \*/(.*?)\n        return;", re.S)
LOOP = re.compile(r"for \(long t = 0; t < (\d+); t\+\+\)[^\n]*\n\s*for \(long j = 0; j < (\d+); j\+\+\)\n\s*"
                  r"for \(long r = 0; r < (\d+);[^\n]*\n\s*memcpy\([^;]*, (\d+)\);")
DIMS = re.compile(r"(\d+) x (\d+) x (\d+) B")


def streams(path):
    """[(arg, tensor bytes, arranged bytes)] of one plan header (in-place streams have no arrangement)."""
    out = []
    for m in BLOCK.finditer(open(path).read()):
        arg, desc, body = int(m.group(1)), m.group(2), m.group(3)
        if "in place" in desc:
            continue
        arranged = sum(int(a) * int(b) * int(c) * int(d) for a, b, c, d in LOOP.findall(body))
        dims = DIMS.match(desc)
        tensor = int(dims.group(1)) * int(dims.group(2)) * int(dims.group(3)) if dims else -1
        out.append((arg, tensor, arranged))
    return out


def main(argv=None):
    args = list(sys.argv[1:] if argv is None else argv)
    strict = "--strict" in args
    paths = []
    for a in (x for x in args if x != "--strict"):
        if not os.path.isdir(a):
            paths.append(a)
            continue
        found = [f for f in sorted(glob.glob(os.path.join(a, "aiehlc_plan*.h"))) if not f.endswith("_undef.h")]
        # a program of several kernels: aiehlc_plan.h repeats the members' own headers
        paths += [f for f in found if os.path.basename(f) != "aiehlc_plan.h"] if len(found) > 1 else found
    marked = total = 0
    for p in paths:
        if p.endswith("_undef.h"):
            continue
        for arg, tensor, arranged in streams(p):
            total += 1
            flag = "" if arranged == tensor else "   <-- arranged != tensor"
            marked += bool(flag)
            print(f"{os.path.basename(p):55s} arg {arg}: tensor {tensor:8d} B, arranged {arranged:8d} B{flag}")
    print(f"plan_arranged: {total} stream(s), {marked} larger or smaller than their tensor")
    return 1 if strict and marked else 0


if __name__ == "__main__":
    sys.exit(main())
