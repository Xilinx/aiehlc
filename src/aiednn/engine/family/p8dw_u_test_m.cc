/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Member copy of p8dw_u_test.cc (depthwise 3x3, p8dw_u_kernel.cc; the layer's own geometry, as p8dw_dl) for a
 * chain (net_gen3). Same checks, split into the member API:
 *   <F>_member_init()                          nothing to prepare (the kernel has no weights)
 *   <F>_member_fill(x, sx, n)                  the input of n images. Standalone: image i at x + i * P8D_S, the data's
 *                                              distinct input DWG_K(i), borders as the padded layout, gap 0x5A. Chain:
 *                                              image i at x + i * sx, the data's image 0 with rows rotated by 7 i
 *   <F>_member_poison(z, sz, n, v)             the interiors of planes 0..DW_CB-1 of n images (image i at z + i * sz) := v
 *   <F>_member_launch(x, z, res, n)            one group of n images. DW_ADD=1 (the kernel's fused residual add,
 *                                              layers 52 / 98): res = the addend's P8 batch buffer (the geometry of
 *                                              z), read in place by the kernel; else res is unused
 *   <F>_member_check(x, sx, z, sz, n)          bad bytes of the interiors of n output images against the data's golden
 *                                              (DWG_K(i)). x unused. Valid when the chain's input is the data's input.
 * The input, output and planes are the P8 layout of the depthwise layer (DW1_NR x DW1_ROW per plane).
 * main() exists only when NET_CHAIN is not defined.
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
#ifdef NET_CHAIN /* a chain: one spare column left of the mesh grants the control spine (as the old chain) */
    aieMesh mesh = device.partition({DW1_COL0 - 1, DW1_COL0 + 3, 0, 6}, 4, 4);
#else
    aieMesh mesh = device.partition({DW1_COL0, DW1_COL0 + 3, 0, 6}, 4, 4);
#endif
#if DW_ADD
    layer_p8dw<<<mesh>>>(x, a, z);
#else
    layer_p8dw<<<mesh>>>(x, z);
#endif
}

/* X of image i: planes p = the padded rows R of dwg_xs row (p / 2) * 82 + R, half p % 2; gap = 0x5A */
static void p8d_fill_one(int8_t *x, int i) {
    const int8_t *xs = dwg_xs + DWG_K(i) * P8D_IN;
    memset(x + P8D_B, 0x5A, P8D_S - P8D_B);
    for (long p = 0; p < DW_CB; p++)
        for (long R = 0; R < DW1_NR; R++)
            memcpy(x + p * P8D_PL + R * DW1_ROW, xs + ((p / 2) * DW1_NR + R) * 2 * DW1_ROW + (p % 2) * DW1_ROW, DW1_ROW);
}

/* the expected output interiors of image i (its border and gap are the buffer's own) */
static void p8d_expect_one(int8_t *z, int i) {
    const int8_t *ref = dwg_ref + DWG_K(i) * P8D_OUT;
    for (long p = 0; p < DW_CB; p++)
        for (long r = 0; r < DW_H; r++)
            memcpy(z + p * P8D_PL + (r + 1) * DW1_ROW + 8, ref + ((p / 2) * DW_H + r) * 2 * DW1_OBLK + (p % 2) * DW1_OBLK,
                   DW1_OBLK);
}

/* ---- member API ---- */
static int p8d_member_init(void) { return 0; }

