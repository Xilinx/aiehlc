/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Member copy of add3_test.cc (YOLO engine layer 53: 1x1 conv 256 -> 256 with the fused residual add in one launch,
 * add3_kernel.cc), split into the member API used by a chain (net_gen3.py). The same checks as add3_test.cc.
 *   <F>_member_init()                          the weights (arranged for the plan)
 *   <F>_member_fill(x, sx, n)                  the input of n images (image i at x + i * sx; standalone data only)
 *   <F>_member_fill_res(res, sr, n)            the addend of n images (standalone data only)
 *   <F>_member_poison(z, sz, n, v)             the interiors of planes 0..31 of n output images := v
 *   <F>_member_launch(x, z, res, n)            one group of n images (n <= 1: a plain launch): z = conv(x) + res
 *   <F>_member_check(x, sx, z, sz, n)          bad bytes of the ADD_BUF bytes of n output images (x unused)
 * The expected output of image i is the data's golden (add_out, rotated by 7 i in the standalone test; the
 * chain's propagated golden of image i in a chain: net_gen3 chain_goldens writes N images into add_out).
 * main() exists only when NET_CHAIN is not defined (standalone regression: the checks of add3_test.cc, Z only).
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
#ifndef ADD_COL0
#define ADD_COL0 7
#endif
#ifndef ADD_N
#define ADD_N 20
#endif
#define ADD_PASSES 4

#include "add_data.h" /* add_in, add_res, add_out (P8 image 0), add_w (logical weights) */
#include "add3_kernel.cc"

#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);

#define ADD_PL 4224                                /* one plane: 22 rows x 24 px x 8 ch */
#define ADD_BUF (32 * ADD_PL)                      /* one buffer of one image: 135,168 B */
#define ADD_SZ ((ADD_BUF + 2 * 16384 + 63) & ~63L) /* standalone image stride: 167,936 */

static int8_t *g_w;
static int8_t *g_expZ; /* ADD_N expected output images (ADD_BUF each, the whole image incl. its border) */

static void add_run(int8_t *x, int8_t *z, int8_t *res) {
    aieSetDevice(0);
    aieArray device;
#ifdef NET_CHAIN /* a chain: one spare column left of the mesh grants the control spine (as the old chain) */
    aieMesh mesh = device.partition({ADD_COL0 - 1, ADD_COL0 + 3, 0, 6}, 4, 4);
#else
    aieMesh mesh = device.partition({ADD_COL0, ADD_COL0 + 3, 0, 6}, 4, 4);
#endif
    layer_add<<<mesh>>>(x, g_w, res, z);
}

/* image i: the base image with its interior rows rotated by 7 i (the borders are the base's) */
static int add_rot(int i, int r) { return (r + 7 * i) % ADD_NR; }

static void add_image(int8_t *dst, const int8_t *src, int i) {
    memcpy(dst, src, ADD_BUF);
    for (long q = 0; q < 32; q++)
        for (long r = 0; r < ADD_NR; r++)
            memcpy(dst + q * ADD_PL + (1 + r) * 192 + 8, src + q * ADD_PL + (1 + add_rot(i, r)) * 192 + 8, ADD_IPX);
}

/* ---- member API ---- */
static int add3_member_init(void) {
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)4 * 2 * 8192);
    g_expZ = (int8_t *)malloc((size_t)ADD_N * ADD_BUF);
    if (!g_w || !g_expZ)
        return 1;
    aiehlc_plan_arrange(1, add_w, g_w);
#ifdef NET_CHAIN /* a chain: the header holds the golden of every image (net_gen3 chain_goldens, propagated) */
    memcpy(g_expZ, add_out, (size_t)ADD_N * ADD_BUF);
#else
    for (int i = 0; i < ADD_N; i++)
        add_image(g_expZ + (long)i * ADD_BUF, add_out, i);
#endif
    return 0;
}

static void add3_member_fill(int8_t *x, long sx, int n) {
    for (int i = 0; i < n; i++) {
        int8_t *dst = x + (long)i * sx;
        add_image(dst, add_in, i);
        memset(dst + ADD_BUF, 0x5A, (size_t)(sx - ADD_BUF));
    }
}

