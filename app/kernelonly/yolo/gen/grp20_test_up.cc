/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * A whole batch per host call: the generated YOLO engine upsample kernel (ye_gen_up_kernel.cc, the kernel of
 * test_gen_up.cc) on YT_B = 20 images, GRP_N images per launch group (default 20 = the whole batch).
 * The images lie back to back as they are (no arrangement): __Runtime_plan_group_stride(n, x, image) makes the
 * input shim BDs read the n images in one transfer. The output is one group buffer of n images,
 * __Runtime_plan_out_group: output block b (64512 B, one output BD's area per launch) of image i sits at
 * (b * n + i) * 64512. A BD's iteration field (64) holds 8 launches of this kernel, so the runtime serves the
 * group in chunks (n = 20: 4 x 5) inside the call.
 * Checked: every output byte the kernel defines (pixels 0 .. 46 of the 48 per row; pixel 47 is never written by
 * the kernel) of every image of every call, against the image's own input; the group buffer is poisoned before
 * every call. Then the same images one launch each (N = 1, same session) as the reference time.
 *   source script/aiehlc.sh --aie-version 5 --runtime-source-file app/kernelonly/yolo/gen/grp20_test_up.cc
 *   (--define GRP_N=10 for groups of ten)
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
#define YG_CB 64
#ifndef YG_H
#define YG_H 20
#endif
#ifndef YG_IP
#define YG_IP 24
#endif
#ifndef YG_OP
#define YG_OP 48
#endif
#ifndef YG_LP
#define YG_LP 4
#endif
#ifndef YG_SR
#define YG_SR 21
#endif
#ifndef YG_COL0
#define YG_COL0 7
#endif
#define YG_IR (YG_H + 2)
#define YG_IB (YG_IP * 8)
#define YG_OR (2 * YG_H + 2)
#define YG_OB (YG_OP * 8)
#define YG_PPC (YG_CB / 16)
#define OPTS_ROW {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 2}
#ifndef YT_B
#define YT_B 20
#endif
#ifndef GRP_N
#define GRP_N 20
#endif

#include "ye_gen_up_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_group_stride(int n, void *base, size_t image);
void __Runtime_plan_out_group(void *base, size_t bytes);

#define YT_IN ((long)YG_CB * YG_IR * YG_IB)
#define YT_OUT ((long)YG_CB * YG_OR * YG_OB)
#define GRP_BLK 64512L /* one output BD's area per launch: 8 iterations of 8064 B (host.cc, multidim_ooo, iter 8) */
#define GRP_G (YT_B / GRP_N)
#define GRP_PASSES 4
#define REF_PASSES 3
#define GRP_PIX (2 * YG_IP - 1) /* output pixels the kernel writes per row: 0 .. 2 YG_IP - 2 */

static void yt_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({YG_COL0, YG_COL0 + 3, 0, 6}, 4, 4);
    layer_up<<<mesh>>>(x, z);
}

// bad pixels of image i of a group buffer (n images) against its input x
static long check_image(const int8_t *grp, long n, long i, const int8_t *x) {
    long bad = 0;
    for (long cb = 0; cb < YG_CB; cb++)
        for (long r = 0; r < YG_OR; r++)
            for (long p = 0; p < GRP_PIX && p < YG_OP; p++) {
                const long X = (cb * YG_OR + r) * YG_OB + p * 8; // byte offset in one image's output
                const int8_t *got = grp + ((X / GRP_BLK) * n + i) * GRP_BLK + X % GRP_BLK;
                const int8_t *want = x + (cb * YG_IR + (r + 1) / 2) * YG_IB + ((p + 1) / 2) * 8;
                bad += memcmp(got, want, 8) != 0;
            }
    return bad;
}

int main() {
    if (YT_OUT % GRP_BLK != 0 || YT_B % GRP_N != 0) {
        printf("GOLDEN FAIL: geometry: output %ld B not whole blocks, or %d images not a multiple of %d\n", YT_OUT,
               YT_B, GRP_N);
        return 1;
    }
    int8_t *xs = (int8_t *)__Runtime_alloc_uncached((size_t)YT_B * YT_IN); // the images, back to back
    for (int b = 0; b < YT_B; b++) {
        uint32_t s = 77u + 13u * (uint32_t)b;
        for (long i = 0; i < YT_IN; i++)
            s = s * 1664525u + 1013904223u, xs[(long)b * YT_IN + i] = (int8_t)(s >> 24);
    }
    int8_t *yg = (int8_t *)__Runtime_alloc_uncached((size_t)GRP_N * YT_OUT); // the group buffer
    int8_t *zp[YT_B];                                                     // per-image outputs (N = 1)
    for (int b = 0; b < YT_B; b++)
        zp[b] = (int8_t *)__Runtime_alloc_uncached((size_t)YT_OUT);
    __Runtime_plan_out_group(yg, (size_t)YT_OUT);
    yt_run(xs, zp[0]); // the first launch is a plain one: it starts the cores

    long fail = 0;
    double gsum = 0;
    for (int pass = 0; pass < GRP_PASSES; pass++) {
        double ms = 0;
        long bad = 0;
        for (int g = 0; g < GRP_G; g++) {
            memset(yg, 0x55, (size_t)GRP_N * YT_OUT);
            int8_t *x = xs + (long)g * GRP_N * YT_IN;
            XTime t0, t1;
            XTime_GetTime(&t0);
            __Runtime_plan_group_stride(GRP_N, x, (size_t)YT_IN);
            yt_run(x, yg);
            XTime_GetTime(&t1);
            ms += 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
            for (int i = 0; i < GRP_N; i++)
                bad += check_image(yg, GRP_N, i, x + (long)i * YT_IN);
        }
        printf("[grp20] N=%d pass %d: %.1f us per image, %ld bad pixels (%d calls)\n", GRP_N, pass,
               1000.0 * ms / YT_B, bad, GRP_G);
        fail += bad;
        if (pass >= 1)
            gsum += 1000.0 * ms / YT_B;
    }
    __Runtime_plan_group_stride(0, 0, 0);

    double rbest = 1e18;
    for (int pass = 0; pass < REF_PASSES; pass++) { // N = 1: one launch per image, per-image outputs
        for (int b = 0; b < YT_B; b++)
            memset(zp[b], 0x55, (size_t)YT_OUT);
        XTime t0, t1;
        XTime_GetTime(&t0);
        for (int b = 0; b < YT_B; b++)
            yt_run(xs + (long)b * YT_IN, zp[b]);
        XTime_GetTime(&t1);
        const double us = 1000.0 * 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND / YT_B;
        long bad = 0;
        for (int b = 0; b < YT_B; b++) // a plain launch's output is the group layout with n = 1
            bad += check_image(zp[b], 1, 0, xs + (long)b * YT_IN);
        printf("[grp20] N=1 pass %d: %.1f us per image, %ld bad pixels\n", pass, us, bad);
        fail += bad;
        if (us < rbest)
            rbest = us;
    }
    printf("PERF SUMMARY grp20_up N=%d: %.1f us per image (mean of passes 1-%d); N=1: %.1f us per image\n", GRP_N,
           gsum / (GRP_PASSES - 1), GRP_PASSES - 1, rbest);
    printf("GOLDEN %s: grp20_up N=%d, %d images x %d passes + N=1 x %d passes\n", fail ? "FAIL" : "PASS", GRP_N, YT_B,
           GRP_PASSES, REF_PASSES);
    return fail ? 1 : 0;
}
