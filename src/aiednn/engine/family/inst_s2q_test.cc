/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * inst_s2q_test: host side of the generated wide 3x3 stride-2 layer (inst_s2q_kernel.cc). N images (S2Q_N, default 20;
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
#include "inst_s2q_data.h"
#include "inst_s2q_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);

#define S2Q_IN_OFF S2Q_XBASE                                  /* the input planes start here in the image */
#define S2Q_IMG_IN ((long)S2Q_XBASE + (long)S2Q_CB * S2Q_PLI + 32768L)   /* image stride of the input buffer */
#define S2Q_OUT_PLANE ((long)S2Q_PLO)                         /* one output plane (zero-point border incl.) */
#define S2Q_OUT_PLANES 32                                     /* planes written by the layer (0..31) */
#define S2Q_OUT_BYTES (S2Q_OUT_PLANES * S2Q_OUT_PLANE)
#define S2Q_IMG_OUT (64L * S2Q_PLO + 32768L)                  /* image stride of the output buffer (64 planes + guard) */
#define S2Q_WBLOB ((long)S2Q_WCOL)                            /* weights of one column */

static int8_t s2q_gold[2][S2Q_OUT_BYTES];
static int8_t s2q_wblob[4 * S2Q_WBLOB];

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
    aieMesh mesh = device.partition({S2Q_COL0, S2Q_COL0 + 3, 0, 6}, 4, 4);
    s2q_layer<<<mesh>>>(x, w, z);
}

/* counts the bytes of one output image that differ from the golden planes 0..31 and checks planes 32..63 untouched */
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
    for (long b = S2Q_OUT_BYTES; b < 64 * S2Q_OUT_PLANE; b++)
        if (Z[b] != 0x55)
            (*bad_poison)++;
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

/* output image i: the zero-point border of planes 0..31 and planes 32..63 as the engine leaves them (planes 0..31 from
   the golden of variant v, planes 32..63 poisoned), the interiors of planes 0..31 poisoned (0x55) */
static void s2q_prepare(int8_t *Zi, int v) {
    memset(Zi, 0x55, (size_t)S2Q_IMG_OUT);
    memcpy(Zi, &s2q_gold[v][0], S2Q_OUT_BYTES);
    for (int ob = 0; ob < S2Q_OUT_PLANES; ob++)
        for (int y = 0; y < S2Q_HO; y++)
            memset(Zi + ob * S2Q_OUT_PLANE + S2Q_RPO * (y + 1) + 8, 0x55, S2Q_OWB);
}

int main() {
    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)S2Q_N * S2Q_IMG_IN);
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)S2Q_N * S2Q_IMG_OUT);
    int8_t *W = (int8_t *)__Runtime_alloc_uncached((size_t)4 * S2Q_WR * S2Q_WBLOB);
    if (!P || !Z || !W) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    s2q_decode(s2q_w_rows, 4 * (int)(S2Q_WBLOB / 2048), s2q_wblob);
    for (int pm = 0; pm < 4; pm++) /* port row pm = column pm's weights (S2Q_WR copies: 1 kept, RPC replicated) */
        for (int r = 0; r < S2Q_WR; r++)
            memcpy(W + (pm * S2Q_WR + r) * S2Q_WBLOB, s2q_wblob + pm * S2Q_WBLOB, S2Q_WBLOB);
    s2q_decode(s2q_ref_rows, 2 * S2Q_REF_ROWS_PER_IMAGE, &s2q_gold[0][0]);
    /* the goldens: rows [0, REF) = variant 0, [REF, 2 REF) = variant 1 (contiguous in s2q_gold) */
    for (int i = 0; i < S2Q_N; i++) {
        int8_t *img = P + (long)i * S2Q_IMG_IN;
        memset(img, 0x5A, (size_t)S2Q_IMG_IN);
        s2q_decode(s2q_in_rows + (i % 2) * S2Q_IN_ROWS_PER_IMAGE, S2Q_IN_ROWS_PER_IMAGE, img + S2Q_IN_OFF);
    }
    s2q_prepare(Z, 0);
    s2q_run(P, W, Z); /* plain launch: image 0 only */
    long first;
    int poison;
    const long bad0 = s2q_check(Z, &s2q_gold[0][0], &first, &poison);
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
        for (int i = 0; i < S2Q_N; i++)
            s2q_prepare(Z + (long)i * S2Q_IMG_OUT, i % 2);
        XTime t0, t1;
        XTime_GetTime(&t0);
        __Runtime_plan_image_group(S2Q_N);
        s2q_run(P, W, Z);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / S2Q_N;
        long nb = 0, f = -1;
        int np = 0;
        for (int i = 0; i < S2Q_N; i++) {
            const long b = s2q_check(Z + (long)i * S2Q_IMG_OUT, &s2q_gold[i % 2][0], &first, &poison);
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
#ifdef S2Q_STAMPO /* the kernel's cycle totals of invocation S2Q_STAMPO (pass 0, image S2Q_STAMPO - 1), in the first 32 output bytes of every core of the next image */
        if (pass == 0 && S2Q_STAMPO < S2Q_N)
            for (int pm = 0; pm < 4; pm++)
                for (int pn = 0; pn < 4; pn++) {
                    unsigned v[8];
                    memcpy(v, Z + (long)S2Q_STAMPO * S2Q_IMG_OUT + (long)8 * pm * S2Q_PLO + (long)S2Q_RPO * (S2Q_RPC * pn + 1) + 8, 32);
                    printf("[stamp] core pm %d pn %d: TOT %u GAP %u XW %u SPL %u WW %u MAC %u RQ %u ZW %u\n", pm, pn, v[0],
                           v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
                }
#endif
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY s2q_layer layer %d N=%d: %.1f us per image (mean of passes 1-%d)\n", S2Q_LAYER, S2Q_N,
           us / (S2Q_PASSES - 1), S2Q_PASSES - 1);
    printf("GOLDEN %s: s2q_layer layer %d N=%d, %d passes, every output byte checked\n", fail ? "FAIL" : "PASS",
           S2Q_LAYER, S2Q_N, S2Q_PASSES);
    return fail ? 1 : 0;
}
