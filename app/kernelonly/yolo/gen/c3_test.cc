/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Standalone check of the kernel of YOLO engine layer 117 (c3_kernel.cc): input, weights and
 * expected output from c3_data.h (written from the reference npz by c3_gen_data.py), 20 images
 * per pass, 3 passes, one launch per image. Every interior output byte is compared with the
 * expected output; per-image time. The output is de-tiled (output_tile_major).
 *   source script/aiehlc.sh --aie-version 5 --runtime-source-file app/kernelonly/yolo/gen/c3_test.cc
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
#define C3_IMAGES 20
#define C3_PASSES 3

#include "c3_data.h"
#include "c3_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
#if __has_include("aiehlc_plan.h") // aiehlc_plan_arrange(arg, src, dst): the DDR order of stream arg
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define C3_OUT (20 * 1280) /* 20 rows x 8 planes x 160 B */
/* output_tile_major: core (pm, pn) writes its 10 blocks back to back at (pm * 4 + pn) * 1600, block
   k = p * 5 + y (plane 2 pm + p outer, row 5 pn + y inner, the kernel's store order), so tile
   (plane q, row r) = 160 B at ((q / 2 * 4 + r / 5) * 10 + q % 2 * 5 + r % 5) * 160 */
#define C3_TILE(q, r) (((((q) / 2) * 4 + (r) / 5) * 10 + ((q) % 2) * 5 + (r) % 5) * 160)
static int8_t *g_x, *g_w, *g_z[C3_IMAGES];

static void c3_run(int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({C3_COL0, C3_COL0 + 3, 0, 6}, 4, 4);
    layer_c3<<<mesh>>>(g_x, g_w, z);
}

static void c3_prefill(int8_t *z) { memset(z, 0x55, C3_OUT); }

int main() {
    g_x = (int8_t *)__Runtime_alloc_uncached((size_t)sizeof(c3_x) * 4);
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)sizeof(c3_w) * 4);
    aiehlc_plan_arrange(0, c3_x, g_x);
    aiehlc_plan_arrange(1, c3_w, g_w);
    for (int b = 0; b < C3_IMAGES; b++) {
        g_z[b] = (int8_t *)__Runtime_alloc_uncached(C3_OUT);
        c3_prefill(g_z[b]);
    }
    c3_run(g_z[0]); // loads the kernel and the plan
    long fail = 0;
    double best = 1e18;
    for (int pass = 0; pass < C3_PASSES; pass++) {
        XTime t0, t1;
        XTime_GetTime(&t0);
        for (int b = 0; b < C3_IMAGES; b++)
            c3_run(g_z[b]);
        XTime_GetTime(&t1);
        const double ms = 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
        long bad = 0;
        for (int b = 0; b < C3_IMAGES; b++)
            for (long q = 0; q < 8; q++)
                for (long r = 0; r < 20; r++)
                    for (long i = 0; i < 160; i++)
                        bad += g_z[b][C3_TILE(q, r) + i] != c3_ref[r * 1280 + q * 160 + i];
        printf("[c3] pass %d: %d images (1 launch each) in %.3f ms = %.1f us per image, %ld bad bytes\n", pass,
               C3_IMAGES, ms, 1000.0 * ms / C3_IMAGES, bad);
        fail += bad;
        if (ms < best)
            best = ms;
        for (int b = 0; b < C3_IMAGES; b++)
            c3_prefill(g_z[b]);
    }
    printf("PERF SUMMARY c3 layer 117: %.1f us per image\n", 1000.0 * best / C3_IMAGES);
    printf("GOLDEN %s: c3 layer 117, %d images x %d passes, %d bytes per image\n", fail ? "FAIL" : "PASS", C3_IMAGES,
           C3_PASSES, C3_OUT);
    return fail ? 1 : 0;
}
