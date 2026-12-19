/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Group test of the YOLO layer 1 kernel (s2w_kernel.cc). One image is one set of 8 launches
 * (L = 0..7: output rows 40 pn + 5 L .. + 4 of every band). Two distinct images: image 0 is the
 * layer input (s2w_in_rows), image 1 is image 0 rolled by (3, 12) and offset by -1, derived here.
 * The group is the 16 launches of the two images (__Runtime_plan_group_stride), one group output
 * buffer (__Runtime_plan_out_group). Every output byte of every launch is checked against the
 * golden of its image (s2w_ref_rows). Then N = 1 plain launches for reference.
 *   build: AIEHLC_BIN=... build.sh <name> app/kernelonly/yolo/gen/s2w_test.cc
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
#ifndef S2W_COL0
#define S2W_COL0 7
#endif
#define S2W_NL 8                 /* launches per image */
#define S2W_IMAGES 2
#define GRP_N (S2W_NL * S2W_IMAGES)
#define S2W_PASSES 4
#define S2W_REF_PASSES 3

#include "s2w_data.h"   /* s2w_in_rows, s2w_ref_rows (hex), s2w_w */
#include "s2w_s1x_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_group_stride(int n, void *base, size_t image);
void __Runtime_plan_out_group(void *base, size_t bytes);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define S2W_IN_BYTES (64 * 320 * 320)       /* image 0, CHW interior */
#define S2W_REF_BYTES (128 * 160 * 160)     /* one golden image, CHW */
#define S2W_NAT (176 * S2W_BLK)             /* one launch's natural input: 176 blocks of 5632 B */
#define S2W_ZOUT (16 * S2W_ZAREA)           /* one launch's output: 16 areas of 25600 B */
#define S2W_ZAREA_L 25600L
#define S2W_ZG(t, g, a) ((long)(t) * S2W_ZAREA_L * GRP_N + (long)(g) * S2W_ZAREA_L + (a))
#define S2W_ZP(t, a) ((long)(t) * S2W_ZAREA_L + (a))
#define S2W_PAD (-127)

static int8_t *g_w;
static int8_t *g_in0;   /* image 0 interior, CHW */
static int8_t *g_ref;   /* golden, image 0 then image 1, CHW each */

/* image img at interior (c, h, w): image 1 = image 0 rolled by (3, 12), offset -1, clipped */
static inline int img_at(int img, int c, int h, int w) {
    if (img == 0)
        return g_in0[((long)c * 320 + h) * 320 + w];
    const int hs = (h - 3 + 320) % 320, ws = (w - 12 + 320) % 320;
    int v = g_in0[((long)c * 320 + hs) * 320 + ws] - 1;
    return v < -128 ? -128 : (v > 127 ? 127 : v);
}

/* natural input of launch L of image img: block (pn, q, k) at row 44 pn + 11 q + k,
   [cb 8][px 88][ch 8], padded row 80 pn + 10 L + k, padded column 80 q + px, zero-point border */
static void s2w_natural(int img, int L, int8_t *nat) {
    for (int pn = 0; pn < 4; pn++)
        for (int q = 0; q < 4; q++)
            for (int k = 0; k < 11; k++) {
                int8_t *blk = nat + (long)(44 * pn + 11 * q + k) * S2W_BLK;
                const int R = 80 * pn + 10 * L + k;
                for (int cb = 0; cb < 8; cb++)
                    for (int px = 0; px < 88; px++)
                        for (int ch = 0; ch < 8; ch++) {
                            const int C = 80 * q + px, c = 8 * cb + ch;
                            int v = S2W_PAD;
                            if (R >= 1 && R <= 320 && C >= 1 && C <= 320)
                                v = img_at(img, c, R - 1, C - 1);
                            blk[cb * 704 + px * 8 + ch] = (int8_t)v;
                        }
            }
}

/* golden of launch (image img, L) at tile t, quarter q, row y, plane p, px j, channel ch */
static inline int8_t s2w_gold(int img, int L, int t, int q, int y, int p, int j, int ch) {
    const int pm = t / 4, pn = t % 4;
    const int c = 8 * (4 * pm + p) + ch, o = 40 * pn + 5 * L + y, px = 40 * q + j;
    return g_ref[(long)img * S2W_REF_BYTES + ((long)c * 160 + o) * 160 + px];
}

static int s2w_prints = 0;

/* checks launch g (image img, launch L) of a group buffer of NL launches: tile t, area offset a
   (q, y, p, j, ch) sits at (t * 25600 * NL + g * 25600 + a) */
