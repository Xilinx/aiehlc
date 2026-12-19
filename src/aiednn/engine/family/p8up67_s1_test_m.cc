/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Member copy of p8up67_s1_test.cc (yolo26m layer 67, 2x nearest upsample 40x40 -> 80x80, p8up67_s1_kernel.cc) for a
 * chain (net_gen3):
 *   <F>_member_init()                          nothing to prepare (the kernel has no weights)
 *   <F>_member_fill(x, sx, n)                  the input images: X of n images (image i at x + i * sx; random interiors)
 *   <F>_member_poison(z, sz, n, v)             the interiors of planes 0..63 of n output images := v
 *   <F>_member_launch(x, z, res, n)            one group of n images (res unused: no fused add)
 *   <F>_member_check(x, sx, z, sz, n)          bad bytes: Z planes 0..63 interiors against up(X planes 32..95) of x
 * x and z are the base of the image (plane 0 of buffers 50 / 17: the kernel's aie_layout offsets start there). The
 * check reads the input from x, so it is valid for any upstream input. Partner planes 64..127 of z and the borders
 * are not checked here. main() exists only when NET_CHAIN is not defined (standalone: every byte, as p8up67_s1_test.cc).
 ******************************************************************************/
#include "unistd.h"
#include "xil_cache.h"
#include "xiltimer.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#ifdef P8U_DIAG
#pragma aie_debug_level(AIE_DEBUG_LOG)
#endif
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel
#ifndef P8U67_COL0
#define P8U67_COL0 7
#endif
#ifndef P8U67_N
#define P8U67_N 20
#endif
#define P8U67_PASSES 4

#include "p8up67_s1_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);

#define P8U67_ZP (-117)
#define P8U67_XPL 16128L  /* input plane: 42 rows x 48 px x 8 ch */
#define P8U67_XB (96L * P8U67_XPL)   /* buffer 50: 96 planes */
#define P8U67_ZPL 57728L  /* output plane: 82 rows x 88 px x 8 ch */
#define P8U67_ZB (128L * P8U67_ZPL)  /* buffer 17: 128 planes */
#define P8U67_SX ((P8U67_XB + 2 * 16384 + 63) & ~63L) /* 1,581,056 */
#define P8U67_SZ ((P8U67_ZB + 2 * 16384 + 63) & ~63L) /* 7,421,952 */

static void p8u67_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
#ifdef NET_CHAIN /* a chain: one spare column left of the mesh grants the control spine (as the old chain) */
    aieMesh mesh = device.partition({P8U67_COL0 - 1, P8U67_COL0 + 3, 0, 6}, 4, 4);
#else
    aieMesh mesh = device.partition({P8U67_COL0, P8U67_COL0 + 3, 0, 6}, 4, 4);
#endif
    layer_up67<<<mesh>>>(x, z);
}

static uint32_t s_rng = 12345u;
static int8_t p8u67_rand(void) { return (int8_t)((s_rng = s_rng * 1664525u + 1013904223u) >> 24); }

/* the input images: borders = zero point, gap = 0x5A, random interiors of all 96 planes */
static void p8u67_fill(int8_t *x, long sx, int n) {
    for (int i = 0; i < n; i++) {
        int8_t *X = x + (long)i * sx;
        memset(X, P8U67_ZP, P8U67_XB), memset(X + P8U67_XB, 0x5A, sx - P8U67_XB);
        for (long q = 0; q < 96; q++)
            for (long r = 1; r <= 40; r++)
                for (long b = 0; b < 320; b++)
                    X[q * P8U67_XPL + r * 384 + 8 + b] = p8u67_rand();
    }
}

/* the expected interior byte of planes 0..63 of one output image: up(x planes 32..95) (nearest, 2x) */
static inline int8_t p8u67_up(const int8_t *X, long q, long y, long px, long c) {
    return X[(32 + q) * P8U67_XPL + (1 + y / 2) * 384 + (1 + px / 2) * 8 + c];
}

/* interiors of planes 0..63 of every image := v */
static void p8u67_poison(int8_t *z, long sz, int n, int v) {
    for (int i = 0; i < n; i++)
        for (long q = 0; q < 64; q++)
            for (long y = 1; y <= 80; y++)
                memset(z + (long)i * sz + q * P8U67_ZPL + y * 704 + 8, v, 640);
}

/* differing bytes of images [0, n) of Z (stride s): interior of planes 0..63 vs everything else */
static void p8u67_cmp(const int8_t *got, const int8_t *want, long s, long n, long *bad_in, long *bad_out) {
    for (long b = 0; b < n * s; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % s, q = o / P8U67_ZPL, rr = o % P8U67_ZPL / 704, px = o % 704 / 8;
        ++*(q < 64 && rr >= 1 && rr <= 80 && px >= 1 && px <= 80 ? bad_in : bad_out);
    }
}

