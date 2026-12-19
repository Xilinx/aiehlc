#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""x86 emulation of the ResNet-18 stem member (r18_stem_kernel.cc: conv1 7x7 s2 + fused max pool 3x3 s2).

usage: r18_stem_emu.py <member dir> [--kernel <r18_stem_kernel.cc>] [--keep <dir>] [-D NAME=value ...]

<member dir> holds inst_data.h, inst_params.h and r18_stem_conv_ref.h (r18_stem_gen_data.py) and, unless --kernel
is given, the kernel copy. The kernel text is compiled as it is against src/mlir/runtime/aie_api_x86emu.h with the
block model of net_emu.py (its PRELUDE: load_buffer gathers a block into an exact-size allocation, commit
scatters it, every misuse is an error) and run once per core of the 4 x 4 mesh for every image:

  x   the staged image [232][232][4]: the data at px 2 .. 231 of rows 0 .. 229, channel 3 and every margin byte
      filled with a varying junk value (the result must not depend on them), mapped through the x aie_layout
  z   compared with inst_refs (TVM call 2 as the P8 image): interiors through the z aie_layout, then the whole
      image with the borders
  conv the kernel's R18S_TAP hook collects the conv rows before the pool; compared with r18s_conv_refs (TVM call 1)

Prints `EMU PASS` / `EMU FAIL`; exits nonzero on any difference or block-model error.
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", ".."))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
import net_emu  # noqa: E402  (PRELUDE: the block model)

TAP = r"""
static int8_t *g_conv; /* [8 planes][114][120][8], the conv output of the image being run */
static void emu_tap(int y, int p, const int8_t *row) {
    memcpy(g_conv + (((long)(2 * emu::g_p1 + p) * 114 + y + 1) * 120 + 28 * emu::g_p0 + 1) * 8, row, 28 * 8);
}
#define R18S_TAP(y, p, row) emu_tap(y, p, row);
"""

MAIN = r"""
namespace emu {
struct Lay { long base; int nd; long n[4], s[4]; };
static long lay_elems(const Lay &l) { long m = 1; for (int d = 0; d < l.nd; d++) m *= l.n[d]; return m; }
template <class F> static void lay_walk(const Lay &l, F f) {
    long i[4] = {0, 0, 0, 0}, k = 0;
    const long n1 = l.nd > 1 ? l.n[1] : 1, n2 = l.nd > 2 ? l.n[2] : 1, n3 = l.nd > 3 ? l.n[3] : 1;
    for (i[0] = 0; i[0] < l.n[0]; i[0]++) for (i[1] = 0; i[1] < n1; i[1]++)
        for (i[2] = 0; i[2] < n2; i[2]++) for (i[3] = 0; i[3] < n3; i[3]++) {
            long a = l.base;
            for (int d = 0; d < l.nd; d++) a += i[d] * l.s[d];
            f(k++, a);
        }
}
} // namespace emu

#define XIMG (232L * 928)
#define ZIMG (8L * 58 * 512)
#define CIMG (8L * 114 * 960)

int main() {
    const emu::Lay lx = EMU_LX, lz = EMU_LZ;
    const long xn = emu::lay_elems(lx), zn = emu::lay_elems(lz);
    long bad = 0;
    for (int i = 0; i < R18S_D_IMAGES; i++) {
        int8_t *img = (int8_t *)malloc(XIMG);
        for (long b = 0; b < XIMG; b++) img[b] = (int8_t)(b * 37 + 11 + i); /* margins and channel 3: junk */
        for (int r = 0; r < 230; r++) for (int p = 0; p < 230; p++) for (int c = 0; c < 3; c++)
            img[(r * 232L + p + 2) * 4 + c] = inst_xs[((i * 230L + r) * 230 + p) * 3 + c];
        unsigned char *x = (unsigned char *)malloc(xn), *z = (unsigned char *)malloc(zn);
        emu::lay_walk(lx, [&](long k, long a) { x[k] = (unsigned char)img[a]; });
        memset(z, 0x55, zn);
        g_conv = (int8_t *)malloc(CIMG);
        memset(g_conv, -128, CIMG);
        typedef aie::port<input_window_int8 *, aie::shape<R18S_XR, R18S_XB>> PX;
        typedef aie::port<input_window_int8 *, aie::shape<R18S_WR, R18S_WB>> PW;
        typedef aie::port<output_window_int8 *, aie::shape<R18S_ZR, R18S_ZB>> PZ;
        for (emu::g_p0 = 0; emu::g_p0 < 4; emu::g_p0++)
            for (emu::g_p1 = 0; emu::g_p1 < 4; emu::g_p1++)
                r18_stem_layer(PX(x), PW((unsigned char *)inst_w), PZ(z));
        const int8_t *ref = inst_refs + i * ZIMG;
        int8_t *out = (int8_t *)malloc(ZIMG);
        memcpy(out, ref, ZIMG); /* the borders the kernel does not write */
        long bi = 0, bw = 0, bc = 0;
        emu::lay_walk(lz, [&](long k, long a) { bi += (int8_t)z[k] != ref[a]; out[a] = (int8_t)z[k]; });
        for (long b = 0; b < ZIMG; b++) bw += out[b] != ref[b];
        for (long b = 0; b < CIMG; b++) bc += g_conv[b] != r18s_conv_refs[i * CIMG + b];
        printf("EMU image %d: pooled output (TVM call 2) %ld of %ld interior bytes differ, %ld of %ld image bytes differ; "
               "conv stage (TVM call 1) %ld of %ld bytes differ\n", i, bi, zn, bw, ZIMG, bc, CIMG);
        bad += bi + bw + bc;
    }
    if (emu::g_err) printf("EMU FAIL %d kernel-model error(s)\n", emu::g_err);
    if (bad || emu::g_err) { printf("EMU FAIL r18_stem: %ld differing bytes\n", bad); return 1; }
    printf("EMU PASS r18_stem: %d image(s), every pooled output byte and every conv byte equals the golden\n", R18S_D_IMAGES);
    return 0;
}
"""