static void add3_member_fill_res(int8_t *res, long sr, int n) {
    for (int i = 0; i < n; i++) {
        int8_t *dst = res + (long)i * sr;
        add_image(dst, add_res, i);
        memset(dst + ADD_BUF, 0x5A, (size_t)(sr - ADD_BUF));
    }
}

/* interiors of planes 0..31 := v (poison) */
static void add3_member_poison(int8_t *z, long sz, int n, int v) {
    for (int i = 0; i < n; i++)
        for (long q = 0; q < 32; q++)
            for (long r = 1; r <= ADD_NR; r++)
                memset(z + (long)i * sz + q * ADD_PL + r * 192 + 8, v, ADD_IPX);
}

static int add3_member_launch(int8_t *x, int8_t *z, int8_t *res, int n) {
    __Runtime_plan_image_group(n); /* n <= 1: a plain launch */
    add_run(x, z, res);
    return 0;
}

static long add3_member_check(const int8_t *x, long sx, const int8_t *z, long sz, int n) {
    (void)x, (void)sx;
    long bad = 0;
    for (int i = 0; i < n; i++) {
        const int8_t *want = g_expZ + (long)i * ADD_BUF, *got = z + (long)i * sz;
        for (long b = 0; b < (long)ADD_BUF; b++)
            bad += got[b] != want[b];
    }
    return bad;
}

#ifndef NET_CHAIN
int main() {
    int8_t *X = (int8_t *)__Runtime_alloc_uncached((size_t)ADD_N * ADD_SZ);
    int8_t *RS = (int8_t *)__Runtime_alloc_uncached((size_t)ADD_N * ADD_SZ);
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)ADD_N * ADD_SZ);
    if (!X || !RS || !Z || add3_member_init()) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    add3_member_fill(X, ADD_SZ, ADD_N);
    add3_member_fill_res(RS, ADD_SZ, ADD_N);
    /* Z's border and gap: the image's own (the expected image carries the border of add_out) */
    for (int i = 0; i < ADD_N; i++)
        memcpy(Z + (long)i * ADD_SZ, g_expZ + (long)i * ADD_BUF, ADD_BUF), memset(Z + (long)i * ADD_SZ + ADD_BUF, 0x5A, ADD_SZ - ADD_BUF);
    add3_member_poison(Z, ADD_SZ, ADD_N, 0x55);

    add3_member_launch(X, Z, RS, 1); // the first launch is a plain one (image 0): it loads the kernel and the plan
    long fail = (long)0;
    {
        long bad = 0;
        for (long q = 0; q < 32; q++)
            for (long r = 1; r <= ADD_NR; r++)
                for (long k = 0; k < ADD_IPX; k++)
                    bad += Z[q * ADD_PL + r * 192 + 8 + k] != g_expZ[q * ADD_PL + r * 192 + 8 + k];
        printf("[add] plain launch, image 0: %ld bad interior bytes\n", bad);
        fail += bad;
    }

    __Runtime_plan_image_buffer(X, (size_t)ADD_SZ);
    __Runtime_plan_image_buffer(RS, (size_t)ADD_SZ);
    __Runtime_plan_image_buffer(Z, (size_t)ADD_SZ);
    double us = 0;
    for (int pass = 0; pass < ADD_PASSES; pass++) {
        add3_member_poison(Z, ADD_SZ, ADD_N, 0x55 + pass);
        XTime t0, t1;
        XTime_GetTime(&t0);
        add3_member_launch(X, Z, RS, ADD_N);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / ADD_N;
        const long bad = add3_member_check(X, ADD_SZ, Z, ADD_SZ, ADD_N);
        printf("[add] N=%d pass %d: %.1f us/image; bad bytes of Z: %ld\n", ADD_N, pass, a, bad);
        fail += bad;
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY add3 N=%d: %.1f us per image (mean of passes 1-%d)\n", ADD_N, us / (ADD_PASSES - 1),
           ADD_PASSES - 1);
    printf("GOLDEN %s: add3 N=%d, %d passes, every byte of Z checked\n", fail ? "FAIL" : "PASS", ADD_N, ADD_PASSES);
    return fail ? 1 : 0;
}
#endif
