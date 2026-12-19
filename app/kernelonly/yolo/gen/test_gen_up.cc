/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Standalone check of the generated YOLO engine upsample kernel (ye_gen_up.cc
 * and other shapes by --define): the same kernel and geometry, random tensors in the engine's
 * layout, every output pixel compared, per-image time.
 *   source script/aiehlc.sh --aie-version 5 --runtime-source-file app/kernelonly/yolo/gen/test_gen_up.cc
 * (the default is layer 57, 512 x 20 x 20 -> 40 x 40; layer 67, 512 x 40 x 40 -> 80 x 80:
 *  --define YG_H=40 --define YG_IP=48 --define YG_OP=88 --define YG_LP=1 --define YG_SR=2)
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
#define YG_CB 64
// Defaults: layer 57. The port shapes are read from the source text: plain #ifndef defaults, no #if chain and no
// comment on the #ifndef lines.
#ifndef YG_H
#define YG_H 20
#endif
#ifndef YG_IP
#define YG_IP 24
#endif
#ifndef YG_OP
#define YG_OP 48
#endif
#ifndef YG_LP
#define YG_LP 4
#endif
#ifndef YG_SR
#define YG_SR 21
#endif
#ifndef YG_COL0
#define YG_COL0 7
#endif
#define YG_IR (YG_H + 2)
#define YG_IB (YG_IP * 8)
#define YG_OR (2 * YG_H + 2)
#define YG_OB (YG_OP * 8)
#define YG_PPC (YG_CB / 16)
#define OPTS_ROW {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 2}
#ifndef YT_B
#define YT_B 20
#endif

#include "ye_gen_up_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
#define YT_IN ((long)YG_CB * YG_IR * YG_IB)
#define YT_OUT ((long)YG_CB * YG_OR * YG_OB)
static int8_t *g_x[YT_B], *g_z[YT_B];

static void yt_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({YG_COL0, YG_COL0 + 3, 0, 6}, 4, 4);
    layer_up<<<mesh>>>(x, z);
}

int main() {
    for (int b = 0; b < YT_B; b++) {
        g_x[b] = (int8_t *)__Runtime_alloc_uncached(YT_IN);
        g_z[b] = (int8_t *)__Runtime_alloc_uncached(YT_OUT);
        uint32_t s = 77u + 13u * (uint32_t)b;
        for (long i = 0; i < YT_IN; i++)
            s = s * 1664525u + 1013904223u, g_x[b][i] = (int8_t)(s >> 24);
        memset(g_z[b], 0x55, (size_t)YT_OUT);
    }
    yt_run(g_x[0], g_z[0]); // loads the kernel and the plan
    long fail = 0;
    double ms = 0;
    for (int pass = 0; pass < 4; pass++) {
        XTime t0, t1;
        XTime_GetTime(&t0);
        for (int b = 0; b < YT_B; b++)
            yt_run(g_x[b], g_z[b]);
        XTime_GetTime(&t1);
        ms = 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
        long bad = 0;
        for (int b = 0; b < YT_B; b++)
            for (long cb = 0; cb < YG_CB; cb++)
                for (long r = 0; r < YG_OR; r++)
                    for (long p = 0; p < 2 * YG_H + 2; p++)
                        bad += memcmp(g_z[b] + (cb * YG_OR + r) * YG_OB + p * 8,
                                      g_x[b] + (cb * YG_IR + (r + 1) / 2) * YG_IB + ((p + 1) / 2) * 8, 8) != 0;
        printf("[gen_up] H %d pass %d: %d images in %.3f ms = %.1f us per image, %ld bad pixels\n", YG_H, pass,
               YT_B, ms, 1000.0 * ms / YT_B, bad);
        fail += bad;
        for (int b = 0; b < YT_B; b++)
            memset(g_z[b], 0x55, (size_t)YT_OUT);
    }
    printf("PERF SUMMARY gen_up H %d: %.1f us per image\n", YG_H, 1000.0 * ms / YT_B);
    printf("GOLDEN %s: gen_up H %d\n", fail ? "FAIL" : "PASS", YG_H);
    return fail ? 1 : 0;
}
