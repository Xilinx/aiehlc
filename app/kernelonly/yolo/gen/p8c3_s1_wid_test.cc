/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * p8c3: YOLO engine layer 117 in place on the engine's P8 batch buffers (p8c3_kernel.cc).
 * Input buffer: N images at stride SI, each [8 planes][22][24][8] (zero-point -121 borders). Output buffer: N images
 * at stride SI, each [8 planes][22][24][8] (zero-point -122 borders). Layer 117 has no concat partner planes.
 * Image i = the 20 distinct images of the c3g tests (p8c3_data.h), each with its own golden output.
 * Every pass: the interiors of the output are poisoned (0x55), then the N images run as ONE host launch group.
 * Checked every pass: every byte of both buffers of every image (interior against the golden output; borders,
 * pitch padding, the gaps between images, and the input buffer unchanged).
 *   build: AIEHLC_BIN=... build.sh <name> app/kernelonly/yolo/gen/p8c3_test.cc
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
#ifndef P8C3_COL0
#define P8C3_COL0 7
#endif
#ifndef P8C3_N
#define P8C3_N 20
#endif
#define P8C3_PASSES 4

#include <string.h>
#include "c3_data.h"    /* c3_w (test-packed weights of layer 117), c3_B / c3_M / c3_lut in c3_params.h */
#include "p8c3_data.h"  /* p8c3_in, p8c3_ref: 20 input / golden output P8 images */
#include "p8c3_s1_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define P8C3_PLANE 4224L            /* 22 rows x 24 px x 8 ch */
#define P8C3_IMG (8 * P8C3_PLANE)   /* one image: 8 planes */
#define P8C3_GUARD 16384L           /* the engine's per-image guard */
#define P8C3_S ((P8C3_IMG + 2 * P8C3_GUARD + 63) & ~63L)
#define P8C3_ZP_IN (-121)
#define P8C3_ZP_OUT (-122)
#define P8C3_ALL (P8C3_N * P8C3_S)

static int8_t *g_w;

static void p8c3_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({P8C3_COL0, P8C3_COL0 + 3, 0, 6}, 4, 4);
    layer_p8c3<<<mesh>>>(x, g_w, z);
}

/* interiors (rows 1..20, px 1..20) of all 8 planes of an image := v */
static void p8c3_poison(int8_t *img, int v) {
    for (long q = 0; q < 8; q++)
        for (long r = 0; r < 20; r++)
            memset(img + q * P8C3_PLANE + (1 + r) * 192 + 8, v, 160); /* px 1..20 x 8 ch */
}

/* differing bytes of n images at stride s; interior = rows 1..20, px 1..20 of the 8 planes */
static void p8c3_cmp(const int8_t *got, const int8_t *want, long n, long *bad_in, long *bad_out, long *first_o) {
    for (long b = 0; b < n * P8C3_S; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % P8C3_S;
        const long rr = o % P8C3_PLANE / 192, px = o % 192 / 8;
        const int interior = o < P8C3_IMG && rr >= 1 && rr <= 20 && px >= 1 && px <= 20;
        if (interior) {
            if (*bad_in == 0)
                *first_o = b;
            ++*bad_in;
        } else {
            ++*bad_out;
        }
    }
}

/* the expected image: data (IMG bytes) followed by the 0x5A gap up to the stride */
static void p8c3_make(int8_t *dst, const int8_t *img) {
    memcpy(dst, img, P8C3_IMG);
    memset(dst + P8C3_IMG, 0x5A, P8C3_S - P8C3_IMG);
}

int main() {
    /* the weights: arranged once, as the c3g tests */
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)sizeof(c3_w) * 4);
    memcpy(g_w, c3_w, sizeof(c3_w)); /* DIAG wkeep: identity arrange */

    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)P8C3_ALL); /* input P8 batch buffer */
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)P8C3_ALL); /* output P8 batch buffer */
    int8_t *eP = (int8_t *)malloc((size_t)P8C3_ALL);
    int8_t *eZ = (int8_t *)malloc((size_t)P8C3_ALL);
    if (!P || !Z || !eP || !eZ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    for (int i = 0; i < P8C3_N; i++) {
        p8c3_make(eP + (long)i * P8C3_S, p8c3_in + (long)i * P8C3_IMG);
        p8c3_make(eZ + (long)i * P8C3_S, p8c3_ref + (long)i * P8C3_IMG);
    }
    memcpy(P, eP, (size_t)P8C3_ALL);
    memcpy(Z, eZ, (size_t)P8C3_ALL);
    for (int i = 0; i < P8C3_N; i++)
        p8c3_poison(Z + (long)i * P8C3_S, 0x55);

    p8c3_run(P, Z); /* the first launch is a plain one (image 0): it loads the kernel and the plan */
    long bi = 0, bo = 0, first = -1, pi = 0, po = 0, pf = -1;
    p8c3_cmp(Z, eZ, 1, &bi, &bo, &first);
    p8c3_cmp(P, eP, 1, &pi, &po, &pf);
    printf("[p8c3] plain launch, image 0: output %ld bad interior bytes, %ld bad other bytes; input %ld / %ld\n", bi,
           bo, pi, po);
    long fail = bi + bo + pi + po;

    __Runtime_plan_image_buffer(P, (size_t)P8C3_S);
    __Runtime_plan_image_buffer(Z, (size_t)P8C3_S);
    double us = 0;
    for (int pass = 0; pass < P8C3_PASSES; pass++) {
        for (int i = 0; i < P8C3_N; i++)
            p8c3_poison(Z + (long)i * P8C3_S, 0x55);
        XTime t0, t1;
        XTime_GetTime(&t0);
        __Runtime_plan_image_group(P8C3_N);
        p8c3_run(P, Z); /* layer 117: P -> Z, N images in one launch group */
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / P8C3_N;
        long oi = 0, oo = 0, ii = 0, io = 0, f1 = -1, f2 = -1;
        p8c3_cmp(Z, eZ, P8C3_N, &oi, &oo, &f1);
        p8c3_cmp(P, eP, P8C3_N, &ii, &io, &f2);
        printf("[p8c3] N=%d pass %d: %.1f us/image; bad bytes: output interior %ld, output other %ld, input %ld / %ld\n",
               P8C3_N, pass, a, oi, oo, ii, io);
        if (oi && f1 >= 0)
            printf("[p8c3]   first bad output interior byte: image %ld, offset %ld\n", f1 / P8C3_S, f1 % P8C3_S);
        fail += oi + oo + ii + io;
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY p8c3 layer 117 N=%d: %.1f us per image (mean of passes 1-%d)\n", P8C3_N,
           us / (P8C3_PASSES - 1), P8C3_PASSES - 1);
    printf("GOLDEN %s: p8c3 layer 117 N=%d, %d passes, every byte of the input and output P8 buffers checked\n",
           fail ? "FAIL" : "PASS", P8C3_N, P8C3_PASSES);
    return fail ? 1 : 0;
}