/* ---- member API ---- */
static int p8up67_member_init(void) { return 0; }

static void p8up67_member_fill(int8_t *x, long sx, int n) { p8u67_fill(x, sx, n); }

static void p8up67_member_poison(int8_t *z, long sz, int n, int v) { p8u67_poison(z, sz, n, v); }

static int p8up67_member_launch(int8_t *x, int8_t *z, int8_t *res, int n) {
    (void)res; /* no fused add */
    if (n > 1)
        __Runtime_plan_image_group(n); /* n <= 1: a plain launch (no group, as the standalone's first launch) */
    p8u67_run(x, z);
    return 0;
}

static long p8up67_member_check(const int8_t *x, long sx, const int8_t *z, long sz, int n) {
    long bad = 0;
    for (int i = 0; i < n; i++) {
        const int8_t *X = x + (long)i * sx, *Z = z + (long)i * sz;
        for (long q = 0; q < 64; q++)
            for (long y = 0; y < 80; y++)
                for (long px = 0; px < 80; px++)
                    for (long c = 0; c < 8; c++)
                        bad += Z[q * P8U67_ZPL + (1 + y) * 704 + (1 + px) * 8 + c] != p8u67_up(X, q, y, px, c);
    }
    return bad;
}

#ifndef NET_CHAIN
int main() {
    int8_t *X = (int8_t *)__Runtime_alloc_uncached((size_t)P8U67_N * P8U67_SX);
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)P8U67_N * P8U67_SZ);
    int8_t *eX = (int8_t *)malloc((size_t)P8U67_N * P8U67_SX), *eZ = (int8_t *)malloc((size_t)P8U67_N * P8U67_SZ);
    if (!X || !Z || !eX || !eZ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    p8up67_member_fill(X, P8U67_SX, P8U67_N);
    for (int i = 0; i < P8U67_N; i++) { /* expected Z: planes 0..63 = up(X), partner planes random, borders zp */
        int8_t *z = eZ + (long)i * P8U67_SZ;
        memset(z, P8U67_ZP, P8U67_ZB), memset(z + P8U67_ZB, 0x5A, P8U67_SZ - P8U67_ZB);
        for (long q = 0; q < 128; q++)
            for (long y = 0; y < 80; y++)
                for (long px = 0; px < 80; px++)
                    for (long c = 0; c < 8; c++)
                        z[q * P8U67_ZPL + (1 + y) * 704 + (1 + px) * 8 + c] =
                            q < 64 ? p8u67_up(X + (long)i * P8U67_SX, q, y, px, c) : p8u67_rand();
    }
    memcpy(eX, X, (size_t)P8U67_N * P8U67_SX), memcpy(Z, eZ, (size_t)P8U67_N * P8U67_SZ);
    p8up67_member_poison(Z, P8U67_SZ, P8U67_N, 0x55);

    p8up67_member_launch(X, Z, NULL, 1); // the first launch is a plain one (image 0): it loads the kernel and the plan
    long zi = 0, zo = 0;
    p8u67_cmp(Z, eZ, P8U67_SZ, 1, &zi, &zo);
    printf("[p8up67] plain launch, image 0: %ld bad interior bytes, %ld bad other bytes\n", zi, zo);
    long fail = zi + zo;

    __Runtime_plan_image_buffer(X, (size_t)P8U67_SX);
    __Runtime_plan_image_buffer(Z, (size_t)P8U67_SZ);
    double us = 0;
    for (int pass = 0; pass < P8U67_PASSES; pass++) {
        p8up67_member_poison(Z, P8U67_SZ, P8U67_N, 0x55 + pass);
        XTime t0, t1;
        XTime_GetTime(&t0);
        p8up67_member_launch(X, Z, NULL, P8U67_N);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / P8U67_N;
        const long mc = p8up67_member_check(X, P8U67_SX, Z, P8U67_SZ, P8U67_N);
        zi = zo = 0;
        p8u67_cmp(Z, eZ, P8U67_SZ, P8U67_N, &zi, &zo);
        long xb = 0;
        for (long b = 0; b < (long)P8U67_N * P8U67_SX; b++)
            xb += X[b] != eX[b];
        printf("[p8up67] N=%d pass %d: %.1f us/image; bad bytes: Z interior %ld, Z other %ld, X %ld; member check %ld\n",
               P8U67_N, pass, a, zi, zo, xb, mc);
        fail += zi + zo + xb + mc;
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY p8up67 N=%d: %.1f us per image (mean of passes 1-%d)\n", P8U67_N,
           us / (P8U67_PASSES - 1), P8U67_PASSES - 1);
    printf("GOLDEN %s: p8up67 N=%d, %d passes, every byte of X / Z checked\n", fail ? "FAIL" : "PASS", P8U67_N,
           P8U67_PASSES);
    return fail ? 1 : 0;
}
#endif
