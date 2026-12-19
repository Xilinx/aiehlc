#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Derives the ResNet-18 form of the 3x3 stride-1 band kernel from inst_c3_kernel.cc (stdout).

usage: r18_c3_derive.py <inst_c3_kernel.cc>

The geometry, the DMA blocks, the band and the MAC loops stay those of the yolo kernel. Only the epilogue changes,
because TVM's int8 arithmetic is not the yolo engine's (doc/plan/yolo_generated_engine_next.md, stage S2R):

  requantize   yolo: two stages through int16 with a layer-wide shift pair and an int16 multiplier per channel.
               TVM:  (acc * mult31[c] + round) >> (31 + shift[c]), + c0, clamp 0..255: requant_q31.h.
  fused add    yolo: sat8(rsr(v Av + a Aa + C, SH)), one rounding.
               TVM:  clamp(Q(v - szp) + Q(res - rzr), 0, 255), each operand rounded on its own: add_q31_s8_32.
  rounding     floor (the constants are explicit) instead of positive_inf.
  parameters   inst_p column record = [bias int32 x 8 OPC][16 OPC unused][q31 record x OPC] (r18_c3_gen_data.py).

Every edit is an exact anchor that must match ONCE; a changed inst_c3_kernel.cc makes this script fail by name
instead of producing a kernel that is silently wrong. The right home of these edits is an `INST3_RQ` knob inside
inst_c3_kernel.cc itself; this script exists so the ResNet-18 bring-up does not edit a kernel under tuning.
"""
import os
import re
import sys

REQ = r"""#define INST3_REQ(RR, p, t)                                                                                     \
    for (int hh = 0; hh < 2; hh++)                                                                              \
        aie::store_v(sc[p] + (t) * 64 + hh * 32, aiednn::micro::requant_q31_s8_32(RR.extract<32>(hh), qk[p]));
"""
ADDROW = r"""#define INST3_ADDROW(SC, AR)                                                                                    \
    for (int i = 0; i < INST3_IPX; i += 32)                                                                     \
        aie::store_v((SC) + i, aiednn::micro::add_q31_s8_32(aie::load_v<32>((SC) + i), aie::load_v<32>((AR) + i), add_c));
"""
QK = r"""    aiehlc_lut8_set(L, pp + INST3_OPC * 48);
    aiednn::micro::q31_regs qk[INST3_OPC]; /* the exact requantize constants of the core's planes */
    for (int p = 0; p < INST3_OPC; p++)
        qk[p] = aiednn::micro::q31_load(pp + INST3_OPC * 48 + p * AIEDNN_Q31_REC);
