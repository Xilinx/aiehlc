#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""net4: one generated program for a block of yolo26m engine layers (members = generated kernels, one core program each).

usage: net_gen.py --root <repo> --s2 <s2 recipe dir> --npz <layer npz dir> --ye-net <ye_net.h> --out <dir>
                  [--layers 13,14,15,16,17,18,19] [--n 20] [--rot 7] [--gap 4096]

<s2 recipe dir> holds sweepcv/defs_sw.py (1x1 define script) and c3add/defs.py (3x3 define script); <npz dir> holds
layerNNN.npz (the engine references); <ye_net.h> is the engine table, whose rows give the wiring of every layer
(input / output / addend buffer, channel block, planes) and whose order is the network order.

For every layer of the list it writes, into <out>:
  L<n>_inst_cv_kernel.cc | L<n>_inst_c3_kernel.cc   the member copy (net_member.py: prefixed macros, defines at the top)
  L<n>_inst_data.h, L<n>_inst_params.h              its weights and parameters (one image: the chain makes the images)
and the chain of the block:
  chain_data.h   the buffer images of every image i = 0 .. N-1: image 0 as bytes (the layer goldens), images 1.. as a CRC32
                 per plane; the chain is computed in numpy from the weights, exactly as the kernels compute it.
  net4_test.cc   the program: the buffer table (engine buffer ids and planes), the CHAIN table (one row per member in
                 network order), the geometry and zero-point checks, the launches, the checks and the timings.

