/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Standalone check of the generated YOLO engine SPPF pool kernel
 * (ye_gen_pool_kernel.cc): random tensors in the engine's layout, every output
 * pixel compared with a clipped-window reference, per-image time (window 5; --define
 * YP_HALF=4 / 6 for 9 / 13).
 *   source script/aiehlc.sh --aie-version 5 --runtime-source-file app/kernelonly/yolo/gen/test_gen_pool.cc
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
#define YP_CB 32 // channel blocks (C / 8)
#define YP_H 20  // rows = pixels per row (without the border)
#define YP_IP 24 // row pitch, pixels
#ifndef YP_HALF
#define YP_HALF 2
#endif
#define YP_IR (YP_H + 2)
#define YP_IB (YP_IP * 8)
#define YP_PL (YP_IR * YP_IB) // bytes per plane
#define YP_PPC (YP_CB / 16)   // planes per core
#ifndef YP_COL0
#define YP_COL0 7
#endif
#define OPTS_ROW {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 2}
#ifndef YT_B
#define YT_B 20
#endif

#include "ye_gen_pool_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
#define YT_IN ((long)YP_CB * YP_PL)
#define YT_OUT ((long)YP_CB * YP_PL)
static int8_t *g_x[YT_B], *g_z[YT_B];

static void yt_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({YP_COL0, YP_COL0 + 3, 0, 6}, 4, 4);
    layer_pool<<<mesh>>>(x, z);
}

static long yt_bad(int b) {
    long bad = 0;
    const int h = YP_HALF;
    for (long cb = 0; cb < YP_CB; cb++) {
        const int8_t *xp = g_x[b] + cb * YP_PL, *zp = g_z[b] + cb * YP_PL;
        for (int y = 0; y < YP_H; y++)
            for (int px = 0; px < YP_H; px++)
                for (int c = 0; c < 8; c++) {
                    int m = -128;
                    for (int yy = y - h; yy <= y + h; yy++)
                        for (int xx = px - h; xx <= px + h; xx++)
                            if (yy >= 0 && yy < YP_H && xx >= 0 && xx < YP_H) {
                                const int v = xp[((yy + 1) * YP_IP + xx + 1) * 8 + c];
                                m = v > m ? v : m;
                            }
                    bad += zp[((y + 1) * YP_IP + px + 1) * 8 + c] != (int8_t)m;
                }
        for (int r = 0; r < YP_IR; r++) // the border and the row padding: the input plane's
            for (int px = 0; px < YP_IP; px++)
                if (r == 0 || r == YP_IR - 1 || px == 0 || px > YP_H)
                    bad += memcmp(zp + (r * YP_IP + px) * 8, xp + (r * YP_IP + px) * 8, 8) != 0;
    }
    return bad;
}

int main() {
    for (int b = 0; b < YT_B; b++) {
        g_x[b] = (int8_t *)__Runtime_alloc_uncached(YT_IN);
        g_z[b] = (int8_t *)__Runtime_alloc_uncached(YT_OUT);
        uint32_t s = 91u + 17u * (uint32_t)b;
        for (long i = 0; i < YT_IN; i++)
            s = s * 1664525u + 1013904223u, g_x[b][i] = (int8_t)(s >> 24);
        memset(g_z[b], 0x55, (size_t)YT_OUT);
    }
    yt_run(g_x[0], g_z[0]); // loads the kernel and the plan
    long fail = 0;
    double ms = 0;
    for (int pass = 0; pass < 3; pass++) {
        XTime t0, t1;
        XTime_GetTime(&t0);
        for (int b = 0; b < YT_B; b++)
            yt_run(g_x[b], g_z[b]);
        XTime_GetTime(&t1);
        ms = 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
        long bad = 0;
        for (int b = 0; b < YT_B; b++)
            bad += yt_bad(b);
        printf("[gen_pool] pass %d: %d images in %.3f ms = %.1f us per image, %ld bad values\n", pass, YT_B, ms,
               1000.0 * ms / YT_B, bad);
        fail += bad;
        for (int b = 0; b < YT_B; b++)
            memset(g_z[b], 0x55, (size_t)YT_OUT);
    }
    printf("PERF SUMMARY gen_pool window %d: %.1f us per image\n", 2 * YP_HALF + 1, 1000.0 * ms / YT_B);
    printf("GOLDEN %s: gen_pool\n", fail ? "FAIL" : "PASS");
    return fail ? 1 : 0;
}
