#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""x86 emulation of ONE generated member of the geometry-general families p8dw_g (depthwise 3x3) and at_g
(attention): the output directory of net_gen2.py --single.

usage: geom_emu.py <member dir> [--images N] [--keep <dir>]

Compiles the member's kernel copy (the file a board build takes; one change: a once-per-launch-group flag of the
kernel, `static int ..._ready`, loses its `static`, because the cores run in one process here) with g++ against
the emulated AIE API (src/mlir/runtime/aie_api_x86emu.h, the port / block model of gen/net_emu.py) and runs it once
per core of the member's mesh (DWL_MR x 4, ATL_NH x 4) for every image, on P8 images built as the family's board
test builds them:

  layout   #pragma aie_layout(name, base, n:s, ...) with any number of factors (single-token macros are read from the
           member's files): the leading factors whose counts multiply to the port's first dimension address it, the
           rest the second (a 3-dim port: its last two); element = base + sum(digit * stride)
  p8dw_g   X = image DWG_K(i) of dwg_xs, the addend dwg_as, golden dwg_ref (dw_layer_gen_data.py); every byte of Z is
           compared: the interiors with the golden, the borders unchanged
  at_g     P = the P8 image of at_in rolled by 3 i rows, golden = at_out rolled the same way (at_gen_data.py checks
           that rule); every byte of Z is compared

It models the data each core reads and writes and the vector arithmetic, not the DMA program (a build judges the plan,
a board run the timing). Prints `EMU PASS` / `EMU FAIL`; exits nonzero on any difference or model error.
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", ".."))
sys.path.insert(0, os.path.join(HERE, "..", "gen"))
import net_emu  # noqa: E402  (PRELUDE: the port / block model)

COMMON = r"""
namespace emu {
struct Lay { long base; int nf; long n[8], s[8]; };
/* offset of logical (i0, i1) of a port [R][C]: the leading factors with product R are the digits of i0 */
static long lay_off(const Lay &l, long R, long i0, long i1) {
    long o = l.base, prod = 1;
    int k = 0;
    for (; k < l.nf && prod < R; k++) prod *= l.n[k];
    if (prod != R) { printf("EMU ERROR layout: the factors do not split at the first dimension %ld\n", R); exit(2); }
    for (int d = k - 1; d >= 0; d--) { o += (i0 % l.n[d]) * l.s[d]; i0 /= l.n[d]; }
    for (int d = l.nf - 1; d >= k; d--) { o += (i1 % l.n[d]) * l.s[d]; i1 /= l.n[d]; }
    if (i0 || i1) { printf("EMU ERROR layout: index outside the factors\n"); exit(2); }
    return o;
}
static unsigned char *gather(const Lay &l, long R, long C, const int8_t *img, long bytes) {
    unsigned char *t = (unsigned char *)malloc(R * C);
    for (long a = 0; a < R; a++) for (long b = 0; b < C; b++) {
        const long o = lay_off(l, R, a, b);
        if (o < 0 || o >= bytes) { printf("EMU ERROR layout: element (%ld, %ld) at %ld leaves the image (%ld B)\n", a, b, o, bytes); exit(2); }
        t[a * C + b] = (unsigned char)img[o];
    }
    return t;
}
/* scatter the logical tensor into the image; `seen` counts the writers of every image byte */
static void scatter(const Lay &l, long R, long C, const unsigned char *t, int8_t *img, long bytes, unsigned char *seen) {
    for (long a = 0; a < R; a++) for (long b = 0; b < C; b++) {
        const long o = lay_off(l, R, a, b);
        if (o < 0 || o >= bytes) { printf("EMU ERROR layout: element (%ld, %ld) at %ld leaves the image (%ld B)\n", a, b, o, bytes); exit(2); }
        img[o] = (int8_t)t[a * C + b];
        if (seen[o] < 255) seen[o]++;
    }
}
template <class P> struct dims;
template <class W, class S> struct dims<aie::port<W, S>> { static constexpr long R = aie::port<W, S>::rows, C = aie::port<W, S>::cols; };
} // namespace emu
"""

