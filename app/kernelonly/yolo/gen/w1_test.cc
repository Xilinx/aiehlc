/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * w1: YOLO engine layer 43 (model.9.cv1, 512 -> 256 channels, 20 x 20 px, no activation) on the kernel-only
 * kernel w1_kernel.cc. N = GRP_N images per launch group (default 20). Image i = the layer's input with its
 * rows rotated by 3 i (a 1x1 conv maps row to row): image row r is layer row ROT(i, r) = (r + 3 i) % 20, and
 * its expected output row r is the layer's output row ROT(i, r). The input is staged per image as
 * [row 20][cb 64][px 24][ch 8] (px 20 .. 23 zero) and arranged by aiehlc_plan_arrange; the weights are the
 * group's 8 planes x 4096 B repeated 5 times (one copy per mesh row of the core's band), arranged once.
 * Output: 16 tiles (pm, pn) of 8 planes x 5 rows x 160 B = 102400 B per image, tile-major.
 *   source script/aiehlc.sh --aie-version 5 --runtime-source-file app/kernelonly/yolo/gen/w1_test.cc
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
#ifndef W1_COL0
#define W1_COL0 7
#endif
#ifndef GRP_N
#define GRP_N 20
#endif
#define W1_B 20
#define W1_PASSES 4
#define W1_REF_PASSES 3

#include "w1_data.h"
#include "w1_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_group_stride(int n, void *base, size_t image);
void __Runtime_plan_out_group(void *base, size_t bytes);
#if __has_include("aiehlc_plan.h") // aiehlc_plan_arrange(arg, src, dst): the DDR order of stream arg
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define W1_ARR_IN (20L * 64 * 192)  /* one image's staged input in the kernel's layout, 245760 B */
#define W1_ARR_W (4L * W1_WN * 4096) /* the weights: 4 groups x (W1_WN blocks) x 4096 B */
#define W1_OUT (256L * 20 * 20)     /* one image's output, 102400 B */
#define W1_AREA 6400L               /* one tile (pm, pn) of 8 planes x 5 rows x 160 B */
#define W1_GN (W1_B / GRP_N)
#define W1_ROT(i, r) (((r) + 3 * (i)) % 20)

static int8_t *g_w;

static void w1_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({W1_COL0, W1_COL0 + 3, 0, 6}, 4, 4);
    layer_w1<<<mesh>>>(x, g_w, z);
}

/* bad bytes of image i (rotation ri) in a group buffer of n images. Output tile t = pm * 4 + pn (16 tiles of
   8 planes x 5 rows x 160 B, one store block per core, #pragma output_tile_major): byte p of the launch is
   at tile p / 6400, and the group buffer holds tile area a of image i at (p / 6400) * 6400 * n + i * 6400 + p % 6400. */
static long w1_check(const int8_t *grp, long n, long i, long ri) {
    long bad = 0;
    for (long q = 0; q < 32; q++)
        for (long h = 0; h < 20; h++)
            for (long w = 0; w < 20; w++)
                for (long c = 0; c < 8; c++) {
                    const long t = (q / 8) * 4 + h / 5;
                    const long p = t * 6400 + (q % 8) * 800 + (h % 5) * 160 + w * 8 + c;
                    const int8_t *got = grp + (p / W1_AREA) * W1_AREA * n + i * W1_AREA + p % W1_AREA;
                    bad += *got != w1_out[(8 * q + c) * 400 + W1_ROT(ri, h) * 20 + w];
                }
    return bad;
}

