/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * r18_stem: the ResNet-18 stem member (r18_stem_kernel.cc: conv1 7x7 stride 2 with the max pool 3x3 stride 2 fused)
 * on the buffers a chain would give it, data from inst_data.h / inst_params.h (r18_stem_gen_data.py).
 * Input buffer: N staged images at stride R18S_SX, each [232 rows][232 px][4] (TVM's zero-point padded [230][230][3]
 *   input at px 2 .. 231 of rows 0 .. 229; channel 3 = 0, margins = the zero point).
 * Output buffer: N P8 images at stride R18S_SZ, each [8 planes][58][64][8] (-128 border, interior px 1 .. 56) --
 *   the input image of the 3x3 layers at 56 px (layer 2 of net_r18.py).
 * Image i uses data image i % R18S_D_IMAGES (each one a TVM run: input of call 1, output of call 2).
 * Every pass: the output interiors are poisoned, then the N images run as ONE launch group; every byte of both
 * buffers of every image is checked.
 * The member API (a chain calls it; main() exists only when NET_CHAIN is not defined):
 *   r18_stem_member_init()                 once: the filter (arranged for the plan)
 *   r18_stem_member_fill(x, sx, n)         the staged input images (image i at x + i * sx)
 *   r18_stem_member_poison(z, sz, n, v)    the interiors of the 8 output planes of n images := v
 *   r18_stem_member_launch(x, z, n)        one group of n images
 *   r18_stem_member_check(z, sz, n)        bad bytes of the output images against the goldens
 *   build: AIEHLC_PLAN_INPLACE=1 AIEHLC_HALO_INPUT_WINDOW=1 AIEHLC_DM_MIN_STACK=2048 build4.sh <name> <this file>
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
#ifndef R18S_COL0
#define R18S_COL0 7
#endif
#ifndef R18S_N
#define R18S_N 2
#endif
#ifndef R18S_PASSES
#define R18S_PASSES 4
#endif

#include "inst_data.h"   /* inst_w, inst_xs, inst_refs */
#include "inst_params.h" /* R18S_D_*, inst_p */
#include "r18_stem_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define R18S_XIMG (232L * 928)           /* staged image bytes */
#define R18S_ZPITCH 512L                 /* output row bytes: 64 px x 8 ch */
#define R18S_ZPLANE (58 * R18S_ZPITCH)
#define R18S_ZIMG (8 * R18S_ZPLANE)
#define R18S_GUARD 16384L
#define R18S_SX ((R18S_XIMG + 2 * R18S_GUARD + 63) & ~63L)
#define R18S_SZ ((R18S_ZIMG + 2 * R18S_GUARD + 63) & ~63L)
#define R18S_IN3 (230L * 230 * 3)        /* one data image of inst_xs */

static int8_t *g_r18s_w;

static void r18s_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
#ifdef NET_CHAIN /* a chain: one spare column left of the mesh grants the control spine */
    aieMesh mesh = device.partition({R18S_COL0 - 1, R18S_COL0 + 3, 0, 6}, 4, 4);
#else
    aieMesh mesh = device.partition({R18S_COL0, R18S_COL0 + 3, 0, 6}, 4, 4);
#endif
    r18_stem_layer<<<mesh>>>(x, g_r18s_w, z);
}

/* ---- member API ---- */
static int r18_stem_member_init(void) {
    g_r18s_w = (int8_t *)__Runtime_alloc_uncached((size_t)sizeof(inst_w) * 4);
    if (!g_r18s_w)
        return 1;
    aiehlc_plan_arrange(1, inst_w, g_r18s_w);
    return 0;
}

/* the staged image of data image v: the zero point everywhere, channel 3 = 0, the data at px 2 .. 231 */
static void r18s_stage(int8_t *dst, int v) {
    memset(dst, R18S_D_ZP_IN, (size_t)R18S_XIMG);
    const int8_t *src = inst_xs + (long)v * R18S_IN3;
    for (int r = 0; r < 230; r++)
        for (int p = 0; p < 230; p++) {
            int8_t *d = dst + ((long)r * 232 + p + 2) * 4;
            d[0] = src[((long)r * 230 + p) * 3], d[1] = src[((long)r * 230 + p) * 3 + 1];
            d[2] = src[((long)r * 230 + p) * 3 + 2], d[3] = 0;
        }
}

static void r18_stem_member_fill(int8_t *x, long sx, int n) {
    for (int i = 0; i < n; i++)
        r18s_stage(x + (long)i * sx, i % R18S_D_IMAGES);
}

static void r18_stem_member_poison(int8_t *z, long sz, int n, int v) {
    for (int i = 0; i < n; i++)
        for (long q = 0; q < 8; q++)
            for (long r = 0; r < 56; r++)
                memset(z + (long)i * sz + q * R18S_ZPLANE + (1 + r) * R18S_ZPITCH + 8, v, 56 * 8);
}

