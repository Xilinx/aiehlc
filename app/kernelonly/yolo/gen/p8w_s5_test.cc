/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * p8w: YOLO engine layer 43 (model.9.cv1) in place on the engine's P8 batch buffers (p8w_kernel.cc).
 * Input buffer: N images at stride SI, each [64 planes][22][24][8] (zero-point -121 borders). Output buffer: N images
 * at stride SO, each [128 planes][22][24][8] (zero-point -2 borders); planes 0..31 are written by the layer, planes
 * 32..127 are concat partners (pattern, must stay). Image i = the layer's input with its interior rows rotated by 3 i
 * (a 1x1 conv maps row to row), so every image has its own expected output. Every pass: the interiors of planes
 * 0..31 of the output are poisoned, then the N images run as ONE host launch group. Checked every pass: every byte
 * of every image of both buffers (interior against the expected output; borders, pitch padding, partner planes, the
 * gap between images and the input buffer unchanged).
 *   source script/aiehlc.sh --aie-version 5 --runtime-source-file app/kernelonly/yolo/gen/p8w_test.cc
 ******************************************************************************/
#include "unistd.h"
#include "xil_cache.h"
#include "xiltimer.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef S3_STAMP
#define S3_STAMP 0
#endif
#if S3_STAMP
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN | AIE_KERNEL_CONFIG_TRACE)
#else
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#endif
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel
#ifndef P8W_COL0
#define P8W_COL0 7
#endif
#ifndef P8W_N
#define P8W_N 20
#endif
#define P8W_PASSES 4

#include "p8w_data.h"
#include "p8w_s5_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define P8W_PLANE 4224L                  /* 22 rows x 24 px x 8 ch */
#define P8W_IN_B (64 * P8W_PLANE)        /* input buffer: 64 planes */
#define P8W_OUT_B (128 * P8W_PLANE)      /* output buffer: 128 planes */
#define P8W_GUARD 16384L                 /* the engine's per-image guard */
#define P8W_SI ((P8W_IN_B + 2 * P8W_GUARD + 63) & ~63L)
#define P8W_SO ((P8W_OUT_B + 2 * P8W_GUARD + 63) & ~63L)
#define P8W_ZP_IN (-121)
#define P8W_ZP_OUT (-2)
#define P8W_ROT(i, r) (((r) + 3 * (i)) % 20)
#define P8W_ALL_IN (P8W_N * P8W_SI)
#define P8W_ALL_OUT (P8W_N * P8W_SO)

static int8_t *g_w;

static void p8w_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({P8W_COL0, P8W_COL0 + 3, 0, 6}, 4, 4);
#if WS_RESP > 0
    layer_p8w<<<mesh>>>(x, g_w, z);
#else
    layer_p8w<<<mesh>>>(x, g_w, z);
#endif
}

/* one expected input image i: all planes zp, interior rows rotated (the engine's P8 image of the same layer input) */
static void p8w_make_in(int8_t *img, int i) {
    memset(img, P8W_ZP_IN, P8W_IN_B);
    for (long q = 0; q < 64; q++)
        for (long r = 0; r < 20; r++)
            memcpy(img + q * P8W_PLANE + (1 + r) * 192 + 8, p8w_in + q * P8W_PLANE + (1 + P8W_ROT(i, r)) * 192 + 8, 160);
}

/* the expected final state of output image i: borders zp, planes 0..31 interior = expected output rows, partner
   planes 32..127 = pattern, the gap after the image = 0x5A */
static void p8w_make_out(int8_t *img, int i) {
    memset(img, 0x5A, P8W_SO);
    for (long q = 0; q < 128; q++) {
        if (q < 32)
            memset(img + q * P8W_PLANE, P8W_ZP_OUT, P8W_PLANE);
        else
            memset(img + q * P8W_PLANE, (int)(0x33 + q), P8W_PLANE);
    }
    for (long q = 0; q < 32; q++)
        for (long r = 0; r < 20; r++)
            memcpy(img + q * P8W_PLANE + (1 + r) * 192 + 8, p8w_ref + q * P8W_PLANE + (1 + P8W_ROT(i, r)) * 192 + 8, 160);
}

/* interiors of planes 0..31 := v (poison) */
static void p8w_poison(int8_t *img, int v) {
    for (long q = 0; q < 32; q++)
        for (long r = 0; r < 20; r++)
            memset(img + q * P8W_PLANE + (1 + r) * 192 + 8, v, 160);
}

