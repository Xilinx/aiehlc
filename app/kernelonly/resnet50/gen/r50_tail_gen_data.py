#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Constants of the ResNet-50 host steps (input quantize, global average pool + fc for 2048 channels) on the A78.

usage: r50_tail_gen_data.py <out_dir> [--deploy <deploy tree>] [--check]

The arithmetic is the ResNet-18 tail's (r18_tail.h / r18_quant.h are used as they are: they take the feature count,
the class count and every constant from r18_tail_params.h), so this module only writes that header from THIS
network's layers (net_r50_tvm.py: the pool's rescale Q(u, l, M, s), the dense weights [1000][2048], bias, multiplier,
shift, output zero point and scale; the quantize scale / zero point / padding value as the float tokens of TVM's
generated C). --check runs r18_tail.h on x86 on the model's last tensor: the 1000 logits must equal TVM's dump bit
for bit, and r18_quant.h must turn TVM's float image into TVM's quantized, padded input byte for byte.

For a chain (net_r50_chain.py): write_params(out_dir), image_bits(k) (the float image of distinct image k: 0 = TVM's,
1 = TVM's flipped top to bottom, the chain's derived image) and tvm_logit_bits().
"""
import os
import re
import subprocess
import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, os.path.join(str(HERE), "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
from inst_c3_gen_data import c_array  # noqa: E402

CHECK_MAIN = r"""
#include <stdio.h>
#include <string.h>
#include "r18_tail_params.h"
#include "r18_tail.h"
#include "r18_quant.h"
#include "r50_tail_check.h"
int main(void) {
    static float lg[R18T_NCLASS];
    static int8_t img[232 * 232 * 4];
    long bad = 0, qbad = 0;
    r18_tail_logits(r50t_x, lg);
    for (int o = 0; o < R18T_NCLASS; o++) {
        uint32_t u;
        memcpy(&u, &lg[o], 4);
        bad += u != r50t_logit_bits[o];
    }
    r18_quant_border(img);
    r18_quantize((const r18q_f32 *)r50q_image_bits, img);
    for (int h = 0; h < R18Q_FRAME; h++)
        for (int w = 0; w < R18Q_FRAME; w++)
            for (int c = 0; c < 3; c++)
                qbad += img[(h * R18Q_PITCH + R18Q_X0 + w) * 4 + c] != r50q_want[(c * R18Q_FRAME + h) * R18Q_FRAME + w];
    printf("r50 tail: %ld of %d logits differ from TVM's; quantize: %ld of %d bytes differ from TVM's input\n", bad,
           R18T_NCLASS, qbad, 3 * R18Q_FRAME * R18Q_FRAME);
    printf("R50 TAIL CHECK %s\n", bad || qbad ? "FAIL" : "PASS");
    return bad || qbad ? 1 : 0;
}
"""


def die(msg):
    sys.exit(f"r50_tail_gen_data.py: error: {msg}")


def _units():
    import net_r50
    return net_r50.build()


def _net():
    import net_r50
    import net_r50_tvm
    return net_r50_tvm.Net(str(net_r50.deploy_dir()))


def quant_consts():
    """(scale token, zero-point token, padding value) of TVM's call 0 (the float tokens TVM compiled)."""
    net = _net()
    q0 = net.src[net.fn(0)].read_text()
    m = re.search(r"roundf\(\(\(\(float\*\)p0_1\)\[[^\]]*\] \* ([-0-9.e+]+f)\)\) \+ ([-0-9.e+]+f);", q0)
    pad = re.search(r"condval = \(int8_t\)(-?\d+);", q0)
    if not m or not pad:
        die(f"the quantize of {net.fn(0)} is not the known form")
    return m.group(1), m.group(2), int(pad.group(1))


def image_bits(k=0):
    """The float input image [3][224][224] of distinct image k as uint32 bits (1: flipped top to bottom)."""
    img = np.ascontiguousarray(_net().dump(0, "in")[0], "<f4").reshape(3, 224, 224)
    if k == 1:
        img = np.ascontiguousarray(img[:, ::-1, :])
    elif k:
        die(f"no float image for distinct image {k}")
    return img.reshape(-1).view("<u4")


def tvm_logit_bits():
    fc = next(u for u in _units() if u["kind"] == "fc")
    return np.ascontiguousarray(fc["logits"], "<f4").reshape(-1).view("<u4")


def last_p8():
    """The model's last conv tensor as the P8 image the tail reads (the network layout)."""
    import net_r18_layout as lay
    gap = next(u for u in _units() if u["kind"] == "gap")
    return lay.p8(gap["x"], lay.plane_rows(gap["x"].shape[1]))


