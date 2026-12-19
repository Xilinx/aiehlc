/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * One attention layer of any geometry (at_g_kernel.cc; the geometry literals ATL_* of at_params.h, at_gen_data.py
 * with AT_GEOM=1) in place on P8 batch buffers, on a mesh of ATL_NH x 4 cores: ATG_N images per pass, one plain
 * launch per image (the form of the chain member at_g_test_m.cc: the runtime's image group has no output channel
 * to pace this kernel's re-based broadcast inputs, so a group launch of it does not run).
 *   P   = input buffer of the image (ATL_CBI planes of ATL_PL B: Q, K, V), image stride ATG_SI
 *   Z   = output buffer of the image (ATL_CBO planes), image stride ATG_SO
 * The data (at_data.h: at_in [channels][H][W], at_out, natural order) is converted to the P8 layout here.
 * Image i is the base image with its H interior rows rotated by 3 i (the attention is token-permutation
 * equivariant, so its output rotates the same way; at_gen_data.py checks it). Checked every pass: every byte of Z
 * (interiors against the expected outputs, borders and guard unchanged) and every byte of P unchanged.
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
#ifndef ATG_COL0
#define ATG_COL0 7
#endif
#ifndef ATG_N
#define ATG_N 20
#endif
#define ATG_PASSES 4

#include "at_data.h" /* at_in [channels][H][W], at_out (natural order, image 0) */
#include "at_g_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);

#define ATG_BI (ATL_CBI * (long)ATL_PL) /* input buffer of one image */
#define ATG_BO (ATL_CBO * (long)ATL_PL) /* output buffer of one image */
#define ATG_SI ((ATG_BI + 2 * 16384 + 63) & ~63L)
#define ATG_SO ((ATG_BO + 2 * 16384 + 63) & ~63L)

static void s2_run(int8_t *P, int8_t *Z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({ATG_COL0, ATG_COL0 + 3, 0, 6}, ATL_NH, 4);
    layer_at<<<mesh>>>(P, P, Z);
}

/* source token of output token (row, col) of an image rolled by s rows */
static int s2_src_row(int r, int s) { return (r - s + ATL_H) % ATL_H; }

/* image i of the input: the interior of every plane, lane = channel % 8; borders 0x5A */
static void s2_image_in(int8_t *dst, int i) {
    const int s = (3 * i) % ATL_H;
    memset(dst, 0x5A, ATG_BI);
    for (int ch = 0; ch < ATL_CBI * 8; ch++)
        for (int r = 0; r < ATL_H; r++)
            for (int c = 0; c < ATL_W; c++)
                dst[(ch / 8) * (long)ATL_PL + (r + 1) * ATL_ROW + (c + 1) * 8 + ch % 8] =
                    at_in[ch * ATL_N + s2_src_row(r, s) * ATL_W + c];
}

/* expected output of image i: interiors of the output planes; everything else 0x55 (the poison of the pass) */
static void s2_image_out(int8_t *dst, int i, int poison) {
    const int s = (3 * i) % ATL_H;
    memset(dst, poison, ATG_SO); /* the whole image: borders, pitch and guard keep the poison */
    for (int ch = 0; ch < ATL_CBO * 8; ch++)
        for (int r = 0; r < ATL_H; r++)
            for (int c = 0; c < ATL_W; c++)
                dst[(ch / 8) * (long)ATL_PL + (r + 1) * ATL_ROW + (c + 1) * 8 + ch % 8] =
                    at_out[ch * ATL_N + s2_src_row(r, s) * ATL_W + c];
}

static long s2_cmp(const int8_t *got, const int8_t *want, long n, long stride, long bytes) {
    long bad = 0;
    for (long i = 0; i < n; i++)
        for (long b = 0; b < bytes; b++)
            bad += got[i * stride + b] != want[i * stride + b];
    return bad;
}

int main() {
    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)ATG_N * ATG_SI);
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)ATG_N * ATG_SO);
    int8_t *eP = (int8_t *)malloc((size_t)ATG_N * ATG_SI), *eZ = (int8_t *)malloc((size_t)ATG_N * ATG_SO);
    if (!P || !Z || !eP || !eZ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    for (int i = 0; i < ATG_N; i++) {
        s2_image_in(eP + i * ATG_SI, i);
        memset(eP + i * ATG_SI + ATG_BI, 0x5A, ATG_SI - ATG_BI);
        s2_image_out(eZ + i * ATG_SO, i, 0x55);
    }
    memcpy(P, eP, (size_t)ATG_N * ATG_SI);
    memset(Z, 0x55, (size_t)ATG_N * ATG_SO);

    s2_run(P, Z);                                 /* plain launch: image 0 (loads the kernel and the plan) */
    long fail = s2_cmp(Z, eZ, 1, ATG_SO, ATG_SO); /* eZ: the expected image 0 (poison 0x55) */
    printf("[at3] plain launch, image 0: %ld bad bytes\n", fail);

    double us = 0;
    for (int pass = 0; pass < ATG_PASSES; pass++) {
        memset(Z, 0x55 + pass, (size_t)ATG_N * ATG_SO);
        XTime t0, t1;
        XTime_GetTime(&t0);
        for (int i = 0; i < ATG_N; i++)
            s2_run(P + (long)i * ATG_SI, Z + (long)i * ATG_SO);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / ATG_N;
        long zi = 0;
        for (int i = 0; i < ATG_N; i++) {
            int8_t *want = (int8_t *)malloc(ATG_SO);
            s2_image_out(want, i, 0x55 + pass);
            zi += s2_cmp(Z + i * ATG_SO, want, 1, ATG_SO, ATG_SO);
            free(want);
        }
        const long pi = s2_cmp(P, eP, ATG_N, ATG_SI, ATG_SI);
        printf("[at3] N=%d pass %d: %.1f us/image; bad bytes: Z %ld, P (input unchanged) %ld\n", ATG_N, pass, a, zi,
               pi);
        fail += zi + pi;
        if (pass >= 1)
            us += a;
    }
    printf("PERF SUMMARY at_g layer %d N=%d: %.1f us per image (mean of passes 1-%d)\n", AT_LAYER, ATG_N,
           us / (ATG_PASSES - 1), ATG_PASSES - 1);
    printf("GOLDEN %s: at_g layer %d N=%d, %d passes, every byte of Z / P checked\n", fail ? "FAIL" : "PASS", AT_LAYER,
           ATG_N, ATG_PASSES);
    return fail ? 1 : 0;
}