/* differing bytes of n images at stride s, split into interior (rows 1..20, px 1..20 of planes [0, planes)) and other */
static void p8w_cmp(const int8_t *got, const int8_t *want, long s, long n, long planes, long *bad_in, long *bad_out) {
    for (long b = 0; b < n * s; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % s;
        const long rr = o % P8W_PLANE / 192, px = o % 192 / 8;
        const int interior = o < planes * P8W_PLANE && rr >= 1 && rr <= 20 && px >= 1 && px <= 20;
        ++*(interior ? bad_in : bad_out);
    }
}

int main() {
    /* the weights: each group's 8 planes repeated for the 5 rows of the band, arranged once (as wf_test.cc) */
    int8_t *wrep = (int8_t *)malloc((size_t)4 * P8W_WN * 4096);
    memset(wrep, 0, (size_t)4 * P8W_WN * 4096);
    for (int pm = 0; pm < 4; pm++)
        for (int r = 0; r < P8W_WN / 8; r++)
            for (int j = WS_RESP; j < 8; j++) /* streamed planes: block WS_RESP + r * (8 - WS_RESP) + j - WS_RESP */
                memcpy(wrep + ((long)pm * P8W_WN + WS_RESP + r * (8 - WS_RESP) + j - WS_RESP) * 4096, &p8w_w[(pm * 8 + j) * 4096], 4096);
    for (int pm = 0; pm < 4; pm++) /* resident planes: blocks 0 .. WS_RESP-1 */
        for (int j = 0; j < WS_RESP; j++)
            memcpy(wrep + ((long)pm * P8W_WN + j) * 4096, &p8w_w[(pm * 8 + j) * 4096], 4096);
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)4 * P8W_WN * 4096);
    aiehlc_plan_arrange(1, wrep, g_w);

    free(wrep);

    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)P8W_ALL_IN); /* input P8 batch buffer */
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)P8W_ALL_OUT); /* output P8 batch buffer */
    int8_t *eP = (int8_t *)malloc((size_t)P8W_ALL_IN);
    int8_t *eZ = (int8_t *)malloc((size_t)P8W_ALL_OUT);
    if (!P || !Z || !eP || !eZ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    for (int i = 0; i < P8W_N; i++) {
        p8w_make_in(eP + i * P8W_SI, i);
        p8w_make_out(eZ + i * P8W_SO, i);
    }
    /* the gap after each input image: a pattern too */
    for (int i = 0; i < P8W_N; i++)
        memset(eP + i * P8W_SI + P8W_IN_B, 0x5A, P8W_SI - P8W_IN_B);
    memcpy(P, eP, (size_t)P8W_ALL_IN);
    memcpy(Z, eZ, (size_t)P8W_ALL_OUT);
    for (int i = 0; i < P8W_N; i++)
        p8w_poison(Z + i * P8W_SO, 0x55);

    p8w_run(P, Z); // the first launch is a plain one (image 0): it loads the kernel and the plan
    long bi = 0, bo = 0, pi = 0, po = 0;
    p8w_cmp(Z, eZ, P8W_SO, 1, 32, &bi, &bo);
    p8w_cmp(P, eP, P8W_SI, 1, 64, &pi, &po);
    printf("[p8w] plain launch, image 0: output %ld bad interior bytes, %ld bad other bytes; input %ld / %ld\n", bi, bo,
           pi, po);
    long fail = bi + bo + pi + po;

    __Runtime_plan_image_buffer(P, (size_t)P8W_SI);
    __Runtime_plan_image_buffer(Z, (size_t)P8W_SO);
    double us = 0;
    for (int pass = 0; pass < P8W_PASSES; pass++) {
        for (int i = 0; i < P8W_N; i++)
            p8w_poison(Z + i * P8W_SO, 0x55);
        XTime t0, t1;
        XTime_GetTime(&t0);
        __Runtime_plan_image_group(P8W_N);
        p8w_run(P, Z); // layer 43: P -> Z planes 0..31, N images in one launch group
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / P8W_N;
        long oi = 0, oo = 0, ii = 0, io = 0;
        p8w_cmp(Z, eZ, P8W_SO, P8W_N, 32, &oi, &oo);
        p8w_cmp(P, eP, P8W_SI, P8W_N, 64, &ii, &io);
        printf("[p8w] N=%d pass %d: %.1f us/image; bad bytes: output interior %ld, output other %ld, input %ld / %ld\n",
               P8W_N, pass, a, oi, oo, ii, io);
        fail += oi + oo + ii + io;
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY p8w layer 43 N=%d: %.1f us per image (mean of passes 1-%d)\n", P8W_N, us / (P8W_PASSES - 1),
           P8W_PASSES - 1);
    printf("GOLDEN %s: p8w layer 43 N=%d, %d passes, every byte of the input and output P8 buffers checked\n",
           fail ? "FAIL" : "PASS", P8W_N, P8W_PASSES);
    return fail ? 1 : 0;
}
