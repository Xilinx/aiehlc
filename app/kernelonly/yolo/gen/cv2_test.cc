/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Standalone check of the fast kernel of YOLO engine layer 59 (cv2_kernel.cc): the layer's
 * input and expected output (cv2_data.h, written from the reference npz by
 * cv1_gen_data.py --cv2), 20 images per pass, 3 passes, one launch per image. Every output
 * byte of the 40 interior rows is compared with the expected planes; per-image time. The
 * output tensor has no border rows (the kernel's output starts at the tensor origin).
 *   source script/aiehlc.sh --aie-version 5 --runtime-source-file app/kernelonly/yolo/gen/cv2_test.cc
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
#ifndef CV2_COL0
#define CV2_COL0 7
#endif
#define CV2_IMAGES 20
#define CV2_PASSES 3

#include "cv2_data.h"
#include "cv2_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
#if __has_include("aiehlc_plan.h") // aiehlc_plan_arrange(arg, src, dst): the DDR order of stream arg
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define CV2_IN (32 * 42 * 384)
#define CV2_OUT (16 * 40 * 384) /* the 40 interior rows of the 16 planes */
/* output_tile_major: tile (group pm, row r) = 4 planes x 384 B at (pm * 40 + r) * 1536; natural plane q = 4 pm + j */
#define CV2_TILE(q, r) ((((q) / 4) * 40 + (r)) * 1536 + ((q) % 4) * 384)
#define CV2_ZPB ((int8_t)(-115))
// the input and the weights in the plan's DDR order (arranged once: the same for every image); generous sizes
static int8_t *g_x, *g_w, *g_z[CV2_IMAGES];

static void cv2_run(int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({CV2_COL0, CV2_COL0 + 3, 0, 6}, 4, 4);
    layer_cv2<<<mesh>>>(g_x, g_w, z);
}

// the output buffer: the kernel writes every byte of the 40 interior rows; poison it between passes
static void cv2_prefill(int8_t *z) { memset(z, 0x55, CV2_OUT); }

int main() {
    g_x = (int8_t *)__Runtime_alloc_uncached((size_t)CV2_IN * 4);
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)4 * 8192 * 4);
    aiehlc_plan_arrange(0, cv2_x, g_x);
    aiehlc_plan_arrange(1, cv2_w, g_w);
    for (int b = 0; b < CV2_IMAGES; b++) {
        g_z[b] = (int8_t *)__Runtime_alloc_uncached(CV2_OUT);
        cv2_prefill(g_z[b]);
    }
    cv2_run(g_z[0]); // loads the kernel and the plan
    long fail = 0;
    double best = 1e18;
    for (int pass = 0; pass < CV2_PASSES; pass++) {
        XTime t0, t1;
        XTime_GetTime(&t0);
        for (int b = 0; b < CV2_IMAGES; b++)
            cv2_run(g_z[b]);
        XTime_GetTime(&t1);
        const double ms = 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
        long bad = 0;
        for (int b = 0; b < CV2_IMAGES; b++) /* interior rows 1 .. 40 of each plane */
            for (long q = 0; q < 16; q++)
                for (long r = 0; r < 40; r++)
                    for (long i = 0; i < 384; i++)
                        bad += g_z[b][CV2_TILE(q, r) + i] != cv2_ref[q * 42 * 384 + (r + 1) * 384 + i];
        if (pass == 0) { /* diagnostic: image 0, plane 0 and 4, bad bytes per row; first bytes of row 1 */
            for (long q = 0; q < 16; q += 4) {
                printf("[cv2dbg] plane %ld bad/row:", q);
                for (long r = 0; r < 40; r++) {
                    long nb = 0;
                    for (long i = 0; i < 384; i++)
                        nb += g_z[0][CV2_TILE(q, r) + i] != cv2_ref[q * 42 * 384 + (r + 1) * 384 + i];
                    printf(" %ld", nb);
                }
                printf("\n");
            }
            printf("[cv2dbg] plane 0 row 1 got:");
            for (long i = 0; i < 24; i++) printf(" %d", (int)g_z[0][i]);
            for (long q = 0; q < 16; q += 5) /* where does each got block of plane q come from? */
                for (long r = 0; r < 4; r++) {
                    long fq = -1, fr = -1;
                    for (long eq = 0; eq < 16 && fq < 0; eq++)
                        for (long er = 0; er < 40 && fq < 0; er++)
                            if (memcmp(g_z[0] + CV2_TILE(q, r), cv2_ref + eq * 42 * 384 + (er + 1) * 384, 384) == 0)
                                fq = eq, fr = er;
                    printf("[cv2dbg] got plane %ld row %ld == exp plane %ld row %ld\n", q, r, fq, fr);
                }
            printf("\n[cv2dbg] plane 0 row 1 exp:");
            for (long i = 0; i < 24; i++) printf(" %d", (int)cv2_ref[384 + i]);
            printf("\n");
        }
        printf("[cv2] pass %d: %d images (1 launch each) in %.3f ms = %.1f us per image, %ld bad bytes\n", pass,
               CV2_IMAGES, ms, 1000.0 * ms / CV2_IMAGES, bad);
        fail += bad;
        if (ms < best)
            best = ms;
        for (int b = 0; b < CV2_IMAGES; b++)
            cv2_prefill(g_z[b]);
    }
    printf("PERF SUMMARY cv2 layer 59: %.1f us per image\n", 1000.0 * best / CV2_IMAGES);
    printf("GOLDEN %s: cv2 layer 59, %d images x %d passes, %d bytes per image\n", fail ? "FAIL" : "PASS", CV2_IMAGES,
           CV2_PASSES, CV2_OUT);
    return fail ? 1 : 0;
}
