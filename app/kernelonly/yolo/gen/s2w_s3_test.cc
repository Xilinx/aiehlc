/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Group test of the YOLO layer 1 s3 kernel (s2w_s3_kernel.cc, no-copy input blocks). One image is
 * 40 / NO launches (NO = S2B_NO, default 10: 4 launches; launch L = output rows 40 pn + NO L .. + NO - 1
 * of every band). Two distinct images: image 0 is the layer input (s2w_in_rows), image 1 is image 0
 * rolled by (3, 12) and offset by -1, derived here. The group is the launches of the two images
 * (__Runtime_plan_group_stride), one group output buffer (__Runtime_plan_out_group). Every output byte of
 * every launch is checked against the golden of its image (s2w_ref_rows). Then N = 1 plain launches.
 * The host stages each launch's input as the kernel's blocks (3 padded rows per output row,
 * deinterleaved even | odd per channel block) and repacks the weights [dy][cb][dx][64].
 *   build: AIEHLC_BIN=... build.sh <name> app/kernelonly/yolo/gen/s2w_s3_test.cc --define S3_TRIM=1
 ******************************************************************************/
#include "unistd.h"
#include "xil_cache.h"
#include "xiltimer.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if S3_STAMP
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN | AIE_KERNEL_CONFIG_TRACE)
#else
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#endif
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel
#ifndef S2W_COL0
#define S2W_COL0 7
#endif
#ifndef S2B_NO
#define S2B_NO 10                /* output rows per core per launch (kernel knob) */
#endif
#define S2W_NL (40 / S2B_NO)     /* launches per image: 40 rows per core-row band */
#define S2W_IMAGES 2
#define GRP_N (S2W_NL * S2W_IMAGES)
#define S2W_PASSES 4
#define S2W_REF_PASSES 3

#include "s2w_data.h"   /* s2w_in_rows, s2w_ref_rows (hex), s2w_w */
#include "s2w_s3_kernel.cc"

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
#define S2W_NAT (4L * S3_NSEG * S3_NO * S3_XB) /* one launch's natural input: 4 NSEG NO blocks of XB */
#define S2W_ZOUT (16 * S3_ZAREA)            /* one launch's output: 16 areas */
#define S2W_ZAREA_L ((long)S3_ZAREA)
#define S2W_ZG(t, g, a) ((long)(t) * S2W_ZAREA_L * GRP_N + (long)(g) * S2W_ZAREA_L + (a))
#define S2W_ZP(t, a) ((long)(t) * S2W_ZAREA_L + (a))
#define S2W_PAD (-127)

static int8_t *g_w;
static int8_t *g_in0;   /* image 0 interior, CHW */
static int8_t *g_ref;   /* golden, image 0 then image 1, CHW each */

static void s2w_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({S2W_COL0, S2W_COL0 + 3, 0, 6}, 4, 4);
    layer_s3<<<mesh>>>(x, g_w, z);
}

/* image img at interior (c, h, w): image 1 = image 0 rolled by (3, 12), offset -1, clipped */
static inline int img_at(int img, int c, int h, int w) {
    if (img == 0)
        return g_in0[((long)c * 320 + h) * 320 + w];
    const int hs = (h - 3 + 320) % 320, ws = (w - 12 + 320) % 320;
    int v = g_in0[((long)c * 320 + hs) * 320 + ws] - 1;
    return v < -128 ? -128 : (v > 127 ? 127 : v);
}

/* natural input of launch L of image img: block (pn, q, y) at row (NSEG pn + q) NO + y, [dy 3][cb 8][px][ch 8]:
   padded row 2 o + dy (o = 40 pn + NO L + y), px < EV = even padded column 2 SW q + 2 px, px >= EV = odd padded
   column 2 SW q + 2 (px - EV) + 1; S3_TRIM: even px SW of (dy, cb) at TAIL + (8 dy + cb) 8; zero-point border */