int main() {
    if (W1_B % GRP_N) {
        printf("GOLDEN FAIL: %d images not a multiple of %d\n", W1_B, GRP_N);
        return 1;
    }
    /* the weights: each group's 8 planes repeated for the 5 rows of the band, arranged once */
    int8_t *wrep = (int8_t *)malloc((size_t)W1_ARR_W);
    for (int pm = 0; pm < 4; pm++)
        for (int r = 0; r < W1_WN / 8; r++)
            for (int j = 0; j < 8; j++)
                memcpy(wrep + ((long)pm * W1_WN + r * 8 + j) * 4096, &w1_w[(pm * 8 + j) * 4096], 4096);
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)4 * W1_WN * 4096);
    aiehlc_plan_arrange(1, wrep, g_w);
    free(wrep);

    int8_t *xg = (int8_t *)__Runtime_alloc_uncached((size_t)W1_B * W1_ARR_IN); // arranged images, back to back
    int8_t *img = (int8_t *)malloc((size_t)W1_ARR_IN);
    for (int i = 0; i < W1_B; i++) {
        /* the staged image [row][cb][px 24][ch 8]; px 20 .. 23 are zero */
        memset(img, 0, (size_t)W1_ARR_IN);
        for (int r = 0; r < 20; r++)
            for (int cb = 0; cb < 64; cb++)
                for (int w = 0; w < 20; w++)
                    for (int c = 0; c < 8; c++)
                        img[((r * 64 + cb) * 24 + w) * 8 + c] = w1_in[(cb * 8 + c) * 400 + W1_ROT(i, r) * 20 + w];
        aiehlc_plan_arrange(0, img, xg + (long)i * W1_ARR_IN);
    }
    free(img);
    int8_t *yg = (int8_t *)__Runtime_alloc_uncached((size_t)GRP_N * W1_OUT); // the group buffer
    int8_t *zp[W1_B];
    for (int b = 0; b < W1_B; b++)
        zp[b] = (int8_t *)__Runtime_alloc_uncached((size_t)W1_OUT);
    __Runtime_plan_out_group(yg, (size_t)W1_OUT);
    w1_run(xg, zp[0]); // the first launch is a plain one: it loads the kernel and the plan

    long fail = 0;
    double gsum = 0;
    for (int pass = 0; pass < W1_PASSES; pass++) {
        double ms = 0;
        long bad = 0;
        for (int g = 0; g < W1_GN; g++) {
            memset(yg, 0x55, (size_t)GRP_N * W1_OUT);
            int8_t *x = xg + (long)g * GRP_N * W1_ARR_IN;
            XTime t0, t1;
            XTime_GetTime(&t0);
            __Runtime_plan_group_stride(GRP_N, x, (size_t)W1_ARR_IN);
            w1_run(x, yg);
            XTime_GetTime(&t1);
            ms += 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
            for (int i = 0; i < GRP_N; i++)
                bad += w1_check(yg, GRP_N, i, (long)g * GRP_N + i);
        }
        printf("[w1] N=%d pass %d: %.1f us per image, %ld bad bytes (%d calls)\n", GRP_N, pass,
               1000.0 * ms / W1_B, bad, W1_GN);
        fail += bad;
        if (pass >= 1)
            gsum += 1000.0 * ms / W1_B;
    }
    __Runtime_plan_group_stride(0, 0, 0);

    double rbest = 1e18;
    for (int pass = 0; pass < W1_REF_PASSES; pass++) { // N = 1: one launch per image
        for (int b = 0; b < W1_B; b++)
            memset(zp[b], 0x55, (size_t)W1_OUT);
        XTime t0, t1;
        XTime_GetTime(&t0);
        for (int b = 0; b < W1_B; b++)
            w1_run(xg + (long)b * W1_ARR_IN, zp[b]);
        XTime_GetTime(&t1);
        const double us = 1000.0 * 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND / W1_B;
        long bad = 0;
        for (int b = 0; b < W1_B; b++)
            bad += w1_check(zp[b], 1, 0, b);
        printf("[w1] N=1 pass %d: %.1f us per image, %ld bad bytes\n", pass, us, bad);
        fail += bad;
        if (us < rbest)
            rbest = us;
    }
    printf("PERF SUMMARY w1 layer 43 N=%d: %.1f us per image (mean of passes 1-%d); N=1: %.1f us per image\n", GRP_N,
           gsum / (W1_PASSES - 1), W1_PASSES - 1, rbest);
    printf("GOLDEN %s: w1 layer 43 N=%d, %d images x %d passes + N=1 x %d passes, %ld bytes per image\n",
           fail ? "FAIL" : "PASS", GRP_N, W1_B, W1_PASSES, W1_REF_PASSES, W1_OUT);
    return fail ? 1 : 0;
}
