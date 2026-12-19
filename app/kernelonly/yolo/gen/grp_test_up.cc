/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launch groups of the generated YOLO engine upsample kernel (ye_gen_up_kernel.cc, the kernel of test_gen_up.cc):
 * the YT_B images are launched as groups of GRP_N (--define GRP_N=10 for ten), one host call per group. The
 * group form of the input is aiehlc_plan_arrange_group (one image of a group per launch, column regions
 * interleaved); __Runtime_plan_group(n, x, image, region) makes the next call run n launches. The output is a
 * ring of R = 2 n launches (__Runtime_plan_out_ring): the output block b (64512 B, 16 per tensor in this
 * geometry: the host's output BDs) of the launch in ring slot s sits at (b * R + s) * 64512. A launch's slot is
 * its number (launches since the first, plain, one) mod R. Each call's outputs are checked after the next call
 * returned (its slots are then not written again until the call after next).
 *   source script/aiehlc.sh --aie-version 5 --runtime-source-file app/kernelonly/yolo/gen/grp_test_up.cc
 *   (--define GRP_N=10 for groups of ten; the default geometry is test_gen_up.cc's, layer 57)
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
#define GRP_N 4
#endif

#include "ye_gen_up_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_group(int n, void *base, size_t image, size_t region);
void __Runtime_plan_out_ring(void *base, size_t bytes, int n);
#ifdef __has_include
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
int aiehlc_plan_arrange_group(int arg, int n, const void *src, long src_bytes, void *dst);
#define AIEHLC_PLAN_GROUP_REGION(arg) 67584L
#endif
#else
int aiehlc_plan_arrange_group(int arg, int n, const void *src, long src_bytes, void *dst);
#define AIEHLC_PLAN_GROUP_REGION(arg) 67584L
#endif

#define YT_IN ((long)YG_CB * YG_IR * YG_IB)
#define YT_OUT ((long)YG_CB * YG_OR * YG_OB)
#define GRP_R (2 * GRP_N)  /* the output ring: two host calls of launches */
#define GRP_BLK 64512L     /* one output BD's block: 8 iterations of 8064 B (host.cc, multidim_ooo, iter 8) */
#define GRP_G (YT_B / GRP_N)
#define GRP_PASSES 4

static void yt_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({YG_COL0, YG_COL0 + 3, 0, 6}, 4, 4);
    layer_up<<<mesh>>>(x, z);
}

static void grp_run(int8_t *xgrp, int8_t *z) {
    __Runtime_plan_group(GRP_N, xgrp, (size_t)YT_IN, (size_t)AIEHLC_PLAN_GROUP_REGION(0));
    yt_run(xgrp, z);
}

// bad pixels of one launch: output in ring slot `slot` vs the reference of image x (as test_gen_up.cc)
static long check_launch(const int8_t *ring, const int8_t *x, long slot) {
    long bad = 0;
    for (long cb = 0; cb < YG_CB; cb++)
        for (long r = 0; r < YG_OR; r++)
            for (long p = 0; p < 2 * YG_H + 2; p++) {
                const long X = (cb * YG_OR + r) * YG_OB + p * 8; // byte offset in the output tensor
                const long b = X / GRP_BLK, r0 = X % GRP_BLK;
                const int8_t *got = ring + (b * GRP_R + slot) * GRP_BLK + r0;
                const int8_t *want = x + (cb * YG_IR + (r + 1) / 2) * YG_IB + ((p + 1) / 2) * 8;
                bad += memcmp(got, want, 8) != 0;
            }
    return bad;
}

int main() {
    if (YT_OUT % GRP_BLK != 0 || YT_B % GRP_N != 0) {
        printf("GOLDEN FAIL: geometry: output %ld B not whole blocks, or %d images not a multiple of %d\n",
               YT_OUT, YT_B, GRP_N);
        return 1;
    }
    int8_t *xs = (int8_t *)__Runtime_alloc_uncached((size_t)YT_B * YT_IN); // the images, contiguous
    for (int b = 0; b < YT_B; b++) {
        uint32_t s = 77u + 13u * (uint32_t)b;
        for (long i = 0; i < YT_IN; i++)
            s = s * 1664525u + 1013904223u, xs[(long)b * YT_IN + i] = (int8_t)(s >> 24);
    }
    int8_t *yr = (int8_t *)__Runtime_alloc_uncached((size_t)GRP_R * YT_OUT); // the output ring
    memset(yr, 0x55, (size_t)GRP_R * YT_OUT);
    __Runtime_plan_out_ring(yr, (size_t)GRP_R * YT_OUT, GRP_R);
    // the group inputs: GRP_N images per group in aiehlc_plan_arrange_group's layout
    int8_t *xg[GRP_G];
    for (int g = 0; g < GRP_G; g++) {
        xg[g] = (int8_t *)__Runtime_alloc_uncached((size_t)GRP_N * YT_IN);
        if (aiehlc_plan_arrange_group(0, GRP_N, xs + (long)g * GRP_N * YT_IN, YT_IN, xg[g])) {
            printf("GOLDEN FAIL: grp_test_up: the plan has no group form for the input\n");
            return 1;
        }
    }
    yt_run(xs, yr); // the first launch is a plain one: it starts the cores (ring slot 0)
    long L = 1;     // launches so far: the next launch's ring slot is L % GRP_R

    // calls: GRP_PASSES x GRP_G group calls, then one extra group call that makes the last call's output final
    const int calls = GRP_PASSES * GRP_G;
    long slot0[GRP_PASSES * GRP_G + 1];
    double ptime[GRP_PASSES] = {0};
    long pbad[GRP_PASSES] = {0};
    for (int c = 0; c <= calls; c++) {
        const int g = c % GRP_G;
        slot0[c] = L;
        XTime t0, t1;
        XTime_GetTime(&t0);
        grp_run(xg[g], yr);
        XTime_GetTime(&t1);
        L += GRP_N;
        if (c < calls)
            ptime[c / GRP_G] += 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
        if (c >= 1 && c - 1 < calls) { // the previous call's outputs (its slots are not written by this call)
            const int pc = c - 1, pg = pc % GRP_G, pp = pc / GRP_G;
            for (int i = 0; i < GRP_N; i++)
                pbad[pp] += check_launch(yr, xs + ((long)pg * GRP_N + i) * YT_IN, (slot0[pc] + i) % GRP_R);
        }
    }
    long fail = 0;
    double sum = 0;
    for (int p = 0; p < GRP_PASSES; p++) {
        const double us = 1000.0 * ptime[p] / YT_B;
        printf("[grp] N=%d: %.1f us per image, %ld bad pixels (pass %d, %d calls)\n", GRP_N, us, pbad[p], p,
               GRP_G);
        fail += pbad[p];
        if (p >= 1)
            sum += us;
    }
    printf("PERF SUMMARY grp_up N=%d: %.1f us per image (mean of passes 1-%d)\n", GRP_N,
           sum / (GRP_PASSES - 1), GRP_PASSES - 1);
    printf("GOLDEN %s: grp_up N=%d\n", fail ? "FAIL" : "PASS", GRP_N);
    return fail ? 1 : 0;
}
