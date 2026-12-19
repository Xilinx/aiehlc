#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""x86 emulation of ONE generated member of the 3x3 band family (net_gen2 / net_desc output directory).

usage: net_emu.py <member dir> [--images N] [--keep <dir>]

Compiles the member's kernel copy (L<n>_inst_c3_kernel.cc, exactly the file a board build takes) with g++ against
src/mlir/runtime/aie_api_x86emu.h and runs it once per core of the 4 x 4 mesh for every image of the member's data
header, then compares the whole output image (interior and borders) with the header's golden:

  ports       aie::port<window *, aie::shape<R, C>> = a logical [R][C] byte tensor
  layout      #pragma aie_layout(name, base, n0:s0, n1:s1, n2:s2) maps the logical tensor onto the P8 image the
              test passes (the engine buffer): logical (i0, i1, i2) is the byte base + i0 s0 + i1 s1 + i2 s2
  blocks      aie::load_buffer gathers the block into a fresh 64-byte aligned allocation of exactly the block's size,
              aie::store_buffer hands out a poisoned block that aie::commit scatters back; a block outside the
              tensor, a block still held at the kernel's end, or a release / commit without a block is an error
  weights     the logical w tensor is the header's inst_w (the test's aiehlc_plan_arrange source)

It models the DATA each core reads and writes and the vector arithmetic, not the DMA program: the kernel analysis
(`aiehlc-convtile trace`) and a build judge the plan, a board run the timing. Prints `EMU PASS` / `EMU FAIL` and
exits nonzero on any difference or model error.
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", ".."))

PRELUDE = r"""
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <type_traits>
#define __global__
#define chess_prepare_for_pipelining
#define chess_loop_range(...)
#define chess_flatten_loop
#define chess_unroll_loop(...)
#define chess_storage(...)
namespace emu {
inline int g_p0, g_p1, g_err;
#define EMU_E(...) do { if (emu::g_err++ < 20) { printf("EMU ERROR core(%d,%d): ", emu::g_p0, emu::g_p1); \
    printf(__VA_ARGS__); putchar('\n'); } } while (0)
struct Blk { unsigned char *m; int r, c, nr, nc; };
struct AnyPtr { void *p; template <class T> operator T *() const { return (T *)p; } };
} // namespace emu
namespace aie {
enum class share { none, neighbor, broadcast };
enum class stage { none, memtile, memtile_ring };
struct load_opts { int depth = 0; bool resident = false; aie::share share = aie::share::none;
                   aie::stage stage = aie::stage::none; int ring = 0; bool keep = false; int parts = 0; int align = 0; };
template <int... D> struct shape {};
template <class W, class S> struct port;
template <class W, int R, int C> struct port<W, shape<R, C>> {
    static constexpr int rows = R, cols = C, dim2 = 0;
    static constexpr int out = std::remove_pointer_t<W>::out;
    unsigned char *base;
    std::deque<emu::Blk> live;
    explicit port(unsigned char *b) : base(b) {}
    port(const port &) = delete;
    ~port() {
        if (!live.empty()) EMU_E("%zu block(s) still held at the kernel's end", live.size());
        for (auto &b : live) free(b.m);
    }
};
/* a 3-dim port [A][B][C] is the logical [A][B * C]; its blocks take whole last dims: {a, b, 0} + {na, nb, C} */
template <class W, int A, int B, int C> struct port<W, shape<A, B, C>> {
    static constexpr int rows = A, cols = B * C, dim2 = C;
    static constexpr int out = std::remove_pointer_t<W>::out;
    unsigned char *base;
    std::deque<emu::Blk> live;
    explicit port(unsigned char *b) : base(b) {}
    port(const port &) = delete;
    ~port() {
        if (!live.empty()) EMU_E("%zu block(s) still held at the kernel's end", live.size());
        for (auto &b : live) free(b.m);
    }
};
template <class P> emu::AnyPtr emu_block(P &p, std::initializer_list<int> o, std::initializer_list<int> s, int st) {
    emu::Blk b{nullptr, o.begin()[0], o.begin()[1], s.begin()[0], s.begin()[1]};
    if (P::dim2) {
        if (o.size() != 3 || s.size() != 3 || o.begin()[2] != 0 || s.begin()[2] != P::dim2) {
            EMU_E("a block of a 3-dim port needs 3 dims and the whole last dim");
            abort();
        }
        b.c *= P::dim2, b.nc *= P::dim2;
    } else if (o.size() != 2 || s.size() != 2) { EMU_E("a block needs 2 dims"); abort(); }
    if (st != P::out) EMU_E("%s on an %s port", st ? "store_buffer" : "load_buffer", P::out ? "output" : "input");
    if (b.nr <= 0 || b.nc <= 0 || b.r < 0 || b.c < 0 || b.r + b.nr > P::rows || b.c + b.nc > P::cols) {
        EMU_E("block [%d,%d]+[%d,%d] leaves the tensor [%d][%d]", b.r, b.c, b.nr, b.nc, P::rows, P::cols);
        abort();
    }
    const size_t bytes = (size_t)b.nr * b.nc;
    void *q = nullptr;
    if (posix_memalign(&q, 64, (bytes + 63) / 64 * 64)) abort();
    b.m = (unsigned char *)q;
    memset(b.m, 0xA5, (bytes + 63) / 64 * 64);
    if (!st)
        for (int i = 0; i < b.nr; i++) memcpy(b.m + (size_t)i * b.nc, p.base + (size_t)(b.r + i) * P::cols + b.c, b.nc);
    p.live.push_back(b);
    return {b.m};
}
template <class P> emu::AnyPtr load_buffer(P &p, std::initializer_list<int> o, std::initializer_list<int> s, load_opts = {}) {
    return emu_block(p, o, s, 0);
}
template <class P> emu::AnyPtr store_buffer(P &p, std::initializer_list<int> o, std::initializer_list<int> s, load_opts = {}) {
    return emu_block(p, o, s, 1);
}
template <class P> void emu_unblock(P &p, int st) {
    if (st != P::out) EMU_E("%s on an %s port", st ? "commit" : "release", P::out ? "output" : "input");
    if (p.live.empty()) { EMU_E("%s without a block held", st ? "commit" : "release"); return; }
    emu::Blk b = p.live.front();
    p.live.pop_front();
    if (st)
        for (int i = 0; i < b.nr; i++) memcpy(p.base + (size_t)(b.r + i) * P::cols + b.c, b.m + (size_t)i * b.nc, b.nc);
    free(b.m);
}
template <class P> void release(P &p) { emu_unblock(p, 0); }
template <class P> void commit(P &p) { emu_unblock(p, 1); }
inline int program_id(int a) { return a == 0 ? emu::g_p0 : emu::g_p1; }
} // namespace aie
struct input_window_int8 { static constexpr int out = 0; };
struct output_window_int8 { static constexpr int out = 1; };
static inline void klog(const char *, int) {}
#include "aie_api_x86emu.h"
"""

