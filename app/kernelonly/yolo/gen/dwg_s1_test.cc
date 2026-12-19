/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Group test of the depthwise kernel of YOLO layer 99 (dwg_kernel.cc): GRP_N images per launch group
 * (__Runtime_plan_group_stride: the arranged images back to back; __Runtime_plan_out_group: one group
 * output buffer). Slot i carries the distinct input dwg_xs[K(i)], K(i) = (i + i / 4) % 4 (dwg_gen_data.py):
 * neighbouring slots always differ and every image appears in every group of 4 slots. Golden per slot:
 * dwg_ref[K(i)], every output byte of every slot. Then N = 1 plain launches for reference.
 * Output of slot i, natural byte p (the plain launch's order): (p / DWG_AREA) * DWG_AREA * N + i *
 * DWG_AREA + p % DWG_AREA, DWG_AREA = one core's output (80 rows x 1280 B).
 *   build: AIEHLC_BIN=... build.sh <name> app/kernelonly/yolo/gen/dwg_test.cc [flags]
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
#ifdef S1_STAMP
#pragma aie_debug_level(AIE_KERNEL_CONFIG_TRACE)
#endif
#ifndef DW1_COL0
#define DW1_COL0 7
#endif
#ifndef GRP_N
#define GRP_N 20
#endif
#define DWG_SLOTS 20
#define DWG_DISTINCT 4
#define DWG_PASSES 3
#ifdef DWG_PLAIN_ONLY /* probe: no group call, only the N = 1 plain launches (checked the same way) */
#define DWG_GROUP_PASSES 0
#else
#define DWG_GROUP_PASSES DWG_PASSES
#endif
#define DWG_REF_PASSES 2

#include "dwg_data.h" /* dwg_xs [4 * 1847296], dwg_ref [4 * 1638400]: flat, image k at k * size */
#include "dwg_s1_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_group_stride(int n, void *base, size_t image);
void __Runtime_plan_out_group(void *base, size_t bytes);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define DWG_IN (16 * 82 * 1408)   /* 1847296 B: one arranged input image (the plain launch's argument) */
#define DWG_OUT (16 * 80 * 1280)  /* 1638400 B: one plain output */
#define DWG_AREA (80 * 1280)      /* one core's output: 102400 B */
#define DWG_K(i) (((i) + (i) / 4) % DWG_DISTINCT)
#define DWG_GADDR(i, p) (((p) / DWG_AREA) * (long)DWG_AREA * GRP_N + (long)(i) * DWG_AREA + (p) % DWG_AREA)

static int8_t *g_x0; /* the plain launch's input: image 0, arranged */

static void dwg_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({DW1_COL0, DW1_COL0 + 3, 0, 6}, 4, 4);
    layer_dw1<<<mesh>>>(x, z);
}

static int dwg_prints = 0;
/* slot s (local index i in the group's output yg) against dwg_ref[K(s)]; the first mismatch is printed (<= 8) */
static long dwg_check_slot(const int8_t *yg, int i, int s, const char *tag) {
    const int8_t *want = dwg_ref + (long)DWG_K(s) * DWG_OUT;
    long bad = 0, first = -1;
    for (long p = 0; p < DWG_OUT; p++)
        if (yg[DWG_GADDR(i, p)] != want[p]) {
            if (first < 0) first = p;
            bad++;
        }
    if (bad && dwg_prints < 8) {
        dwg_prints++;
        printf("[dwg] %s slot %d (image %d): %ld bad bytes, first at core %ld row %ld col %ld\n", tag, s, DWG_K(s),
               bad, first / DWG_AREA, (first % DWG_AREA) / 1280, first % 1280);
    }
    return bad;
}