def i32(a):
    return ", ".join(str((int(v) + 2 ** 31) % 2 ** 32 - 2 ** 31) for v in a)


def write_params(out_dir):
    """r18_tail_params.h for this network; returns (classes, features)."""
    units = _units()
    gap = next(u for u in units if u["kind"] == "gap")
    fc = next(u for u in units if u["kind"] == "fc")
    l, M, s = (int(v) for v in gap["final_q"])
    w, c = fc["W"], fc["fc"]
    n, k = w.shape
    if gap["x"].shape[1:] != (7, 7) or k != gap["x"].shape[0] or k % 16:
        die(f"the tail reads a {gap['x'].shape} tensor; r18_tail.h takes [16 k][7][7]")
    lut = [int(((v << l) * M + (1 << (s - 1))) >> s) for v in range(256)]
    if max(lut) * 49 >= 2 ** 31 or min(lut) < 0:
        die("the pool's rescale table leaves the int32 sum of r18_tail.h")
    qs, qz, qp = quant_consts()
    scale = "%.9gf" % np.float32(c["scale"])
    if np.float32(scale[:-1]) != np.float32(c["scale"]):
        die("the dense output scale does not print exactly")
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, "r18_tail_params.h"), "w") as f:
        f.write("/* generated by r50_tail_gen_data.py -- do not edit: the constants of r18_tail.h / r18_quant.h for "
                "ResNet-50 */\n#ifndef R18_TAIL_PARAMS_H\n#define R18_TAIL_PARAMS_H\n#include <stdint.h>\n")
        f.write(f"#define R18T_NCLASS {n}\n#define R18T_FEAT {k}\n#define R18T_DENSE_C0 {int(c['c0'])}\n"
                f"#define R18T_DENSE_ZP {int(c['zp'])}\n#define R18T_DENSE_SCALE {scale}\n"
                f"#define R18Q_SCALE {qs}\n#define R18Q_ZP {qz}\n#define R18Q_PAD {qp}\n")
        f.write(f"static const int32_t r18t_final_lut[256] = {{{', '.join(map(str, lut))}}};\n")
        f.write(f"static const int32_t r18t_dense_bz[{n}] = {{{i32(c['bias'])}}};\n")
        f.write(f"static const int32_t r18t_dense_mult[{n}] = {{{i32(c['mult'])}}};\n")
        f.write(f"static const int32_t r18t_dense_shift[{n}] = {{{i32(c['shift'])}}};\n")
        f.write(c_array("r18t_dense_w", "int8_t", w.astype(np.int8)).replace("alignas(64) ", "__attribute__((aligned(64))) "))
        f.write("#endif\n")
    return n, k


def u32_array(name, bits):
    return f"static const uint32_t {name}[{bits.size}] = {{{', '.join('0x%08xu' % b for b in bits)}}};\n"


def check(out_dir):
    """x86: r18_tail.h / r18_quant.h with this network's constants against TVM's dumps."""
    units = _units()
    xpad = next(u for u in units if u["kind"] == "conv" and u["k"] == 7)["xpad"].astype(np.int8)
    with open(os.path.join(out_dir, "r50_tail_check.h"), "w") as f:
        f.write(c_array("r50t_x", "int8_t", last_p8()).replace("alignas(64) ", ""))
        f.write(u32_array("r50t_logit_bits", tvm_logit_bits()))
        f.write(u32_array("r50q_image_bits", image_bits(0)))
        f.write(c_array("r50q_want", "int8_t", xpad).replace("alignas(64) ", ""))
    open(os.path.join(out_dir, "r50_tail_check.c"), "w").write(CHECK_MAIN)
    exe = os.path.join(out_dir, "r50_tail_check")
    subprocess.run(["gcc", "-O2", "-std=gnu11", f"-I{out_dir}", f"-I{os.path.dirname(engine_paths.find('r18_tail.h'))}", os.path.join(out_dir, "r50_tail_check.c"),
                    "-o", exe, "-lm"], check=True)
    return subprocess.run([exe]).returncode


def main():
    args = [a for a in sys.argv[1:] if a != "--check"]
    if "--deploy" in args:
        i = args.index("--deploy")
        os.environ["R50_DEPLOY"] = args[i + 1]
        del args[i:i + 2]
    if len(args) != 1:
        sys.exit(__doc__)
    n, k = write_params(args[0])
    print(f"r50_tail_gen_data: wrote {args[0]}/r18_tail_params.h: {n} classes, {k} features")
    if "--check" in sys.argv:
        sys.exit(check(args[0]))


if __name__ == "__main__":
    main()
