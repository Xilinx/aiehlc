/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Member form of r18_s2_test.cc (net_gen3 chains, stage S2R step R5): one ResNet-18 stride-2 layer (family r18_s2:
 * 3x3 s2, or the 1x1 s2 downsample as centre-tap weights) behind the member API a chain calls.
 *   r18_s2_member_init()                      once: the weights
 *   r18_s2_member_fill(x, sx, n)              the layer's input images, when the member is the chain's first reader:
 *                                             image i = chain_in image i modulo the images the chain wrote there
 *   r18_s2_member_poison(z, sz, n, v)         every real output byte (rows 0 .. HO - 1 of every plane) of n images := v
 *   r18_s2_member_launch(x, z, res, n)        one group of n images (res unused: no addend)
 *   r18_s2_member_check(x, sx, z, sz, n)      bad bytes of the output images (R2S_ZIMG each) against chain_out
 * chain_in (input images, R2S_XIMG bytes each) and chain_out (n golden output images) are arrays the chain
 * generator adds to the member's data header. The buffers are the network layout's (net_r18_layout.py): the input
 * planes have R2S_PLI / R2S_RPI rows (>= the 2 HP + 1 rows walked), the output planes R2S_PLO / R2S_RPO rows; rows
 * HO .. HP - 1 of the run store the border value on border rows inside the plane.
 * A fused member (R2S_DS, step R6) writes R2S_ZPLT = 2 R2S_ZPL planes: the conv tensor, then the downsample's.
 * main() exists only when NET_CHAIN is not defined: the member alone on its data header's two images.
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
#ifndef R2S_COL0
#define R2S_COL0 7
#endif
#ifndef R2S_N
#define R2S_N 2
#endif
#ifndef R2S_PASSES
#define R2S_PASSES 3
#endif
#include "r18_s2_data.h"
#include "r18_s2_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);

#define R2S_IMG_IN ((long)R2S_XIMG + 32768L) /* image stride of the input buffer (CB planes of XPR rows + gap) */
#define R2S_IMG_OUT ((long)R2S_ZIMG + 32768L) /* image stride of the output buffer (planes + guard + untouched gap) */

static int8_t *g_r2s_w;

static void r2s_run(int8_t *x, int8_t *w, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
#ifdef NET_CHAIN /* a chain: one spare column left of the mesh grants the control spine */
    aieMesh mesh = device.partition({R2S_COL0 - 1, R2S_COL0 + 3, 0, 6}, 4, 4);
#else
    aieMesh mesh = device.partition({R2S_COL0, R2S_COL0 + 3, 0, 6}, 4, 4);
#endif
#if R2S_WRF /* the resident form declares its weights first (the core-memory allocator places them first) */
    r18_s2_layer<<<mesh>>>(w, x, z);
#else
    r18_s2_layer<<<mesh>>>(x, w, z);
#endif
}

/* output image of variant v before a launch: the golden with every real output byte poisoned */
static void r2s_prepare(int8_t *Zi, int v) {
    memset(Zi, 0x55, (size_t)R2S_IMG_OUT);
    memcpy(Zi, r18_s2_refs + (long)v * R2S_ZIMG, R2S_ZIMG);
    for (int p = 0; p < R2S_ZPLT; p++)
        for (int y = 0; y < R2S_HO; y++)
            memset(Zi + (long)p * R2S_PLO + R2S_RPO * y + R2S_ZBASE, 0x55, R2S_OWB);
}

/* bytes of one output image that differ from the golden, and bytes of the gap behind it that changed */
static long r2s_check(const int8_t *Zi, int v, long *first, int *gap) {
    const int8_t *g = r18_s2_refs + (long)v * R2S_ZIMG;
    long bad = 0;
    *first = -1;
    for (long b = 0; b < R2S_ZIMG; b++)
        if (Zi[b] != g[b]) {
            if (*first < 0)
                *first = b;
            bad++;
        }
    *gap = 0;
    for (long b = R2S_ZIMG; b < R2S_IMG_OUT; b++)
        if (Zi[b] != 0x55)
            (*gap)++;
    return bad;
}

/* ---- member API ---- */
static int r18_s2_member_init(void) {
    g_r2s_w = (int8_t *)__Runtime_alloc_uncached((size_t)4 * R2S_WCOL);
    if (!g_r2s_w)
        return 1;
    memcpy(g_r2s_w, r18_s2_w, (size_t)4 * R2S_WCOL);
    return 0;
}

#ifdef NET_CHAIN
static void r18_s2_member_fill(int8_t *x, long sx, int n) {
    const int k = (int)(sizeof(chain_in) / R2S_XIMG);
    for (int i = 0; i < n; i++)
        memcpy(x + (long)i * sx + R2S_XBASE, chain_in + (long)(i % k) * R2S_XIMG, R2S_XIMG);
}
#endif

