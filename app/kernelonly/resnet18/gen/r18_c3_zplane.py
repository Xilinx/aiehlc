#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""An OUTPUT plane stride of its own for a 3x3 band member (stdout): INST3_ZPLANE.

usage: r18_c3_zplane.py kernel|test|test_m <file>

The band kernel and its tests have ONE plane stride, INST3_PLANE, for the input, the output and the addend. The
network layout of ResNet-18 (net_r18_layout.py) gives one tensor a taller plane than its neighbours: buffer 10 (28 px,
33 rows instead of 30, because the stride-2 members 11 / 12 walk 33 input rows). Layer 10 therefore reads planes of
INST3_PLANE and writes planes of INST3_ZPLANE; this script makes that one change in the copies of a member:

  kernel   the z aie_layout pragma takes INST3_ZPLANE as its plane stride
  test     inst_c3_test.cc: the output image (Q, its expected copy and the golden) is INST3_CO planes of INST3_ZPLANE;
           the addend stays at INST3_PLANE
  test_m   inst_c3_test_m.cc: the member API (poison, check) on output images of INST3_ZPLANE planes; the copy's
           own main() is refused (a chain calls the member API)

Not changed: inst3_cmp's interior / other labels of a differing output byte (it folds by INST3_PLANE); the byte
counts and the verdict are exact. Every edit is an anchor with an expected count: a changed source fails by name.
"""
import re
import sys


def die(msg):
    sys.exit(f"r18_c3_zplane.py: error: {msg}")


def sub(text, pat, new, count, what):
    n = len(re.findall(pat, text, re.M))
    if n != count:
        die(f"{what}: {n} matches (expected {count}); the source changed, update the anchor")
    return re.sub(pat, new, text, flags=re.M)


def kernel(text):
    return sub(text, r"^(#pragma aie_layout\(z, INST3_BASE, INST3_NR:INST3_PITCH, INST3_CO:)INST3_PLANE(, INST3_IPX:1\))$",
               r"\1INST3_ZPLANE\2", 1, "the z aie_layout pragma")


POISON = (r"^(            memset\(img \+ q \* )INST3_PLANE( \+ \(1 \+ r\) \* INST3_PITCH \+ 8, v, INST3_IPX\);)$",
          r"\1INST3_ZPLANE\2")
ZDEFS = ("#define INST3_ZIMG (INST3_CO * INST3_ZPLANE) /* r18_c3_zplane.py: the output image has its own plane stride */\n"
         "#define INST3_ZSP (INST3_ZIMG + INST3_GAP)\n")


def test(text):
    text = sub(text, *POISON, 1, "inst3_poison")
    text = sub(text, r"^(#define INST3_OSP \(INST3_OIMG \+ INST3_GAP\)\n)", lambda m: m.group(1) + ZDEFS, 1, "INST3_OSP")
    out, n = [], 0
    for line in text.split("\n"):
        if re.search(r"\b(Q|eQ|inst_refs)\b", line) and "RS" not in line and re.search(r"INST3_O(SP|IMG)\b", line):
            line = line.replace("INST3_OSP", "INST3_ZSP").replace("INST3_OIMG", "INST3_ZIMG")
            n += 1
        out.append(line)
    if n != 10:
        die(f"the output image lines of the test: {n} (expected 10); the source changed")
    return "\n".join(out)


def test_m(text):
    text = sub(text, *POISON, 1, "inst3_poison")
    text = sub(text, r"^(#define INST3_SP \(INST3_IMG \+ INST3_GAP\)\n)", lambda m: m.group(1) + ZDEFS, 1, "INST3_SP")
    a, b = text.find("static long inst_c3_member_check("), text.find("#ifndef NET_CHAIN\nint main() {")
    if a < 0 or b < a:
        die("the member check / main of the member test not found")
    body = text[a:b]
    if body.count("INST3_IMG") != 2 or body.count("INST3_PLANE") != 2:
        die("the member check uses INST3_IMG / INST3_PLANE differently; the source changed")
    body = body.replace("INST3_IMG", "INST3_ZIMG").replace("INST3_PLANE", "INST3_ZPLANE")
    stop = '#ifndef NET_CHAIN\n#error "INST3_ZPLANE: the member test\'s own main() is not adapted; build the member in a chain"\n'
    return text[:a] + body + stop + text[b + len("#ifndef NET_CHAIN\n"):]


def main():
    if len(sys.argv) != 3 or sys.argv[1] not in ("kernel", "test", "test_m"):
        sys.exit(__doc__)
    sys.stdout.write({"kernel": kernel, "test": test, "test_m": test_m}[sys.argv[1]](open(sys.argv[2]).read()))


if __name__ == "__main__":
    main()
