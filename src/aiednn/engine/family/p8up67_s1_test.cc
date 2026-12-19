/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * yolo26m layer 67 (up105, 2x nearest upsample 40x40 -> 80x80) in place on the engine's own P8 batch buffers,
 * 20 images per host launch (p8up67_kernel.cc). Buffer geometry from ye_net.json (buffers 50 and 17):
 *   X = buffer 50 (cat123, 96 planes of 42 x 48 x 8, plane 16,128 B, zp -117): the layer reads planes 32..95
 *       (image stride 1,581,056 B)
 *   Z = buffer 17 (cat106, 128 planes of 82 x 88 x 8, plane 57,728 B, zp -117): the layer writes planes 0..63;
 *       planes 64..127 are a concat partner (image stride 7,421,952 B, above 4 MiB: the output re-base path)
 * Checked every pass: every byte of every image of X and Z. Z's interiors of planes 0..63 are poisoned before
 * each pass and must equal the upsampled input; everything else (borders, pitch padding, partner planes, the
 * guard between images) must be unchanged. Image i has its own random interiors.
 *   build: build.sh p8up67_s1 src/aiednn/engine/family/p8up67_s1_test.cc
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
    aieMesh mesh = device.partition({P8U67_COL0, P8U67_COL0 + 3, 0, 6}, 4, 4);
    layer_up67<<<mesh>>>(x, z);
}

static uint32_t s_rng = 12345u;
static int8_t p8u67_rand(void) { return (int8_t)((s_rng = s_rng * 1664525u + 1013904223u) >> 24); }

/* the images: X (all 96 planes random interiors), expected Z (partner planes random, planes 0..63 = up(X)) */
static void p8u67_fill(int8_t *X, int8_t *eZ) {
    for (int i = 0; i < P8U67_N; i++) {
        int8_t *x = X + i * P8U67_SX, *z = eZ + i * P8U67_SZ;
        memset(x, P8U67_ZP, P8U67_XB), memset(x + P8U67_XB, 0x5A, P8U67_SX - P8U67_XB);
        memset(z, P8U67_ZP, P8U67_ZB), memset(z + P8U67_ZB, 0x5A, P8U67_SZ - P8U67_ZB);
        for (long q = 0; q < 96; q++)
            for (long r = 1; r <= 40; r++)
                for (long b = 0; b < 320; b++)
                    x[q * P8U67_XPL + r * 384 + 8 + b] = p8u67_rand();
        for (long q = 0; q < 128; q++)
            for (long y = 0; y < 80; y++)
                for (long px = 0; px < 80; px++)
                    for (long c = 0; c < 8; c++)
                        z[q * P8U67_ZPL + (1 + y) * 704 + (1 + px) * 8 + c] =
                            q < 64 ? x[(32 + q) * P8U67_XPL + (1 + y / 2) * 384 + (1 + px / 2) * 8 + c]
                                   : p8u67_rand();
    }
}

/* interiors of planes 0..63 of every image := v */
static void p8u67_poison(int8_t *Z, int v) {
    for (int i = 0; i < P8U67_N; i++)
        for (long q = 0; q < 64; q++)
            for (long y = 1; y <= 80; y++)
                memset(Z + i * P8U67_SZ + q * P8U67_ZPL + y * 704 + 8, v, 640);
}

/* differing bytes of images [0, n) of Z: interior of planes 0..63 vs everything else */
static void p8u67_cmp_z(const int8_t *got, const int8_t *want, long n, long *bad_in, long *bad_out) {
    for (long b = 0; b < n * P8U67_SZ; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % P8U67_SZ, q = o / P8U67_ZPL, rr = o % P8U67_ZPL / 704, px = o % 704 / 8;
        ++*(q < 64 && rr >= 1 && rr <= 80 && px >= 1 && px <= 80 ? bad_in : bad_out);
    }
}

static long p8u67_cmp_x(const int8_t *got, const int8_t *want, long n) {
    long bad = 0;
    for (long b = 0; b < n * P8U67_SX; b++)
        bad += got[b] != want[b];
    return bad;
}

int main() {
    int8_t *X = (int8_t *)__Runtime_alloc_uncached((size_t)P8U67_N * P8U67_SX);
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)P8U67_N * P8U67_SZ);
    int8_t *eX = (int8_t *)malloc((size_t)P8U67_N * P8U67_SX), *eZ = (int8_t *)malloc((size_t)P8U67_N * P8U67_SZ);
    if (!X || !Z || !eX || !eZ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    p8u67_fill(X, eZ);
    memcpy(eX, X, (size_t)P8U67_N * P8U67_SX), memcpy(Z, eZ, (size_t)P8U67_N * P8U67_SZ);
    p8u67_poison(Z, 0x55);

    p8u67_run(X, Z); // the first launch is a plain one (image 0): it loads the kernel and the plan
    long zi = 0, zo = 0;
    p8u67_cmp_z(Z, eZ, 1, &zi, &zo);
    printf("[p8up67] plain launch, image 0: %ld bad interior bytes, %ld bad other bytes\n", zi, zo);
    long fail = zi + zo;

    __Runtime_plan_image_buffer(X, (size_t)P8U67_SX);
    __Runtime_plan_image_buffer(Z, (size_t)P8U67_SZ);
    double us = 0;
    for (int pass = 0; pass < P8U67_PASSES; pass++) {
        p8u67_poison(Z, 0x55 + pass);
        XTime t0, t1;
        XTime_GetTime(&t0);
        __Runtime_plan_image_group(P8U67_N);
        p8u67_run(X, Z);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / P8U67_N;
        zi = zo = 0;
        p8u67_cmp_z(Z, eZ, P8U67_N, &zi, &zo);
        const long xb = p8u67_cmp_x(X, eX, P8U67_N);
        long first = -1; /* the first bad image, for a diagnosis */
        for (int i = 0; i < P8U67_N && first < 0; i++)
            if (memcmp(Z + i * P8U67_SZ, eZ + i * P8U67_SZ, P8U67_SZ))
                first = i;
        printf("[p8up67] N=%d pass %d: %.1f us/image; bad bytes: Z interior %ld, Z other %ld, X %ld; first bad image "
               "%ld\n",
               P8U67_N, pass, a, zi, zo, xb, first);
        fail += zi + zo + xb;
        /* probe: the kernel's cycle counts of invocation P8U67_STAMP (the plain launch is invocation 0) are the
           first 32 output bytes of every core in invocation P8U67_STAMP + 1 = image P8U67_STAMP of pass 0 */
#ifdef P8U67_STAMP
        if (pass == 0 && P8U67_STAMP < P8U67_N)
            for (int pm = 0; pm < 4; pm++)
                for (int pn = 0; pn < 4; pn++) {
                    unsigned v[8];
                    memcpy(v, Z + (long)P8U67_STAMP * P8U67_SZ + (16L * pn + 4L * pm) * P8U67_ZPL + 704 + 8, 32);
                    printf("[stamp] core pm %d pn %d: TOT %u GAP %u XLD %u ZST %u X0 %u Z0 %u ZMX %u\n", pm, pn, v[0], v[1],
                           v[2], v[3], v[4], v[5], v[6]);
                }
#endif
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
