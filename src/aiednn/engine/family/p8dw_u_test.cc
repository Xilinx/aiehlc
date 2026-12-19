/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * yolo26m layer 99 (depthwise 3 x 3, 256 ch, 80 x 80) in place on the engine's own P8 batch buffers, 20 images per
 * host launch (p8dw_kernel.cc). Buffers with the engine's geometry and image stride ((bytes + 2 GUARD + 63) & ~63):
 *   X = buffer 57 (c121: 32 planes [82][88][8], 1,847,296 B, stride 1,880,064 B, zero point -114)
 *   Z = buffer 77 (c162: same geometry, zero point -120), interiors written by the layer
 * Image i = distinct input DWG_K(i) of dwg_data.h (dwg_gen_data.py: 4 inputs of layer 99 with their reference
 * outputs, channel-block order = the P8 plane order). Each core stores 8 blocks per image (DWG_RPS = 10 rows),
 * so the output shim BDs iterate over the blocks and the image group re-bases them per image.
 * Checked every pass: every byte of every image of X and Z (Z's interiors against the reference, borders / pitch
 * padding / the guard between images unchanged); Z's interiors poisoned before each pass.
 * DW_ADD=1 (the kernel's fused residual add, layers 52 / 98): A = the addend's P8 batch buffer (the geometry of Z,
 * image i = dwg_as[DWG_K(i)]), read in place by the kernel and checked unchanged; the golden is the layer output
 * after the add (dw_layer_gen_data.py with DW_ADD=1).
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
#ifdef S1_STAMP
#pragma aie_debug_level(AIE_KERNEL_CONFIG_TRACE)
#endif
#ifndef DW1_COL0
#define DW1_COL0 7
#endif
#ifndef P8D_N
#define P8D_N 20
#endif
#define P8D_PASSES 4
#define DWG_DISTINCT 4

#include "dwg_data.h" /* dwg_xs [4 * 1847296] (as dw1_x [1312][1408]), dwg_ref [4 * 1638400] ([1280][1280]) */
#include "p8dw_u_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);

#ifndef DW_ZP_OUT /* buffer zero point of Z (layer 99: -120; dwg_params.h of a layer may define it) */
#define DW_ZP_OUT (-120)
#endif
#define P8D_PL (DW1_NR * DW1_ROW) /* one plane: (H + 2) rows x WPX px x 8 ch (layer 99: 82 x 88 x 8) */
#define P8D_B (DW_CB * P8D_PL)
#define P8D_S ((P8D_B + 2 * 16384 + 63) & ~63L)
#define P8D_IN (DW_CB * DW1_NR * DW1_ROW)  /* one packed input image (layer 99: 16 x 82 x 1408) */
#define P8D_OUT (DW_CB * DW_H * DW1_OBLK)  /* one packed golden image (layer 99: 16 x 80 x 1280) */
#define DWG_K(i) (((i) + (i) / 4) % DWG_DISTINCT)

#if DW_ADD
#if !defined(DW_D_ADD)
#error "DW_ADD=1 needs the data of dw_layer_gen_data.py with DW_ADD=1 (dwg_as, DW_AV ...)"
#endif
#if DW_NOACT && !DW_D_NOACT
#error "DW_NOACT=1 but the layer has an activation"
#endif
#endif
static void p8d_run(int8_t *x, int8_t *z, int8_t *a) {
    (void)a;
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({DW1_COL0, DW1_COL0 + 3, 0, 6}, 4, 4);
#if DW_ADD
    layer_p8dw<<<mesh>>>(x, a, z);
#else
    layer_p8dw<<<mesh>>>(x, z);
#endif
}

/* X: image k's 32 planes (padded rows R of plane p = dwg_xs row (p / 2) * 82 + R, half p % 2); expected Z */
static void p8d_fill(int8_t *X, int8_t *eZ) {
    for (int i = 0; i < P8D_N; i++) {
        const int8_t *xs = dwg_xs + DWG_K(i) * P8D_IN, *ref = dwg_ref + DWG_K(i) * P8D_OUT;
        int8_t *x = X + i * P8D_S, *z = eZ + i * P8D_S;
        memset(x + P8D_B, 0x5A, P8D_S - P8D_B);
        memset(z, DW_ZP_OUT, P8D_B), memset(z + P8D_B, 0x5A, P8D_S - P8D_B);
        for (long p = 0; p < DW_CB; p++) {
            for (long R = 0; R < DW1_NR; R++)
                memcpy(x + p * P8D_PL + R * DW1_ROW, xs + ((p / 2) * DW1_NR + R) * 2 * DW1_ROW + (p % 2) * DW1_ROW, DW1_ROW);
            for (long r = 0; r < DW_H; r++)
                memcpy(z + p * P8D_PL + (r + 1) * DW1_ROW + 8, ref + ((p / 2) * DW_H + r) * 2 * DW1_OBLK + (p % 2) * DW1_OBLK, DW1_OBLK);
        }
    }
}

static void p8d_poison(int8_t *Z, int v) {
    for (int i = 0; i < P8D_N; i++)
        for (long p = 0; p < DW_CB; p++)
            for (long r = 1; r <= DW_H; r++)
                memset(Z + i * P8D_S + p * P8D_PL + r * DW1_ROW + 8, v, DW1_OBLK);
}

static void p8d_cmp(const int8_t *got, const int8_t *want, long n, long *bad_in, long *bad_out) {
    for (long b = 0; b < n * P8D_S; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % P8D_S, rr = o % P8D_PL / DW1_ROW, px = o % DW1_ROW / 8;
        ++*(o < P8D_B && rr >= 1 && rr <= DW_H && px >= 1 && px <= DW_H ? bad_in : bad_out);
    }
}

#ifdef P8D_DIAG /* image 0 interior mismatches per 32-byte group of the output row (where in the row they fall) */
static void p8d_diag(const int8_t *got, const int8_t *want) {
    long grp[DW1_OBLK / 32] = {0};
    long total = 0;
    for (long p = 0; p < DW_CB; p++)
        for (long r = 1; r <= DW_H; r++)
            for (long k = 0; k < DW1_OBLK; k++) {
                const long o = p * P8D_PL + r * DW1_ROW + 8 + k;
                if (got[o] == want[o])
                    continue;
                ++grp[k / 32], ++total;
                if (total <= 3)
                    printf("[p8dw diag] first bad: plane %ld row %ld byte %ld got %d want %d\n", p, r - 1, k, got[o], want[o]);
            }
    printf("[p8dw diag] image 0 interior: %ld bad bytes; per 32-byte group of the row:", total);
    for (long g = 0; g < DW1_OBLK / 32; g++)
        printf(" %ld", grp[g]);
    printf("\n");
}
#endif

int main() {
    int8_t *X = (int8_t *)__Runtime_alloc_uncached((size_t)P8D_N * P8D_S);
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)P8D_N * P8D_S);
    int8_t *eX = (int8_t *)malloc((size_t)P8D_N * P8D_S), *eZ = (int8_t *)malloc((size_t)P8D_N * P8D_S);
    if (!X || !Z || !eX || !eZ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    p8d_fill(X, eZ);
    memcpy(eX, X, (size_t)P8D_N * P8D_S), memcpy(Z, eZ, (size_t)P8D_N * P8D_S);
    int8_t *A = NULL, *eA = NULL;
#if DW_ADD /* the addend batch: image i = dwg_as[DWG_K(i)] (a whole P8 image), the guard 0x5A */
    A = (int8_t *)__Runtime_alloc_uncached((size_t)P8D_N * P8D_S);
    eA = (int8_t *)malloc((size_t)P8D_N * P8D_S);
    if (!A || !eA) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    memset(eA, 0x5A, (size_t)P8D_N * P8D_S);
    for (int i = 0; i < P8D_N; i++)
        memcpy(eA + i * P8D_S, dwg_as + DWG_K(i) * P8D_B, P8D_B);
    memcpy(A, eA, (size_t)P8D_N * P8D_S);
#endif
    p8d_poison(Z, 0x55);

    p8d_run(X, Z, A); // the first launch is a plain one (image 0): it loads the kernel and the plan
    long zi = 0, zo = 0, xi = 0, xo = 0;
    p8d_cmp(Z, eZ, 1, &zi, &zo);
    printf("[p8dw] plain launch, image 0: %ld bad interior bytes, %ld bad other bytes\n", zi, zo);
#ifdef P8D_DIAG
    p8d_diag(Z, eZ);
#endif
    long fail = zi + zo;

    __Runtime_plan_image_buffer(X, (size_t)P8D_S);
    __Runtime_plan_image_buffer(Z, (size_t)P8D_S);
#if DW_ADD
    __Runtime_plan_image_buffer(A, (size_t)P8D_S);
#endif
    double us = 0;
    for (int pass = 0; pass < P8D_PASSES; pass++) {
        p8d_poison(Z, 0x55 + pass);
        XTime t0, t1;
        XTime_GetTime(&t0);
        __Runtime_plan_image_group(P8D_N);
        p8d_run(X, Z, A);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / P8D_N;
        zi = zo = xi = xo = 0;
        p8d_cmp(Z, eZ, P8D_N, &zi, &zo);
        p8d_cmp(X, eX, P8D_N, &xi, &xo);
#if DW_ADD
        p8d_cmp(A, eA, P8D_N, &xi, &xo); /* the addend is read only: counted with X */
#endif
        printf("[p8dw] N=%d pass %d: %.1f us/image; bad bytes: Z interior %ld, Z other %ld, X %ld\n", P8D_N, pass, a,
               zi, zo, xi + xo);
        fail += zi + zo + xi + xo;
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY p8dw layer 99 N=%d: %.1f us per image (mean of passes 1-%d)\n", P8D_N,
           us / (P8D_PASSES - 1), P8D_PASSES - 1);
    printf("GOLDEN %s: p8dw N=%d, %d passes, every byte of X / Z checked\n", fail ? "FAIL" : "PASS", P8D_N,
           P8D_PASSES);
    return fail ? 1 : 0;
}