static void r18_s2_member_poison(int8_t *z, long sz, int n, int v) {
    for (int i = 0; i < n; i++)
        for (int p = 0; p < R2S_ZPLT; p++)
            for (int y = 0; y < R2S_HO; y++)
                memset(z + (long)i * sz + (long)p * R2S_PLO + R2S_RPO * y + R2S_ZBASE, v, R2S_OWB);
}

static int r18_s2_member_launch(int8_t *x, int8_t *z, int8_t *res, int n) {
    (void)res;
    __Runtime_plan_image_group(n); /* n <= 1: a plain launch */
    r2s_run(x, g_r2s_w, z);
    return 0;
}

#ifdef NET_CHAIN
static long r18_s2_member_check(const int8_t *x, long sx, const int8_t *z, long sz, int n) {
    (void)x, (void)sx; /* the expected output is the chain's golden of each image */
    long bad = 0;
    for (int i = 0; i < n; i++) {
        const int8_t *want = chain_out + (long)i * R2S_ZIMG, *got = z + (long)i * sz;
        long shown = 0;
        for (long b = 0; b < (long)R2S_ZIMG; b++) {
            if (got[b] == want[b])
                continue;
            bad++;
            if (i < 2 && shown++ < 4)
                printf("[diag] img %d plane %ld row %ld px %ld ch %ld got %d want %d\n", i, b / R2S_PLO,
                       b % R2S_PLO / R2S_RPO, b % R2S_RPO / 8, b % 8, got[b], want[b]);
        }
    }
    return bad;
}
#endif

#ifndef NET_CHAIN
static void r2s_where(long b) {
    const long in = b % R2S_PLO;
    printf(", first at plane %ld row %ld px %ld ch %ld", b / R2S_PLO, in / R2S_RPO, (in % R2S_RPO) / 8, in % 8);
}

int main() {
    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)R2S_N * R2S_IMG_IN);
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)R2S_N * R2S_IMG_OUT);
    if (!P || !Z || r18_s2_member_init()) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    int8_t *W = g_r2s_w;
    for (int i = 0; i < R2S_N; i++) {
        int8_t *img = P + (long)i * R2S_IMG_IN;
        memset(img, 0x5A, (size_t)R2S_IMG_IN);
        memcpy(img + R2S_XBASE, r18_s2_xs + (long)(i % 2) * R2S_XIMG, R2S_XIMG);
    }
    r2s_prepare(Z, 0);
    r2s_run(P, W, Z); /* plain launch: image 0 only */
    long first;
    int gap;
    const long bad0 = r2s_check(Z, 0, &first, &gap);
    printf("[r18_s2] plain launch, image 0: %ld bad bytes, gap bytes changed %d", bad0, gap);
    if (bad0)
        r2s_where(first);
    printf("\n");
    long fail = bad0 + gap;

    __Runtime_plan_image_buffer(P, (size_t)R2S_IMG_IN);
    __Runtime_plan_image_buffer(Z, (size_t)R2S_IMG_OUT);
    double us = 0;
    for (int pass = 0; pass < R2S_PASSES; pass++) {
        for (int i = 0; i < R2S_N; i++)
            r2s_prepare(Z + (long)i * R2S_IMG_OUT, i % 2);
        XTime t0, t1;
        XTime_GetTime(&t0);
        __Runtime_plan_image_group(R2S_N);
        r2s_run(P, W, Z);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / R2S_N;
        long nb = 0, f = -1;
        int ng = 0;
        for (int i = 0; i < R2S_N; i++) {
            const long b = r2s_check(Z + (long)i * R2S_IMG_OUT, i % 2, &first, &gap);
            if (b && f < 0)
                f = first;
            nb += b;
            ng += gap;
        }
        printf("[r18_s2] N=%d pass %d: %.1f us/image; bad output bytes %ld, gap bytes changed %d", R2S_N, pass, a, nb, ng);
        if (nb)
            r2s_where(f);
        printf("\n");
        fail += nb + ng;
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY r18_s2_layer layer %d N=%d: %.1f us per image (mean of passes 1-%d)\n", R2S_LAYER, R2S_N,
           us / (R2S_PASSES - 1), R2S_PASSES - 1);
    printf("GOLDEN %s: r18_s2_layer layer %d (k %d) N=%d, %d passes, every output byte checked\n",
           fail ? "FAIL" : "PASS", R2S_LAYER, R2S_K, R2S_N, R2S_PASSES);
    return fail ? 1 : 0;
}
#endif
