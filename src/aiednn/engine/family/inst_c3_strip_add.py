#!/usr/bin/env python3
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
#
# Removes the INST3_ADD blocks from a copy of inst_c3_kernel.cc / inst_c3_test.cc for a build without the
# fused residual add: the aiehlc port parser reads the __global__ parameter list as text and ignores #if,
# so the res port must not be in the source of an INST3_ADD=0 build.
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Writes the kernel with its INST3_ADD blocks removed (stdout), for the INST3_ADD=0 builds.

usage: strip_add.py <inst_c3_kernel.cc>

The aiehlc kernel analysis reads the __global__ parameter list as TEXT and does not evaluate #if, so a port declared
under `#if INST3_ADD` is seen by it in every build (a declared-unused port then changes the plan). Removing the
blocks gives the ADD=0 build exactly the source of the kernel without the option. Only `#if INST3_ADD` blocks
(nested #if/#endif balanced) are removed, and in `#if INST3_ADD ... #else ... #endif` the #else part is kept
(the ADD=0 branch); every other line is copied unchanged.
"""
import re
import sys

OPEN = re.compile(r"^\s*#\s*if\s+INST3_ADD\b")


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    out = []
    # per open #if: 'keep' (ordinary block: directives and lines copied), 'drop' (INST3_ADD body: nothing copied),
    # 'else' (the #else part of an INST3_ADD block: lines copied, its directives not), 'skip' (inside a dropped part)
    stack = []
    for line in open(sys.argv[1]).read().split("\n"):
        dropping = any(st in ("drop", "skip") for st in stack)
        if re.match(r"^\s*#\s*if", line):
            if dropping:
                stack.append("skip")
            elif OPEN.match(line):
                stack.append("drop")
            else:
                stack.append("keep")
                out.append(line)
            continue
        if re.match(r"^\s*#\s*else\b", line) and stack:
            if stack[-1] == "drop":
                stack[-1] = "else"
            elif stack[-1] == "keep":
                out.append(line)
            continue
        if re.match(r"^\s*#\s*endif", line) and stack:
            if stack.pop() == "keep":
                out.append(line)
            continue
        if not dropping:
            out.append(line)
    sys.stdout.write("\n".join(out))


if __name__ == "__main__":
    main()
