/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * inst_s2q_test_m: member copy (net_gen3 chain, NET_CHAIN) of inst_s2q_test.cc. Member API: <F>_member_init / _fill /
 * _poison / _launch / _check; main() only without NET_CHAIN. Standalone: the same test (image i = input variant i % 2).
 * inst_s2q_test of the generated wide 3x3 stride-2 layer (inst_s2q_kernel.cc). N images (S2Q_N, default 20;
 * the build's copy of this file sets it in the source) in one launch group. Image i uses data variant i % 2
 * (inst_s2q_data.h: variant 0 = the layer's own P8 input, variant 1 = that input rolled by (3, 12), offset by -1),
 * golden = the P8 output of that variant (planes 0..31, every byte including the zero-point border). Planes 32..63 of
 * the output image are poisoned and must stay untouched. The geometry comes from inst_s2q_params.h (defaults: layer 21).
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
#ifndef S2Q_COL0
#define S2Q_COL0 7
#endif
#ifndef S2Q_N
#define S2Q_N 20
#endif
#ifndef S2Q_PASSES
#define S2Q_PASSES 3
#endif
#ifdef NET_CHAIN /* a chain: the header holds N input images (chain_in: one, rotated per image) and N goldens (chain_out) */
#define S2Q_IN_IMAGES S2Q_N
#define S2Q_REF_IMAGES S2Q_N
#else /* standalone: the data's two images (variant i % 2) */
#define S2Q_IN_IMAGES 2
#define S2Q_REF_IMAGES 2
#endif
#include "inst_s2q_data.h"
#include "inst_s2q_kernel.cc"
#define ROT_ROW_STEP_S2Q 7 /* the chain's rotation step (net_gen3 ROT_ROW_STEP) */

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);

/* Positions: the kernel's x pragma is relative to the image base (the input planes start at S2Q_XBASE), its z pragma to
   the output plane 0. The member API takes PLANE-0 pointers (as the chain does for every family): the kernel base is
   x - S2Q_XBASE. The standalone main passes P + S2Q_XBASE, so its kernel base is the image P. */
#define S2Q_IN_OFF S2Q_XBASE                                  /* the input planes start here in the image */
#define S2Q_IMG_IN ((long)S2Q_XBASE + (long)S2Q_CB * S2Q_PLI + 32768L)   /* image stride of the input buffer */
#define S2Q_OUT_PLANE ((long)S2Q_PLO)                         /* one output plane (zero-point border incl.) */
#define S2Q_OUT_PLANES 32                                     /* planes written by the layer (0..31) */
#define S2Q_OUT_BYTES (S2Q_OUT_PLANES * S2Q_OUT_PLANE)
#define S2Q_IMG_OUT (64L * S2Q_PLO + 32768L)                  /* image stride of the output buffer (64 planes + guard) */
#define S2Q_WBLOB ((long)S2Q_WCOL)                            /* weights of one column */
#define S2Q_NR_IN (S2Q_HI - 2)                                /* input interior rows = px (the layer's input is square) */
#define S2Q_IPX_IN (8 * S2Q_NR_IN)                            /* input interior bytes of one row */

static int8_t *s2q_gold;   /* golden output images, [S2Q_REF_IMAGES][S2Q_OUT_BYTES] (chain: N images) */
static int8_t *s2q_wblob;  /* decoded weights, 4 columns */
static int8_t *s2q_W;      /* the weights as the port reads them (4 x S2Q_WR copies) */

static void s2q_decode(const char *const *rows, int nrows, int8_t *dst) {
    for (int r = 0; r < nrows; r++) {
        const char *s = rows[r];
        for (int i = 0; i < 2048; i++) {
            unsigned v = 0;
            for (int h = 0; h < 2; h++) {
                const char c = s[2 * i + h];
                const unsigned d = c <= '9' ? (unsigned)(c - '0') : (unsigned)(c - 'a' + 10);
                v = (v << 4) | d;
            }
            dst[2048L * r + i] = (int8_t)(uint8_t)v;
        }
    }
}

static void s2q_run(int8_t *x, int8_t *w, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
#ifdef NET_CHAIN /* a chain: one spare column left of the mesh grants the control spine (as the old chain) */
    aieMesh mesh = device.partition({S2Q_COL0 - 1, S2Q_COL0 + 3, 0, 6}, 4, 4);
#else
    aieMesh mesh = device.partition({S2Q_COL0, S2Q_COL0 + 3, 0, 6}, 4, 4);
#endif
    s2q_layer<<<mesh>>>(x - S2Q_XBASE, w, z);
}

/* counts the bytes of one output image that differ from the golden planes 0..31 (standalone: and checks planes 32..63
   untouched) */
static long s2q_check(const int8_t *Z, const int8_t *g, long *first, int *bad_poison) {
    long bad = 0;
    *first = -1;
    for (long b = 0; b < S2Q_OUT_BYTES; b++)
        if (Z[b] != g[b]) {
            if (*first < 0)
                *first = b;
            bad++;
        }
    *bad_poison = 0;
#ifndef NET_CHAIN
    for (long b = S2Q_OUT_BYTES; b < 64 * S2Q_OUT_PLANE; b++)
        if (Z[b] != 0x55)
            (*bad_poison)++;
#endif
    return bad;
}

/* coordinates of output byte b of one image: plane, row, px, channel */
static void s2q_where(long b, long *pl, long *row, long *px, long *ch) {
    *pl = b / S2Q_OUT_PLANE;
    const long in = b % S2Q_OUT_PLANE;
    *row = in / S2Q_RPO;
    *px = (in % S2Q_RPO - 8) / 8;
    *ch = in % 8;
}

/* chain input: image i = the input planes of the chain's initial image rotated per image (inst_fill rule: whole planes
   zp, interior rows (r + ROT_STEP * i) % NR) -- net_gen3 chain_goldens / _rot_image */
static void s2q_rot_fill(int8_t *img, const int8_t *src, int i) {
    memset(img, S2Q_ZP_IN, (size_t)S2Q_CB * S2Q_PLI);
    for (long q = 0; q < S2Q_CB; q++)
        for (long r = 0; r < S2Q_NR_IN; r++) {
            const long rr = (r + ROT_ROW_STEP_S2Q * i) % S2Q_NR_IN;
            memcpy(img + q * S2Q_PLI + (1 + r) * S2Q_RPI + 8, src + q * S2Q_PLI + (1 + rr) * S2Q_RPI + 8, S2Q_IPX_IN);
        }
}

/* ---- member API ---- */
static int s2q_member_init(void) {
    s2q_gold = (int8_t *)malloc((size_t)S2Q_REF_IMAGES * S2Q_OUT_BYTES);
    s2q_wblob = (int8_t *)malloc((size_t)4 * S2Q_WBLOB);
    s2q_W = (int8_t *)__Runtime_alloc_uncached((size_t)4 * S2Q_WR * S2Q_WBLOB);
    if (!s2q_gold || !s2q_wblob || !s2q_W)
        return 1;
    s2q_decode(s2q_w_rows, 4 * (int)(S2Q_WBLOB / 2048), s2q_wblob);
    for (int pm = 0; pm < 4; pm++) /* port row pm = column pm's weights (S2Q_WR copies: 1 kept, RPC replicated) */
        for (int r = 0; r < S2Q_WR; r++)
            memcpy(s2q_W + (pm * S2Q_WR + r) * S2Q_WBLOB, s2q_wblob + pm * S2Q_WBLOB, S2Q_WBLOB);
#ifdef NET_CHAIN /* the header holds the golden of every image (net_gen3 chain_goldens, propagated) */
    memcpy(s2q_gold, chain_out, (size_t)S2Q_REF_IMAGES * S2Q_OUT_BYTES);
#else
    s2q_decode(s2q_ref_rows, S2Q_REF_IMAGES * S2Q_REF_ROWS_PER_IMAGE, s2q_gold);
#endif
    return 0;
}

/* input image i at x + i * sx (x = plane-0 pointer) */
static void s2q_member_fill(int8_t *x, long sx, int n) {
    for (int i = 0; i < n; i++) {
#ifdef NET_CHAIN
        s2q_rot_fill(x + (long)i * sx, chain_in, i);
#else
        int8_t *img = x + (long)i * sx;
        s2q_decode(s2q_in_rows + (i % S2Q_IN_IMAGES) * S2Q_IN_ROWS_PER_IMAGE, S2Q_IN_ROWS_PER_IMAGE, img);
#endif
    }
}

/* output images: planes 0..31 := the golden image (border included), their interiors then poisoned (v) */
static void s2q_member_poison(int8_t *z, long sz, int n, int v) {
    for (int i = 0; i < n; i++) {
        int8_t *Zi = z + (long)i * sz;
        const int8_t *g = s2q_gold + (long)(i % S2Q_REF_IMAGES) * S2Q_OUT_BYTES;
        memcpy(Zi, g, S2Q_OUT_BYTES);
        for (int ob = 0; ob < S2Q_OUT_PLANES; ob++)
            for (int y = 0; y < S2Q_HO; y++)
                memset(Zi + ob * S2Q_OUT_PLANE + S2Q_RPO * (y + 1) + 8, v, S2Q_OWB);
    }
}

static void s2q_member_launch(int8_t *x, int8_t *z, int8_t *res, int n) {
    (void)res; /* no fused add */
    __Runtime_plan_image_group(n); /* n <= 1: a plain launch */
    s2q_run(x, s2q_W, z);
}

static long s2q_member_check(const int8_t *x, long sx, const int8_t *z, long sz, int n) {
    (void)x, (void)sx;
    long bad = 0;
    for (int i = 0; i < n; i++) {
        long first = -1;
        int poison = 0;
        const long b = s2q_check(z + (long)i * sz, s2q_gold + (long)(i % S2Q_REF_IMAGES) * S2Q_OUT_BYTES, &first, &poison);
        if (b && first >= 0)
            printf("[s2q] image %d first bad at byte %ld\n", i, first);
        bad += b;
    }
    return bad;
}

#ifndef NET_CHAIN
int main() {
    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)S2Q_N * S2Q_IMG_IN);
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)S2Q_N * S2Q_IMG_OUT);
    if (!P || !Z || s2q_member_init()) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    s2q_member_fill(P + S2Q_XBASE, S2Q_IMG_IN, S2Q_N); /* plane-0 pointers: the kernel base is P */
    memset(Z, 0x55, (size_t)S2Q_N * S2Q_IMG_OUT);     /* planes 32..63 and the guard stay 0x55 */
    s2q_member_poison(Z, S2Q_IMG_OUT, S2Q_N, 0x55);
    s2q_member_launch(P + S2Q_XBASE, Z, NULL, 1); /* plain launch: image 0 only */
    long first;
    int poison;
    const long bad0 = s2q_check(Z, s2q_gold, &first, &poison);
    printf("[s2q] plain launch, image 0: %ld bad bytes, poison planes changed %d", bad0, poison);
    if (bad0) {
        long pl, row, px, ch;
        s2q_where(first, &pl, &row, &px, &ch);
        printf(", first at plane %ld row %ld px %ld ch %ld", pl, row, px, ch);
    }
    printf("\n");
    long fail = bad0 + poison;

    __Runtime_plan_image_buffer(P, (size_t)S2Q_IMG_IN);
    __Runtime_plan_image_buffer(Z, (size_t)S2Q_IMG_OUT);
    double us = 0;
    for (int pass = 0; pass < S2Q_PASSES; pass++) {
        memset(Z, 0x55, (size_t)S2Q_N * S2Q_IMG_OUT);
        s2q_member_poison(Z, S2Q_IMG_OUT, S2Q_N, 0x55);
        XTime t0, t1;
        XTime_GetTime(&t0);
        s2q_member_launch(P + S2Q_XBASE, Z, NULL, S2Q_N);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / S2Q_N;
        long nb = 0, f = -1;
        int np = 0;
        for (int i = 0; i < S2Q_N; i++) {
            const long b = s2q_check(Z + (long)i * S2Q_IMG_OUT, s2q_gold + (long)(i % S2Q_REF_IMAGES) * S2Q_OUT_BYTES, &first, &poison);
            if (b && f < 0)
                f = (long)i * S2Q_OUT_BYTES + first;
            nb += b;
            np += poison;
        }
        printf("[s2q] N=%d pass %d: %.1f us/image; bad output bytes %ld, poison planes changed %d", S2Q_N, pass, a, nb,
               np);
        if (nb) {
            long pl, row, px, ch;
            s2q_where(f % S2Q_OUT_BYTES, &pl, &row, &px, &ch);
            printf(", first: image %ld plane %ld row %ld px %ld ch %ld", f / S2Q_OUT_BYTES, pl, row, px, ch);
        }
        printf("\n");
        fail += nb + np;
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY s2q_layer layer %d N=%d: %.1f us per image (mean of passes 1-%d)\n", S2Q_LAYER, S2Q_N,
           us / (S2Q_PASSES - 1), S2Q_PASSES - 1);
    printf("GOLDEN %s: s2q_layer layer %d N=%d, %d passes, every output byte checked\n", fail ? "FAIL" : "PASS",
           S2Q_LAYER, S2Q_N, S2Q_PASSES);
    return fail ? 1 : 0;
}
#endif
