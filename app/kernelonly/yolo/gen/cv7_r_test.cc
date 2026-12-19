/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * A whole batch per host call on the fast kernel of YOLO engine layer 59 (cv2_kernel.cc, unchanged): 20 images,
 * GRP_N per launch group (default 20). Each image has its own input: the layer's input (cv2_data.h) with its 40
 * interior rows rotated by 7 i rows (a 1x1 conv maps row to row, so image i's expected output is the reference
 * rotated the same way; the border rows 0 and 41 stay). Inputs: each image in the plan's DDR order
 * (aiehlc_plan_arrange), the images back to back -- __Runtime_plan_group_stride(n, x, image) makes the input shim
 * BDs read the n images in one transfer (one launch's 11-iteration BD becomes one linear walk per image). The
 * weights are the same for every image and are read per launch. Output: one group buffer,
 * __Runtime_plan_out_group: tile-major byte p of image i sits at (p / 15360) * 15360 * n + i * 15360 + p % 15360
 * (16 output BD areas, 10 x 1536 B per launch); the runtime serves the group in chunks of 5 launches (a BD's
 * iteration field holds 6 launches of 10 blocks).
 * Checked: every output byte of every image of every call; the group buffer is poisoned before every call. Then
 * the same images one launch each (N = 1, same session) as the reference time.
 *   source script/aiehlc.sh --aie-version 5 --runtime-source-file app/kernelonly/yolo/gen/grp20_cv_test.cc
 ******************************************************************************/
#include "unistd.h"
#include "xil_cache.h"
#include "xiltimer.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#ifdef CV5_CYC
#pragma aie_debug_level(AIE_KERNEL_CONFIG_TRACE)
#endif
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel
#ifndef CV2_COL0
#define CV2_COL0 7
#endif
#ifndef CV6_RB
#define CV6_RB 5
#endif
#ifndef GRP_N
#define GRP_N 20
#endif
#define CVG_B 20
#define CVG_PASSES 4
#define CVG_REF_PASSES 3

#include "cv2_data.h"
#include "cv2_params.h" /* cv2_p: the per-group constants, copied behind each group's weights */
#include "cv7_r_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_group_stride(int n, void *base, size_t image);
void __Runtime_plan_out_group(void *base, size_t bytes);
#if __has_include("aiehlc_plan.h") // aiehlc_plan_arrange(arg, src, dst): the DDR order of stream arg
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define CV4_ROWB (32 * 320)     /* one input row: the 32 planes of the 40 interior px */
#define CV2_ARR (4 * 102400L)   /* one launch's arranged input (4 bands x 10 rows x 10240 B), no duplicated rows */
#define CV2_OUT (16 * 40 * 320) /* the 40 interior rows of the 16 planes, interior px only (cv7) */
#define CV2_AREA 12800L         /* one output BD's area per launch: 10 iterations of 1280 B */
#define CV2_TILE(q, r) ((((q) / 4) * (40 / CV6_RB) + (r) / CV6_RB) * (CV6_RB * 1280) + ((q) % 4) * (CV6_RB * 320) + ((r) % CV6_RB) * 320)
#define CVG_G (CVG_B / GRP_N)
#define CVG_ROT(i, r) ((r + 7 * (i)) % 40) /* image i's interior row r (0 .. 39) is the layer's row ROT */

static int8_t *g_w;

static void cvg_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({CV2_COL0, CV2_COL0 + 3, 0, 6}, 4, 4);
    layer_cv4<<<mesh>>>(x, g_w, z);
}

/* bad bytes of image i (rotation ri) in a group buffer of n images */
static long cvg_check(const int8_t *grp, long n, long i, long ri) {
    long bad = 0;
    for (long q = 0; q < 16; q++)
        for (long r = 0; r < 40; r++) {
            const long p = CV2_TILE(q, r);
            const int8_t *got = grp + (p / CV2_AREA) * CV2_AREA * n + i * CV2_AREA + p % CV2_AREA;
            const int8_t *want = cv2_ref + q * 42 * 384 + (1 + CVG_ROT(ri, r)) * 384 + 8; /* px 1 .. 40 */
            for (long j = 0; j < 320; j++) /* a row never crosses an area (1280 B tiles, 12800 B areas) */
                bad += got[j] != want[j];
        }
    return bad;
}

