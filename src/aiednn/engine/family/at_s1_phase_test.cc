/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * at: YOLO engine layer 51 (at78, attention 512 -> 256 channels over 20 x 20 tokens) on the kernel-only
 * kernel at_kernel.cc. 20 images per pass, 3 passes. Image i is the layer input rolled by s = 3 i mod 20 rows
 * (np.roll along the rows); its expected output is the stored output rolled by the same s (at_gen_data.py
 * checks that the numpy steps give exactly this for every image). Every output byte of every image is compared.
 *   N = 1: one launch per image (plain), 3 passes.
 *   N = GRP_N: one launch group of GRP_N images per call (__Runtime_plan_group_stride), 3 passes. The group's
 *   input is one buffer of [kv of image i | q of image i] per image, back to back (one stride for both streams).
 * The output is tile-major: tile t = 4 pm + pn at t * 6400 B, inside a tile [block 8][token 100][lane 8].
 *   source script/aiehlc.sh --aie-version 5 --runtime-source-file app/kernelonly/yolo/gen/at_test.cc
 ******************************************************************************/
#include "unistd.h"
#include "xil_cache.h"
#include "xiltimer.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma aie_debug_level(AIE_KERNEL_CONFIG_TRACE)
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel
#ifndef AT_COL0
#define AT_COL0 7
#endif
#ifndef GRP_N
#define GRP_N 10
#endif
#define AT_IMG 20
#define AT_PASSES 3
#define AT_KV (4L * 38400)     /* per image: 4 heads x [V 0..7 | K^T 0, 1 | K^T 2, 3] (kv port, 6 x 6400 B) */
#define AT_Q (16L * 3200)      /* per image: 16 cores x the Q slice (q port) */
#define AT_IN (AT_KV + AT_Q)   /* per image in the input buffer: kv then q */
#define AT_IMGOUT (16L * 6400) /* per image: 16 output tiles, tile-major */

#include "at_data.h" /* at_in [512][20][20], at_out [256][20][20] (the stored image) */
#include "at_s1_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_group_stride(int n, void *base, size_t image);
void __Runtime_plan_out_group(void *base, size_t bytes);
#if __has_include("aiehlc_plan.h") // aiehlc_plan_arrange(arg, src, dst): the DDR order the plan's shim transfers read stream arg
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

static void at_run(int8_t *kv, int8_t *q, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({AT_COL0, AT_COL0 + 3, 0, 6}, 4, 4);
    layer_at<<<mesh>>>(kv, q, z);
}

/* source token n = row * 20 + px of image i (rolled by s rows) */
static int src_tok(long n, int s) { return (int)((((n / 20) - s + 20) % 20) * 20 + n % 20); }

/* the natural kv and q tensors of image i (rolled by s = 3 i mod 20 rows) */
static void at_fill(int i, int8_t *kv, int8_t *q) {
    const int s = (3 * i) % 20;
    for (int hh = 0; hh < 4; hh++) {
        int8_t *dst = kv + hh * 38400;
        for (int b = 0; b < 8; b++) /* V blocks [400][8]: channel block 32 + 8 hh + b */
            for (int n = 0; n < 400; n++)
                for (int l = 0; l < 8; l++)
                    dst[b * 3200 + n * 8 + l] = at_in[((32 + 8 * hh + b) * 8 + l) * 400 + src_tok(n, s)];
        for (int b = 0; b < 4; b++) /* K^T of K block 16 + 4 hh + b: [jb 50][c 8][j 8], B[c][j] = K[8 jb + j][8 b + c] */
            for (int jb = 0; jb < 50; jb++)
                for (int c = 0; c < 8; c++)
                    for (int j = 0; j < 8; j++)
                        dst[25600 + b * 3200 + jb * 64 + c * 8 + j] =
                            at_in[((16 + 4 * hh + b) * 8 + c) * 400 + src_tok(8 * jb + j, s)];
    }
    for (int t = 0; t < 16; t++) {
        const int hh = t / 4, r = t % 4;
        int8_t *tq = q + t * 3200;
        for (int b = 0; b < 4; b++) /* Q blocks: [100][8] of query share r */
            for (int tl = 0; tl < 100; tl++)
                for (int l = 0; l < 8; l++)
                    tq[b * 800 + tl * 8 + l] = at_in[((4 * hh + b) * 8 + l) * 400 + src_tok(100 * r + tl, s)];
    }
}

/* bad bytes of image gi (rolled by 3 gi) in output byte k of its tile-major layout; got(k) gives the byte */
static long at_check_with(int gi, const int8_t *zb, long stride_tile, long base_img) {
    const int s = (3 * gi) % 20;
    long bad = 0;
    for (int t = 0; t < 16; t++)
        for (int vb = 0; vb < 8; vb++)
            for (int tl = 0; tl < 100; tl++)
                for (int l = 0; l < 8; l++) {
                    const int ch = (t / 4) * 64 + vb * 8 + l;
                    const int8_t want = at_out[ch * 400 + src_tok(100 * (t % 4) + tl, s)];
                    const long off = t * stride_tile + base_img + vb * 800 + tl * 8 + l;
                    bad += zb[off] != want;
                }
    return bad;
}

