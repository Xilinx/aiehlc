/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Standalone check of the generated kernel of YOLO engine layer 59 (cv1_kernel.cc): the
 * layer's own input and expected output (cv1_data.h, written from the reference npz by
 * cv1_gen_data.py), 20 images per pass (the same input), 3 passes. Every image is two
 * launches (layer_cv1_top: output rows 0..20, layer_cv1_bot: rows 21..41). Every output
 * byte is compared with the expected planes; per-image time.
 *   source script/aiehlc.sh --aie-version 5 --runtime-source-file app/kernelonly/yolo/gen/cv1_test.cc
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
#ifndef CV1_COL0
#define CV1_COL0 7
#endif
#define CV1_IMAGES 20
#define CV1_PASSES 3

#include "cv1_data.h"
#include "cv1_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
#if __has_include("aiehlc_plan.h") // one arrange function per kernel: aiehlc_plan_arrange_layer_cv1_top / _bot
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange_layer_cv1_top(int arg, const void *src, void *dst);
void aiehlc_plan_arrange_layer_cv1_bot(int arg, const void *src, void *dst);
#endif

#define CV1_HALF (16 * 21 * 384) // one output tensor: 16 planes x 21 rows x 384 B
#define CV1_IN (32 * 42 * 384)
// the input and the weights in each kernel's plan order: one copy per mesh column for x (4 x 516096 B)
static int8_t *g_xa_t, *g_wa_t, *g_xa_b, *g_wa_b, *g_zt[CV1_IMAGES], *g_zb[CV1_IMAGES];

static void cv1_run(int8_t *zt, int8_t *zb) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({CV1_COL0, CV1_COL0 + 3, 0, 6}, 4, 4);
    layer_cv1_top<<<mesh>>>(g_xa_t, g_wa_t, zt);
    layer_cv1_bot<<<mesh>>>(g_xa_b, g_wa_b, zb);
}

int main() {
    // the input and the weights in the plan's DDR order (arranged once: the same for every image)
    g_xa_t = (int8_t *)__Runtime_alloc_uncached((size_t)CV1_IN * 4);
    g_xa_b = (int8_t *)__Runtime_alloc_uncached((size_t)CV1_IN * 4);
    g_wa_t = (int8_t *)__Runtime_alloc_uncached((size_t)16 * 2368 * 4);
    g_wa_b = (int8_t *)__Runtime_alloc_uncached((size_t)16 * 2368 * 4);
    aiehlc_plan_arrange_layer_cv1_top(0, cv1_x, g_xa_t);
    aiehlc_plan_arrange_layer_cv1_top(1, cv1_w, g_wa_t);
    aiehlc_plan_arrange_layer_cv1_bot(0, cv1_x, g_xa_b);
    aiehlc_plan_arrange_layer_cv1_bot(1, cv1_w, g_wa_b);
    for (int b = 0; b < CV1_IMAGES; b++) {
        g_zt[b] = (int8_t *)__Runtime_alloc_uncached(CV1_HALF);
        g_zb[b] = (int8_t *)__Runtime_alloc_uncached(CV1_HALF);
        memset(g_zt[b], 0x55, CV1_HALF);
        memset(g_zb[b], 0x55, CV1_HALF);
    }
    cv1_run(g_zt[0], g_zb[0]); // loads the kernels and the plan
    long fail = 0;
    double best = 1e18;
    for (int pass = 0; pass < CV1_PASSES; pass++) {
        XTime t0, t1;
        XTime_GetTime(&t0);
        for (int b = 0; b < CV1_IMAGES; b++)
            cv1_run(g_zt[b], g_zb[b]);
        XTime_GetTime(&t1);
        const double ms = 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
        long bad = 0;
        for (int b = 0; b < CV1_IMAGES; b++)
            for (long q = 0; q < 16; q++)
                for (long i = 0; i < 21 * 384; i++) {
                    bad += g_zt[b][q * 21 * 384 + i] != cv1_ref[q * 42 * 384 + i];
                    bad += g_zb[b][q * 21 * 384 + i] != cv1_ref[q * 42 * 384 + 21 * 384 + i];
                }
        printf("[cv1] pass %d: %d images (2 launches each) in %.3f ms = %.1f us per image, %ld bad bytes\n", pass,
               CV1_IMAGES, ms, 1000.0 * ms / CV1_IMAGES, bad);
        fail += bad;
        if (ms < best)
            best = ms;
        for (int b = 0; b < CV1_IMAGES; b++) {
            memset(g_zt[b], 0x55, CV1_HALF);
            memset(g_zb[b], 0x55, CV1_HALF);
        }
    }
    printf("PERF SUMMARY cv1 layer 59: %.1f us per image\n", 1000.0 * best / CV1_IMAGES);
    printf("GOLDEN %s: cv1 layer 59, %d images x %d passes, %d bytes per image\n", fail ? "FAIL" : "PASS", CV1_IMAGES,
           CV1_PASSES, 16 * 42 * 384);
    return fail ? 1 : 0;
}