static void s2w_natural(int img, int L, int8_t *nat) {
    for (int pn = 0; pn < 4; pn++)
        for (int q = 0; q < S3_NSEG; q++)
            for (int y = 0; y < S3_NO; y++) {
                int8_t *blk = nat + (long)((S3_NSEG * pn + q) * S3_NO + y) * S3_XB;
                const int o = 40 * pn + S3_NO * L + y;
                memset(blk, 0, S3_XB);
                for (int dy = 0; dy < 3; dy++) {
                    const int R = 2 * o + dy;
                    for (int cb = 0; cb < 8; cb++)
                        for (int px = 0; px < S3_CBSTR / 8 + S3_TRIM; px++) { /* S3_TRIM: last = the tail px */
                            const int tail = px == S3_CBSTR / 8;
                            const int C = 2 * S3_SW * q + (tail ? 2 * S3_SW : px < S3_EV ? 2 * px : 2 * (px - S3_EV) + 1);
                            for (int ch = 0; ch < 8; ch++) {
                                const int c = 8 * cb + ch;
                                int v = S2W_PAD;
                                if (R >= 1 && R <= 320 && C >= 1 && C <= 320)
                                    v = img_at(img, c, R - 1, C - 1);
                                blk[tail ? S3_TAIL + (dy * 8 + cb) * 8 + ch : dy * S3_ROWB + cb * S3_CBSTR + px * 8 + ch] =
                                    (int8_t)v;
                            }
                        }
                }
            }
}

/* weights: s2w_w plane ob [tap = 3 dy + dx][cb 8][64] -> [dy 3][cb 8][dx 3][64] */
static void s3_wpack(int8_t *dst) {
    for (int ob = 0; ob < 16; ob++)
        for (int dy = 0; dy < 3; dy++)
            for (int cb = 0; cb < 8; cb++)
                for (int dx = 0; dx < 3; dx++)
                    memcpy(dst + (long)ob * S3_PLANE + ((dy * 8 + cb) * 3 + dx) * 64,
                           s2w_w + (long)ob * S3_PLANE + ((dy * 3 + dx) * 8 + cb) * 64, 64);
}

/* golden of launch (image img, L) at tile t, quarter q, row y, plane p, px j, channel ch */
static inline int8_t s2w_gold(int img, int L, int t, int q, int y, int p, int j, int ch) {
    const int pm = t / 4, pn = t % 4;
    const int c = 8 * (4 * pm + p) + ch, o = 40 * pn + S2B_NO * L + y, px = S3_SW * q + j;
    return g_ref[(long)img * S2W_REF_BYTES + ((long)c * 160 + o) * 160 + px];
}

static int s2w_prints = 0;

/* checks launch g (image img, launch L) of a group buffer of NL launches: tile t, area offset a
   (q, y, p, j, ch) sits at (t * ZAREA * NL + g * ZAREA + a) */
