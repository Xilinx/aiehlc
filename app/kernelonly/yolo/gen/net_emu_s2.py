#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""x86 emulation of ONE generated member of the ResNet-18 stride-2 family (r18_s2; net_desc output directory).

usage: net_emu_s2.py <member dir> [--images N] [--keep <dir>]

The port / block / layout model is net_emu.py's (its PRELUDE is used as is): the member's kernel file, exactly as
a board build takes it, is compiled with g++ against aie_api_x86emu.h and run once per core of the 4 x 4 mesh for
every image of the data header. What the stride-2 layouts add to net_emu.py's driver:
  images    an input / output image has the size the data generator gives it (R2S_XIMG, R2S_ZIMG): input planes of
            2 HP + 1 rows (rows below the image: any value), output planes plus the guard a padded row count stores to
  stride 2  the logical input is 2 HP + 1 rows; the blocks of a core step by two rows per output row (a real
            stride-2 dataflow: nothing of a stride-1 result is decimated)
  golden    the WHOLE output image: interior, zero-point border, and the guard (what masked rows store)
A block outside its tensor, a block held at the kernel's end or an unaligned vector access is an error, as in
net_emu.py. Prints `EMU PASS` / `EMU FAIL`; exits nonzero on any difference or model error.
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
import net_emu  # noqa: E402  PRELUDE (ports, blocks), layout(), die()

MAIN = r"""
namespace emu {
struct Lay { long base; int nd; long n[5], s[5]; }; /* dims past nd: extent 1 */
static long lay_elems(const Lay &l) { long m = 1; for (int d = 0; d < l.nd; d++) m *= l.n[d]; return m; }
/* f(logical index, byte address, index of dim 0) for every logical element, row-major */
template <class F> static void lay_walk(const Lay &l, F f) {
    long i[5], k = 0;
    for (i[0] = 0; i[0] < l.n[0]; i[0]++) for (i[1] = 0; i[1] < l.n[1]; i[1]++) for (i[2] = 0; i[2] < l.n[2]; i[2]++)
        for (i[3] = 0; i[3] < l.n[3]; i[3]++) for (i[4] = 0; i[4] < l.n[4]; i[4]++) {
            long a = l.base;
            for (int d = 0; d < 5; d++) a += i[d] * l.s[d];
            f(k++, a, i[0]);
        }
}
/* every logical element inside the image, and no two on one byte */
static void lay_check(const Lay &l, long img, const char *what) {
    unsigned char *seen = (unsigned char *)calloc(img, 1);
    int bad = 0;
    lay_walk(l, [&](long k, long at, long) {
        if (bad) return;
        if (at < 0 || at >= img) { printf("EMU ERROR layout %s: element %ld at byte %ld leaves the image of %ld B\n", what, k, at, img); bad = 1; }
        else if (seen[at]++) { printf("EMU ERROR layout %s: byte %ld holds two elements\n", what, at); bad = 1; }
    });
    g_err += bad;
    free(seen);
}
static unsigned char *gather(const Lay &l, const int8_t *img) {
    unsigned char *t = (unsigned char *)malloc(lay_elems(l));
    lay_walk(l, [&](long k, long at, long) { t[k] = (unsigned char)img[at]; });
    return t;
}
static void scatter(const Lay &l, const unsigned char *t, int8_t *img) {
    lay_walk(l, [&](long k, long at, long) { img[at] = (int8_t)t[k]; });
}
template <class X, class W, class Z> void cores(void (*k)(X, W, Z), unsigned char *x, unsigned char *w, unsigned char *z) {
    for (g_p0 = 0; g_p0 < 4; g_p0++) for (g_p1 = 0; g_p1 < 4; g_p1++) k(X(x), W(w), Z(z));
}
} // namespace emu

int main() {
    const emu::Lay lx = EMU_LX, lz = EMU_LZ;
    const long ximg = EMU_XIMG, zimg = EMU_ZIMG, zn = emu::lay_elems(lz);
    emu::lay_check(lx, ximg, "x");
    emu::lay_check(lz, zimg, "z");
    long bad = 0, total = 0;
    for (int i = 0; i < EMU_N && !emu::g_err; i++) {
        unsigned char *x = emu::gather(lx, EMU_XS + i * ximg);
        unsigned char *z = (unsigned char *)malloc(zn);
        memset(z, 0x55, zn);
        int8_t *out = (int8_t *)malloc(zimg);
        memcpy(out, EMU_REFS + i * zimg, zimg);            /* the bytes the layer does not write */
        emu::lay_walk(lz, [&](long, long at, long row) { if (row < EMU_HO) out[at] = 0x55; }); /* every real output byte poisoned */
        emu::cores(EMU_KERNEL, x, (unsigned char *)EMU_W, z);
        emu::scatter(lz, z, out);
        long w = 0, first = -1;
        for (long k = 0; k < zimg; k++)
            if (out[k] != EMU_REFS[i * zimg + k]) { if (first < 0) first = k; w++; }
        printf("EMU image %d: %ld of %ld image bytes differ (%ld stored by the cores)", i, w, zimg, zn);
        if (w) printf(", first at byte %ld: got %d, golden %d", first, out[first], EMU_REFS[i * zimg + first]);
        printf("\n");
        bad += w;
        total += zimg;
        free(x); free(z); free(out);
    }
    if (emu::g_err) printf("EMU FAIL %d kernel-model error(s)\n", emu::g_err);
    if (bad || emu::g_err) { printf("EMU FAIL layer %d: %ld differing bytes\n", EMU_LAYER, bad); return 1; }
    printf("EMU PASS layer %d: %d image(s), every output byte (%ld) equals the golden\n", EMU_LAYER, EMU_N, total);
    return 0;
}
"""