DW_MAIN = r"""
#define E_NR (DW_H + 2)
#define E_PL (E_NR * DW1_ROW)
#define E_B ((long)DW_CB * E_PL)
#define E_K(i) (((i) + (i) / 4) % 4)
template <class X, class Z> static void run_cores(void (*k)(X, Z), unsigned char *x, unsigned char *, unsigned char *z) {
    for (emu::g_p0 = 0; emu::g_p0 < DWL_MR; emu::g_p0++) for (emu::g_p1 = 0; emu::g_p1 < 4; emu::g_p1++) k(X(x), Z(z));
}
template <class X, class A, class Z> static void run_cores(void (*k)(X, A, Z), unsigned char *x, unsigned char *a, unsigned char *z) {
    for (emu::g_p0 = 0; emu::g_p0 < DWL_MR; emu::g_p0++) for (emu::g_p1 = 0; emu::g_p1 < 4; emu::g_p1++) k(X(x), A(a), Z(z));
}
template <class X, class Z> static void dims_of(void (*)(X, Z), long *d) {
    d[0] = emu::dims<X>::R, d[1] = emu::dims<X>::C, d[2] = d[3] = 0, d[4] = emu::dims<Z>::R, d[5] = emu::dims<Z>::C;
}
template <class X, class A, class Z> static void dims_of(void (*)(X, A, Z), long *d) {
    d[0] = emu::dims<X>::R, d[1] = emu::dims<X>::C, d[2] = emu::dims<A>::R, d[3] = emu::dims<A>::C, d[4] = emu::dims<Z>::R, d[5] = emu::dims<Z>::C;
}
int main() {
    const emu::Lay lx = EMU_LX, lz = EMU_LZ;
    long d[6];
    dims_of(EMU_KERNEL, d);
    long bad = 0;
    for (int i = 0; i < EMU_N; i++) {
        const int8_t *xs = dwg_xs + E_K(i) * E_B, *ref = dwg_ref + E_K(i) * ((long)DW_CB * DW_H * DW1_OBLK);
        int8_t *X = (int8_t *)malloc(E_B), *Z = (int8_t *)malloc(E_B), *eZ = (int8_t *)malloc(E_B);
        unsigned char *seen = (unsigned char *)calloc(E_B, 1);
        memset(eZ, DW_ZP_OUT, E_B);
        for (long p = 0; p < DW_CB; p++) {
            for (long R = 0; R < E_NR; R++)
                memcpy(X + p * E_PL + R * DW1_ROW, xs + ((p / 2) * E_NR + R) * 2 * DW1_ROW + (p % 2) * DW1_ROW, DW1_ROW);
            for (long r = 0; r < DW_H; r++)
                memcpy(eZ + p * E_PL + (r + 1) * DW1_ROW + 8, ref + ((p / 2) * DW_H + r) * 2 * DW1_OBLK + (p % 2) * DW1_OBLK, DW1_OBLK);
        }
        memcpy(Z, eZ, E_B);
        for (long p = 0; p < DW_CB; p++)
            for (long r = 1; r <= DW_H; r++) memset(Z + p * E_PL + r * DW1_ROW + 8, 0x55, DW1_OBLK);
        unsigned char *x = emu::gather(lx, d[0], d[1], X, E_B), *a = nullptr;
#if DW_ADD
        const emu::Lay la = EMU_LA;
        a = emu::gather(la, d[2], d[3], dwg_as + E_K(i) * E_B, E_B);
#endif
        unsigned char *z = (unsigned char *)malloc(d[4] * d[5]);
        memset(z, 0x66, d[4] * d[5]);
        run_cores(EMU_KERNEL, x, a, z);
        emu::scatter(lz, d[4], d[5], z, Z, E_B, seen);
        long b = 0, multi = 0, miss = 0;
        for (long k = 0; k < E_B; k++) {
            b += Z[k] != eZ[k];
            multi += seen[k] > 1;
            const long rr = k % E_PL / DW1_ROW, px = k % DW1_ROW / 8;
            miss += (rr >= 1 && rr <= DW_H && px >= 1 && px <= DW_W) != (seen[k] == 1);
        }
        printf("EMU image %d: %ld of %ld image bytes differ; %ld bytes written twice, %ld interior / border bytes off the layout\n",
               i, b, E_B, multi, miss);
        bad += b + multi + miss;
    }
    if (emu::g_err) printf("EMU FAIL %d kernel-model error(s)\n", emu::g_err);
    if (bad || emu::g_err) { printf("EMU FAIL layer %d: %ld differing bytes\n", EMU_LAYER, bad); return 1; }
    printf("EMU PASS layer %d: %d image(s), every output byte (%ld per image) equals the golden\n", EMU_LAYER, EMU_N, E_B);
    return 0;
}
"""

