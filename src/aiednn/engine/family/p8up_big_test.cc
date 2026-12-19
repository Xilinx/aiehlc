/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * yolo26m layer 57 (up88, 2x nearest upsample) in place on the engine's own P8 batch buffers, 20 images per
 * host launch (p8up_kernel.cc). The buffers have the engine's geometry and image stride (eng/host.cc:
 * (bytes + 2 GUARD + 63) & ~63, GUARD 16384):
 *   X = buffer 43 (cat140, 128 planes of 20 x 20, stride 573,440 B): the layer reads planes 64..127
 *   Z = buffer 25 (cat89, 128 planes of 40 x 40, stride 2,097,152 B): the layer writes planes 0..63; planes
 *       64..127 are a concat partner the host writes here (another layer in the engine)
 * p8up_big_test: the same layer with X at an image stride of P8U_BIG_SX (6 MiB, over 4 MiB) -- the input re-base.
 * Each core writes 4 output blocks per image (one output plane each), so the output shim BDs' iteration walks
 * the blocks and the image group re-bases them per image (__Runtime_plan_image_group).
 * Checked every pass: every byte of every image of X and Z -- Z's planes 0..63 interiors against the upsampled
 * input, everything else (borders, pitch padding, partner planes, the guard between images) unchanged; Z's
 * interiors poisoned before each pass. Image i: its own random interiors.
 *   build: /scratch/.../build.sh p8up src/aiednn/engine/family/p8up_test.cc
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
    aieMesh mesh = device.partition({P8U_COL0, P8U_COL0 + 3, 0, 6}, 4, 4);
    layer_up<<<mesh>>>(x, z);
}

static uint32_t s_rng = 12345u;
static int8_t p8u_rand(void) { return (int8_t)((s_rng = s_rng * 1664525u + 1013904223u) >> 24); }

/* the images: X (all 128 planes random interiors), expected Z (partner planes random, planes 0..63 = up(X)) */
static void p8u_fill(int8_t *X, int8_t *eZ) {
    for (int i = 0; i < P8U_N; i++) {
        int8_t *x = X + i * P8U_SX, *z = eZ + i * P8U_SZ;
        memset(x, P8U_ZP, P8U_XB), memset(x + P8U_XB, 0x5A, P8U_SX - P8U_XB);
        memset(z, P8U_ZP, P8U_ZB), memset(z + P8U_ZB, 0x5A, P8U_SZ - P8U_ZB);
        for (long q = 0; q < 128; q++)
            for (long r = 1; r <= 20; r++)
                for (long b = 0; b < P8U_IROW; b++)
                    x[q * P8U_IPL + r * 192 + 8 + b] = p8u_rand();
        for (long q = 0; q < 128; q++)
            for (long y = 0; y < 40; y++)
                for (long px = 0; px < 40; px++)
                    for (long c = 0; c < 8; c++)
                        z[q * P8U_OPL + (1 + y) * 384 + (1 + px) * 8 + c] =
                            q < 64 ? x[(64 + q) * P8U_IPL + (1 + y / 2) * 192 + (1 + px / 2) * 8 + c] : p8u_rand();
    }
}

/* interiors of planes 0..63 of every image := v */
static void p8u_poison(int8_t *Z, int v) {
    for (int i = 0; i < P8U_N; i++)
        for (long q = 0; q < 64; q++)
            for (long y = 1; y <= 40; y++)
                memset(Z + i * P8U_SZ + q * P8U_OPL + y * 384 + 8, v, P8U_OROW);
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

int main() {
    int8_t *X = (int8_t *)__Runtime_alloc_uncached((size_t)P8U_N * P8U_SX);
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)P8U_N * P8U_SZ);
    int8_t *eX = (int8_t *)malloc((size_t)P8U_N * P8U_SX), *eZ = (int8_t *)malloc((size_t)P8U_N * P8U_SZ);
    if (!X || !Z || !eX || !eZ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    p8u_fill(X, eZ);
    memcpy(eX, X, (size_t)P8U_N * P8U_SX), memcpy(Z, eZ, (size_t)P8U_N * P8U_SZ);
    p8u_poison(Z, 0x55);

    p8u_run(X, Z); // the first launch is a plain one (image 0): it loads the kernel and the plan
    long zi = 0, zo = 0, xb = 0, xo = 0;
    p8u_cmp(Z, eZ, P8U_SZ, 1, &zi, &zo);
    printf("[p8up] plain launch, image 0: %ld bad interior bytes, %ld bad other bytes\n", zi, zo);
    long fail = zi + zo;

    __Runtime_plan_image_buffer(X, (size_t)P8U_SX);
    __Runtime_plan_image_buffer(Z, (size_t)P8U_SZ);
    double us = 0;
    for (int pass = 0; pass < P8U_PASSES; pass++) {
        p8u_poison(Z, 0x55 + pass);
        XTime t0, t1;
        XTime_GetTime(&t0);
        __Runtime_plan_image_group(P8U_N);
        p8u_run(X, Z);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / P8U_N;
        zi = zo = xb = xo = 0;
        p8u_cmp(Z, eZ, P8U_SZ, P8U_N, &zi, &zo);
        p8u_cmp(X, eX, P8U_SX, P8U_N, &xb, &xo);
        long first = -1; /* the first bad image, for a diagnosis */
        for (int i = 0; i < P8U_N && first < 0; i++)
            if (memcmp(Z + i * P8U_SZ, eZ + i * P8U_SZ, P8U_SZ))
                first = i;
        printf("[p8up] N=%d pass %d: %.1f us/image; bad bytes: Z interior %ld, Z other %ld, X %ld; first bad image "
               "%ld\n",
               P8U_N, pass, a, zi, zo, xb + xo, first);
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