def layout(text, name):
    """The aie_layout pragma of port `name` (1 .. 5 extent:stride pairs, dim 0 = the rows) as an emu::Lay initializer."""
    m = re.search(r"^#pragma aie_layout\(%s,([^)]*)\)" % name, text, re.M)
    if not m:
        return None
    parts = [p.strip() for p in m.group(1).split(",")]
    dims = [p.split(":") for p in parts[1:]]
    if not 1 <= len(dims) <= 5:
        net_emu.die(f"port {name}: the emulation takes 1 to 5 layout dims, the pragma has {len(dims)}")
    pad = ["1"] * (5 - len(dims))
    return "{%s, %d, {%s}, {%s}}" % (parts[0], len(dims), ", ".join([d[0] for d in dims] + pad),
                                     ", ".join([d[1] for d in dims] + pad))


def harness(mdir, n_images):
    env = dict(l.split(" ", 1) for l in open(os.path.join(mdir, "build.env")).read().splitlines() if " " in l)
    if env.get("FAMILY") != "r18_s2":
        net_emu.die(f"{mdir}: family {env.get('FAMILY')!r}; this harness covers r18_s2 (net_emu.py: the 3x3 band family)")
    kernel = os.path.join(mdir, "r18_s2_kernel.cc")
    text = open(kernel).read()
    fn = re.findall(r"__global__\s+void\s+(\w+)\s*\(", text)[0]
    lx, lz = layout(text, "x"), layout(text, "z")
    if not lx or not lz:
        net_emu.die("the kernel has no aie_layout pragma for x and z")
    n = min(n_images, 2) if n_images else 2   # the data header holds two variants
    # the build's --define values, as aiehlc writes them: #define lines above everything
    defs = [f"#define {l.split('=')[0]} {l.split('=')[1]}" for k, l in
            (x.split(" ", 1) for x in open(os.path.join(mdir, "build.env")).read().splitlines() if x.startswith("DEFINE "))]
    lines = defs + [net_emu.PRELUDE, '#include "r18_s2_data.h"', '#include "r18_s2_kernel.cc"',
                    f"#define EMU_LX emu::Lay{lx}", f"#define EMU_LZ emu::Lay{lz}", f"#define EMU_N {n}",
                    "#define EMU_LAYER R2S_LAYER", f"#define EMU_KERNEL {fn}", "#define EMU_XS r18_s2_xs",
                    "#define EMU_REFS r18_s2_refs", "#define EMU_W r18_s2_w", "#define EMU_XIMG ((long)R2S_XIMG)",
                    "#define EMU_ZIMG ((long)R2S_ZIMG)", "#define EMU_HO R2S_HO"]
    return "\n".join(lines) + "\n" + MAIN


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("member_dir")
    ap.add_argument("--images", type=int, default=0, help="emulate the first N images only (default: both)")
    ap.add_argument("--keep", default=None, help="keep the harness and the binary in this directory")
    a = ap.parse_args(argv)
    mdir = os.path.abspath(a.member_dir)
    with tempfile.TemporaryDirectory(prefix="net_emu_s2_") as tmp:
        work = a.keep or tmp
        os.makedirs(work, exist_ok=True)
        open(os.path.join(work, "harness.cc"), "w").write(harness(mdir, a.images))
        cmd = ["g++", "-std=c++20", "-O2", "-w", f"-I{mdir}", f"-I{net_emu.REPO}/src/mlir/runtime",
               f"-I{net_emu.REPO}/src/aiednn/micro", f"-I{net_emu.REPO}/src/aiednn/engine/micro", os.path.join(work, "harness.cc"), "-o", os.path.join(work, "emu")]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode:
            net_emu.die("x86 compile of the member failed:\n" + "\n".join((r.stdout + r.stderr).splitlines()[:40]))
        r = subprocess.run([os.path.join(work, "emu")], capture_output=True, text=True)
        sys.stdout.write(r.stdout)
        if r.returncode and "EMU FAIL" not in r.stdout:
            sys.stdout.write("EMU FAIL the x86 run crashed:\n" + "\n".join(r.stderr.splitlines()[-20:]) + "\n")
        return 1 if r.returncode else 0


if __name__ == "__main__":
    sys.exit(main())