static int r18_stem_member_launch(int8_t *x, int8_t *z, int n) {
    __Runtime_plan_image_group(n); /* n <= 1: a plain launch */
    r18s_run(x, z);
    return 0;
}

static long r18_stem_member_check(const int8_t *z, long sz, int n) {
    long bad = 0;
    int shown = 0;
    for (int i = 0; i < n; i++) {
        const int8_t *want = inst_refs + (long)(i % R18S_D_IMAGES) * R18S_ZIMG, *got = z + (long)i * sz;
        for (long b = 0; b < R18S_ZIMG; b++) {
            if (got[b] == want[b])
                continue;
            bad++;
            if (shown++ < 10)
                printf("[r18_stem]   mismatch image %d, plane %ld, row %ld, px %ld, ch %ld: got %d want %d\n", i,
                       b / R18S_ZPLANE, b % R18S_ZPLANE / R18S_ZPITCH - 1, b % R18S_ZPITCH / 8 - 1, b % 8, got[b], want[b]);
        }
    }
    return bad;
}

#ifndef NET_CHAIN
/* differing bytes of a whole buffer against its expected copy */
static long r18s_diff(const int8_t *a, const int8_t *b, long n) {
    long bad = 0;
    for (long i = 0; i < n; i++)
        bad += a[i] != b[i];
    return bad;
}

int main() {
    const long allx = (long)R18S_N * R18S_SX, allz = (long)R18S_N * R18S_SZ;
    int8_t *X = (int8_t *)__Runtime_alloc_uncached((size_t)allx), *Z = (int8_t *)__Runtime_alloc_uncached((size_t)allz);
    int8_t *eX = (int8_t *)malloc((size_t)allx), *eZ = (int8_t *)malloc((size_t)allz);
    if (r18_stem_member_init() || !X || !Z || !eX || !eZ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    memset(eX, 0x5A, (size_t)allx), memset(eZ, 0x5A, (size_t)allz);
    r18_stem_member_fill(eX, R18S_SX, R18S_N);
    for (int i = 0; i < R18S_N; i++)
        memcpy(eZ + (long)i * R18S_SZ, inst_refs + (long)(i % R18S_D_IMAGES) * R18S_ZIMG, R18S_ZIMG);
    memcpy(X, eX, (size_t)allx), memcpy(Z, eZ, (size_t)allz);
    r18_stem_member_poison(Z, R18S_SZ, R18S_N, 0x55);

    r18_stem_member_launch(X, Z, 1); /* the first launch is a plain one (image 0): it loads the kernel and the plan */
    long fail = r18_stem_member_check(Z, R18S_SZ, 1) + r18s_diff(X, eX, R18S_SX);
    printf("[r18_stem] plain launch, image 0: %ld bad bytes (output image and input image)\n", fail);

    __Runtime_plan_image_buffer(X, (size_t)R18S_SX);
    __Runtime_plan_image_buffer(Z, (size_t)R18S_SZ);
    double us = 0;
    for (int pass = 0; pass < R18S_PASSES; pass++) {
        r18_stem_member_poison(Z, R18S_SZ, R18S_N, 0x55);
        XTime t0, t1;
        XTime_GetTime(&t0);
        r18_stem_member_launch(X, Z, R18S_N);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / R18S_N;
#ifdef R18S_STAMPO /* the kernel's cycle totals of invocation R18S_STAMPO: first 40 output bytes of every core, next image */
        if (pass == 0 && R18S_STAMPO < R18S_N)
            for (int pm = 0; pm < 4; pm++)
                for (int pn = 0; pn < 4; pn++) {
                    unsigned v[10];
                    memcpy(v, Z + (long)R18S_STAMPO * R18S_SZ + 520 + pn * 59392L + pm * 112L, 40);
                    printf("[stamp] core pm %d pn %d: TOT %u GAP %u XLD %u CPY %u MAC %u REQ %u POOL %u ZST %u ZCM %u OTH %u\n",
                           pm, pn, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9]);
                }
#endif
        const long bz = r18s_diff(Z, eZ, allz), bx = r18s_diff(X, eX, allx);
        if (bz)
            r18_stem_member_check(Z, R18S_SZ, R18S_N);
        printf("[r18_stem] N=%d pass %d: %.1f us/image; bad bytes: output buffer %ld, input buffer %ld\n", R18S_N, pass, a,
               bz, bx);
        fail += bz + bx;
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY r18_stem layer 0+1 N=%d: %.1f us per image (mean of passes 1-%d)\n", R18S_N,
           us / (R18S_PASSES - 1), R18S_PASSES - 1);
    printf("GOLDEN %s: r18_stem (conv1 + max pool) N=%d, %d passes, every byte of the input and output buffers checked\n",
           fail ? "FAIL" : "PASS", R18S_N, R18S_PASSES);
    return fail ? 1 : 0;
}
#endif