int main() {
    if (CVG_B % GRP_N) {
        printf("GOLDEN FAIL: %d images not a multiple of %d\n", CVG_B, GRP_N);
        return 1;
    }
    /* the weight port tensor: per group 8192 B of weights, then its 512 B of constants (CV7_WB = 8704) */
    int8_t *wcat = (int8_t *)malloc((size_t)4 * 8704);
    for (int g = 0; g < 4; g++) {
        memcpy(wcat + g * 8704, cv2_w + g * 8192, 8192);
        memcpy(wcat + g * 8704 + 8192, cv2_p + g * 512, 512);
    }
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)4 * 8704);
    aiehlc_plan_arrange(1, wcat, g_w);
    free(wcat);
    int8_t *xg = (int8_t *)__Runtime_alloc_uncached((size_t)CVG_B * CV2_ARR); // arranged images, back to back
    int8_t *img = (int8_t *)malloc((size_t)40 * CV4_ROWB);
    for (int i = 0; i < CVG_B; i++) {
        /* the staged image: interior row r = interior row ROT(i, r) of the layer's input; pixels 1 .. 40 of each
           plane row (cv2_x is [42 rows][32 planes][48 px][8 ch]), 320 B per plane row, 40 rows, no halo */
        for (int r = 0; r < 40; r++)
            for (int cb = 0; cb < 32; cb++)
                memcpy(img + (long)r * CV4_ROWB + cb * 320,
                       cv2_x + ((long)(1 + CVG_ROT(i, r)) * 32 + cb) * 384 + 8, 320);
        aiehlc_plan_arrange(0, img, xg + (long)i * CV2_ARR);
    }
    free(img);
    int8_t *yg = (int8_t *)__Runtime_alloc_uncached((size_t)GRP_N * CV2_OUT); // the group buffer
    int8_t *zp[CVG_B];
    for (int b = 0; b < CVG_B; b++)
        zp[b] = (int8_t *)__Runtime_alloc_uncached((size_t)CV2_OUT);
    __Runtime_plan_out_group(yg, (size_t)CV2_OUT);
    cvg_run(xg, zp[0]); // the first launch is a plain one: it loads the kernel and the plan

    long fail = 0;
    double gsum = 0;
    for (int pass = 0; pass < CVG_PASSES; pass++) {
        double ms = 0;
        long bad = 0;
        for (int g = 0; g < CVG_G; g++) {
            memset(yg, 0x55, (size_t)GRP_N * CV2_OUT);
            int8_t *x = xg + (long)g * GRP_N * CV2_ARR;
            XTime t0, t1;
            XTime_GetTime(&t0);
            __Runtime_plan_group_stride(GRP_N, x, (size_t)CV2_ARR);
            cvg_run(x, yg);
            XTime_GetTime(&t1);
            ms += 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
            for (int i = 0; i < GRP_N; i++)
                bad += cvg_check(yg, GRP_N, i, (long)g * GRP_N + i);
        }
        printf("[cv4] N=%d pass %d: %.1f us per image, %ld bad bytes (%d calls)\n", GRP_N, pass,
               1000.0 * ms / CVG_B, bad, CVG_G);
        fail += bad;
        if (pass >= 1)
            gsum += 1000.0 * ms / CVG_B;
    }
    __Runtime_plan_group_stride(0, 0, 0);

    double rbest = 1e18;
    for (int pass = 0; pass < CVG_REF_PASSES; pass++) { // N = 1: one launch per image
        for (int b = 0; b < CVG_B; b++)
            memset(zp[b], 0x55, (size_t)CV2_OUT);
        XTime t0, t1;
        XTime_GetTime(&t0);
        for (int b = 0; b < CVG_B; b++)
            cvg_run(xg + (long)b * CV2_ARR, zp[b]);
        XTime_GetTime(&t1);
        const double us = 1000.0 * 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND / CVG_B;
        long bad = 0;
        for (int b = 0; b < CVG_B; b++)
            bad += cvg_check(zp[b], 1, 0, b);
        printf("[cv4] N=1 pass %d: %.1f us per image, %ld bad bytes\n", pass, us, bad);
        fail += bad;
        if (us < rbest)
            rbest = us;
    }
    printf("PERF SUMMARY cv4_grp N=%d: %.1f us per image (mean of passes 1-%d); N=1: %.1f us per image\n", GRP_N,
           gsum / (CVG_PASSES - 1), CVG_PASSES - 1, rbest);
    printf("GOLDEN %s: cv4_grp N=%d, %d images x %d passes + N=1 x %d passes, %d bytes per image\n",
           fail ? "FAIL" : "PASS", GRP_N, CVG_B, CVG_PASSES, CVG_REF_PASSES, CV2_OUT);
    return fail ? 1 : 0;
}
