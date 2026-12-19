#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""x86 emulation of ONE generated member of the data-movement families p8up2 (nearest x2 upsample) and p8mp (max
pool): the output directory of net_gen2.py --single.

usage: p8move_emu.py <member dir> [--keep <dir>]

Compiles the member's kernel copy (exactly the file a board build takes) with g++ against the emulated AIE API
(src/mlir/runtime/aie_api_x86emu.h and the port / block model of gen/net_emu.py) and runs it once per core of the
4 x 4 mesh on image 0 of the layer file (the member's chain_in):

  layout   the #pragma aie_layout line of each port that the preprocessor leaves (the member's literal defines pick
           it), with any number of factors: the leading factors whose counts multiply to the port's first dimension
           address it, the rest the second; element = base + sum(digit * stride), relative to the layer's first plane
  check    the output planes start as 0x77: after the run their interiors must have the crc32 of the layer file's
           output (the member's *_CRC0, written by the data generator from layerNNN.npz) and every other byte must
           still be 0x77; every logical output byte must have been stored exactly once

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

# family -> (kernel stem, macro prefix of the kernel, of the test; output rows / px per input row / px)
FAMILIES = {"p8up2": ("p8up2_kernel.cc", "UP2_", "P8UP2T_", "{p}UP2_CB", "2 * {p}UP2_H", "2 * {p}UP2_W", "{p}UP2_OPITCH",
                      "{p}UP2_OPL", "{p}UP2_IPL"),
            "p8mp": ("p8mp_kernel.cc", "MP_", "P8MPT_", "{p}MP_CB", "{p}MP_H", "{p}MP_W", "{p}MP_PITCH", "{p}MP_PLANE",
                     "{p}MP_PLANE")}

MAIN = r"""
namespace emu {
struct Lay { long base; int nf; long n[8], s[8]; };
/* byte offset of logical (i0, i1) of a port [R][C]: the leading factors with product R are the digits of i0 */
static long lay_off(const Lay &l, long R, long i0, long i1) {
    long o = l.base, prod = 1;
    int k = 0;
    for (; k < l.nf && prod < R; k++) prod *= l.n[k];
    if (prod != R) { printf("EMU FAIL layout: the factors do not split at the first dimension %ld\n", R); exit(2); }
    for (int d = k - 1; d >= 0; d--) { o += (i0 % l.n[d]) * l.s[d]; i0 /= l.n[d]; }
    for (int d = l.nf - 1; d >= k; d--) { o += (i1 % l.n[d]) * l.s[d]; i1 /= l.n[d]; }
    if (i0 || i1) { printf("EMU FAIL layout: index outside the factors\n"); exit(2); }
    return o;
}
template <class X, class Z> void run(void (*k)(X, Z), const int8_t *ximg, long xbytes, int8_t *zimg, long zbytes,
                                     const Lay &lx, const Lay &lz, long *twice, long *never) {
    const long xr = X::rows, xc = X::cols;
    const long zr = Z::rows, zc = Z::cols;
    unsigned char *x = (unsigned char *)malloc(xr * xc), *z = (unsigned char *)malloc(zr * zc);
    for (long a = 0; a < xr; a++) for (long b = 0; b < xc; b++) {
        const long o = lay_off(lx, xr, a, b);
        if (o < 0 || o >= xbytes) { printf("EMU FAIL layout x: element (%ld, %ld) at %ld leaves the planes\n", a, b, o); exit(2); }
        x[a * xc + b] = (unsigned char)ximg[o];
    }
    memset(z, 0x55, zr * zc);
    for (g_p0 = 0; g_p0 < 4; g_p0++) for (g_p1 = 0; g_p1 < 4; g_p1++) k(X(x), Z(z));
    unsigned char *hit = (unsigned char *)calloc(zbytes, 1);
    for (long a = 0; a < zr; a++) for (long b = 0; b < zc; b++) {
        const long o = lay_off(lz, zr, a, b);
        if (o < 0 || o >= zbytes) { printf("EMU FAIL layout z: element (%ld, %ld) at %ld leaves the planes\n", a, b, o); exit(2); }
        *twice += hit[o]++;
        zimg[o] = (int8_t)z[a * zc + b];
    }
    (void)never;
}
} // namespace emu

static unsigned int crc32_of(unsigned int c, const unsigned char *p, long n) {
    for (long i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c & 1) ? (c >> 1) ^ 0xEDB88320u : c >> 1;
    }
    return c;
}

int main() {
    const emu::Lay lx = EMU_LX, lz = EMU_LZ;
    const long xbytes = (long)EMU_CB * EMU_IPL, zbytes = (long)EMU_CB * EMU_OPL;
    int8_t *zimg = (int8_t *)malloc(zbytes);
    memset(zimg, 0x77, zbytes);
    long twice = 0, never = 0, other = 0;
    emu::run(EMU_KERNEL, (const int8_t *)EMU_X, xbytes, zimg, zbytes, lx, lz, &twice, &never);
    unsigned int crc = 0xFFFFFFFFu;
    for (long q = 0; q < EMU_CB; q++)
        for (long r = 0; r < EMU_OPL / EMU_OPITCH; r++) {
            const int8_t *row = zimg + q * EMU_OPL + r * EMU_OPITCH;
            const int in = r >= 1 && r <= EMU_OH;
            for (long b = 0; b < EMU_OPITCH; b++)
                if (!(in && b >= 8 && b < 8 + EMU_OW * 8))
                    other += row[b] != 0x77;
            if (in)
                crc = crc32_of(crc, (const unsigned char *)row + 8, EMU_OW * 8);
        }
    const int ok = ~crc == EMU_CRC0 && !other && !twice && !emu::g_err;
    printf("EMU %s layer %d: output interior crc32 %08x (layer file %08x), %ld bytes outside the interior written, "
           "%ld bytes stored twice, %d kernel-model error(s)\n", ok ? "PASS" : "FAIL", EMU_LAYER, ~crc, EMU_CRC0,
           other, twice, emu::g_err);
    return ok ? 0 : 1;
}
"""


def die(msg):
    sys.stderr.write(f"p8move_emu.py: error: {msg}\n")
    sys.exit(1)


def layout(pre_text, name):
    """The active aie_layout pragma of port `name` (the preprocessor's output) as a C++ initializer of emu::Lay."""
    m = re.findall(r"^\s*#pragma aie_layout\(%s,([^)]*)\)" % name, pre_text, re.M)
    if len(m) != 1:
        die(f"port {name}: expected one active aie_layout line, found {len(m)}")
    parts = [p.strip() for p in m[0].split(",")]
    dims = [p.split(":") for p in parts[1:]]
    return "{%s, %d, {%s}, {%s}}" % (parts[0], len(dims), ", ".join(d[0] for d in dims), ", ".join(d[1] for d in dims))


def harness(mdir, work):
    env = dict(l.split(" ", 1) for l in open(os.path.join(mdir, "build.env")).read().splitlines() if " " in l)
    layer, fam = int(env["LAYER"]), env["FAMILY"]
    if fam not in FAMILIES:
        die(f"{mdir}: family {fam} is not one of {', '.join(FAMILIES)}")
    stem, _kp, tp, cb, oh, ow, opitch, opl, ipl = FAMILIES[fam]
    p = f"L{layer}_"
    kernel = os.path.join(mdir, p + stem)
    r = subprocess.run(["g++", "-E", "-x", "c++", "-w", kernel], capture_output=True, text=True)
    if r.returncode:
        die("preprocessing the member kernel failed:\n" + r.stderr[-800:])
    fn = re.findall(r"__global__\s+void\s+(\w+)\s*\(", r.stdout)[0]
    f = lambda s: s.format(p=p)  # noqa: E731
    lines = [net_emu.PRELUDE, f'#include "{p}inst_params.h"', f'#include "{p}inst_data.h"', f'#include "{p}{stem}"',
             f"#define EMU_LX emu::Lay{layout(r.stdout, 'x')}", f"#define EMU_LZ emu::Lay{layout(r.stdout, 'z')}",
             f"#define EMU_LAYER {layer}", f"#define EMU_KERNEL {fn}", f"#define EMU_X {p}chain_in",
             f"#define EMU_CRC0 {p}{tp}CRC0", f"#define EMU_CB ({f(cb)})", f"#define EMU_OH ({f(oh)})",
             f"#define EMU_OW ({f(ow)})", f"#define EMU_OPITCH ({f(opitch)})", f"#define EMU_OPL ({f(opl)})",
             f"#define EMU_IPL ({f(ipl)})"]
    open(os.path.join(work, "harness.cc"), "w").write("\n".join(lines) + "\n" + MAIN)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("member_dir")
    ap.add_argument("--keep", default=None, help="keep the harness and the binary in this directory")
    a = ap.parse_args(argv)
    mdir = os.path.abspath(a.member_dir)
    with tempfile.TemporaryDirectory(prefix="p8move_emu_") as tmp:
        work = a.keep or tmp
        os.makedirs(work, exist_ok=True)
        harness(mdir, work)
        cmd = ["g++", "-std=c++20", "-O2", "-w", f"-I{mdir}", f"-I{REPO}/src/mlir/runtime",
               os.path.join(work, "harness.cc"), "-o", os.path.join(work, "emu")]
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