def die(msg):
    sys.stderr.write(f"r18_stem_emu.py: error: {msg}\n")
    sys.exit(1)


def layout(text, name):
    m = re.search(r"^#pragma aie_layout\(%s,([^)]*)\)" % name, text, re.M)
    if not m:
        die(f"the kernel has no aie_layout pragma for {name}")
    parts = [p.strip() for p in m.group(1).split(",")]
    dims = [p.split(":") for p in parts[1:]]
    if len(dims) > 4:
        die(f"port {name}: more than 4 layout dims")
    pad = ["1"] * (4 - len(dims))
    return "{%s, %d, {%s}, {%s}}" % (parts[0], len(dims), ", ".join([d[0] for d in dims] + pad),
                                     ", ".join([d[1] for d in dims] + pad))


def harness(kernel):
    text = open(kernel).read()
    return "\n".join([net_emu.PRELUDE, TAP, '#include "inst_data.h"', '#include "r18_stem_conv_ref.h"',
                      f'#include "{os.path.abspath(kernel)}"', f"#define EMU_LX emu::Lay{layout(text, 'x')}",
                      f"#define EMU_LZ emu::Lay{layout(text, 'z')}", MAIN])


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("member_dir")
    ap.add_argument("--kernel", default=None)
    ap.add_argument("--keep", default=None, help="keep the harness and the binary in this directory")
    ap.add_argument("-D", action="append", default=[], metavar="NAME=value")
    a = ap.parse_args(argv)
    mdir = os.path.abspath(a.member_dir)
    kernel = a.kernel or os.path.join(mdir, "r18_stem_kernel.cc")
    if not os.path.exists(kernel):
        die(f"{kernel}: no kernel")
    with tempfile.TemporaryDirectory(prefix="r18_stem_emu_") as tmp:
        work = a.keep or tmp
        os.makedirs(work, exist_ok=True)
        open(os.path.join(work, "harness.cc"), "w").write(harness(kernel))
        cmd = ["g++", "-std=c++20", "-O2", "-w", f"-I{mdir}", f"-I{REPO}/src/mlir/runtime", f"-I{REPO}/src/aiednn/micro", f"-I{REPO}/src/aiednn/engine/micro"]
        cmd += [f"-D{d}" for d in a.D] + [os.path.join(work, "harness.cc"), "-o", os.path.join(work, "emu")]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode:
            die("x86 compile of the member failed:\n" + "\n".join((r.stdout + r.stderr).splitlines()[:40]))
        r = subprocess.run([os.path.join(work, "emu")], capture_output=True, text=True)
        sys.stdout.write(r.stdout)
        if r.returncode and "EMU FAIL" not in r.stdout:
            sys.stdout.write("EMU FAIL the x86 run crashed:\n" + "\n".join(r.stderr.splitlines()[-20:]) + "\n")
        return 1 if r.returncode else 0


if __name__ == "__main__":
    sys.exit(main())