static long s2w_check(const int8_t *yg, int NL, int g, int img, int L, const char *tag) {
    long bad = 0, first = -1;
    for (int t = 0; t < 16; t++)
        for (int q = 0; q < S3_NSEG; q++)
            for (int y = 0; y < S2B_NO; y++)
                for (int p = 0; p < 4; p++)
                    for (int j = 0; j < S3_SW; j++)
                        for (int ch = 0; ch < 8; ch++) {
                            const long a = (long)(S2B_NO * q + y) * S3_ZROW + p * S3_OPX + j * 8 + ch;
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

int main() {
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)sizeof(s2w_w) * 4);
    {
        int8_t *wp = (int8_t *)__Runtime_alloc_uncached((size_t)sizeof(s2w_w));
        s3_wpack(wp);
        aiehlc_plan_arrange(1, wp, g_w);
    }
    g_in0 = (int8_t *)__Runtime_alloc_uncached((size_t)S2W_IN_BYTES);
    s2w_decode(s2w_in_rows, S2W_IN_BYTES / 2048, g_in0);
    g_ref = (int8_t *)__Runtime_alloc_uncached((size_t)S2W_IMAGES * S2W_REF_BYTES);
    s2w_decode(s2w_ref_rows, S2W_IMAGES * S2W_REF_BYTES / 2048, g_ref);

    int8_t *nat = (int8_t *)__Runtime_alloc_uncached((size_t)S2W_NAT);
    int8_t *xg = (int8_t *)__Runtime_alloc_uncached((size_t)GRP_N * S2W_NAT);
    for (int g = 0; g < GRP_N; g++) {
        s2w_natural(g / S2W_NL, g % S2W_NL, nat);
        aiehlc_plan_arrange(0, nat, xg + (long)g * S2W_NAT);
    }
    int8_t *yg = (int8_t *)__Runtime_alloc_uncached((size_t)GRP_N * S2W_ZOUT);
    int8_t *zp[GRP_N];
    for (int b = 0; b < GRP_N; b++)
        zp[b] = (int8_t *)__Runtime_alloc_uncached((size_t)S2W_ZOUT);
    __Runtime_plan_out_group(yg, (size_t)S2W_ZOUT);
    s2w_run(xg, zp[0]); /* the first launch is a plain one: it loads the kernel and the plan */

    long fail = 0;
    double gsum = 0;
    for (int pass = 0; pass < S2W_PASSES; pass++) {
        double ms = 0;
        long bad = 0;
        memset(yg, 0x55, (size_t)GRP_N * S2W_ZOUT);
        XTime t0, t1;
        XTime_GetTime(&t0);
        __Runtime_plan_group_stride(GRP_N, xg, (size_t)S2W_NAT);
        s2w_run(xg, yg);
        XTime_GetTime(&t1);
        ms = 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
        for (int g = 0; g < GRP_N; g++)
            bad += s2w_check(yg, GRP_N, g, g / S2W_NL, g % S2W_NL, "group");
        printf("[s2w] N=%d group pass %d: %.1f us per image, %ld bad bytes\n", GRP_N, pass,
               1000.0 * ms / S2W_IMAGES, bad);
        fail += bad;
        if (pass >= 1)
            gsum += 1000.0 * ms / S2W_IMAGES;
    }
    __Runtime_plan_group_stride(0, 0, 0);

    double rbest = 1e18;
    for (int pass = 0; pass < S2W_REF_PASSES; pass++) { /* N = 1: one launch per call */
        for (int b = 0; b < GRP_N; b++)
            memset(zp[b], 0x55, (size_t)S2W_ZOUT);
        XTime t0, t1;
        XTime_GetTime(&t0);
        for (int b = 0; b < GRP_N; b++)
            s2w_run(xg + (long)b * S2W_NAT, zp[b]);
        XTime_GetTime(&t1);
        const double us = 1000.0 * 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND / S2W_IMAGES;
        long bad = 0;
        for (int b = 0; b < GRP_N; b++)
            bad += s2w_check(zp[b], 1, 0, b / S2W_NL, b % S2W_NL, "plain");
        printf("[s2w] N=1 pass %d: %.1f us per image, %ld bad bytes\n", pass, us, bad);
        fail += bad;
        if (us < rbest)
            rbest = us;
    }
    /* per-launch times: the 8 launches of image 0 as plain launches, each timed alone */
    {
        double tot = 0;
        for (int L = 0; L < S2W_NL; L++) {
            XTime t0, t1;
            memset(zp[L], 0x55, (size_t)S2W_ZOUT);
            XTime_GetTime(&t0);
            s2w_run(xg + (long)L * S2W_NAT, zp[L]);
            XTime_GetTime(&t1);
            const double us = 1000.0 * 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
            tot += us;
            long bad = s2w_check(zp[L], 1, 0, 0, L, "perlaunch");
            printf("[s2w] launch L=%d: %.1f us, %ld bad bytes\n", L, us, bad);
            fail += bad;
        }
        printf("[s2w] per-launch plain: sum of %d = %.1f us per image\n", S2W_NL, tot);
    }
    printf("PERF SUMMARY s2w layer 1 N=%d launches (2 images): %.1f us per image (mean of passes 1-%d); N=1: %.1f us per image\n",
           GRP_N, gsum / (S2W_PASSES - 1), S2W_PASSES - 1, rbest);
    printf("GOLDEN %s: s2w layer 1, %d launches x %d passes + N=1 x %d passes, %d bytes per launch\n",
           fail ? "FAIL" : "PASS", GRP_N, S2W_PASSES, S2W_REF_PASSES, S2W_ZOUT);
    return fail ? 1 : 0;
}
