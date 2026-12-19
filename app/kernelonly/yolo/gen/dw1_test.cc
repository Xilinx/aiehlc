/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Standalone check of the depthwise kernel of YOLO engine layer 99 (dw1_kernel.cc): the layer's input
 * and expected output (dw1_data.h, from layer99.npz by dw1_gen_data.py --dw1), 20 images per pass, 3
 * passes, one launch per image. The first launch is timed apart (partition init, plan, kernel load).
 * Every output byte (all 80 x 80 interior pixels of all 256 channels) is compared with the expected
 * output; the output is poisoned between passes.
 *   source script/aiehlc.sh --aie-version 5 --runtime-source-file app/kernelonly/yolo/gen/dw1_test.cc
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
#ifndef DW1_COL0
#define DW1_COL0 7
#endif
#define DW1_IMAGES 20
#define DW1_PASSES 3

#include "dw1_data.h"
#include "dw1_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
#if __has_include("aiehlc_plan.h") // aiehlc_plan_arrange(arg, src, dst): the DDR order of stream arg
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define DW1_IN (16 * 82 * 1408)  /* 1847296 B */
#define DW1_OUT (16 * 80 * 1280) /* 1638400 B: 256 channels x 80 x 80 */

static int8_t *g_x, *g_z[DW1_IMAGES];

static void dw1_run(int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({DW1_COL0, DW1_COL0 + 3, 0, 6}, 4, 4);
    layer_dw1<<<mesh>>>(g_x, z);
}

int main() {
    g_x = (int8_t *)__Runtime_alloc_uncached((size_t)DW1_IN * 4);
    aiehlc_plan_arrange(0, dw1_x, g_x); // the input in the plan's DDR order (the same for every image)
    for (int b = 0; b < DW1_IMAGES; b++) {
        g_z[b] = (int8_t *)__Runtime_alloc_uncached(DW1_OUT);
        memset(g_z[b], 0x55, DW1_OUT);
    }
    XTime t0, t1;
    XTime_GetTime(&t0);
    dw1_run(g_z[0]); // loads the kernel and the plan
    XTime_GetTime(&t1);
    printf("[dw1] first launch (kernel load, plan, partition): %.1f us\n",
           1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND);

    long fail = 0;
    double best = 1e18;
    for (int pass = 0; pass < DW1_PASSES; pass++) {
        XTime_GetTime(&t0);
        for (int b = 0; b < DW1_IMAGES; b++)
            dw1_run(g_z[b]);
        XTime_GetTime(&t1);
        const double ms = 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
        long bad = 0, first = -1;
        for (int b = 0; b < DW1_IMAGES; b++)
            for (long k = 0; k < DW1_OUT; k++)
                if (g_z[b][k] != dw1_ref[k]) {
                    bad++;
                    if (first < 0)
                        first = k;
                }
        if (first >= 0) // row = q * 80 + r, column = i * 640 + px * 8 + ch (q, i: core and block)
            printf("[dw1] first bad byte (image 0): row %ld col %ld (q %ld r %ld i %ld px %ld ch %ld): got %d want %d\n",
                   first / 1280, first % 1280, (first / 1280) / 80, (first / 1280) % 80, (first % 1280) / 640,
                   ((first % 1280) % 640) / 8, first % 8, (int)g_z[0][first], (int)dw1_ref[first]);
        printf("[dw1] pass %d: %d images (1 launch each) in %.3f ms = %.1f us per image, %ld bad bytes\n", pass,
               DW1_IMAGES, ms, 1000.0 * ms / DW1_IMAGES, bad);
        fail += bad;
        if (ms < best)
            best = ms;
        for (int b = 0; b < DW1_IMAGES; b++)
            memset(g_z[b], 0x55, DW1_OUT);
    }
    printf("PERF SUMMARY dw1 layer 99: %.1f us per image\n", 1000.0 * best / DW1_IMAGES);
    printf("GOLDEN %s: dw1 layer 99, %d images x %d passes, %d bytes per image\n", fail ? "FAIL" : "PASS",
           DW1_IMAGES, DW1_PASSES, DW1_OUT);
    return fail ? 1 : 0;
}
