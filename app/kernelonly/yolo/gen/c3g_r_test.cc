/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Group test of the YOLO layer 117 kernel (c3g_kernel.cc): GRP_N images per launch group, the
 * images back to back (__Runtime_plan_group_stride), one group output buffer
 * (__Runtime_plan_out_group). Image i carries input c3g_xs[i]; golden per image; so
 * every output byte of every image is checked against c3g_ref[image] (20 distinct images, c3g_data.h). Then N = 1 launches for reference.
 * Output: image i, tile-major byte p at (p / 1600) * 1600 * N + i * 1600 + p % 1600 (one 1600 B
 * area per core of the plain launch; C3_TILE gives p).
 *   build: AIEHLC_BIN=... build.sh <name> app/kernelonly/yolo/gen/c3g_test.cc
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
#ifndef C3_COL0
#define C3_COL0 7
#endif
#ifndef GRP_N
#define GRP_N 20
#endif
#define C3_IMAGES 20
#define C3_PASSES 4
#define C3_REF_PASSES 3

#include "c3_data.h"  /* c3_w (the weights), the plain layer data */
#include "c3g_data.h" /* c3g_xs: 20 distinct inputs, c3g_ref: their 20 golden outputs */
#include "c3g_r_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_group_stride(int n, void *base, size_t image);
void __Runtime_plan_out_group(void *base, size_t bytes);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define C3_OUT (20 * 1280)        /* 20 rows x 8 planes x 160 B */
#define C3_XB (22 * 1536)        /* one padded input image, int8 (c3_x layout) */
#define C3_REFB (20 * 1280)      /* one golden output image, int8 (c3_ref layout) */
#define C3_ARR (4 * C3_XB)       /* one arranged input (the size the plain test allocates) */
#define C3_AREA 1600L             /* one core's output area in the plain launch */
/* tile-major offset of (plane q, row r) within one image's output (the plain launch's order) */
#define C3_TILE(q, r) (((((q) / 2) * 4 + (r) / 5) * 10 + ((q) % 2) * 5 + (r) % 5) * 160)
#define C3_GADDR(i, p) (((p) / C3_AREA) * C3_AREA * GRP_N + (long)(i) * C3_AREA + (p) % C3_AREA)
#define C3_G (C3_IMAGES / GRP_N)

static int8_t *g_w;

static void c3_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({C3_COL0, C3_COL0 + 3, 0, 6}, 4, 4);
    layer_c3<<<mesh>>>(x, g_w, z);
}

/* golden of image i against c3g_ref[i]; the first mismatch of an image is printed (at most 8 images) */
static int c3_prints = 0;
static long c3_check(const int8_t *yg, int i, const char *tag) {
    long bad = 0, first = -1;
    for (long q = 0; q < 8; q++)
        for (long r = 0; r < 20; r++)
            for (long k = 0; k < 160; k++) {
                const long p = C3_TILE(q, r) + k;
                const int got = yg[C3_GADDR(i, p)], want = c3g_ref[i * C3_REFB + r * 1280 + q * 160 + k];
                if (got != want) {
                    if (first < 0) first = (long)(q * 1000000 + r * 1000 + k);
                    bad++;
                }
            }
    if (bad && c3_prints < 8) {
        c3_prints++;
        printf("[c3g] %s image %d: %ld bad bytes, first at plane %ld row %ld ch-px %ld\n", tag, i, bad,
               first / 1000000, (first / 1000) % 1000, first % 1000);
    }
    return bad;
}

int main() {
    if (C3_IMAGES % GRP_N) {
        printf("GOLDEN FAIL: %d images not a multiple of %d\n", C3_IMAGES, GRP_N);
        return 1;
    }
    if (GRP_N != C3_IMAGES) {
        printf("GOLDEN FAIL: the distinct-image test needs GRP_N == %d (got %d)\n", C3_IMAGES, GRP_N);
        return 1;
    }
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)sizeof(c3_w) * 4);
    aiehlc_plan_arrange(1, c3_w, g_w);
    int8_t *xg = (int8_t *)__Runtime_alloc_uncached((size_t)C3_IMAGES * C3_ARR);
    for (int i = 0; i < C3_IMAGES; i++)
        aiehlc_plan_arrange(0, c3g_xs + (long)i * C3_XB, xg + (long)i * C3_ARR);
    int8_t *yg = (int8_t *)__Runtime_alloc_uncached((size_t)GRP_N * C3_OUT);
    int8_t *zp[C3_IMAGES];
    for (int b = 0; b < C3_IMAGES; b++)
        zp[b] = (int8_t *)__Runtime_alloc_uncached((size_t)C3_OUT);
    __Runtime_plan_out_group(yg, (size_t)C3_OUT);
    c3_run(xg, zp[0]); /* the first launch is a plain one: it loads the kernel and the plan */

    long fail = 0;
    double gsum = 0;
    for (int pass = 0; pass < C3_PASSES; pass++) {
        double ms = 0;
        long bad = 0;
        for (int g = 0; g < C3_G; g++) {
            memset(yg, 0x55, (size_t)GRP_N * C3_OUT);
            XTime t0, t1;
            XTime_GetTime(&t0);
            __Runtime_plan_group_stride(GRP_N, xg, (size_t)C3_ARR);
            c3_run(xg, yg);
            XTime_GetTime(&t1);
            ms += 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
            for (int i = 0; i < GRP_N; i++)
                bad += c3_check(yg, i, "group");
        }
        printf("[c3g] N=%d pass %d: %.1f us per image, %ld bad bytes (%d calls)\n", GRP_N, pass,
               1000.0 * ms / C3_IMAGES, bad, C3_G);
        fail += bad;
        if (pass >= 1)
            gsum += 1000.0 * ms / C3_IMAGES;
    }
    __Runtime_plan_group_stride(0, 0, 0);

    double rbest = 1e18;
    for (int pass = 0; pass < C3_REF_PASSES; pass++) { /* N = 1: one launch per image */
        for (int b = 0; b < C3_IMAGES; b++)
            memset(zp[b], 0x55, (size_t)C3_OUT);
        XTime t0, t1;
        XTime_GetTime(&t0);
        for (int b = 0; b < C3_IMAGES; b++)
            c3_run(xg + (long)b * C3_ARR, zp[b]);
        XTime_GetTime(&t1);
        const double us = 1000.0 * 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND / C3_IMAGES;
        long bad = 0;
        for (int b = 0; b < C3_IMAGES; b++) {
            for (long q = 0; q < 8; q++)
                for (long r = 0; r < 20; r++)
                    for (long k = 0; k < 160; k++)
                        bad += zp[b][C3_TILE(q, r) + k] != c3g_ref[b * C3_REFB + r * 1280 + q * 160 + k];
        }
        printf("[c3g] N=1 pass %d: %.1f us per image, %ld bad bytes\n", pass, us, bad);
        fail += bad;
        if (us < rbest)
            rbest = us;
    }
    printf("PERF SUMMARY c3g layer 117 N=%d: %.1f us per image (mean of passes 1-%d); N=1: %.1f us per image\n", GRP_N,
           gsum / (C3_PASSES - 1), C3_PASSES - 1, rbest);
    printf("GOLDEN %s: c3g layer 117, N=%d, %d images x %d passes + N=1 x %d passes, %d bytes per image\n",
           fail ? "FAIL" : "PASS", GRP_N, C3_IMAGES, C3_PASSES, C3_REF_PASSES, C3_OUT);
    return fail ? 1 : 0;
}
