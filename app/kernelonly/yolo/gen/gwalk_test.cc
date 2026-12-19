/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * gwalk: the grouped in-place copy of gwalk_kernel.cc on P8 batch buffers (layer 115 geometry).
 * N images (GW_N, default 20) at stride SI in the input and output buffers, each [8 planes][42][48][8] with a
 * zero-point border (-121 in, -122 out) and the 0x5A gap. Image i has the data of distinct image i % 4.
 * Expected output: the interior (padded rows 1..40, px 1..40, all planes) equals the input interior at the same byte
 * offset; the output border stays the zero point. Checked every pass: every byte of both buffers of every image.
 *   build: AIEHLC_BIN=... build.sh <name> app/kernelonly/yolo/gen/gwalk_test.cc [--define GW_R=2]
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
#ifndef GW_COL0
#define GW_COL0 7
#endif
#ifndef GW_N
#define GW_N 20
#endif
#define GW_PASSES 4
#include "gwalk_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);

#define GW_PLANE 16128L             /* 42 padded rows x 48 px x 8 ch */
#define GW_IMG (8 * GW_PLANE)       /* one image: 8 planes */
#define GW_GUARD 16384L             /* the engine's per-image guard */
#define GW_S ((GW_IMG + 2 * GW_GUARD + 63) & ~63L)
#define GW_ZP_IN (-121)
#define GW_ZP_OUT (-122)
#define GW_ALL (GW_N * GW_S)
#define GW_NDISTINCT 4

static int8_t gw_in[GW_NDISTINCT][GW_IMG];

/* the interior of an image: padded rows 1..40, px 1..40 (bytes 8..327 of a 384 B row), all 8 planes */
static int gw_interior(long o) {
    if (o >= GW_IMG)
        return 0;
    const long rr = o % GW_PLANE / 384, b = o % 384;
    return rr >= 1 && rr <= 40 && b >= 8 && b < 328;
}

static void gw_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({GW_COL0, GW_COL0 + 3, 0, 6}, 4, 4);
    gwalk<<<mesh>>>(x, z);
}

static void gw_poison(int8_t *img) {
    for (long o = 0; o < GW_IMG; o++)
        if (gw_interior(o))
            img[o] = 0x55;
}

/* differing bytes of n images at stride s: interior of the output vs the expected interior, else the border/gap */
static void gw_cmp(const int8_t *got, const int8_t *want, long n, long *bad_in, long *bad_out, long *first) {
    for (long b = 0; b < n * GW_S; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % GW_S;
        if (gw_interior(o)) {
            if (*bad_in == 0)
                *first = b;
            ++*bad_in;
        } else {
            ++*bad_out;
        }
    }
}

int main() {
    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)GW_ALL); /* input P8 batch buffer */
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)GW_ALL); /* output P8 batch buffer */
    int8_t *eP = (int8_t *)malloc((size_t)GW_ALL);
    int8_t *eZ = (int8_t *)malloc((size_t)GW_ALL);
    if (!P || !Z || !eP || !eZ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    uint32_t seed = 12345u;
    for (int d = 0; d < GW_NDISTINCT; d++)
        for (long o = 0; o < GW_IMG; o++) {
            seed = seed * 1664525u + 1013904223u;
            gw_in[d][o] = (int8_t)(seed >> 24);
        }
    for (int i = 0; i < GW_N; i++) {
        int8_t *ip = eP + (long)i * GW_S, *iz = eZ + (long)i * GW_S;
        const int8_t *src = gw_in[i % GW_NDISTINCT];
        memcpy(ip, src, GW_IMG);
        memset(ip + GW_IMG, 0x5A, GW_S - GW_IMG);
        for (long o = 0; o < GW_IMG; o++)
            iz[o] = gw_interior(o) ? src[o] : (int8_t)GW_ZP_OUT;
        memset(iz + GW_IMG, 0x5A, GW_S - GW_IMG);
    }
    memcpy(P, eP, (size_t)GW_ALL);
    memcpy(Z, eZ, (size_t)GW_ALL);
    for (int i = 0; i < GW_N; i++)
        gw_poison(Z + (long)i * GW_S);

    gw_run(P, Z); /* the first launch is a plain one (image 0): it loads the kernel and the plan */
    long bi = 0, bo = 0, first = -1, pi = 0, po = 0, pf = -1;
    gw_cmp(Z, eZ, 1, &bi, &bo, &first);
    gw_cmp(P, eP, 1, &pi, &po, &pf);
    printf("[gwalk] plain launch, image 0: output %ld bad interior bytes, %ld bad other bytes; input %ld / %ld\n", bi,
           bo, pi, po);
    long fail = bi + bo + pi + po;

    __Runtime_plan_image_buffer(P, (size_t)GW_S);
    __Runtime_plan_image_buffer(Z, (size_t)GW_S);
    double us = 0;
    for (int pass = 0; pass < GW_PASSES; pass++) {
        for (int i = 0; i < GW_N; i++)
            gw_poison(Z + (long)i * GW_S);
        XTime t0, t1;
        XTime_GetTime(&t0);
        __Runtime_plan_image_group(GW_N);
        gw_run(P, Z);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / GW_N;
        long oi = 0, oo = 0, ii = 0, io = 0, f1 = -1, f2 = -1;
        gw_cmp(Z, eZ, GW_N, &oi, &oo, &f1);
        gw_cmp(P, eP, GW_N, &ii, &io, &f2);
        printf("[gwalk] N=%d pass %d: %.1f us/image; bad bytes: output interior %ld, output other %ld, input %ld / %ld\n",
               GW_N, pass, a, oi, oo, ii, io);
        if (oi && f1 >= 0)
            printf("[gwalk]   first bad output interior byte: image %ld, offset %ld\n", f1 / GW_S, f1 % GW_S);
        fail += oi + oo + ii + io;
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY gwalk layer 115 geometry GW_R=%d N=%d: %.1f us per image (mean of passes 1-%d)\n", GW_R, GW_N,
           us / (GW_PASSES - 1), GW_PASSES - 1);
    printf("GOLDEN %s: gwalk N=%d, %d passes, every byte of the input and output P8 buffers checked\n",
           fail ? "FAIL" : "PASS", GW_N, GW_PASSES);
    return fail ? 1 : 0;
}