int main() {
    if (GRP_N < 1 || DWG_SLOTS % GRP_N) {
        printf("GOLDEN FAIL: GRP_N %d must divide the %d slots\n", GRP_N, DWG_SLOTS);
        return 1;
    }
    /* the arranged images: each as a plain launch reads its argument (the same arrangement for all) */
    int8_t *xg = (int8_t *)__Runtime_alloc_uncached((size_t)DWG_SLOTS * DWG_IN);
    for (int i = 0; i < DWG_SLOTS; i++)
        aiehlc_plan_arrange(0, (dwg_xs + (long)DWG_K(i) * DWG_IN), xg + (long)i * DWG_IN);
    g_x0 = xg;
    int8_t *yg = (int8_t *)__Runtime_alloc_uncached((size_t)GRP_N * DWG_OUT);
    /* one uncached block for the N = 1 outputs: __Runtime_alloc_uncached keeps only RT_NC_MAX (8) uncached
       buffers, the later ones would be cached memory */
    int8_t *zall = (int8_t *)__Runtime_alloc_uncached((size_t)DWG_SLOTS * DWG_OUT);
    int8_t *zp[DWG_SLOTS];
    for (int b = 0; b < DWG_SLOTS; b++)
        zp[b] = zall + (long)b * DWG_OUT;
    __Runtime_plan_out_group(yg, (size_t)DWG_OUT);
    dwg_run(xg, zp[0]); /* the first launch is a plain one: it loads the kernel and the plan */

    long fail = 0;
    double gsum = 0;
    for (int pass = 0; pass < DWG_GROUP_PASSES; pass++) { /* DWG_SLOTS / GRP_N group calls per pass */
        double ms = 0;
        long bad = 0;
        for (int g = 0; g < DWG_SLOTS / GRP_N; g++) {
            int8_t *xgg = xg + (long)g * GRP_N * DWG_IN;
            memset(yg, 0x55, (size_t)GRP_N * DWG_OUT);
            XTime t0, t1;
            XTime_GetTime(&t0);
            __Runtime_plan_group_stride(GRP_N, xgg, (size_t)DWG_IN);
            dwg_run(xgg, yg);
            XTime_GetTime(&t1);
            ms += 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
            for (int i = 0; i < GRP_N; i++)
                bad += dwg_check_slot(yg, i, g * GRP_N + i, "group");
        }
        printf("[dwg] N=%d pass %d: %.1f us per image, %ld bad bytes (%d calls)\n", GRP_N, pass, ms / DWG_SLOTS * 1000.0,
               bad, DWG_SLOTS / GRP_N);
        fail += bad;
        if (pass >= 1)
            gsum += 1000.0 * ms / DWG_SLOTS;
    }
    __Runtime_plan_group_stride(0, 0, 0);

    double rbest = 1e18;
    for (int pass = 0; pass < DWG_REF_PASSES; pass++) { /* N = 1: one plain launch per slot */
        for (int b = 0; b < DWG_SLOTS; b++)
            memset(zp[b], 0x55, (size_t)DWG_OUT);
        XTime t0, t1;
        XTime_GetTime(&t0);
        for (int b = 0; b < DWG_SLOTS; b++)
            dwg_run(xg + (long)b * DWG_IN, zp[b]);
        XTime_GetTime(&t1);
        const double us = 1000.0 * 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND / DWG_SLOTS;
        long bad = 0;
        for (int b = 0; b < DWG_SLOTS; b++)
            for (long p = 0; p < DWG_OUT; p++)
                bad += zp[b][p] != dwg_ref[(long)DWG_K(b) * DWG_OUT + p];
        printf("[dwg] N=1 pass %d: %.1f us per image, %ld bad bytes\n", pass, us, bad);
        fail += bad;
        if (us < rbest)
            rbest = us;
    }
    printf("PERF SUMMARY dwg layer 99 N=%d: %.1f us per image (mean of passes 1-%d); N=1: %.1f us per image\n", GRP_N,
           gsum / (DWG_PASSES - 1), DWG_PASSES - 1, rbest);
    printf("GOLDEN %s: dwg layer 99, N=%d, %d slots x %d passes + N=1 x %d passes, %d distinct images, %d bytes per image\n",
           fail ? "FAIL" : "PASS", GRP_N, DWG_SLOTS, DWG_PASSES, DWG_REF_PASSES, DWG_DISTINCT, DWG_OUT);
    return fail ? 1 : 0;
}
