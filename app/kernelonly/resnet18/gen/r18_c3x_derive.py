#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Adds the valid-region mask to the ResNet-18 form of the 3x3 stride-1 band kernel (stdout).

usage: r18_c3x_derive.py <inst_c3_kernel.cc>          (applies r18_c3_derive.py first, then the mask)

A layer whose tensor is not a whole number of mesh rows / 32-byte row steps (14 px, 7 px) runs as INST3_NR x INST3_W
cells on a P8 image whose planes have INST3_NR + 2 rows (r18_c3x_gen_data.py): the cells of rows >= INST3_VR and
px >= INST3_VW are border cells of that image. The kernel computes them like any cell (their inputs are border
cells and, for the last lanes of a row, whatever follows the plane row in the band) and then writes the border value
INST_ZP_OUT over them, in the row buffer, after the fused add and before the row is copied into the output block.
That is the whole change: one block in front of the row's store loop. Nothing is skipped (the streams of a masked
row are still consumed), so the DMA program is the one of a full layer.

Negative control: R18X_NOMASK=1 leaves the mask out (the border cells then hold computed values: the member FAILs).
The right home of this block is an INST3_VR knob in inst_c3_kernel.cc itself (S2R step R7).
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
import r18_c3_derive  # noqa: E402

ANCHOR = (r"            for \(int p = 0; p < INST3_OPC; p\+\+\)\n"
          r"                for \(int i = 0; i < INST3_IPX; i \+= 32\) /\* pixels 0 \.\. W - 1 of the plane row; "
          r"the overhang is dropped \*/\n")
MASK = r"""            /* valid region (r18_c3x_derive.py): rows >= VR and px >= VW are border cells of the image */
            if (INST3_NROW * pn + y >= INST3_VR) {
                for (int p = 0; p < INST3_OPC; p++)
                    for (int i = 0; i < INST3_IPX; i += 32)
                        aie::store_v(sc[p] + i, aie::broadcast<int8_t, 32>((int8_t)INST_ZP_OUT));
            } else {
                for (int p = 0; p < INST3_OPC; p++)
                    for (int i = 8 * INST3_VW; i < INST3_IPX; i++)
                        sc[p][i] = (int8_t)INST_ZP_OUT;
            }
"""


def derive(text, mask=True):
    text = r18_c3_derive.derive(text)
    if not mask:
        return text
    n = len(re.findall(ANCHOR, text))
    if n != 1:
        sys.exit(f"r18_c3x_derive.py: error: the row store loop matches {n} times in the kernel (expected 1): "
                 f"inst_c3_kernel.cc changed, update the anchor")
    return re.sub(ANCHOR, lambda m: MASK + m.group(0), text, count=1)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    sys.stdout.write(derive(open(sys.argv[1]).read(), os.environ.get("R18X_NOMASK") != "1"))


if __name__ == "__main__":
    main()
