#!/usr/bin/env python3
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Writes the short-row form of the 3x3 pass kernel (stdout): inst_c3q_kernel.cc for rows shorter than one 8-px tile.

usage: inst_c3q_short_row.py <inst_c3q_kernel.cc>

The pass kernel's last tile starts at px W - 8, which is in front of the x block when W < 8 (HRNet 4 x 4 px maps):
the kernel analysis stops at that read, and the requantized row would be stored in front of its buffer. The short-row
form differs from the family source in two places, both under `#if` on INST3_W:
  1. INST3_TB(t) is 0 for W < 8: the row's only tile starts at px 0;
  2. for W + 2 <= 8 the padded row is one 64-byte slot, so the taps dx 1, 2 are that slot shifted down (a load at
     + 8 dx would end past the block in its last row).
The generator (net_gen2.gen_c3) takes this form ONLY for a layer with W < 8; every other layer is built from
inst_c3q_kernel.cc itself, so its generated kernel text does not depend on this file. Each of the two places must be
in the source exactly once and unchanged: the script stops otherwise (the kernel was edited; edit the texts below too).
"""
import sys

TB_OLD = "#define INST3_TB(t) (8 * (t) < INST3_W - 8 ? 8 * (t) : INST3_W - 8)\n"
TB_NEW = ("#if INST3_W < 8 /* a row shorter than one tile: its only tile starts at px 0 (W - 8 would be in front of the "
          "block) */\n"
          "#define INST3_TB(t) 0\n"
          "#else\n" + TB_OLD + "#endif\n")

IND = " " * 24
TAPS_OLD = (IND + "for (int dy = 0; dy < 3; dy++)\n"
            + IND + "    for (int dx = 0; dx < 3; dx++)\n"
            + IND + "        for (int cbl = 0; cbl < INST3_CBS; cbl++)\n"
            + IND + "            m.mac(aie::load_unaligned_v<64>(xb + INST3_XAT(cbl, dy) + INST3_TB(t) * 8 + dx * 8, 8),\n"
            + IND + "                  aie::load_v<64>(ws + ((dy * 3 + dx) * INST3_CBS + cbl) * 64));\n")
TAPS_NEW = (IND + "/* W + 2 <= 8: the padded row is one 64-byte slot (the pitch); the taps dx 1, 2 are the slot\n"
            + IND + "   shifted down (a load at + 8 dx would end past the block in its last row); lanes of px >= W\n"
            + IND + "   are no output */\n"
            "#if INST3_W + 2 <= 8\n"
            + IND + "for (int dy = 0; dy < 3; dy++)\n"
            + IND + "    for (int cbl = 0; cbl < INST3_CBS; cbl++) {\n"
            + IND + "        const aie::vector<int8_t, 64> a0 =\n"
            + IND + "            aie::load_unaligned_v<64>(xb + INST3_XAT(cbl, dy), 8);\n"
            + IND + "        m.mac(a0, aie::load_v<64>(ws + ((dy * 3 + 0) * INST3_CBS + cbl) * 64));\n"
            + IND + "        m.mac(aie::shuffle_down_fill(a0, a0, 8),\n"
            + IND + "              aie::load_v<64>(ws + ((dy * 3 + 1) * INST3_CBS + cbl) * 64));\n"
            + IND + "        m.mac(aie::shuffle_down_fill(a0, a0, 16),\n"
            + IND + "              aie::load_v<64>(ws + ((dy * 3 + 2) * INST3_CBS + cbl) * 64));\n"
            + IND + "    }\n"
            "#else\n" + TAPS_OLD + "#endif\n")


def short_row(text):
    """The family source with the two short-row places put in; stops when a place is missing or not unique."""
    for what, old, new in (("INST3_TB", TB_OLD, TB_NEW), ("the tap loop", TAPS_OLD, TAPS_NEW)):
        if text.count(old) != 1:
            sys.exit(f"inst_c3q_short_row.py: error: {what} is {text.count(old)} times in the kernel source (want 1)")
        text = text.replace(old, new)
    return text


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    sys.stdout.write(short_row(open(sys.argv[1]).read()))


if __name__ == "__main__":
    main()
