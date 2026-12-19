/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Member copy of p8up_big_test.cc (yolo26m layer 57, 2x nearest upsample, p8up_kernel.cc) for a chain (net_gen3):
 *   <F>_member_init()                          nothing to prepare (the kernel has no weights)
 *   <F>_member_fill(x, sx, n)                  the input images: X of n images (image i at x + i * sx; random interiors)
 *   <F>_member_poison(z, sz, n, v)             the interiors of planes 0..63 of n output images := v
 *   <F>_member_launch(x, z, res, n)            one group of n images (res unused: no fused add)
 *   <F>_member_check(x, sx, z, sz, n)          bad bytes: Z planes 0..63 interiors against up(X planes 64..127) of x
 * x and z are the base of the image (plane 0). The check reads the input from x, so it is valid for any upstream
 * input (not only the standalone random images). Partner planes 64..127 of z and the borders are not checked here.
 * main() exists only when NET_CHAIN is not defined (standalone regression: every byte as in p8up_big_test.cc).
 ******************************************************************************/
#include "unistd.h"
#include "xil_cache.h"
#include "xiltimer.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#ifdef P8U_DIAG /* the runtime's debug log costs ~20 s per launch: diagnostics only (as p8up_big_test.cc) */
#pragma aie_debug_level(AIE_DEBUG_LOG)
#endif
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel

#ifndef P8U_COL0
#define P8U_COL0 7
#endif
#ifndef P8U_N
#define P8U_N 20
#endif
#define P8U_PASSES 4

#include "p8up_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);

#define P8U_ZP (-119)
#define P8U_XB 540672L  /* buffer 43: 128 x 4224 */
#define P8U_ZB 2064384L /* buffer 25: 128 x 16128 */
/* the engine stride (573,440 B) unless P8U_BIG_SX says otherwise: 6 MiB is an input stride over 4 MiB, which the
 * runtime must re-base per image (the 2^20-word shim iteration step cannot reach it) */
#ifndef P8U_BIG_SX
#define P8U_BIG_SX 6291456L
#endif
#define P8U_SX P8U_BIG_SX
#define P8U_SZ ((P8U_ZB + 2 * 16384 + 63) & ~63L) /* 2,097,152 */

static void p8u_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
#ifdef NET_CHAIN /* a chain: one spare column left of the mesh grants the control spine (as the old chain) */
    aieMesh mesh = device.partition({P8U_COL0 - 1, P8U_COL0 + 3, 0, 6}, 4, 4);
#else
    aieMesh mesh = device.partition({P8U_COL0, P8U_COL0 + 3, 0, 6}, 4, 4);
#endif
    layer_up<<<mesh>>>(x, z);
}

static uint32_t s_rng = 12345u;
static int8_t p8u_rand(void) { return (int8_t)((s_rng = s_rng * 1664525u + 1013904223u) >> 24); }

/* the input images: borders = zero point, gap = 0x5A, random interiors of all 128 planes */
static void p8u_fill(int8_t *x, long sx, int n) {
    for (int i = 0; i < n; i++) {
        int8_t *X = x + (long)i * sx;
        memset(X, P8U_ZP, P8U_XB), memset(X + P8U_XB, 0x5A, sx - P8U_XB);
        for (long q = 0; q < 128; q++)
            for (long r = 1; r <= 20; r++)
                for (long b = 0; b < P8U_IROW; b++)
                    X[q * P8U_IPL + r * 192 + 8 + b] = p8u_rand();
    }
}

/* the expected interiors of planes 0..63 of one output image: up(x planes 64..127) (nearest, 2x) */
static inline int8_t p8u_up(const int8_t *X, long q, long y, long px, long c) {
    return X[(64 + q) * P8U_IPL + (1 + y / 2) * 192 + (1 + px / 2) * 8 + c];
}

/* interiors of planes 0..63 of every image := v */
static void p8u_poison(int8_t *z, long sz, int n, int v) {
    for (int i = 0; i < n; i++)
        for (long q = 0; q < 64; q++)
            for (long y = 1; y <= 40; y++)
                memset(z + (long)i * sz + q * P8U_OPL + y * 384 + 8, v, P8U_OROW);
}

/* differing bytes of images [0, n): interior of the written planes vs everything else */
static void p8u_cmp(const int8_t *got, const int8_t *want, long s, long n, long *bad_in, long *bad_out) {
    for (long b = 0; b < n * s; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % s, q = o / P8U_OPL, rr = o % P8U_OPL / 384, px = o % 384 / 8;
        ++*(o < 64 * P8U_OPL && q < 64 && rr >= 1 && rr <= 40 && px >= 1 && px <= 40 ? bad_in : bad_out);
    }
}

/* ---- member API ---- */
static int p8up_member_init(void) { return 0; }

static void p8up_member_fill(int8_t *x, long sx, int n) { p8u_fill(x, sx, n); }

static void p8up_member_poison(int8_t *z, long sz, int n, int v) { p8u_poison(z, sz, n, v); }

