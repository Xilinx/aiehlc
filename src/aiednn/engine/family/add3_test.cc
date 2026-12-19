/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * YOLO engine layer 53 (1x1 conv 256 -> 256 with the fused residual add, add3_kernel.cc: the addend rides the
 * activation stream as a dataflow-plan rider) in place on the engine's own P8 batch buffers, 20 images per host
 * launch. The buffers have the engine's geometry and image stride
 * (eng/host.cc: (bytes + 2 GUARD + 63) & ~63, GUARD 16384):
 *   X   = buffer 40 (input, zp -1)      RS = buffer 37 (addend, zp -121)      Z = buffer 41 (output, zp -23)
 * The data (add_data.h, add_gen_data.py) is the layer's real input, addend and output for image 0. Image i is the
 * same data with its 20 interior rows rotated by 7 i (the layer is pixelwise, so its output rotates the same way).
 * Checked every pass: every byte of every image of Z (interiors against the expected outputs, borders / pitch
 * padding / the guard between images unchanged) and every byte of X and RS unchanged. Z's interiors poisoned
 * before each pass.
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

#include "add_data.h"  /* add_in, add_res, add_out (P8 image 0), add_w (logical weights) */
#include "add3_kernel.cc"

#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);

#define ADD_PL 4224                 /* one plane: 22 rows x 24 px x 8 ch */
#define ADD_BUF (32 * ADD_PL)       /* one buffer of one image: 135,168 B */
#define ADD_SZ ((ADD_BUF + 2 * 16384 + 63) & ~63L) /* image stride: 167,936 */

static int8_t *g_w;
static uint32_t s_rng = 12345u;

static void add_run(int8_t *x, int8_t *z, int8_t *res) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({ADD_COL0, ADD_COL0 + 3, 0, 6}, 4, 4);
    layer_add<<<mesh>>>(x, g_w, res, z);
}

/* image i: the base image with its interior rows rotated by 7 i (the borders and the gap are the base's) */
static int add_rot(int i, int r) { return (r + 7 * i) % ADD_NR; }

static void add_image(int8_t *dst, const int8_t *src, int i) {
    memcpy(dst, src, ADD_BUF);
    for (long q = 0; q < 32; q++)
        for (long r = 0; r < ADD_NR; r++)
            memcpy(dst + q * ADD_PL + (1 + r) * 192 + 8, src + q * ADD_PL + (1 + add_rot(i, r)) * 192 + 8, ADD_IPX);
}

/* interiors of all images, planes 0..31 := v */
static void add_poison(int8_t *Z, int v) {
    for (int i = 0; i < ADD_N; i++)
        for (long q = 0; q < 32; q++)
            for (long r = 1; r <= ADD_NR; r++)
                memset(Z + i * ADD_SZ + q * ADD_PL + r * 192 + 8, v, ADD_IPX);
}

/* differing bytes of n images (stride ADD_SZ): interior of the planes vs everything else */
static void add_cmp(const int8_t *got, const int8_t *want, long n, long *bad_in, long *bad_out) {
    for (long b = 0; b < n * ADD_SZ; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % ADD_SZ, rr = o % ADD_PL / 192, px = o % 192 / 8;
        ++*(o < ADD_BUF && rr >= 1 && rr <= ADD_NR && px >= 1 && px <= ADD_NR ? bad_in : bad_out);
    }
}

int main() {
    int8_t *X = (int8_t *)__Runtime_alloc_uncached((size_t)ADD_N * ADD_SZ);
    int8_t *RS = (int8_t *)__Runtime_alloc_uncached((size_t)ADD_N * ADD_SZ);
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)ADD_N * ADD_SZ);
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)4 * 2 * 8192);
    int8_t *eX = (int8_t *)malloc((size_t)ADD_N * ADD_SZ), *eRS = (int8_t *)malloc((size_t)ADD_N * ADD_SZ);
    int8_t *eZ = (int8_t *)malloc((size_t)ADD_N * ADD_SZ);
    if (!X || !RS || !Z || !g_w || !eX || !eRS || !eZ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    aiehlc_plan_arrange(1, add_w, g_w);
    for (int i = 0; i < ADD_N; i++) {
        int8_t *x = eX + i * ADD_SZ, *rs = eRS + i * ADD_SZ, *z = eZ + i * ADD_SZ;
        add_image(x, add_in, i);
        add_image(rs, add_res, i);
        add_image(z, add_out, i);
        memset(x + ADD_BUF, 0x5A, ADD_SZ - ADD_BUF);
        memset(rs + ADD_BUF, 0x5A, ADD_SZ - ADD_BUF);
        memset(z + ADD_BUF, 0x5A, ADD_SZ - ADD_BUF);
    }
    memcpy(X, eX, (size_t)ADD_N * ADD_SZ), memcpy(RS, eRS, (size_t)ADD_N * ADD_SZ), memcpy(Z, eZ, (size_t)ADD_N * ADD_SZ);
    add_poison(Z, 0x55);

    add_run(X, Z, RS); // the first launch is a plain one (image 0): it loads the kernel and the plan
    long zi = 0, zo = 0;
    add_cmp(Z, eZ, 1, &zi, &zo);
    printf("[add] plain launch, image 0: %ld bad interior bytes, %ld bad other bytes\n", zi, zo);
    long fail = zi + zo;

    __Runtime_plan_image_buffer(X, (size_t)ADD_SZ);
    __Runtime_plan_image_buffer(RS, (size_t)ADD_SZ);
    __Runtime_plan_image_buffer(Z, (size_t)ADD_SZ);
    double us = 0;
    for (int pass = 0; pass < ADD_PASSES; pass++) {
        add_poison(Z, 0x55 + pass);
        XTime t0, t1;
        XTime_GetTime(&t0);
        __Runtime_plan_image_group(ADD_N);
        add_run(X, Z, RS);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / ADD_N;
        zi = zo = 0;
        long xi = 0, xo = 0, ri = 0, ro = 0;
        add_cmp(Z, eZ, ADD_N, &zi, &zo);
        add_cmp(X, eX, ADD_N, &xi, &xo);
        add_cmp(RS, eRS, ADD_N, &ri, &ro);
        printf("[add] N=%d pass %d: %.1f us/image; bad bytes: Z interior %ld, Z other %ld, X %ld, RS %ld\n", ADD_N,
               pass, a, zi, zo, xi + xo, ri + ro);
        fail += zi + zo + xi + xo + ri + ro;
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY add N=%d: %.1f us per image (mean of passes 1-%d)\n", ADD_N, us / (ADD_PASSES - 1),
           ADD_PASSES - 1);
    printf("GOLDEN %s: add N=%d, %d passes, every byte of X / RS / Z checked\n", fail ? "FAIL" : "PASS", ADD_N,
           ADD_PASSES);
    return fail ? 1 : 0;
}