static long s2w_check(const int8_t *yg, int NL, int g, int img, int L, const char *tag) {
    long bad = 0, first = -1;
    for (int t = 0; t < 16; t++)
        for (int q = 0; q < 4; q++)
            for (int y = 0; y < 5; y++)
                for (int p = 0; p < 4; p++)
                    for (int j = 0; j < 40; j++)
                        for (int ch = 0; ch < 8; ch++) {
                            const long a = (long)(5 * q + y) * 1280 + p * 320 + j * 8 + ch;
                            const long addr = (long)t * S2W_ZAREA_L * NL + (long)g * S2W_ZAREA_L + a;
                            const int got = yg[addr], want = s2w_gold(img, L, t, q, y, p, j, ch);
                            if (got != want) {
                                if (first < 0) first = addr;
                                bad++;
                            }
                        }
    if (bad && s2w_prints < 8) {
        s2w_prints++;
        printf("[s2w] %s launch %d (image %d, L %d): %ld bad bytes, first at area-offset %ld of tile %ld\n", tag,
               g, img, L, bad, first % S2W_ZAREA_L, first / (S2W_ZAREA_L * NL));
    }
    return bad;
}

static void s2w_decode(const char *const *rows, int nrows, int8_t *dst) {
    for (int r = 0; r < nrows; r++) {
        const char *s = rows[r];
        for (int i = 0; i < 2048; i++) {
            int v = 0;
            for (int h = 0; h < 2; h++) {
                const char c = s[2 * i + h];
                const int d = (c >= '0' && c <= '9') ? c - '0' : (c - 'a' + 10);
                v = v * 16 + d;
            }
            dst[(long)r * 2048 + i] = (int8_t)(uint8_t)v;
        }
    }
}

/* split-input test: plain launches only (the group stride is bound to one input region).
   Per launch: xa = the first 2816 B of every 5632 B natural block, xb = the second half. */
static void s2w_run(int8_t *xa, int8_t *xb, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({S2W_COL0, S2W_COL0 + 3, 0, 6}, 4, 4);
    layer_s2w<<<mesh>>>(xa, xb, g_w, z);
}

int main() {
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)sizeof(s2w_w) * 4);
    aiehlc_plan_arrange(2, s2w_w, g_w);
    g_in0 = (int8_t *)__Runtime_alloc_uncached((size_t)S2W_IN_BYTES);
    s2w_decode(s2w_in_rows, S2W_IN_BYTES / 2048, g_in0);
    g_ref = (int8_t *)__Runtime_alloc_uncached((size_t)S2W_IMAGES * S2W_REF_BYTES);
    s2w_decode(s2w_ref_rows, S2W_IMAGES * S2W_REF_BYTES / 2048, g_ref);

    int8_t *nat = (int8_t *)__Runtime_alloc_uncached((size_t)S2W_NAT);
    int8_t *half = (int8_t *)__Runtime_alloc_uncached((size_t)S2W_NAT / 2);
    int8_t *xag = (int8_t *)__Runtime_alloc_uncached((size_t)S2W_NL * S2W_NAT / 2);
    int8_t *xbg = (int8_t *)__Runtime_alloc_uncached((size_t)S2W_NL * S2W_NAT / 2);
    for (int L = 0; L < S2W_NL; L++) {
        s2w_natural(0, L, nat);
        for (int b = 0; b < 176; b++) { /* split each 5632 B block into its halves */
            memcpy(half + (long)b * 2816, nat + (long)b * S2W_BLK, 2816);
        }
        aiehlc_plan_arrange(0, half, xag + (long)L * S2W_NAT / 2);
        for (int b = 0; b < 176; b++)
            memcpy(half + (long)b * 2816, nat + (long)b * S2W_BLK + 2816, 2816);
        aiehlc_plan_arrange(1, half, xbg + (long)L * S2W_NAT / 2);
    }
    int8_t *zp = (int8_t *)__Runtime_alloc_uncached((size_t)S2W_ZOUT);
    long fail = 0;
    for (int pass = 0; pass < 3; pass++) {
        double tot = 0;
        for (int L = 0; L < S2W_NL; L++) {
            XTime t0, t1;
            memset(zp, 0x55, (size_t)S2W_ZOUT);
            XTime_GetTime(&t0);
            s2w_run(xag + (long)L * S2W_NAT / 2, xbg + (long)L * S2W_NAT / 2, zp);
            XTime_GetTime(&t1);
            const double us = 1000.0 * 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
            tot += us;
            long bad = s2w_check(zp, 1, 0, 0, L, "split");
            fail += bad;
            printf("[s2w] split pass %d launch L=%d: %.1f us, %ld bad bytes\n", pass, L, us, bad);
        }
        printf("[s2w] split pass %d: sum of 8 launches = %.1f us per image\n", pass, tot);
    }
    printf("GOLDEN %s: s2w split-input plain launches (image 0), %ld bad bytes\n", fail ? "FAIL" : "PASS", fail);
    return fail ? 1 : 0;
}
