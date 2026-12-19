/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Group test of the YOLO engine max-pool layers 44 / 45 / 46 (plg_kernel.cc): PLG_N = 20 distinct
 * images per launch group (__Runtime_plan_group_stride: images back to back; __Runtime_plan_out_group:
 * one group output buffer). Window k = PLG_K (5, 9 or 13; default 5 = layer 44).
 *
 * Image i = the layer-44 input (plg_data.h, engine layout [32][22][24][8]) with its interior rolled by
 * (5 i, 7 i, 11 i) over (channel block, row, pixel) mod (32, 20, 20); image 0 is the base itself.
 * Golden: every interior byte of every image against a clipped-window reference computed here, and the
 * crc32 of each image's interior against the numpy value in plg_data.h (plg_gen_data.py).
 *   source script/aiehlc.sh --aie-version 5 --runtime-source-file app/kernelonly/yolo/gen/plg_test.cc
 *   (--define PLG_K=9 / 13 for layers 45 / 46)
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
#ifndef PLG_K
#define PLG_K 5
#endif
#define YP_HALF (PLG_K / 2)
#define YP_CB 32 // channel blocks (C / 8)
#define YP_H 20  // rows = pixels per row (without the border)
#define YP_IP 24 // row pitch, pixels
#define YP_IR (YP_H + 2)
#define YP_IB (YP_IP * 8)
#define YP_PL (YP_IR * YP_IB) // bytes per plane
#define YP_PPC (YP_CB / 16)   // planes per core
#ifndef YP_COL0
#define YP_COL0 7
#endif
#ifndef PLG_DEPTH
#define PLG_DEPTH 3 // input depth 3 on the staged input (28.1 us vs 38.8 us at depth 2)
#endif
#ifndef PLG_RING
#define PLG_RING 2
#endif
#ifndef PLG_PROBE
#define PLG_PROBE 0
#endif
#define OPTS_ROW {.depth = PLG_DEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = PLG_RING}

#include "plg_kernel.cc"
#include "plg_data.h"

#define PLG_N 20
#define PLG_IMG ((long)YP_CB * YP_PL) // one image, input and output: 135168 B
#define PLG_INT (YP_CB * YP_H * YP_H * 8) // interior bytes of one image: 102400

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_group_stride(int n, void *base, size_t image);
void __Runtime_plan_out_group(void *base, size_t bytes);

static int8_t *g_xg, *g_yg, *g_y1, *g_yd;
#ifndef PLG_AREA
#define PLG_AREA (PLG_IMG / 16) // one core's output (2 planes) per launch: the BD area found on the board
#endif
static unsigned char g_int[PLG_INT];
static const int plg_kidx = PLG_K == 5 ? 0 : PLG_K == 9 ? 1 : 2;

static void plg_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({YP_COL0, YP_COL0 + 3, 0, 6}, 4, 4);
    layer_plg<<<mesh>>>(x, z);
}

/* image i: the base with its interior rolled by (5 i, 7 i, 11 i) mod (32, 20, 20); the border is the base's */
static void plg_make_image(int i, int8_t *dst) {
    const int dcb = (5 * i) % YP_CB, dy = (7 * i) % YP_H, dx = (11 * i) % YP_H;
    memcpy(dst, plg_x0, PLG_IMG);
    for (int cb = 0; cb < YP_CB; cb++)
        for (int y = 0; y < YP_H; y++)
            for (int x = 0; x < YP_H; x++) {
                const int sc = (cb + dcb) % YP_CB, sy = (y + dy) % YP_H, sx = (x + dx) % YP_H;
                memcpy(dst + cb * YP_PL + ((y + 1) * YP_IP + x + 1) * 8,
                       plg_x0 + sc * YP_PL + ((sy + 1) * YP_IP + sx + 1) * 8, 8);
            }
}

/* the interior of an engine-layout image (plane-major, rows, pixels, channels) into g_int */
static void plg_interior(const int8_t *img) {
    long o = 0;
    for (int cb = 0; cb < YP_CB; cb++)
        for (int y = 0; y < YP_H; y++)
            for (int x = 0; x < YP_H; x++) {
                memcpy(g_int + o, img + cb * YP_PL + ((y + 1) * YP_IP + x + 1) * 8, 8);
                o += 8;
            }
}

static unsigned int plg_crc32(const unsigned char *p, long n) {
    unsigned int c = 0xFFFFFFFFu;
    for (long i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? (c >> 1) ^ 0xEDB88320u : c >> 1;
    }
    return ~c;
}