"""
ADDC = ("    const aiednn::micro::q31_add add_c = {INST_CMB_SZP, INST_CMB_SL, INST_CMB_SM, INST_CMB_SS,\n"
        "                                          INST_CMB_RZR, INST_CMB_RL, INST_CMB_RM, INST_CMB_RS};\n")
MACRO = r"#define {name}\([^\n]*\\\n(?:[^\n]*\\\n)*[^\n]*\n"
EDITS = [
    ("the requant.h include", r'#include "requant\.h"[^\n]*\n',
     '#include "requant_q31.h"  // aiednn micro-kernel: exact TVM requantize and fused add (src/aiednn/micro)\n'),
    ("INST3_PSZ", r"#define INST3_PSZ \(\(INST3_OPC \* 48 \+ 256 \+ 63\) / 64 \* 64\)\n",
     "#define INST3_Q31B (INST3_OPC * 144) /* AIEDNN_Q31_REC bytes per plane (the header is not visible to the host parse) */\n"
     "#if INST3_Q31B > 256\n#define INST3_PSZ ((INST3_OPC * 48 + INST3_Q31B + 63) / 64 * 64)\n#else\n"
     "#define INST3_PSZ ((INST3_OPC * 48 + 256 + 63) / 64 * 64)\n#endif\n"),
    ("the INST3_REQ macro", MACRO.format(name="INST3_REQ"), REQ),
    ("the INST3_ADDROW macro", MACRO.format(name="INST3_ADDROW"), ADDROW),
    ("the rounding mode", r"    aie::set_rounding\(aie::rounding_mode::positive_inf\);\n",
     "    aie::set_rounding(aie::rounding_mode::floor); /* requant_q31.h: every rounding constant is explicit */\n"),
    ("the lut8 set line", r"    aiehlc_lut8_set\(L, pp \+ INST3_OPC \* 48\);\n", QK),
    ("the add constants", r"    const aie::vector<int16_t, 32> add_av = [^\n]*\n    const aie::vector<int16_t, 32> add_aa = [^\n]*\n"
                          r"    const aie::vector<int32_t, 32> add_cv = [^\n]*\n", ADDC),
]


# The addend row copied out of its rider window and released in its round (R18_ADDCOPY, default on; 0 = the yolo
# kernel's form, which keeps two addend windows held -- this row's and the next -- until the row is computed). With
# both of the rider's two slots held, the rider chunk of the round after next cannot be delivered, and the x row
# behind it in the same stream cannot either: every round then waits for the whole shim -> MemTile -> core latency
# after the release (R0: the add members' stream-only floor was 81.6 us against 42.7 without the add).
RESCOPY = r"""#if INST3_ADD
/* padded addend row K of the core: copied into arow[K & 1] and released in its round (r18_c3_derive.py) */
#define INST3_RESCOPY(K)                                                                                        \
    {                                                                                                           \
        const int8_t *ag = INST3_RESLOAD(K);                                                                    \
        for (int k = 0; k < INST3_OPC * INST3_IPX; k += 32)                                                     \
            aie::store_v(arow[(K) & 1] + k, aie::load_v<32>(ag + k));                                           \
        aie::release(res);                                                                                      \
    }
#endif

"""
ADDCOPY = [
    ("the kernel's signature", r"__global__ void layer_inst3\(", 1, RESCOPY + "__global__ void layer_inst3("),
    ("the addend row pointer", r"    const int8_t \*ar_cur = 0;[^\n]*\n", 1,
     "    alignas(64) static int8_t arow[2][INST3_OPC * INST3_IPX]; /* addend rows y + 1 (in use) and y + 2, by parity */\n"),
    ("the first addend row", r"    ar_cur = INST3_RESLOAD\(1\);\n", 1, "    INST3_RESCOPY(1)\n"),
    ("the next addend row", r"            const int8_t \*ar_next = INST3_RESLOAD\(y \+ 2\);\n", 2,
     "            INST3_RESCOPY(y + 2)\n"),
    ("the add of a row", r"INST3_ADDROW\(sc\[p\], ar_cur \+ p \* INST3_IPX\)", 1,
     "INST3_ADDROW(sc[p], arow[(y + 1) & 1] + p * INST3_IPX)"),
    ("the row's addend release", r"            aie::release\(res\);\n            ar_cur = ar_next;\n", 1, ""),
    ("the last addend release", r"(#if INST3_ADD /\* the last round's addend row[^\n]*\n)    aie::release\(res\);\n", 1, r"\1"),
]


def addcopy(text):
    for what, pat, cnt, new in ADDCOPY:
        n = len(re.findall(pat, text))
        if n != cnt:
            sys.exit(f"r18_c3_derive.py: error: {what} matches {n} times in the kernel (expected {cnt}): "
                     f"inst_c3_kernel.cc changed, update the anchor")
        text = re.sub(pat, new if "\\1" in new else (lambda m, s=new: s), text)
    return text


def derive(text):
    if os.environ.get("R18_ADDCOPY", "1") != "0":
        text = addcopy(text)
    for what, pat, new in EDITS:
        n = len(re.findall(pat, text))
        if n != 1:
            sys.exit(f"r18_c3_derive.py: error: {what} matches {n} times in the kernel (expected 1): "
                     f"inst_c3_kernel.cc changed, update the anchor")
        text = re.sub(pat, lambda m, s=new: s, text, count=1)
    head = "/* derived by r18_c3_derive.py from inst_c3_kernel.cc: TVM (q31) requantize and fused add -- do not edit */\n"
    return head + text


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    sys.stdout.write(derive(open(sys.argv[1]).read()))


if __name__ == "__main__":
    main()