The recipes (define sets per kind) are the standalone ones: 1x1 layers by sweepcv/defs_sw.py; 3x3 stride-1 layers by
c3add/defs.py with INST3_WSTREAM=1 and ROWB 5, BAND2 0 without the add (the layer 15 build) or BAND2 1, NQ 1 with it
(the layer 16 build). The INST3_ADD=0 copies are stripped with inst_c3_strip_add.py (the layer 15 recipe, go2.sh).
Premise checks (a failure is an error): each layer's input and addend equal the producers' outputs in the engine
table for image 0, and every layer output equals its golden. Test-only knobs stay --define values of the build.
"""
import argparse
import os
import re
import subprocess
import sys
import zlib

import numpy as np
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())

CV_TEST_ONLY = r"INST_(N|PASSES|COL0|ROW0|ROW1|ROT_STEP|GAP)"
C3_TEST_ONLY = r"INST3_(N|PASSES|COL0|ROW0|ROW1|ROT_STEP|GAP)"
C3_KNOBS = {
    False: {"INST3_WSTREAM": "1", "INST3_BAND2": "0", "INST3_ROWB": "5", "INST3_ADD": "0"},
    True: {"INST3_WSTREAM": "1", "INST3_BAND2": "1", "INST3_NQ": "1", "INST3_ROWB": "5", "INST3_ADD": "1"},
}
BUF_ORDER = None  # buffers are numbered in first-use order of the rows


def die(msg):
    sys.stderr.write(f"net_gen.py: error: {msg}\n")
    sys.exit(1)


def run(cmd, env=None):
    e = dict(os.environ)
    e.update(env or {})
    p = subprocess.run(cmd, env=e, capture_output=True, text=True)
    if p.returncode != 0:
        die(f"{' '.join(cmd[:3])} failed rc={p.returncode}: {(p.stderr or p.stdout)[-800:]}")
    return p.stdout


# ---------------------------------------------------------------- the engine table (wiring) ----------------------------
def parse_ye_net(path):
    """Rows of ye_layers[]: index = layer index. Returns list of dicts (kind, k, in_buf, in_blk, cbi, out_buf, out_blk,
    cbo, add_buf, add_blk, name)."""
    lines = open(path).read().split("\n")
    start = next(i for i, l in enumerate(lines) if "ye_layers[YE_NLAYERS]" in l)
    rows = []
    for l in lines[start + 1:]:
        if l.startswith("};"):
            break
        m = re.match(r"\s*\{(.*)\},\s*/\*\s*(.*?)\s*\*/", l)
        if not m:
            continue
        nums = [int(v) for v in re.findall(r"-?\d+", m.group(1).split("{")[0])]
        rows.append(dict(kind=nums[0], k=nums[2], s=nums[3], in_buf=nums[5], in_blk=nums[6], cbi=nums[7],
                         out_buf=nums[8], out_blk=nums[9], cbo=nums[10], add_buf=nums[11], add_blk=nums[12],
                         name=m.group(2)))
    if not rows:
        die(f"no rows in {path}")
    return rows


# ---------------------------------------------------------------- defines -----------------------------------------------
def parse_defines(text, test_only):
    out = []
    for w in text.split():
        pass
    for m in re.finditer(r"--define\s+(\w+)=(\S+)", text):
        if not re.fullmatch(test_only, m.group(1)):
            out.append((m.group(1), m.group(2)))
    return out


def define_dict(pairs):
    return {k: int(v) for k, v in pairs}


# ---------------------------------------------------------------- the chain (numpy, exact integer formula) -------------
def rsr(t, s):
    return (t + (1 << (s - 1))) >> s


class Conv:
    def __init__(self, dl, NR, W):
        Wt = dl["weight"].astype(np.int64)
        self.k = Wt.shape[2]
        self.W = Wt
        self.CO = Wt.shape[0] // 8
        self.CB = Wt.shape[1] // 8
        self.B = dl["bias_B"].astype(np.int64)
        self.M = dl["mult_M"].astype(np.int64)
        self.lut = dl["silu_lut"].astype(np.int64)
        self.S, self.S1 = int(dl["shift_S"]), int(dl["shift_S1"])
        self.act = int(dl["has_act"])
        self.zin, self.zout = int(dl["in_zp"]), int(dl["out_zp"])
        self.add = int(dl["add"])
        self.adda = None
        if self.add:
            self.adda = (int(dl["add_Av"]), int(dl["add_Aa"]), int(dl["add_C"]), int(dl["add_SH"]))
        self.NR, self.Wd = NR, W

    def __call__(self, x, addimg=None):
        NR, Wd, k = self.NR, self.Wd, self.k
        CI = self.CB * 8
        xc = x[:, :, :Wd + 2, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(CI, NR + 2, Wd + 2)
        acc = np.zeros((self.CO * 8, NR * Wd), np.int64)
        off = 1 - (k - 1) // 2
        for dy in range(k):
            for dx in range(k):
                sl = xc[:, off + dy:off + dy + NR, off + dx:off + dx + Wd].reshape(CI, NR * Wd)
                acc += self.W[:, :, dy, dx] @ sl
        a = acc + self.B[:, None]
        t1 = np.clip(rsr(a, self.S1), -32768, 32767)
        p = np.clip(rsr(t1 * self.M[:, None], self.S - self.S1), -128, 127)
        v = self.lut[p + 128] if self.act else p
        if addimg is not None:
            Av, Aa, C, SH = self.adda
            at = addimg[:, 1:NR + 1, 1:Wd + 1, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(self.CO * 8, NR * Wd)
            v = np.clip(rsr(v * Av + at * Aa + C, SH), -128, 127)
        return v.reshape(self.CO * 8, NR, Wd)


def to_p8(interior, planes, NR, Wd, WPAD, zp):
    img = np.full((planes, NR + 2, WPAD, 8), zp, np.int8)
    img[:, 1:NR + 1, 1:Wd + 1, :] = interior.reshape(planes, 8, NR, Wd).transpose(0, 2, 3, 1)
    return img


def rotate(x0, i, NR, Wd, rot):
    idx = (np.arange(NR) + rot * i) % NR
    xi = x0.copy()
    xi[:, 1:NR + 1, 1:Wd + 1, :] = x0[:, 1 + idx, 1:Wd + 1, :]
    return xi


def simulate(rows, convs, npz, N, rot, NR, Wd, WPAD):
    """Runs the block like the device, buffer by buffer. Returns (slots, g0, crc, info).
    slots: sorted list of (buffer id, plane, initial?) of every plane the block defines; g0: image 0 planes (bytes);
    crc: [N][len(slots)] CRC32 of each plane of each image (full planes incl. borders)."""
    PLANE = (NR + 2) * WPAD * 8
    planes = {}
    for r in rows:
        for b, blk, c in [(r["in_buf"], r["in_blk"], r["cbi"]), (r["out_buf"], r["out_blk"], r["cbo"])] + \
                ([(r["add_buf"], r["add_blk"], r["cbo"])] if r["add_buf"] >= 0 else []):
            planes[b] = max(planes.get(b, 0), blk + c)
    # the initial planes: read before any row writes them; their image 0 is the first reader's input
    written, initial, init_src = set(), {}, {}
    for r in rows:
        reads = [(r["in_buf"], r["in_blk"] + q) for q in range(r["cbi"])]
        if r["add_buf"] >= 0:
            reads += [(r["add_buf"], r["add_blk"] + q) for q in range(r["cbo"])]
        for key in reads:
            if key not in written:
                initial.setdefault(key, True)
        for q in range(r["cbo"]):
            written.add((r["out_buf"], r["out_blk"] + q))
    # the initial planes' source: the image-0 input of the first row that reads them as a row input
    for li, r in enumerate(rows):
        srcs = [(r["in_buf"], r["in_blk"] + q, npz[r["name"]]["in_p8"][q]) for q in range(r["cbi"])]
        if r["add_buf"] >= 0:
            srcs += [(r["add_buf"], r["add_blk"] + q, npz[r["name"]]["add_p8"][q]) for q in range(r["cbo"])]
        for b, p, src in srcs:
            key = (b, p)
            if key in initial:
                if key in init_src and not np.array_equal(init_src[key], src):
                    die(f"initial plane {key}: readers disagree on image 0 ({rows[li]['name']})")
                init_src.setdefault(key, src)
    keys = sorted(set(list(initial.keys())) | written)
    bufs0 = {b: np.zeros((planes[b], NR + 2, WPAD, 8), np.int8) for b in planes}
    for (b, p), src in init_src.items():
        bufs0[b][p] = src
    slots = [(b, p, (b, p) in initial) for (b, p) in keys]
    info = []
    # image 0 checked row by row against the engine tables (premises) and the goldens
    g0bufs = {b: v.copy() for b, v in bufs0.items()}
    for r in rows:
        cv = convs[r["name"]]
        xin = g0bufs[r["in_buf"]][r["in_blk"]:r["in_blk"] + r["cbi"]].copy()
        ref_in = npz[r["name"]]["in_p8"]
        bad_in = int((xin != ref_in).sum())
        addimg = None
        if r["add_buf"] >= 0:
            addimg = g0bufs[r["add_buf"]][r["add_blk"]:r["add_blk"] + r["cbo"]].copy()
            bad_add = int((addimg != npz[r["name"]]["add_p8"]).sum())
        else:
            bad_add = 0
        out = cv(xin, addimg)
        outp8 = to_p8(out, r["cbo"], NR, Wd, WPAD, cv.zout)
        bad_out = int((outp8 != npz[r["name"]]["out_p8"]).sum())
        g0bufs[r["out_buf"]][r["out_blk"]:r["out_blk"] + r["cbo"]] = outp8
        info.append((r["name"], bad_in, bad_add, bad_out))
    g0 = np.stack([g0bufs[b][p] for (b, p, _) in slots]).astype(np.int8)
    crc = np.zeros((N, len(slots)), np.uint32)
    for i in range(N):
        bufs = {b: v.copy() for b, v in bufs0.items()}
        # the initial input image i: every initial plane rotated by the same rule (images are rotated per plane)
        for (b, p), src in init_src.items():
            full = src[None]
            bufs[b][p] = rotate(full, i, NR, Wd, rot)[0]
        for r in rows:
            cv = convs[r["name"]]
            xin = bufs[r["in_buf"]][r["in_blk"]:r["in_blk"] + r["cbi"]].copy()
            addimg = bufs[r["add_buf"]][r["add_blk"]:r["add_blk"] + r["cbo"]].copy() if r["add_buf"] >= 0 else None
            out = cv(xin, addimg)
            bufs[r["out_buf"]][r["out_blk"]:r["out_blk"] + r["cbo"]] = to_p8(out, r["cbo"], NR, Wd, WPAD, cv.zout)
        for si, (b, p, _) in enumerate(slots):
            crc[i, si] = zlib.crc32(bufs[b][p].tobytes()) & 0xFFFFFFFF
    return slots, g0, crc, info, planes, init_src


def c_array(name, ctype, arr, per_line=24):
    flat = np.asarray(arr).ravel()
    body = []
    for i in range(0, flat.size, per_line):
        body.append("    " + ", ".join(str(int(v)) for v in flat[i:i + per_line]) + ",")
    return f"alignas(64) static const {ctype} {name}[{flat.size}] = {{\n" + "\n".join(body) + "\n};\n"


# ---------------------------------------------------------------- members -----------------------------------------------
def member(root, s2, npzdir, layer, row, npz, outdir, tmp, single=False):
    dl = npz
    kind3 = int(dl["k"]) == 3
    add = int(dl["add"]) == 1
    py = sys.executable
    gen = engine_paths.finder(root)
    if not kind3:
        pairs = parse_defines(run([py, "-I", os.path.join(s2, "sweepcv/defs_sw.py"), str(layer)]), CV_TEST_ONLY)
        os.makedirs(tmp, exist_ok=True)
        run([py, "-I", gen("inst_gen_data.py"), str(layer), tmp, npzdir])
        src_name, stem, fn_base, pfx_macro = "inst_cv_kernel.cc", "inst_cv_kernel", "layer_inst", "INST_"
        src = gen(src_name)
    else:
        env = C3_KNOBS[add]
        pairs = parse_defines(run([py, "-I", os.path.join(s2, "c3add/defs.py"), str(layer)], env=env), C3_TEST_ONLY)
        os.makedirs(tmp, exist_ok=True)
        run([py, "-I", gen("net/net3/gen_c3_n.py"), str(layer), tmp, npzdir],
            env=dict(env, NET3_N="1"))
        src_name, stem, fn_base, pfx_macro = "inst_c3_kernel.cc", "inst_c3_kernel", "layer_inst3", "INST3_"
        src = gen(src_name)
        if not add:
            stripped = os.path.join(tmp, "inst_c3_kernel.cc")
            open(stripped, "w").write(run([py, "-I", gen("inst_c3_strip_add.py"), src]))
            src = stripped
    ktext = open(src).read()
    words = set(re.findall(r"\b[A-Za-z_]\w*\b", ktext))
    kept = []
    for k, v in pairs:
        if k in words:
            kept.append(f"{k}={v}")
        else:
            sys.stderr.write(f"net_gen: note: {k} not in the {'stripped ' if kind3 and not add else ''}kernel: not passed\n")
    prefix = f"L{layer}_"
    out_kernel = os.path.join(outdir, f"{prefix}{stem}.cc")
    run([py, "-I", gen("net_member.py"), src, prefix] + kept + ["-o", out_kernel, "--data", tmp]
        + (["--single-plan"] if single else []))
    d = define_dict(pairs)
    pre = pfx_macro
    return dict(layer=layer, prefix=prefix, kind3=kind3, add=add, fn=f"{fn_base}_L{layer}",
                arrange="aiehlc_plan_arrange" if single else f"aiehlc_plan_arrange_{fn_base}_L{layer}", stem=stem, defs=d, pm=pre,
                wname="WCOL" if kind3 else "WBLK", kernel=out_kernel)


# ---------------------------------------------------------------- the test program --------------------------------------
TEST_HEAD = r'''/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * net4 (GENERATED by net_gen.py, do not edit): yolo26m engine layers @LAYERS@ as @NMEM@ members of ONE program,
 * one core program per member, in network order. Member L<n> is the generated kernel of its layer; buffers are the
 * engine buffers (ids @BUFIDS@), each one device buffer of N images with plane pointers (a member reads or writes
 * a block of planes at its channel offset, like the engine's ch offset).
 * Checks: image 0 of every plane byte-exact against the layer goldens; images 1.. of every plane by CRC32 against the
 * chain computed by numpy (chain_data.h). A launch is checked after it (its inputs, its outputs), and the whole
 * chain after every pass.
 ******************************************************************************/
#include "unistd.h"
#include "xil_cache.h"
#include "xiltimer.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel
#pragma control_plan_op_control_packet
#pragma control_packet_mode(aot)

#ifndef INST_N
#define INST_N @N@
#endif
#ifndef INST_PASSES
#define INST_PASSES 3
#endif
#ifndef INST_COL0
#define INST_COL0 7
#endif
#ifndef INST_ROW0
#define INST_ROW0 0
#endif
#ifndef INST_ROW1
#define INST_ROW1 6
#endif
#ifndef INST_GAP
#define INST_GAP 4096
#endif

#include "chain_data.h"
@MEMBER_INCLUDES@

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
void __Runtime_ctrl_high_throughput_enable(int on);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
@ARRANGE_DECLS@
#endif

/* the chain premise and the geometry, at compile time */
#if CH_N != INST_N
#error "chain_data.h was generated for another N"
#endif
#define G_PLANE CH_PLANE
#define G_PITCH CH_PITCH
#define G_BASE CH_BASE
#define G_IPX CH_IPX
#define G_NR CH_NR
#define G_W CH_W
@GEOM_CHECKS@
@ZP_CHECKS@

#define NBUF @NBUF@
#define NSLOT CH_NSLOT
#define NLINK @NLINK@
static const int BUF_ID[NBUF] = {@BUF_ID@};
static const int BUF_PLANES[NBUF] = {@BUF_PLANES@};
static const int SLOT_BUF[NSLOT] = {@SLOT_BUF@};
static const int SLOT_PLANE[NSLOT] = {@SLOT_PLANE@};
static const int SLOT_INIT[NSLOT] = {@SLOT_INIT@};

static int8_t *g_w[NLINK];
static int8_t *DEV[NBUF];
static long SP[NBUF];
static int vimg[NSLOT];         /* images of each slot that hold the chain's data (0 .. vimg-1) */
static long g_bad_slot[NSLOT];  /* planes found wrong, over all checks */
static long g_bad_bytes0[NSLOT];/* image 0 bytes found wrong */
static long g_checks;
static int8_t *ptr(int b, int plane, int img) { return DEV[b] + (long)img * SP[b] + (long)plane * G_PLANE; }
static int slot_of(int b, int plane) {
    for (int s = 0; s < NSLOT; s++)
        if (SLOT_BUF[s] == b && SLOT_PLANE[s] == plane)
            return s;
    printf("[net4] internal: no slot for buffer %d plane %d\n", b, plane);
    exit(2);
}

/* ---- the chain: one row per member, network order (buffer indices into BUF_ID) ---- */
typedef void (*LaunchFn)(int8_t *x, int8_t *res, int8_t *z);
@LAUNCHERS@
typedef struct {
    int layer, in_b, in_p, nin, out_b, out_p, nout, add_b, add_p, has_add;
    LaunchFn launch;
} Link;
static const Link CHAIN[NLINK] = {
@CHAIN_ROWS@
};

/* ---- CRC32 (IEEE, as zlib) of a plane ---- */
static uint32_t crc_tab[256];
static void crc_init(void) {
    for (uint32_t n = 0; n < 256; n++) {
        uint32_t c = n;
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_tab[n] = c;
    }
}
static uint32_t crc_plane(const int8_t *p, long n) {
    uint32_t c = 0xFFFFFFFFu;
    for (long k = 0; k < n; k++)
        c = crc_tab[(c ^ (uint8_t)p[k]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/* the input of image i = image 0 (chain_g0) with its interior rows rotated by CH_ROT * i (the border is the chain's) */
static void fill_inputs(void) {
    for (int s = 0; s < NSLOT; s++) {
        if (!SLOT_INIT[s])
            continue;
        for (int i = 0; i < INST_N; i++) {
            int8_t *dst = ptr(SLOT_BUF[s], SLOT_PLANE[s], i);
            const int8_t *src = chain_g0 + (long)s * G_PLANE;
            memcpy(dst, src, G_PLANE);
            for (int r = 0; r < G_NR; r++) {
                int rr = (r + CH_ROT * i) % G_NR;
                memcpy(dst + (1 + r) * G_PITCH + 8, src + (1 + rr) * G_PITCH + 8, G_IPX);
            }
        }
        vimg[s] = INST_N;
    }
}

/* the interior of the first n images of a link's output planes: a per-image value (the launch must overwrite it) */
static void poison(int k, int n) {
    const Link *L = &CHAIN[k];
    for (int i = 0; i < n; i++)
        for (int q = 0; q < L->nout; q++) {
            int8_t *p = ptr(L->out_b, L->out_p + q, i);
            for (int r = 0; r < G_NR; r++)
                memset(p + (1 + r) * G_PITCH + 8, 0x55 + (i & 3), G_IPX);
        }
}

/* one slot over its first n images: image 0 byte-exact against the golden, images 1.. by CRC32. Returns bad planes. */
static long check_slot(int s, int n) {
    long bad = 0;
    for (int i = 0; i < n; i++) {
        const int8_t *p = ptr(SLOT_BUF[s], SLOT_PLANE[s], i);
        if (i == 0) {
            const int8_t *g = chain_g0 + (long)s * G_PLANE;
            long d = 0, first = -1;
            for (long k = 0; k < G_PLANE; k++)
                if (p[k] != g[k]) {
                    if (first < 0)
                        first = k;
                    d++;
                }
            if (d) {
                bad++;
                g_bad_bytes0[s] += d;
                static int dumped = 0;
                if (!dumped++) { /* one dump: rows 1 and 40, px 1..8, ch 0 (golden / got) */
                    const int rows_[2] = {1, 40};
                    for (int q = 0; q < 2; q++) {
                        printf("[net4] dump slot %d row %d px1..8 ch0 golden:", s, rows_[q]);
                        for (int px = 1; px <= 8; px++) printf(" %d", g[rows_[q] * G_PITCH + px * 8]);
                        printf("\n[net4] dump slot %d row %d px1..8 ch0 got   :", s, rows_[q]);
                        for (int px = 1; px <= 8; px++) printf(" %d", p[rows_[q] * G_PITCH + px * 8]);
                        printf("\n");
                    }
                }
                printf("[net4] slot %d (buffer %d plane %d) image 0: %ld bytes differ, first at row %ld px %ld ch %ld "
                       "(golden %d got %d)\n", s, BUF_ID[SLOT_BUF[s]], SLOT_PLANE[s], d, first / G_PITCH,
                       (first % G_PITCH) / 8, first % 8, g[first], p[first]);
            }
        } else if (crc_plane(p, G_PLANE) != chain_crc[(long)i * NSLOT + s]) {
            bad++;
            if (bad <= 2)
                printf("[net4] slot %d (buffer %d plane %d) image %d: CRC32 differs\n", s, BUF_ID[SLOT_BUF[s]],
                       SLOT_PLANE[s], i);
        }
    }
    g_bad_slot[s] += bad;
    return bad;
}

static XTime g_t0, g_t1;
static void launch_chain_group(int k, int n) {
    const Link *L = &CHAIN[k];
    if (n > 1)
        __Runtime_plan_image_group(n);
    L->launch(ptr(L->in_b, L->in_p, 0), L->has_add ? ptr(L->add_b, L->add_p, 0) : NULL, ptr(L->out_b, L->out_p, 0));
    if (n > 1)
        __Runtime_plan_image_group(0);
}

/* one launch of link k over n images, timed; then its inputs (all valid images) and outputs (n images) are checked */
static double run_link(int k, int n) {
    const Link *L = &CHAIN[k];
    poison(k, n);
    XTime_GetTime(&g_t0);
    launch_chain_group(k, n);
    XTime_GetTime(&g_t1);
    long bad = 0;
    for (int q = 0; q < L->nin; q++) {
        int s = slot_of(L->in_b, L->in_p + q);
        bad += check_slot(s, vimg[s]);
    }
    if (L->has_add) /* the addend (read only): its planes must still hold the chain's data */
        for (int q = 0; q < L->nout; q++) {
            int s = slot_of(L->add_b, L->add_p + q);
            bad += check_slot(s, vimg[s]);
        }
    for (int q = 0; q < L->nout; q++) {
        int s = slot_of(L->out_b, L->out_p + q);
        vimg[s] = n;
        bad += check_slot(s, n);
    }
    g_checks++;
    if (bad)
        printf("[net4] after layer %d (n=%d): %ld planes wrong\n", L->layer, n, bad);
    return 1e6 * (double)(g_t1 - g_t0) / COUNTS_PER_SECOND;
}

static long check_all(void) {
    long bad = 0;
    for (int s = 0; s < NSLOT; s++)
        if (vimg[s] > 0)
            bad += check_slot(s, vimg[s]);
    return bad;
}

static void setup(void) {
    crc_init();
    for (int b = 0; b < NBUF; b++) {
        SP[b] = (long)BUF_PLANES[b] * G_PLANE + INST_GAP;
        DEV[b] = (int8_t *)__Runtime_alloc_uncached((size_t)INST_N * SP[b]);
        if (!DEV[b]) {
            printf("GOLDEN FAIL: out of memory (buffer %d)\n", BUF_ID[b]);
            exit(1);
        }
        memset(DEV[b], 0x5A, (size_t)INST_N * SP[b]);
    }
    for (int k = 0; k < NLINK; k++) {
        const Link *L = &CHAIN[k];
        (void)L;
    }
    /* every plane of every image starts as the chain's plane (its zero-point border is the chain's; the interior is
       overwritten by the inputs or by the launches) */
    for (int s = 0; s < NSLOT; s++)
        for (int i = 0; i < INST_N; i++)
            memcpy(ptr(SLOT_BUF[s], SLOT_PLANE[s], i), chain_g0 + (long)s * G_PLANE, G_PLANE);
    @WEIGHTS@
    fill_inputs();
}

int main() {
    __Runtime_ctrl_high_throughput_enable(1); /* AIE2PS control packets: before the device init (as prog6_test.cc) */
    setup();
    long fail = 0;
    /* plain launches (image 0): load each member's program in network order */
    for (int k = 0; k < NLINK; k++) {
        const double us = run_link(k, 1);
        printf("[net4] plain launch layer %d: %.1f us\n", CHAIN[k].layer, us);
    }
    for (int b = 0; b < NBUF; b++)
        __Runtime_plan_image_buffer(DEV[b], (size_t)SP[b]);
    double sum[2][NLINK] = {{0}}, mx[2][NLINK] = {{0}};
    int cnt[2][NLINK] = {{0}};
    double chain_sum = 0;
    int chain_cnt = 0, launches = 0;
    int prev = NLINK - 1;
    for (int r = 0; r < INST_PASSES; r++) {
        fill_inputs();
        double pass_us = 0;
        for (int k = 0; k < NLINK; k++)
            for (int rep = 0; rep < 2; rep++) {
                const int kind = (k == prev) ? 1 : 0;
                const double us = run_link(k, INST_N);
                launches++;
                if (r > 0) {
                    sum[kind][k] += us, cnt[kind][k]++, pass_us += us;
                    mx[kind][k] = us > mx[kind][k] ? us : mx[kind][k];
                }
                printf("[net4] pass %d layer %d (%s): %.1f us per group, %.2f us per image\n", r, CHAIN[k].layer,
                       kind ? "repeat" : "after switch", us, us / INST_N);
                prev = k;
            }
        const long bad = check_all();
        printf("[net4] pass %d end: whole chain checked, %ld planes wrong\n", r, bad);
        if (r > 0)
            chain_sum += pass_us, chain_cnt++;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    for (int k = 0; k < NLINK; k++) {
        for (int kind = 0; kind < 2; kind++)
            if (cnt[kind][k])
                printf("PERF SUMMARY net4 layer=%d N=%d (%s): %.1f us per image (group %.1f us, max %.1f us, %d launches)\n",
                       CHAIN[k].layer, INST_N, kind ? "repeat" : "after switch", sum[kind][k] / cnt[kind][k] / INST_N,
                       sum[kind][k] / cnt[kind][k], mx[kind][k], cnt[kind][k]);
        if (cnt[0][k] && cnt[1][k])
            printf("PERF SWITCH net4 layer=%d: %.1f us per group (after switch - repeat)\n", CHAIN[k].layer,
                   sum[0][k] / cnt[0][k] - sum[1][k] / cnt[1][k]);
    }
    if (chain_cnt)
        printf("PERF SUMMARY net4 chain N=%d: %.1f us per image (two launches of each member per pass, %d passes)\n",
               INST_N, chain_sum / chain_cnt / INST_N, chain_cnt);
    /* per layer output, and the chain input */
    for (int k = 0; k < NLINK; k++) {
        long bad = 0;
        for (int q = 0; q < CHAIN[k].nout; q++)
            bad += g_bad_slot[slot_of(CHAIN[k].out_b, CHAIN[k].out_p + q)];
        printf("GOLDEN %s: net4 layer %d output (buffer %d planes %d..%d) over every image\n", bad ? "FAIL" : "PASS",
               CHAIN[k].layer, BUF_ID[CHAIN[k].out_b], CHAIN[k].out_p, CHAIN[k].out_p + CHAIN[k].nout - 1);
        fail += bad;
    }
    {
        long bad = 0;
        for (int s = 0; s < NSLOT; s++)
            if (SLOT_INIT[s])
                bad += g_bad_slot[s];
        printf("GOLDEN %s: net4 chain input (buffer %d planes %d..%d) over every image\n", bad ? "FAIL" : "PASS",
               BUF_ID[CHAIN[0].in_b], CHAIN[0].in_p, CHAIN[0].in_p + CHAIN[0].nin - 1);
        fail += bad;
    }
    printf("GOLDEN %s: net4 chain layers @LAYERS@ (%d members) on buffers @BUFIDS@, %d launches of %d images\n",
           fail ? "FAIL" : "PASS", NLINK, launches, INST_N);
    return fail ? 1 : 0;
}
'''


# network mode (--mode net): the same head, and this main instead of the check mode's
NET_TAIL = r'''/* ---- network mode (--mode net, GENERATED): a pass fills the chain input once, then launches every member ONCE in
   network order, timed as a whole with no check between launches. After the pass every plane of every slot is checked
   (outside the timer): the chain's final output byte for byte on image 0 and by CRC32 on the other images, every other
   plane by CRC32 on every image (so a failure is localised to a slot). NET_CHECK_ALL=1 checks every launch as the check
   mode does; then the pass time leaves out the checks. */
static XTime g_chk_ticks; /* NET_CHECK_ALL: time spent checking inside a pass */

static long check_crc_slot(int s, int n) {
    long bad = 0;
    for (int i = 0; i < n; i++)
        if (crc_plane(ptr(SLOT_BUF[s], SLOT_PLANE[s], i), G_PLANE) != chain_crc[(long)i * NSLOT + s]) {
            bad++;
            if (bad <= 2)
                printf("[net4] slot %d (buffer %d plane %d) image %d: CRC32 differs\n", s, BUF_ID[SLOT_BUF[s]],
                       SLOT_PLANE[s], i);
        }
    g_bad_slot[s] += bad;
    return bad;
}

static int is_chain_output(int s) {
    const Link *L = &CHAIN[NLINK - 1];
    return SLOT_BUF[s] == L->out_b && SLOT_PLANE[s] >= L->out_p && SLOT_PLANE[s] < L->out_p + L->nout;
}

#ifdef NET_CHECK_ALL
static long net_check_link(int k) {
    const Link *L = &CHAIN[k];
    long bad = 0;
    for (int q = 0; q < L->nin; q++) {
        int s = slot_of(L->in_b, L->in_p + q);
        bad += check_slot(s, vimg[s]);
    }
    if (L->has_add)
        for (int q = 0; q < L->nout; q++) {
            int s = slot_of(L->add_b, L->add_p + q);
            bad += check_slot(s, vimg[s]);
        }
    for (int q = 0; q < L->nout; q++) {
        int s = slot_of(L->out_b, L->out_p + q);
        vimg[s] = INST_N;
        bad += check_slot(s, INST_N);
    }
    if (bad)
        printf("[net4] after layer %d: %ld planes wrong\n", L->layer, bad);
    return bad;
}
#endif

/* one pass; lus[k] = launch k in us; returns the pass time in us (the NET_CHECK_ALL checks are left out) */
static double net_pass(double *lus, long *bad_out) {
    XTime t_start, t_end, t_b, t_c, t_d, t_e;
    long bad = 0;
    g_chk_ticks = 0;
    fill_inputs();
    for (int k = 0; k < NLINK; k++)
        poison(k, INST_N);
    XTime_GetTime(&t_start);
    for (int k = 0; k < NLINK; k++) {
        XTime_GetTime(&t_b);
        launch_chain_group(k, INST_N);
        XTime_GetTime(&t_c);
        lus[k] = 1e6 * (double)(t_c - t_b) / COUNTS_PER_SECOND;
#ifdef NET_CHECK_ALL
        XTime_GetTime(&t_d);
        bad += net_check_link(k);
        XTime_GetTime(&t_e);
        g_chk_ticks += t_e - t_d;
#endif
    }
    XTime_GetTime(&t_end);
    const double pass_us = 1e6 * (double)(t_end - t_start - g_chk_ticks) / COUNTS_PER_SECOND;
    /* after the pass (outside the timer): the chain's final output, then every other slot by CRC32 */
    for (int s = 0; s < NSLOT; s++)
        bad += is_chain_output(s) ? check_slot(s, INST_N) : check_crc_slot(s, INST_N);
    *bad_out = bad;
    return pass_us;
}

int main() {
    __Runtime_ctrl_high_throughput_enable(1); /* AIE2PS control packets: before the device init (as prog6_test.cc) */
    setup();
    /* plain launches (image 0): load each member's program in network order */
    for (int k = 0; k < NLINK; k++) {
        XTime t0, t1;
        XTime_GetTime(&t0);
        launch_chain_group(k, 1);
        XTime_GetTime(&t1);
        printf("[net4] plain launch layer %d: %.1f us\n", CHAIN[k].layer, 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND);
    }
    for (int b = 0; b < NBUF; b++)
        __Runtime_plan_image_buffer(DEV[b], (size_t)SP[b]);
    double lus[NLINK], lmean[NLINK] = {0}, pass_mean = 0;
    long fail = 0;
    int steady = 0;
    for (int r = 0; r < INST_PASSES; r++) {
        long bad = 0;
        const double pass_us = net_pass(lus, &bad);
        double sumlaunch = 0;
        for (int k = 0; k < NLINK; k++) {
            sumlaunch += lus[k];
            printf("PERF NET member layer=%d pass=%d: %.2f us per image (launch %.1f us)\n", CHAIN[k].layer, r,
                   lus[k] / INST_N, lus[k]);
            if (r > 0)
                lmean[k] += lus[k];
        }
        printf("PERF NET pass=%d%s N=%d: %.2f us per image (whole chain, %d members, one launch each; sum of the "
               "launches %.2f us per image, switch and gaps %.2f us per image)\n", r, r == 0 ? " (first, with the first loads)" : "",
               INST_N, pass_us / INST_N, NLINK, sumlaunch / INST_N, (pass_us - sumlaunch) / INST_N);
        printf("[net4] pass %d end: %ld planes wrong (post-pass check)\n", r, bad);
        fail += bad;
        if (r > 0) {
            pass_mean += pass_us;
            steady++;
        }
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    if (steady) {
        printf("PERF SUMMARY net chain N=%d: %.2f us per image (mean of passes 1..%d; pass 0 apart)\n", INST_N,
               pass_mean / steady / INST_N, steady);
        for (int k = 0; k < NLINK; k++)
            printf("PERF SUMMARY net member layer=%d: %.2f us per image (mean of passes 1..%d)\n", CHAIN[k].layer,
                   lmean[k] / steady / INST_N, steady);
    }
    long bad_all = 0;
    for (int s = 0; s < NSLOT; s++)
        bad_all += g_bad_slot[s];
    printf("GOLDEN %s: net4 chain layers @LAYERS@ (%d members, network mode) on buffers @BUFIDS@, %d passes of %d images: "
           "final output byte-exact on image 0, CRC32 on every image and every other plane (%ld planes wrong)\n",
           (bad_all || fail) ? "FAIL" : "PASS", NLINK, INST_PASSES, INST_N, bad_all);
    return (bad_all || fail) ? 1 : 0;
}
'''


def build_program(out, root, s2, npzdir, ye_path, layers, N, rot, gap):
    ye = parse_ye_net(ye_path)
    npz = {}
    for l in layers:
        z = np.load(os.path.join(npzdir, "layer%03d.npz" % l))
        if int(z["layer_index"]) != l:
            die(f"layer {l}: npz says {int(z['layer_index'])}")
        npz[l] = z
    rows = []
    for l in layers:
        r = dict(ye[l])  # index = layer index of the engine table
        r["layer"] = l
        if str(npz[l]["name"]) != r["name"]:
            die(f"layer {l}: engine row is {r['name']}, npz is {npz[l]['name']}")
        if int(npz[l]["in_p8"].shape[0]) != r["cbi"] or int(npz[l]["out_p8"].shape[0]) != r["cbo"]:
            die(f"layer {l}: engine planes differ from the npz")
        rows.append(r)
    # members: their define sets and data
    tmpbase = os.path.join(out, "_gen")
    mems = []
    for r in rows:
        l = r["layer"]
        mems.append(member(root, s2, npzdir, l, r, npz[l], out, os.path.join(tmpbase, f"L{l}"),
                           single=len(layers) == 1))
    # the geometry of the block (from the members' defines; all members share PLANE / PITCH / BASE / IPX)
    d0 = mems[0]["defs"]
    NR = d0[mems[0]["pm"] + "NR"]
    Wd = d0[mems[0]["pm"] + "W"]
    WPAD = -(-(Wd + 2) // 8) * 8
    convs = {}
    for r in rows:
        convs[r["name"]] = Conv(npz[r["layer"]], NR, Wd)
    # the chain (image 0 must reproduce every golden; see simulate)
    slots, g0, crc, info, planes, init_src = simulate(rows, convs, {r["name"]: npz[r["layer"]] for r in rows},
                                                       N, rot, NR, Wd, WPAD)
    for name, bi, ba, bo in info:
        print(f"net_gen: premise {name}: input {bi} bytes differ, addend {ba}, output {bo} (image 0 vs engine table)")
        if bi or ba or bo:
            die(f"image 0 of {name} does not reproduce the engine table")
    PLANE = (NR + 2) * WPAD * 8
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, "chain_data.h"), "w") as f:
        f.write("/* net_gen.py: chain data of the block (generated, do not edit). image 0: bytes of every slot plane (the\n"
                "   layer goldens); CRC32 of every slot plane of images 0..CH_N-1 (zlib polynomial, full planes). */\n")
        f.write("#include <stdint.h>\n")
        f.write(f"#define CH_N {N}\n#define CH_ROT {rot}\n#define CH_NR {NR}\n#define CH_W {Wd}\n")
        f.write(f"#define CH_WPAD {WPAD}\n#define CH_PLANE {PLANE}\n#define CH_PITCH {WPAD * 8}\n")
        f.write(f"#define CH_BASE {WPAD * 8 + 8}\n#define CH_IPX {8 * Wd}\n#define CH_NSLOT {len(slots)}\n")
        f.write(c_array("chain_g0", "int8_t", g0))
        f.write(c_array("chain_crc", "uint32_t", crc.ravel(), per_line=8))
    print(f"net_gen: chain_data.h: {len(slots)} slots, N={N}, PLANE={PLANE}")
    return dict(rows=rows, mems=mems, slots=slots, planes=planes, NR=NR, Wd=Wd, PLANE=PLANE, init_src=init_src)


def write_test(out, prog, layers, N, gap, mode="check"):
    rows, mems, slots, planes = prog["rows"], prog["mems"], prog["slots"], prog["planes"]
    bufids = sorted(planes.keys())
    bidx = {b: i for i, b in enumerate(bufids)}
    lines = {}
    lines["LAYERS"] = ",".join(str(l) for l in layers)
    lines["NMEM"] = str(len(mems))
    lines["BUFIDS"] = ",".join(str(b) for b in bufids)
    lines["N"] = str(N)
    lines["NBUF"] = str(len(bufids))
    lines["NLINK"] = str(len(rows))
    lines["BUF_ID"] = ", ".join(str(b) for b in bufids)
    lines["BUF_PLANES"] = ", ".join(str(planes[b]) for b in bufids)
    lines["SLOT_BUF"] = ", ".join(str(bidx[b]) for (b, p, _) in slots)
    lines["SLOT_PLANE"] = ", ".join(str(p) for (b, p, _) in slots)
    lines["SLOT_INIT"] = ", ".join("1" if i else "0" for (_, _, i) in slots)
    inc = []
    decl = []
    launchers = []
    chain = []
    geom = []
    zp = []
    weights = []
    for m in mems:
        P, pm = m["prefix"], m["pm"]
        L = m["layer"]
        stem = m["stem"]
        inc.append(f'#include "{P}inst_data.h"\n#include "{P}inst_params.h"\n#include "{P}{stem}.cc"')
        decl.append(f"void {m['arrange']}(int arg, const void *src, void *dst);")
        geom.append(
            f"#if {P}{pm}PLANE != CH_PLANE || {P}{pm}PITCH != CH_PITCH || {P}{pm}BASE != CH_BASE || "
            f"{P}{pm}IPX != CH_IPX || {P}{pm}NR != CH_NR || {P}{pm}W != CH_W\n"
            f'#error "layer {L}: geometry differs from the chain"\n#endif')
        geom.append(f"#if {P}{pm}CB != {m['cb']} || {P}{pm}CO != {m['co']}\n"
                    f'#error "layer {L}: planes differ from the engine table"\n#endif')
        mesh = f"{P}{pm}MESH"
        wi = f"g_w[{next(k for k, r in enumerate(rows) if r['layer'] == L)}]"
        if m["kind3"]:
            call_args = f"x, {wi}, res, z" if m["add"] else f"x, {wi}, z"
        else:
            call_args = f"x, {wi}, z"
        sig = "int8_t *x, int8_t *res, int8_t *z" if True else ""
        launchers.append(
            f"static void launch_L{L}(int8_t *x, int8_t *res, int8_t *z) {{\n"
            f"    (void)res;\n"
            f"    aieSetDevice(0);\n"
            f"    aieArray device;\n"
            f"    aieMesh mesh = device.partition({{INST_COL0 - 1, INST_COL0 + {mesh} - 1, INST_ROW0, INST_ROW1}}, "
            f"{mesh}, {mesh});\n"
            f"    {m['fn']}<<<mesh>>>({call_args});\n"
            f"}}")
        weights.append(f"    g_w[{rows.index(next(r for r in rows if r['layer'] == L))}] = "
                       f"(int8_t *)__Runtime_alloc_uncached((size_t)({mesh}) * {P}{pm}{m['wname']});\n"
                       f"    {m['arrange']}(1, {P}inst_w, g_w[{rows.index(next(r for r in rows if r['layer'] == L))}]);")
    # zero-point chain
    chain_rows = []
    for k, r in enumerate(rows):
        m = mems[k]
        in_b = bidx[r["in_buf"]]
        out_b = bidx[r["out_buf"]]
        add_b = bidx[r["add_buf"]] if r["add_buf"] >= 0 else -1
        chain_rows.append(
            f"    {{{r['layer']}, {in_b}, {r['in_blk']}, {r['cbi']}, {out_b}, {r['out_blk']}, {r['cbo']}, "
            f"{add_b}, {r['add_blk'] if r['add_buf'] >= 0 else 0}, {1 if r['add_buf'] >= 0 else 0}, launch_L{r['layer']}}},")
    lines["MEMBER_INCLUDES"] = "\n".join(inc)
    lines["ARRANGE_DECLS"] = "\n".join(decl)
    lines["LAUNCHERS"] = "\n".join(launchers)
    lines["CHAIN_ROWS"] = "\n".join(chain_rows)
    lines["GEOM_CHECKS"] = "\n".join(geom)
    lines["ZP_CHECKS"] = "\n".join(zp_checks(rows, mems))
    lines["WEIGHTS"] = "\n".join(weights)
    text = TEST_HEAD if mode == "check" else TEST_HEAD.split("int main() {")[0] + NET_TAIL
    for k in sorted(lines, key=len, reverse=True):
        text = text.replace("@" + k + "@", lines[k])
    leftover = re.findall(r"@[A-Z_0-9]+@", text)
    if leftover:
        die(f"unfilled template tokens {sorted(set(leftover))}")
    path = os.path.join(out, "net4_test.cc")
    open(path, "w").write(text)
    print(f"net_gen: wrote {path} ({len(rows)} members, {len(slots)} slots, {len(bufids)} buffers)")


def zp_checks(rows, mems):
    """#error when a consumer's zero point differs from the producer's (same buffer), or the add's zero point."""
    out = []
    mm = {m["layer"]: m for m in mems}
    prod = {}
    for r in rows:
        for q in range(r["cbo"]):
            prod[(r["out_buf"], r["out_blk"] + q)] = r["layer"]
    for r in rows:
        for q in range(r["cbi"]):
            key = (r["in_buf"], r["in_blk"] + q)
            if key in prod:
                a, b = mm[prod[key]], mm[r["layer"]]
                out.append(f"#if {a['prefix']}INST_ZP_OUT != {b['prefix']}INST_ZP_IN\n"
                           f'#error "layer {r["layer"]} input zero point differs from layer {prod[key]} output"\n#endif')
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True)
    ap.add_argument("--s2", required=True)
    ap.add_argument("--npz", required=True)
    ap.add_argument("--ye-net", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--layers", default="13,14,15,16,17,18,19")
    ap.add_argument("--n", type=int, default=20)
    ap.add_argument("--rot", type=int, default=7)
    ap.add_argument("--gap", type=int, default=4096)
    ap.add_argument("--mode", choices=["check", "net"], default="check",
                    help="check: every launch checked (default); net: one pass = every member once, checked after")
    a = ap.parse_args()
    layers = [int(v) for v in a.layers.split(",")]
    prog = build_program(a.out, a.root, a.s2, a.npz, a.ye_net, layers, a.n, a.rot, a.gap)
    # the consumer geometry and the chain's planes per member (for the template's #error checks)
    for m, r in zip(prog["mems"], prog["rows"]):
        m["cb"], m["co"] = r["cbi"], r["cbo"]
    write_test(a.out, prog, layers, a.n, a.gap, a.mode)


if __name__ == "__main__":
    main()
