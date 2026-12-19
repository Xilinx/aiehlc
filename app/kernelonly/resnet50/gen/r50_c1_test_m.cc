/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Member form of r50_c1_test.cc (net_gen3 chains of int8 ResNet-50): one output-channel part of a layer of family
 * r50_c1 (1x1 stride 1 / 2, 1x1 + fused add, 3x3 stride 1: r50_c1_kernel.cc) behind the member API a chain calls.
 *   r50_c1_member_init()                   once: the column weights, arranged for the plan (no weight port: nothing)
 *   r50_c1_member_fill(x, sx, n)           the layer's input images, when the member is the chain's first reader:
 *                                          image i = inst_xs image i modulo the images the chain wrote there
 *   r50_c1_member_poison(z, sz, n, v)      every cell the run writes (R50C_NR rows x R50C_IPX bytes of every plane
 *                                          of the part) of n images := v
 *   r50_c1_member_launch(x, z, res, n)     one group of n images (n <= 1: a plain launch); res = the part's addend
 *                                          planes (R50C_ADD), else unused
 *   r50_c1_member_check(x, sx, z, sz, n)   bad bytes of the part's output images (R50C_CO planes of R50C_ZPLANE
 *                                          bytes each) against inst_refs image i modulo its image count
 * x is the image base of the layer's input (plane 0), z / res the first plane of the part in the layer's output /
 * addend buffer; the buffers are the network layout's (net_r18_layout.py). The geometry (R50C_*) is literal
 * defines at the top of the member's kernel copy (net_r50_chain.py), the goldens (inst_refs) are the chain's:
 * net_r50_chain.chain_goldens writes the propagated output of every distinct image into the member's data header.
 * This file has no main(): the standalone member is r50_c1_test.cc.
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

#include "inst_data.h" /* inst_w, inst_xs, inst_refs */
#include "r50_c1_kernel.cc"

#ifndef R50C_COL0
#define R50C_COL0 7
#endif
#if R50C_CB != R50C_D_CB || R50C_CO != R50C_D_CO || R50C_NR != R50C_D_NR || R50C_IPX != R50C_D_IPX
#error "the member's geometry differs from the layer data (regenerate the chain)"
#endif
#if R50C_VR != R50C_D_VR || R50C_VW != R50C_D_VW || R50C_VR > R50C_NR || 8 * R50C_VW > R50C_IPX
#error "the valid region differs from the layer data"
#endif
#if (R50C_S == 1 && R50C_PLANE < (R50C_NR + 2) * R50C_PITCH) || R50C_ZPLANE < (R50C_NR + 2) * R50C_PITCH || \
    R50C_BASE != R50C_PITCH + 8 || R50C_XBASE != (R50C_K == 3 ? 0 : R50C_XPITCH + 8)
#error "the planes must hold the run's rows and the two border rows; the origin is row 1, px 1"
#endif
#if R50C_S == 2 && (2 * R50C_NR + 1) * R50C_XPITCH > R50C_PLANE + R50C_GAP
#error "stride 2: the rows read past the last input plane must lie in the gap between two images"
#endif

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define R50C_IMG ((long)R50C_CB * R50C_PLANE)
#define R50C_OIMG ((long)R50C_CO * R50C_ZPLANE)

static int8_t *g_r50c_w;
static int8_t *g_r50c_img; /* one output image of the part in cached memory (the check reads it, not the uncached buffer) */

static void r50c_run(int8_t *x, int8_t *z, int8_t *res) {
    aieSetDevice(0);
    aieArray device;
#ifdef NET_CHAIN /* a chain: one spare column left of the mesh grants the control spine */
    aieMesh mesh = device.partition({R50C_COL0 - 1, R50C_COL0 + R50C_MESH - 1, 0, 6}, R50C_MESH, R50C_MESH);
#else
    aieMesh mesh = device.partition({R50C_COL0, R50C_COL0 + R50C_MESH - 1, 0, 6}, R50C_MESH, R50C_MESH);
#endif
#if R50C_ADD && R50C_WSTAT /* the weights are a table of the kernel: no weight port */
    layer_r50c1<<<mesh>>>(x, res, z);
#elif R50C_ADD
    layer_r50c1<<<mesh>>>(x, g_r50c_w, res, z);
#elif R50C_WSTAT
    (void)res;
    layer_r50c1<<<mesh>>>(x, z);
#else
    (void)res;
    layer_r50c1<<<mesh>>>(x, g_r50c_w, z);
#endif
}

/* ---- member API ---- */
static int r50_c1_member_init(void) {
    g_r50c_img = (int8_t *)malloc((size_t)R50C_OIMG);
    if (!g_r50c_img)
        return 1;
#if !R50C_WSTAT
    g_r50c_w = (int8_t *)__Runtime_alloc_uncached((size_t)R50C_MESH * R50C_WCOL);
    if (!g_r50c_w)
        return 1;
    aiehlc_plan_arrange(1, inst_w, g_r50c_w);
#endif
    return 0;
}

static void r50_c1_member_fill(int8_t *x, long sx, int n) {
    const int k = (int)(sizeof(inst_xs) / R50C_IMG);
    for (int i = 0; i < n; i++)
        memcpy(x + (long)i * sx, inst_xs + (long)(i % k) * R50C_IMG, R50C_IMG);
}

static void r50_c1_member_poison(int8_t *z, long sz, int n, int v) {
    for (int i = 0; i < n; i++)
        for (long q = 0; q < R50C_CO; q++)
            for (long r = 0; r < R50C_NR; r++)
                memset(z + (long)i * sz + q * R50C_ZPLANE + (1 + r) * R50C_PITCH + 8, v, R50C_IPX);
}

static int r50_c1_member_launch(int8_t *x, int8_t *z, int8_t *res, int n) {
    __Runtime_plan_image_group(n); /* n <= 1: a plain launch */
    r50c_run(x, z, res);
    return 0;
}

static long r50_c1_member_check(const int8_t *x, long sx, const int8_t *z, long sz, int n) {
    (void)x, (void)sx; /* the expected output is the chain's golden of each distinct image */
    const int k = (int)(sizeof(inst_refs) / R50C_OIMG);
    long bad = 0;
    int shown = 0;
    for (int i = 0; i < n; i++) {
        const int8_t *want = inst_refs + (long)(i % k) * R50C_OIMG, *got = g_r50c_img;
        memcpy(g_r50c_img, z + (long)i * sz, (size_t)R50C_OIMG); /* byte reads of the uncached buffer take seconds per image */
        if (!memcmp(got, want, (size_t)R50C_OIMG))
            continue;
        for (long b = 0; b < R50C_OIMG; b++) {
            if (got[b] == want[b])
                continue;
            bad++;
            if (shown++ < 6)
                printf("[r50c1] layer %d part %d: image %d plane %ld row %ld px %ld ch %ld got %d want %d\n", INST_LAYER,
                       R50C_D_PART, i, b / R50C_ZPLANE, b % R50C_ZPLANE / R50C_PITCH, b % R50C_PITCH / 8, b % 8, got[b],
                       want[b]);
        }
    }
    return bad;
}
