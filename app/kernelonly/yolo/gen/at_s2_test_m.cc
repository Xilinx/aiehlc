/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Member copy of at_s2 (yolo26m layer 51 / 97, attention in place on the chain's P8 buffers, at_s2_kernel.cc) for a chain
 * (net_gen3). No host bridge: the chain's P8 input images are the kernel's input and its P8 output images the output.
 *   <F>_member_init()                          nothing to prepare
 *   <F>_member_fill(x, sx, n)                  initial input of n images (only when the chain's input is initial)
 *   <F>_member_poison(z, sz, n, v)             the output of n images := v
 *   <F>_member_launch(x, z, res, n)            n plain launches, image i at x + i * AT_CH_SX, z + i * AT_CH_SZ
 *                                              (one launch per image: the group form of the re-based input is refused
 *                                              by the runtime, see the at_s2 notes)
 *   <F>_member_check(x, sx, z, sz, n)          interior bytes of the n output images against chain_out (P8 images)
 * main() exists only when NET_CHAIN is not defined (the standalone test is at_s2_test.cc).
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

#ifndef AT_COL0
#define AT_COL0 7
#endif
#define AT_P8_PLANES_IN 64L
#define AT_P8_PLANES_OUT 32L
#define AT_P8_IMG (AT_P8_PLANES_OUT * 4224L)
#define AT_CH_SX (AT_P8_PLANES_IN * 4224L + 4096L) /* chain input image stride (net_gen3 AT_STRIDES) */
#define AT_CH_SZ (AT_P8_IMG + 4096L)               /* chain output image stride (net_gen3 AT_STRIDES) */

#include "at_data.h" /* the family data header; the chain appends chain_out (the member golden) to it */
#include "at_s2_kernel.cc"

static void at_run(int8_t *P, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
#ifdef NET_CHAIN /* a chain: one spare column left of the mesh grants the control spine (as the old chain) */
    aieMesh mesh = device.partition({AT_COL0 - 1, AT_COL0 + 3, 0, 6}, 4, 4);
#else
    aieMesh mesh = device.partition({AT_COL0, AT_COL0 + 3, 0, 6}, 4, 4);
#endif
    layer_at<<<mesh>>>(P, P, z);
}

static int at_member_init(void) { return 0; }

/* the P8 interior of an image's input (planes 0..63): nothing to fill in the chain (the input is the chain's own) */
static void at_member_fill(int8_t *x, long sx, int n) {
    (void)x, (void)sx, (void)n;
}

static void at_member_poison(int8_t *z, long sz, int n, int v) {
    for (int i = 0; i < n; i++)
        memset(z + (long)i * sz, v, (size_t)AT_P8_IMG);
}

static int at_member_launch(int8_t *x, int8_t *z, int8_t *res, int n) {
    (void)res; /* no fused add */
    for (int i = 0; i < n; i++)
        at_run(x + (long)i * AT_CH_SX, z + (long)i * AT_CH_SZ);
    return 0;
}

/* chain_out: the chain's golden, N P8 images (AT_P8_IMG each); the interiors of the 32 output planes */
static long at_member_check(const int8_t *x, long sx, const int8_t *z, long sz, int n) {
    (void)x, (void)sx, (void)sz;
    long bad = 0;
    for (int i = 0; i < n; i++) {
        const int8_t *want = chain_out + (long)i * AT_P8_IMG, *got = z + (long)i * AT_CH_SZ;
        long bad_i = 0;
        for (long q = 0; q < AT_P8_PLANES_OUT; q++)
            for (long r = 1; r <= 20; r++)
                for (long px = 1; px <= 20; px++)
                    for (long l = 0; l < 8; l++) {
                        const long o = q * 4224 + (r * 24 + px) * 8 + l;
                        if (got[o] != want[o] && bad_i++ == 0)
                            printf("[at] chain image %d first bad: plane %ld row %ld col %ld lane %ld got %d want %d\n",
                                   i, q, r - 1, px - 1, l, got[o], want[o]);
                    }
        printf("[at] chain image %d bad %ld\n", i, bad_i);
        bad += bad_i;
    }
    return bad;
}