MAIN = r"""
namespace emu {
struct Lay { long base, n[3], s[3]; };
static long lay_bytes(const Lay &l) { long m = 0; for (int d = 0; d < 3; d++) if (l.n[d] * l.s[d] > m) m = l.n[d] * l.s[d]; return m; }
/* logical [n0][n1 * n2] <-> the image: (i0, i1, i2) at base + i0 s0 + i1 s1 + i2 s2 */
static unsigned char *gather(const Lay &l, const int8_t *img) {
    unsigned char *t = (unsigned char *)malloc(l.n[0] * l.n[1] * l.n[2]);
    long k = 0;
    for (long a = 0; a < l.n[0]; a++) for (long b = 0; b < l.n[1]; b++) for (long c = 0; c < l.n[2]; c++)
        t[k++] = (unsigned char)img[l.base + a * l.s[0] + b * l.s[1] + c * l.s[2]];
    return t;
}
static void scatter(const Lay &l, const unsigned char *t, int8_t *img) {
    long k = 0;
    for (long a = 0; a < l.n[0]; a++) for (long b = 0; b < l.n[1]; b++) for (long c = 0; c < l.n[2]; c++)
        img[l.base + a * l.s[0] + b * l.s[1] + c * l.s[2]] = (int8_t)t[k++];
}
template <class X, class W, class Z> void cores(void (*k)(X, W, Z), unsigned char *x, unsigned char *w, unsigned char *, unsigned char *z) {
    for (g_p0 = 0; g_p0 < 4; g_p0++) for (g_p1 = 0; g_p1 < 4; g_p1++) k(X(x), W(w), Z(z));
}
template <class X, class W, class R, class Z> void cores(void (*k)(X, W, R, Z), unsigned char *x, unsigned char *w, unsigned char *r, unsigned char *z) {
    for (g_p0 = 0; g_p0 < 4; g_p0++) for (g_p1 = 0; g_p1 < 4; g_p1++) k(X(x), W(w), R(r), Z(z));
}
} // namespace emu

/* A walk may reach EMU_TAIL bytes past an image (r18_c3x: the addend row of a 14-px tensor run as 16 px). Inputs
   get that tail with any value (0x33); the output's tail (0x5A) must come back unchanged. */
#ifndef EMU_TAIL
#define EMU_TAIL 0
#endif
static int8_t *emu_image(const int8_t *src, long bytes, int fill) {
    int8_t *m = (int8_t *)malloc(bytes + EMU_TAIL + 1);
    memcpy(m, src, bytes);
    memset(m + bytes, fill, EMU_TAIL);
    return m;
}

int main() {
    const emu::Lay lx = EMU_LX, lz = EMU_LZ;
    const long ximg = emu::lay_bytes(lx), zimg = emu::lay_bytes(lz);
    long bad = 0, total = 0;
    for (int i = 0; i < EMU_N; i++) {
        unsigned char *x = emu::gather(lx, emu_image(EMU_XS + i * ximg, ximg, 0x33));
        unsigned char *r = nullptr;
#ifdef EMU_LR
        const emu::Lay lr = EMU_LR;
        r = emu::gather(lr, emu_image(EMU_AS + i * emu::lay_bytes(lr), emu::lay_bytes(lr), 0x33));
#endif
        unsigned char *z = (unsigned char *)malloc(lz.n[0] * lz.n[1] * lz.n[2]);
        memset(z, 0x55, lz.n[0] * lz.n[1] * lz.n[2]);
        int8_t *out = emu_image(EMU_REFS + i * zimg, zimg, 0x5A); /* the borders the layer does not write */
        int8_t *want = emu_image(EMU_REFS + i * zimg, zimg, 0x5A);
        const unsigned char *zr = emu::gather(lz, want);
        emu::cores(EMU_KERNEL, x, (unsigned char *)EMU_W, r, z);
        long b = 0;
        for (long k = 0; k < lz.n[0] * lz.n[1] * lz.n[2]; k++) b += z[k] != zr[k];
        emu::scatter(lz, z, out);
        long w = 0;
        for (long k = 0; k < zimg + EMU_TAIL; k++) w += out[k] != want[k];
        printf("EMU image %d: %ld of %ld interior bytes differ, %ld of %ld image bytes differ\n", i, b,
               lz.n[0] * lz.n[1] * lz.n[2], w, zimg + EMU_TAIL);
        bad += b + w;
        total += zimg + EMU_TAIL;
    }
    if (emu::g_err) printf("EMU FAIL %d kernel-model error(s)\n", emu::g_err);
    if (bad || emu::g_err) { printf("EMU FAIL layer %d: %ld differing bytes\n", EMU_LAYER, bad); return 1; }
    printf("EMU PASS layer %d: %d image(s), every output byte (%ld) equals the golden\n", EMU_LAYER, EMU_N, total);
    return 0;
}
"""


