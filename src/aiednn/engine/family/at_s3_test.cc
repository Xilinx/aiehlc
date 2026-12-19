/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * YOLO engine layer 51 (attention, at_s3_kernel.cc) in place on P8 batch buffers, S2_N images per host launch.
 *   P   = input buffer of the image (layer 50's output, 64 planes, 4224 B each), image stride S2_SI
 *   Z   = output buffer of the image (layer 51's output, 32 planes), image stride S2_SO
 * The data (at_data.h: at_in [512][20][20], at_out [256][20][20], natural order) is converted to the P8 layout here.
 * Image i is the base image with its 20 interior rows rotated by 3 i (the attention is token-permutation
 * equivariant, so its output rotates the same way). Checked every pass: every byte of Z (interiors against the
 * expected outputs, borders and guard unchanged) and every byte of P unchanged.
 ******************************************************************************/
#include "unistd.h"
#include "xil_cache.h"
#include "xiltimer.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#ifdef AT_PHASE
#pragma aie_debug_level(AIE_KERNEL_CONFIG_TRACE)
#endif
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel
#ifndef S2_COL0
#define S2_COL0 7
#endif
#ifndef S2_N
#define S2_N 20
#endif
#define S2_PASSES 4

#include "at_data.h" /* at_in [512][20][20], at_out [256][20][20] (natural order, image 0) */
#include "at_s3_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
void __Runtime_plan_out_group(void *base, size_t bytes); /* the output range that paces the re-based group chunks */

#define S2_PL 4224                          /* one plane: 22 rows x 24 px x 8 ch */
#define S2_BI (64 * S2_PL)                  /* input buffer of one image: 512 channels */
#define S2_BO (32 * S2_PL)                  /* output buffer of one image: 256 channels */
#define S2_SI ((S2_BI + 2 * 16384 + 63) & ~63L)
#define S2_SO ((S2_BO + 2 * 16384 + 63) & ~63L)

static void s2_run(int8_t *P, int8_t *Z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({S2_COL0, S2_COL0 + 3, 0, 6}, 4, 4);
    layer_at<<<mesh>>>(P, P, Z);
}

/* source token of output token (row, col) of an image rolled by s rows */
static int s2_src_row(int r, int s) { return (r - s + 20) % 20; }

/* image i of the input: the interior of every plane, lane = channel % 8; borders 0x5A */
static void s2_image_in(int8_t *dst, int i) {
    const int s = (3 * i) % 20;
    memset(dst, 0x5A, S2_BI);
    for (int ch = 0; ch < 512; ch++)
        for (int r = 0; r < 20; r++)
            for (int c = 0; c < 20; c++)
                dst[(ch / 8) * S2_PL + (r + 1) * 192 + (c + 1) * 8 + ch % 8] =
                    at_in[ch * 400 + s2_src_row(r, s) * 20 + c];
}

/* expected output of image i: interiors of the 32 planes; everything else 0x55 (the poison of the pass) */
static void s2_image_out(int8_t *dst, int i, int poison) {
    const int s = (3 * i) % 20;
    memset(dst, poison, S2_SO); /* the whole image: borders, pitch and guard keep the poison */
    for (int ch = 0; ch < 256; ch++)
        for (int r = 0; r < 20; r++)
            for (int c = 0; c < 20; c++)
                dst[(ch / 8) * S2_PL + (r + 1) * 192 + (c + 1) * 8 + ch % 8] =
                    at_out[ch * 400 + s2_src_row(r, s) * 20 + c];
}

static long s2_cmp(const int8_t *got, const int8_t *want, long n, long stride, long bytes) {
    long bad = 0;
    for (long i = 0; i < n; i++)
        for (long b = 0; b < bytes; b++)
            bad += got[i * stride + b] != want[i * stride + b];
    return bad;
}

int main() {
    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)S2_N * S2_SI);
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)S2_N * S2_SO);
    int8_t *eP = (int8_t *)malloc((size_t)S2_N * S2_SI), *eZ = (int8_t *)malloc((size_t)S2_N * S2_SO);
    if (!P || !Z || !eP || !eZ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    for (int i = 0; i < S2_N; i++) {
        s2_image_in(eP + i * S2_SI, i);
        memset(eP + i * S2_SI + S2_BI, 0x5A, S2_SI - S2_BI);
        s2_image_out(eZ + i * S2_SO, i, 0x55);
    }
    memcpy(P, eP, (size_t)S2_N * S2_SI);
    memset(Z, 0x55, (size_t)S2_N * S2_SO);

    s2_run(P, Z); /* plain launch: image 0 (loads the kernel and the plan) */
    long fail = s2_cmp(Z, eZ, 1, S2_SO, S2_SO); /* eZ: the expected image 0 (poison 0x55) */
    printf("[at3] plain launch, image 0: %ld bad bytes\n", fail);

    if (S2_N > 1) {
        __Runtime_plan_image_buffer(P, (size_t)S2_SI);
        __Runtime_plan_image_buffer(Z, (size_t)S2_SO);
        __Runtime_plan_out_group(Z, (size_t)S2_BO);
    }
    double us = 0;
    for (int pass = 0; pass < S2_PASSES; pass++) {
        memset(Z, 0x55 + pass, (size_t)S2_N * S2_SO);
        XTime t0, t1;
        XTime_GetTime(&t0);
        if (S2_N > 1)
            __Runtime_plan_image_group(S2_N);
        s2_run(P, Z);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / S2_N;
        long zi = 0;
        for (int i = 0; i < S2_N; i++) {
            int8_t *want = (int8_t *)malloc(S2_SO);
            s2_image_out(want, i, 0x55 + pass);
            zi += s2_cmp(Z + i * S2_SO, want, 1, S2_SO, S2_SO);
            free(want);
        }
        const long pi = s2_cmp(P, eP, S2_N, S2_SI, S2_SI);
        printf("[at3] N=%d pass %d: %.1f us/image; bad bytes: Z %ld, P (input unchanged) %ld\n", S2_N, pass, a, zi, pi);
        fail += zi + pi;
        if (pass >= 1)
            us += a;
    }
    if (S2_N > 1) {
        __Runtime_plan_image_group(0);
        __Runtime_plan_out_group(NULL, 0);
        __Runtime_plan_image_buffer(NULL, 0);
    }
    printf("PERF SUMMARY at3 N=%d: %.1f us per image (mean of passes 1-%d)\n", S2_N, us / (S2_PASSES - 1),
           S2_PASSES - 1);
    printf("GOLDEN %s: at3 N=%d, %d passes, every byte of Z / P checked\n", fail ? "FAIL" : "PASS", S2_N, S2_PASSES);
    return fail ? 1 : 0;
}