static int p8up_member_launch(int8_t *x, int8_t *z, int8_t *res, int n) {
    (void)res; /* no fused add */
    if (n > 1)
        __Runtime_plan_image_group(n); /* n <= 1: a plain launch (no group, as the standalone's first launch) */
    p8u_run(x, z);
    return 0;
}

static long p8up_member_check(const int8_t *x, long sx, const int8_t *z, long sz, int n) {
    long bad = 0;
    for (int i = 0; i < n; i++) {
        const int8_t *X = x + (long)i * sx, *Z = z + (long)i * sz;
        for (long q = 0; q < 64; q++)
            for (long y = 0; y < 40; y++)
                for (long px = 0; px < 40; px++)
                    for (long c = 0; c < 8; c++)
                        bad += Z[q * P8U_OPL + (1 + y) * 384 + (1 + px) * 8 + c] != p8u_up(X, q, y, px, c);
    }
    return bad;
}

#ifndef NET_CHAIN
int main() {
    int8_t *X = (int8_t *)__Runtime_alloc_uncached((size_t)P8U_N * P8U_SX);
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)P8U_N * P8U_SZ);
    int8_t *eX = (int8_t *)malloc((size_t)P8U_N * P8U_SX), *eZ = (int8_t *)malloc((size_t)P8U_N * P8U_SZ);
    if (!X || !Z || !eX || !eZ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    p8up_member_fill(X, P8U_SX, P8U_N);
    /* the expected Z: planes 0..63 = up(X), partner planes 64..127 random, borders and gap as the layout */
    for (int i = 0; i < P8U_N; i++) {
        int8_t *z = eZ + (long)i * P8U_SZ;
        memset(z, P8U_ZP, P8U_ZB), memset(z + P8U_ZB, 0x5A, P8U_SZ - P8U_ZB);
        for (long q = 0; q < 128; q++)
            for (long y = 0; y < 40; y++)
                for (long px = 0; px < 40; px++)
                    for (long c = 0; c < 8; c++)
                        z[q * P8U_OPL + (1 + y) * 384 + (1 + px) * 8 + c] =
                            q < 64 ? p8u_up(X + (long)i * P8U_SX, q, y, px, c) : p8u_rand();
    }
    memcpy(eX, X, (size_t)P8U_N * P8U_SX), memcpy(Z, eZ, (size_t)P8U_N * P8U_SZ);
    p8up_member_poison(Z, P8U_SZ, P8U_N, 0x55);

    p8up_member_launch(X, Z, NULL, 1); // the first launch is a plain one (image 0): it loads the kernel and the plan
    long zi = 0, zo = 0, xb = 0, xo = 0;
    p8u_cmp(Z, eZ, P8U_SZ, 1, &zi, &zo);
    printf("[p8up] plain launch, image 0: %ld bad interior bytes, %ld bad other bytes\n", zi, zo);
    long fail = zi + zo;

    __Runtime_plan_image_buffer(X, (size_t)P8U_SX);
    __Runtime_plan_image_buffer(Z, (size_t)P8U_SZ);
    double us = 0;
    for (int pass = 0; pass < P8U_PASSES; pass++) {
        p8up_member_poison(Z, P8U_SZ, P8U_N, 0x55 + pass);
        XTime t0, t1;
        XTime_GetTime(&t0);
        p8up_member_launch(X, Z, NULL, P8U_N);
        XTime_GetTime(&t1);
        __asm__ __volatile__("" ::: "memory"); /* the timer read stays before the checks (they are outside the timer) */
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / P8U_N;
        __asm__ __volatile__("" ::: "memory");
        const long mc = p8up_member_check(X, P8U_SX, Z, P8U_SZ, P8U_N);
        zi = zo = xb = xo = 0;
        p8u_cmp(Z, eZ, P8U_SZ, P8U_N, &zi, &zo);
        p8u_cmp(X, eX, P8U_SX, P8U_N, &xb, &xo);
        long first = -1; /* the first bad image, for a diagnosis */
        for (int i = 0; i < P8U_N && first < 0; i++)
            if (memcmp(Z + i * P8U_SZ, eZ + i * P8U_SZ, P8U_SZ))
                first = i;
        printf("[p8up] N=%d pass %d: %.1f us/image; bad bytes: Z interior %ld, Z other %ld, X %ld; first bad image "
               "%ld; member check %ld\n",
               P8U_N, pass, a, zi, zo, xb + xo, first, mc);
        fail += zi + zo + xb + xo;
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY p8up N=%d: %.1f us per image (mean of passes 1-%d)\n", P8U_N, us / (P8U_PASSES - 1),
           P8U_PASSES - 1);
    printf("GOLDEN %s: p8up N=%d, %d passes, every byte of X / Z checked\n", fail ? "FAIL" : "PASS", P8U_N,
           P8U_PASSES);
    return fail ? 1 : 0;
}
#endif