AT_MAIN = r"""
#define E_ROW (ATL_WPX * 8L)
#define E_PL ((ATL_H + 2) * E_ROW)
#define E_IN (ATL_CBI * E_PL)
#define E_OUT (ATL_CBO * E_PL)
#define E_N (ATL_H * ATL_W)
template <class K, class V, class Z> static void run_cores(void (*k)(K, V, Z), unsigned char *q, unsigned char *v, unsigned char *z) {
    for (emu::g_p0 = 0; emu::g_p0 < ATL_NH; emu::g_p0++) for (emu::g_p1 = 0; emu::g_p1 < 4; emu::g_p1++) k(K(q), V(v), Z(z));
}
template <class K, class V, class Z> static void dims_of(void (*)(K, V, Z), long *d) {
    d[0] = emu::dims<K>::R, d[1] = emu::dims<K>::C, d[2] = emu::dims<V>::R, d[3] = emu::dims<V>::C, d[4] = emu::dims<Z>::R, d[5] = emu::dims<Z>::C;
}
int main() {
    const emu::Lay lk = EMU_LK, lv = EMU_LV, lz = EMU_LZ;
    long d[6];
    dims_of(EMU_KERNEL, d);
    long bad = 0;
    for (int i = 0; i < EMU_N; i++) {
        const int s = (3 * i) % ATL_H;
        int8_t *P = (int8_t *)calloc(E_IN, 1), *Z = (int8_t *)malloc(E_OUT), *eZ = (int8_t *)calloc(E_OUT, 1);
        unsigned char *seen = (unsigned char *)calloc(E_OUT, 1);
        for (long c = 0; c < ATL_CBI * 8; c++)
            for (long r = 0; r < ATL_H; r++)
                for (long px = 0; px < ATL_W; px++)
                    P[(c / 8) * E_PL + (r + 1) * E_ROW + (px + 1) * 8 + c % 8] = at_in[c * E_N + ((r - s + ATL_H) % ATL_H) * ATL_W + px];
        for (long c = 0; c < ATL_CBO * 8; c++)
            for (long r = 0; r < ATL_H; r++)
                for (long px = 0; px < ATL_W; px++)
                    eZ[(c / 8) * E_PL + (r + 1) * E_ROW + (px + 1) * 8 + c % 8] = at_out[c * E_N + ((r - s + ATL_H) % ATL_H) * ATL_W + px];
        memcpy(Z, eZ, E_OUT);
        for (long p = 0; p < ATL_CBO; p++)
            for (long r = 1; r <= ATL_H; r++) memset(Z + p * E_PL + r * E_ROW + 8, 0x55, ATL_W * 8);
        unsigned char *q = emu::gather(lk, d[0], d[1], P, E_IN), *v = emu::gather(lv, d[2], d[3], P, E_IN);
        unsigned char *z = (unsigned char *)malloc(d[4] * d[5]);
        memset(z, 0x66, d[4] * d[5]);
        run_cores(EMU_KERNEL, q, v, z);
        emu::scatter(lz, d[4], d[5], z, Z, E_OUT, seen);
        long b = 0, multi = 0, miss = 0;
        for (long k = 0; k < E_OUT; k++) {
            b += Z[k] != eZ[k];
            multi += seen[k] > 1;
            const long rr = k % E_PL / E_ROW, px = k % E_ROW / 8;
            miss += (rr >= 1 && rr <= ATL_H && px >= 1 && px <= ATL_W) != (seen[k] == 1);
        }
        printf("EMU image %d: %ld of %ld image bytes differ; %ld bytes written twice, %ld interior / border bytes off the layout\n",
               i, b, E_OUT, multi, miss);
        bad += b + multi + miss;
    }
    if (emu::g_err) printf("EMU FAIL %d kernel-model error(s)\n", emu::g_err);
    if (bad || emu::g_err) { printf("EMU FAIL layer %d: %ld differing bytes\n", EMU_LAYER, bad); return 1; }
    printf("EMU PASS layer %d: %d image(s), every output byte (%ld per image) equals the golden\n", EMU_LAYER, EMU_N, E_OUT);
    return 0;
}
"""


def die(msg):
    sys.stderr.write(f"geom_emu.py: error: {msg}\n")
    sys.exit(1)