int main() {
    int8_t *xg = (int8_t *)__Runtime_alloc_uncached((size_t)AT_IMG * AT_IN); /* [kv | q] of each image */
    int8_t *z = (int8_t *)__Runtime_alloc_uncached((size_t)AT_IMG * AT_IMGOUT);
    int8_t *yg = (int8_t *)__Runtime_alloc_uncached((size_t)GRP_N * AT_IMGOUT); /* the group's output buffer */
    int8_t *kvn = (int8_t *)malloc((size_t)AT_KV), *qn = (int8_t *)malloc((size_t)AT_Q);
    /* the natural tensors of each image, then the DDR order the plan reads them in (arg 0 = kv, arg 1 = q) */
    for (int i = 0; i < AT_IMG; i++) {
        at_fill(i, kvn, qn);
        aiehlc_plan_arrange(0, kvn, xg + (long)i * AT_IN);
        aiehlc_plan_arrange(1, qn, xg + (long)i * AT_IN + AT_KV);
    }
    free(kvn);
    free(qn);

    at_run(xg, xg + AT_KV, z); /* the first launch loads the kernel and the plan; it must be a plain launch */

    long fail = 0;
    double sum = 0;
    for (int pass = 0; pass < AT_PASSES; pass++) {
        long bad = 0;
        double us_sum = 0;
        for (int i = 0; i < AT_IMG; i++) {
            int8_t *zi = z + (long)i * AT_IMGOUT;
            memset(zi, 0x55, (size_t)AT_IMGOUT);
            XTime t0, t1;
            XTime_GetTime(&t0);
            at_run(xg + (long)i * AT_IN, xg + (long)i * AT_IN + AT_KV, zi);
            XTime_GetTime(&t1);
            us_sum += 1000.0 * 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
            const long b = at_check_with(i, zi, 6400, 0);
            if (b)
                printf("[at] N=1 pass %d image %d: %ld bad bytes\n", pass, i, b);
            bad += b;
        }
        printf("[at] N=1 pass %d: %.1f us per image, %ld bad bytes\n", pass, us_sum / AT_IMG, bad);
        fail += bad;
        if (pass >= 1)
            sum += us_sum / AT_IMG;
    }
    printf("PERF SUMMARY at layer 51: %.1f us per image (N=1, mean of passes 1-%d)\n", sum / (AT_PASSES - 1),
           AT_PASSES - 1);

    /* N = GRP_N: the launch group. Group g covers images g GRP_N .. g GRP_N + GRP_N - 1; launch i of a group writes
       tile t of its image at t * 6400 * n + i * 6400 of the group buffer (__Runtime_plan_out_group). */
    long gfail = 0;
    double gsum = 0;
    __Runtime_plan_out_group(yg, (size_t)AT_IMGOUT);
    for (int pass = 0; pass < AT_PASSES; pass++) {
        long bad = 0;
        double ms = 0;
        for (int g = 0; g < AT_IMG / GRP_N; g++) {
            int8_t *x = xg + (long)g * GRP_N * AT_IN;
            memset(yg, 0x55, (size_t)GRP_N * AT_IMGOUT);
            XTime t0, t1;
            XTime_GetTime(&t0);
            __Runtime_plan_group_stride(GRP_N, x, (size_t)AT_IN);
            at_run(x, x + AT_KV, yg);
            __Runtime_plan_group_stride(0, 0, 0);
            XTime_GetTime(&t1);
            ms += 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
            for (int i = 0; i < GRP_N; i++) {
                const long b = at_check_with(g * GRP_N + i, yg, (long)GRP_N * 6400, (long)i * 6400);
                if (b)
                    printf("[at] N=%d pass %d group %d image %d: %ld bad bytes\n", GRP_N, pass, g, i, b);
                bad += b;
            }
        }
        const double us = 1000.0 * ms / AT_IMG;
        printf("[at] N=%d pass %d: %.1f us per image, %ld bad bytes\n", GRP_N, pass, us, bad);
        gfail += bad;
        if (pass >= 1)
            gsum += us;
    }
    printf("PERF SUMMARY at layer 51 N=%d: %.1f us per image (mean of passes 1-%d)\n", GRP_N,
           gsum / (AT_PASSES - 1), AT_PASSES - 1);
    fail += gfail;
    printf("GOLDEN %s: at layer 51, %d images x %d passes (N=1 and N=%d), %ld bytes per image\n",
           fail ? "FAIL" : "PASS", AT_IMG, AT_PASSES, GRP_N, (long)AT_IMGOUT);
    return fail ? 1 : 0;
}