static int plg_prints = 0;
/* image i: golden of the output plane image yimg (engine layout) against the clipped-window max of its input */
static long plg_bad(int i, const int8_t *yimg) {
    const int8_t *xin = g_xg + (long)i * PLG_IMG;
    const int h = YP_HALF;
    long bad = 0, first = -1;
    for (long cb = 0; cb < YP_CB; cb++) {
        const int8_t *xp = xin + cb * YP_PL;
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
                    const int got = yimg[cb * YP_PL + ((y + 1) * YP_IP + px + 1) * 8 + c];
                    if (got != (int8_t)m) {
                        if (first < 0)
                            first = cb * 100000 + y * 1000 + px * 8 + c;
                        bad++;
                    }
                }
    }
    /* the crc of the interior in (cb, y, x, c) order against the numpy value */
    plg_interior(yimg);
    const unsigned int crc = plg_crc32(g_int, PLG_INT);
    if (crc != plg_crc[plg_kidx][i]) {
        bad++;
        if (plg_prints < 16)
            printf("[plg] image %d crc %08x != numpy %08x\n", i, crc, plg_crc[plg_kidx][i]);
    }
    if (bad && plg_prints < 16) {
        plg_prints++;
        printf("[plg] image %d: %ld bad values, first at cb %ld y %ld px/ch %ld\n", i, bad, first / 100000,
               (first / 1000) % 100, first % 1000);
    }
    return bad;
}

int main() {
    g_xg = (int8_t *)__Runtime_alloc_uncached((size_t)PLG_N * PLG_IMG);
    g_yg = (int8_t *)__Runtime_alloc_uncached((size_t)PLG_N * PLG_IMG);
    g_y1 = (int8_t *)__Runtime_alloc_uncached((size_t)PLG_IMG);
    g_yd = (int8_t *)malloc((size_t)PLG_N * PLG_IMG);
    for (int i = 0; i < PLG_N; i++)
        plg_make_image(i, g_xg + (long)i * PLG_IMG);
    __Runtime_plan_out_group(g_yg, (size_t)PLG_IMG);
    plg_run(g_xg, g_y1); /* the first launch is a plain one: it loads the kernel and the plan */
    {   /* plain launches, one image each (no group): the kernel and the data alone */
        long pbad = 0;
        for (int i = 0; i < 2; i++) {
            memset(g_y1, 0x55, (size_t)PLG_IMG);
            plg_run(g_xg + (long)i * PLG_IMG, g_y1);
            pbad += plg_bad(i, g_y1);
        }
        printf("[plg] plain launches (images 0, 1): %ld bad values\n", pbad);
        memset(g_yd, 0, (size_t)PLG_IMG);
        memcpy(g_yd, g_y1, (size_t)PLG_IMG); /* plain output of image 0 (checked above) */
    }

    long fail = 0;
    double gsum = 0;
    for (int pass = 0; pass < 3; pass++) {
        memset(g_yg, 0x55, (size_t)PLG_N * PLG_IMG);
        XTime t0, t1;
        XTime_GetTime(&t0);
        __Runtime_plan_group_stride(PLG_N, g_xg, (size_t)PLG_IMG);
        plg_run(g_xg, g_yg);
        XTime_GetTime(&t1);
        __Runtime_plan_group_stride(0, 0, 0);
        const double us = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / PLG_N;
        long bad = 0;
        for (long i = 0; i < PLG_N; i++) /* plain byte p of image i: the group buffer's BD-area layout */
            for (long p = 0; p < PLG_IMG; p++)
                g_yd[i * PLG_IMG + p] = g_yg[(p / PLG_AREA) * PLG_AREA * PLG_N + i * PLG_AREA + p % PLG_AREA];
        for (int i = 0; i < PLG_N; i++)
            bad += plg_bad(i, g_yd + (long)i * PLG_IMG);
        printf("[plg] k=%d N=%d pass %d: %.2f us per image, %ld bad values\n", PLG_K, PLG_N, pass, us, bad);
        fail += bad;
        if (pass >= 1)
            gsum += us;
    }
    printf("PERF SUMMARY plg layer %d N=%d: %.2f us per image\n", PLG_K == 5 ? 44 : PLG_K == 9 ? 45 : 46, PLG_N,
           gsum / 2);
    printf("GOLDEN %s: plg layer %d (k=%d), %d images\n", fail ? "FAIL" : "PASS",
           PLG_K == 5 ? 44 : PLG_K == 9 ? 45 : 46, PLG_K, PLG_N);
    return fail ? 1 : 0;
}