#ifdef NET_CHAIN /* a chain: image i at x + i * sx = the layer's own input (the data's image 0) with its interior rows
                    rotated by 7 i (net_gen3 _rot_image: the chain's goldens are propagated from that fill). The
                    standalone fill (the data's distinct images at the stride P8D_S, the gap written) is not the
                    chain's: an INITIAL depthwise member failed GOLDEN on every image with it (c4_100_110: 100, 109). */
static void p8d_member_fill(int8_t *x, long sx, int n) {
    for (int i = 0; i < n; i++)
        for (long p = 0; p < DW_CB; p++)
            for (long R = 0; R < DW1_NR; R++) {
                const long rr = (R >= 1 && R <= DW_H) ? 1 + (R - 1 + 7L * i) % DW_H : R;
                memcpy(x + (long)i * sx + p * P8D_PL + R * DW1_ROW,
                       dwg_xs + ((p / 2) * DW1_NR + rr) * 2 * DW1_ROW + (p % 2) * DW1_ROW, DW1_ROW);
            }
}
#else
static void p8d_member_fill(int8_t *x, long sx, int n) {
    (void)sx;
    for (int i = 0; i < n; i++)
        p8d_fill_one(x + (long)i * P8D_S, i);
}
#endif

static void p8d_member_poison(int8_t *z, long sz, int n, int v) {
    for (int i = 0; i < n; i++)
        for (long p = 0; p < DW_CB; p++)
            for (long r = 1; r <= DW_H; r++)
                memset(z + (long)i * sz + p * P8D_PL + r * DW1_ROW + 8, v, DW1_OBLK);
}

static int p8d_member_launch(int8_t *x, int8_t *z, int8_t *res, int n) {
    __Runtime_plan_image_group(n); /* n <= 1: a plain launch */
    p8d_run(x, z, res); /* res: the addend (DW_ADD=1), else unused */
    return 0;
}

#ifdef NET_CHAIN /* a chain: chain_out holds the propagated golden of every image, as P8 images (net_gen3 chain_goldens) */
#define P8D_IMG (DW_CB * P8D_PL)
static long p8d_member_check(const int8_t *x, long sx, const int8_t *z, long sz, int n) {
    (void)x, (void)sx;
    long bad = 0;
    for (int i = 0; i < n; i++) {
        const int8_t *want = chain_out + (long)i * P8D_IMG, *got = z + (long)i * sz;
        long bad_i = 0;
        for (long p = 0; p < DW_CB; p++)
            for (long r = 1; r <= DW_H; r++)
                for (long k = 0; k < DW1_OBLK; k++) {
                    const long o = p * P8D_PL + r * DW1_ROW + 8 + k;
                    if (got[o] != want[o] && bad_i++ == 0)
                        printf("[p8d] chain image %d first bad: plane %ld row %ld byte %ld got %d want %d\n", i, p, r,
                               k, got[o], want[o]);
                }
        printf("[p8d] chain image %d bad %ld\n", i, bad_i);
        bad += bad_i;
    }
    return bad;
}
#else
static long p8d_member_check(const int8_t *x, long sx, const int8_t *z, long sz, int n) {
    (void)x, (void)sx;
    long bad = 0;
    for (int i = 0; i < n; i++) {
        const int8_t *ref = dwg_ref + DWG_K(i) * P8D_OUT, *got = z + (long)i * sz;
        for (long p = 0; p < DW_CB; p++)
            for (long r = 0; r < DW_H; r++)
                for (long k = 0; k < DW1_OBLK; k++)
                    bad += got[p * P8D_PL + (r + 1) * DW1_ROW + 8 + k] !=
                           ref[((p / 2) * DW_H + r) * 2 * DW1_OBLK + (p % 2) * DW1_OBLK + k];
    }
    return bad;
}
#endif

static void p8d_cmp(const int8_t *got, const int8_t *want, long n, long *bad_in, long *bad_out) {
    for (long b = 0; b < n * P8D_S; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % P8D_S, rr = o % P8D_PL / DW1_ROW, px = o % DW1_ROW / 8;
        ++*(o < P8D_B && rr >= 1 && rr <= DW_H && px >= 1 && px <= DW_H ? bad_in : bad_out);
    }
}

#ifndef NET_CHAIN
int main() {
    int8_t *X = (int8_t *)__Runtime_alloc_uncached((size_t)P8D_N * P8D_S);
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)P8D_N * P8D_S);
    int8_t *eX = (int8_t *)malloc((size_t)P8D_N * P8D_S), *eZ = (int8_t *)malloc((size_t)P8D_N * P8D_S);
    if (!X || !Z || !eX || !eZ || p8d_member_init()) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    p8d_member_fill(X, P8D_S, P8D_N);
    for (int i = 0; i < P8D_N; i++) {
        int8_t *z = eZ + (long)i * P8D_S;
        memset(z, DW_ZP_OUT, P8D_B), memset(z + P8D_B, 0x5A, P8D_S - P8D_B);
        p8d_expect_one(z, i);
    }
    memcpy(eX, X, (size_t)P8D_N * P8D_S), memcpy(Z, eZ, (size_t)P8D_N * P8D_S);
    p8d_member_poison(Z, P8D_S, P8D_N, 0x55);

    p8d_member_launch(X, Z, NULL, 1); // the first launch is a plain one (image 0): it loads the kernel and the plan
    long zi = 0, zo = 0, xi = 0, xo = 0;
    p8d_cmp(Z, eZ, 1, &zi, &zo);
    printf("[p8dw] plain launch, image 0: %ld bad interior bytes, %ld bad other bytes\n", zi, zo);
    long fail = zi + zo;

    __Runtime_plan_image_buffer(X, (size_t)P8D_S);
    __Runtime_plan_image_buffer(Z, (size_t)P8D_S);
    double us = 0;
    for (int pass = 0; pass < P8D_PASSES; pass++) {
        p8d_member_poison(Z, P8D_S, P8D_N, 0x55 + pass);
        XTime t0, t1;
        XTime_GetTime(&t0);
        p8d_member_launch(X, Z, NULL, P8D_N);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / P8D_N;
        const long mc = p8d_member_check(X, P8D_S, Z, P8D_S, P8D_N);
        zi = zo = xi = xo = 0;
        p8d_cmp(Z, eZ, P8D_N, &zi, &zo);
        p8d_cmp(X, eX, P8D_N, &xi, &xo);
        printf("[p8dw] N=%d pass %d: %.1f us/image; bad bytes: Z interior %ld, Z other %ld, X %ld; member check %ld\n",
               P8D_N, pass, a, zi, zo, xi + xo, mc);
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
#endif