def layout(text, name):
    """The aie_layout pragma of port `name` as a C++ initializer of emu::Lay (the macros stay: the harness includes
    the member's files, so the compiler expands them), or None."""
    m = re.search(r"^#pragma aie_layout\(%s,([^)]*)\)" % name, text, re.M)
    if not m:
        return None
    parts = [p.strip() for p in m.group(1).split(",")]
    base, dims = parts[0], [p.split(":") for p in parts[1:]]
    if len(dims) > 8:
        die(f"port {name}: more than 8 layout factors")
    return "{%s, %d, {%s}, {%s}}" % (base, len(dims), ", ".join(d[0] for d in dims), ", ".join(d[1] for d in dims))


def harness(mdir, n_images, work):
    env = dict(l.split(" ", 1) for l in open(os.path.join(mdir, "build.env")).read().splitlines() if " " in l)
    layer, fam = int(env["LAYER"]), env["FAMILY"]
    pre = f"L{layer}_"
    stem = {"p8dw_g": "p8dw_g_kernel.cc", "at_g": "at_g_kernel.cc"}.get(fam)
    if not stem:
        die(f"family {fam!r}: the emulation covers p8dw_g and at_g")
    kernel = os.path.join(mdir, pre + stem)
    text = open(kernel).read()
    with open(os.path.join(work, "emu_" + os.path.basename(kernel)), "w") as f:  # per-core statics: see the docstring
        f.write(re.sub(r"\bstatic (int \w+_ready = 0;)", r"\1", text))
    fn = re.findall(r"__global__\s+void\s+(\w+)\s*\(", text)[0]
    # the pragmas of the active preprocessor branch (the layout form depends on the geometry literals)
    r = subprocess.run(["g++", "-E", "-x", "c++", "-w", f"-I{mdir}", f"-I{REPO}/src/mlir/runtime", kernel],
                       capture_output=True, text=True)
    if r.returncode:
        die("preprocessing the member failed:\n" + "\n".join(r.stderr.splitlines()[:20]))
    active = r.stdout
    n = n_images or (3 if fam == "at_g" else 8)
    lines = [net_emu.PRELUDE, f'#include "{pre}inst_data.h"', f'#include "emu_{os.path.basename(kernel)}"', COMMON,
             f"#define EMU_N {n}", f"#define EMU_LAYER {layer}", f"#define EMU_KERNEL {fn}"]
    # the member's names carry the prefix: the harness text uses the family's names through these aliases
    names = sorted(set(re.findall(r"\b%s(\w+)\b" % pre, text + open(os.path.join(mdir, pre + "inst_params.h")).read()
                                  + open(os.path.join(mdir, pre + "inst_data.h")).read())))
    lines += [f"#define {nm} {pre}{nm}" for nm in names if re.fullmatch(r"(DW\w*|ATL?_\w+|dwg_\w+|at_in|at_out)", nm)]
    if fam == "p8dw_g":
        lines += [f"#define EMU_LX emu::Lay{layout(active, 'x')}", f"#define EMU_LZ emu::Lay{layout(active, 'z')}"]
        la = layout(active, "a")
        if la:
            lines.append(f"#define EMU_LA emu::Lay{la}")
        return "\n".join(lines) + "\n" + DW_MAIN
    lines += [f"#define EMU_LK emu::Lay{layout(active, 'kqk')}", f"#define EMU_LV emu::Lay{layout(active, 'kvv')}",
              f"#define EMU_LZ emu::Lay{layout(active, 'z')}"]
    return "\n".join(lines) + "\n" + AT_MAIN


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("member_dir")
    ap.add_argument("--images", type=int, default=0, help="images to emulate (default: 8 depthwise, 3 attention)")
    ap.add_argument("--keep", default=None, help="keep the harness and the binary in this directory")
    a = ap.parse_args(argv)
    mdir = os.path.abspath(a.member_dir)
    with tempfile.TemporaryDirectory(prefix="geom_emu_") as tmp:
        work = a.keep or tmp
        os.makedirs(work, exist_ok=True)
        open(os.path.join(work, "harness.cc"), "w").write(harness(mdir, a.images, work))
        cmd = ["g++", "-std=c++20", "-O2", "-w", f"-I{work}", f"-I{mdir}", f"-I{REPO}/src/mlir/runtime", f"-I{REPO}/src/aiednn/micro",
               f"-I{REPO}/src/aiednn/engine/micro", os.path.join(work, "harness.cc"), "-o", os.path.join(work, "emu")]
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