def die(msg):
    sys.stderr.write(f"net_emu.py: error: {msg}\n")
    sys.exit(1)


def layout(text, name):
    """The aie_layout pragma of port `name` as a C++ initializer of emu::Lay, or None."""
    m = re.search(r"^#pragma aie_layout\(%s,([^)]*)\)" % name, text, re.M)
    if not m:
        return None
    parts = [p.strip() for p in m.group(1).split(",")]
    base, dims = parts[0], [p.split(":") for p in parts[1:]]
    if len(dims) != 3:
        die(f"port {name}: the emulation takes 3 layout dims, the pragma has {len(dims)}")
    return "{%s, {%s}, {%s}}" % (base, ", ".join(d[0] for d in dims), ", ".join(d[1] for d in dims))


def harness(mdir, n_images):
    env = dict(l.split(" ", 1) for l in open(os.path.join(mdir, "build.env")).read().splitlines() if " " in l)
    layer = int(env["LAYER"])
    pre = f"L{layer}_"
    kernel = os.path.join(mdir, pre + "inst_c3_kernel.cc")
    if not os.path.exists(kernel):
        die(f"{kernel}: the emulation covers the 3x3 band family (inst_c3 / r18_c3 / r18_c3x) so far")
    text = open(kernel).read()
    fn = re.findall(r"__global__\s+void\s+(\w+)\s*\(", text)[0]
    lx, lz, lr = layout(text, "x"), layout(text, "z"), layout(text, "res")
    if not lx or not lz:
        die("the kernel has no aie_layout pragma for x and z")
    n = min(n_images, int(env["N"])) if n_images else int(env["N"])
    lines = [PRELUDE, f'#include "{pre}inst_data.h"', f'#include "{os.path.basename(kernel)}"',
             f"#define EMU_LX emu::Lay{lx}", f"#define EMU_LZ emu::Lay{lz}", f"#define EMU_N {n}",
             f"#define EMU_LAYER {layer}", f"#define EMU_KERNEL {fn}", f"#define EMU_XS {pre}inst_xs",
             f"#define EMU_REFS {pre}inst_refs", f"#define EMU_W {pre}inst_w"]
    if lr:
        lines += [f"#define EMU_LR emu::Lay{lr}", f"#define EMU_AS {pre}inst_as"]
    if "EMU_TAIL" in env:
        lines.append(f"#define EMU_TAIL ({env['EMU_TAIL']})")
    return "\n".join(lines) + "\n" + MAIN


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("member_dir")
    ap.add_argument("--images", type=int, default=0, help="emulate the first N images only (default: all)")
    ap.add_argument("--keep", default=None, help="keep the harness and the binary in this directory")
    a = ap.parse_args(argv)
    mdir = os.path.abspath(a.member_dir)
    with tempfile.TemporaryDirectory(prefix="net_emu_") as tmp:
        work = a.keep or tmp
        os.makedirs(work, exist_ok=True)
        open(os.path.join(work, "harness.cc"), "w").write(harness(mdir, a.images))
        cmd = ["g++", "-std=c++20", "-O2", "-w", f"-I{mdir}", f"-I{REPO}/src/mlir/runtime", f"-I{REPO}/src/aiednn/micro", f"-I{REPO}/src/aiednn/engine/micro",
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
