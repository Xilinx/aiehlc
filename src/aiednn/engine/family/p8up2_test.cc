/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Test and chain member of the nearest x2 upsample family p8up2 (p8up2_kernel.cc): one file, the member API of a
 * chain (net_gen3 / net_gen4) and, when NET_CHAIN is not defined, the standalone main() of a single layer.
 *   p8up2_member_init()                 nothing to prepare (the kernel has no weights)
 *   p8up2_member_fill(x, sx, n)         the layer's input planes of n images: image i = image 0 (chain_in, the layer
 *                                       file's input) with interior row r := row (r + 7 i) % H, borders = zero point
 *                                       (the chain's rotation rule)
 *   p8up2_member_poison(z, sz, n, v)    the interiors of the layer's output planes of n images := v
 *   p8up2_member_launch(x, z, res, n)   one launch group of n images (res unused: no fused add)
 *   p8up2_member_check(x, sx, z, sz, n) bad bytes of the output interiors against the upsample of the input at x
 *                                       (valid for any upstream input)
 * x / z are the pointers of the layer's FIRST input / output plane of image 0 (buffer base + plane offset x plane
 * bytes); sx / sz the image strides of the two buffers. The geometry is the kernel's literal defines (UP2_*) and the
 * macros of the layer's inst_params.h (P8UP2T_*): nothing here names a layer or a network.
 * Standalone: both buffers with all their planes (the buffer table's count), every interior random, the layer's
 * input planes from the layer file; every byte of both buffers of every image is checked in every pass (output
 * interior = the reference, everything else unchanged), and image 0's reference has the crc32 of the layer file's
 * output (P8UP2T_CRC0, numpy).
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
#ifndef UP2_COL0
#define UP2_COL0 7
#endif
#ifndef UP2_N
#define UP2_N 20
#endif
#ifndef UP2_PASSES
#define UP2_PASSES 4
#endif

#include "p8up2_kernel.cc"
#include "inst_params.h" /* P8UP2T_LAYER, _ZP, _XZ, _ZZ, _XBP, _ZBP, _IN_PLANE, _OUT_PLANE, _CRC0 */
#include "inst_data.h"   /* chain_in: the layer's input planes of image 0 */

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);

#define P8UP2T_XB (P8UP2T_XBP * (long)UP2_IPL)          /* one image of the input buffer */
#define P8UP2T_ZB (P8UP2T_ZBP * (long)UP2_OPL)          /* one image of the output buffer */
#define P8UP2T_SX ((P8UP2T_XB + 2 * 16384 + 63) & ~63L) /* image strides (the engine's guard) */
#define P8UP2T_SZ ((P8UP2T_ZB + 2 * 16384 + 63) & ~63L)
#define P8UP2T_XO (P8UP2T_IN_PLANE * (long)UP2_IPL) /* the layer's first plane in its buffer */
#define P8UP2T_ZO (P8UP2T_OUT_PLANE * (long)UP2_OPL)
#define P8UP2T_INT (UP2_CB * 2L * UP2_H * UP2_OROW) /* output interior bytes of one image */

static void p8up2_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
#ifdef NET_CHAIN /* a chain: one spare column left of the mesh grants the control spine */
    aieMesh mesh = device.partition({UP2_COL0 - 1, UP2_COL0 + 3, 0, 6}, 4, 4);
#else
    aieMesh mesh = device.partition({UP2_COL0, UP2_COL0 + 3, 0, 6}, 4, 4);
#endif
    layer_up2<<<mesh>>>(x, z);
}

/* the expected interior byte of output plane q: the input pixel (y / 2, px / 2) of plane q */
static inline int8_t p8up2_ref(const int8_t *X, long q, long y, long px, long c) {
    return X[q * UP2_IPL + (1 + y / 2) * UP2_IPITCH + (1 + px / 2) * 8 + c];
}

/* ---- member API ---- */
static int p8up2_member_init(void) { return 0; }

static void p8up2_member_fill(int8_t *x, long sx, int n) {
    for (int i = 0; i < n; i++)
        for (long q = 0; q < UP2_CB; q++) {
            int8_t *pl = x + (long)i * sx + q * UP2_IPL;
            memset(pl, P8UP2T_ZP, UP2_IPL);
            for (long r = 0; r < UP2_H; r++)
                memcpy(pl + (1 + r) * UP2_IPITCH + 8,
                       (const int8_t *)chain_in + q * UP2_IPL + (1 + (r + 7L * i) % UP2_H) * UP2_IPITCH + 8, UP2_IROW);
        }
}

static void p8up2_member_poison(int8_t *z, long sz, int n, int v) {
    for (int i = 0; i < n; i++)
        for (long q = 0; q < UP2_CB; q++)
            for (long y = 1; y <= 2 * UP2_H; y++)
                memset(z + (long)i * sz + q * UP2_OPL + y * UP2_OPITCH + 8, v, UP2_OROW);
}

static int p8up2_member_launch(int8_t *x, int8_t *z, int8_t *res, int n) {
    (void)res;                     /* no fused add */
    __Runtime_plan_image_group(n); /* n <= 1: a plain launch */
    p8up2_run(x, z);
    return 0;
}

static long p8up2_member_check(const int8_t *x, long sx, const int8_t *z, long sz, int n) {
    long bad = 0;
    for (int i = 0; i < n; i++) {
        const int8_t *X = x + (long)i * sx, *Z = z + (long)i * sz;
        for (long q = 0; q < UP2_CB; q++)
            for (long y = 0; y < 2 * UP2_H; y++)
                for (long px = 0; px < 2 * UP2_W; px++)
                    for (long c = 0; c < 8; c++)
                        bad += Z[q * UP2_OPL + (1 + y) * UP2_OPITCH + (1 + px) * 8 + c] != p8up2_ref(X, q, y, px, c);
    }
    return bad;
}

#ifndef NET_CHAIN
static uint32_t p8up2_rng = 12345u;
static int8_t p8up2_rand(void) { return (int8_t)((p8up2_rng = p8up2_rng * 1664525u + 1013904223u) >> 24); }

/* n images of a whole buffer: borders = the buffer's zero point, random interiors, the gap between images 0x5A */
static void p8up2_background(int8_t *b, long s, long planes, long pl, long pitch, long rows, long rowb, int zp, int n) {
    for (int i = 0; i < n; i++) {
        int8_t *B = b + (long)i * s;
        memset(B, zp, planes * pl), memset(B + planes * pl, 0x5A, s - planes * pl);
        for (long q = 0; q < planes; q++)
            for (long r = 1; r <= rows; r++)
                for (long k = 0; k < rowb; k++)
                    B[q * pl + r * pitch + 8 + k] = p8up2_rand();
    }
}

static unsigned int p8up2_crc32(unsigned int c, const unsigned char *p, long n) {
    for (long i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? (c >> 1) ^ 0xEDB88320u : c >> 1;
    }
    return c;
}

/* differing bytes of n images of the output buffer: inside the layer's output interior / elsewhere */
static void p8up2_cmp(const int8_t *got, const int8_t *want, long n, long *bad_in, long *bad_out, long *first) {
    *bad_in = *bad_out = 0, *first = -1;
    for (long b = 0; b < n * P8UP2T_SZ; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % P8UP2T_SZ, q = o / UP2_OPL - P8UP2T_OUT_PLANE, r = o % UP2_OPL / UP2_OPITCH,
                   px = o % UP2_OPITCH / 8;
        const int in = o < P8UP2T_ZB && q >= 0 && q < UP2_CB && r >= 1 && r <= 2 * UP2_H && px >= 1 && px <= 2 * UP2_W;
        if (*first < 0)
            *first = b;
        ++*(in ? bad_in : bad_out);
    }
}

int main() {
    const size_t nx = (size_t)UP2_N * P8UP2T_SX, nz = (size_t)UP2_N * P8UP2T_SZ;
    int8_t *X = (int8_t *)__Runtime_alloc_uncached(nx), *Z = (int8_t *)__Runtime_alloc_uncached(nz);
    int8_t *eX = (int8_t *)malloc(nx), *eZ = (int8_t *)malloc(nz);
    if (!X || !Z || !eX || !eZ || p8up2_member_init()) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    long fail = 0;
    /* the expected state of both buffers: X as filled, Z = its background with the layer's interior = the reference */
    p8up2_background(eX, P8UP2T_SX, P8UP2T_XBP, UP2_IPL, UP2_IPITCH, UP2_H, UP2_IROW, P8UP2T_XZ, UP2_N);
    p8up2_background(eZ, P8UP2T_SZ, P8UP2T_ZBP, UP2_OPL, UP2_OPITCH, 2 * UP2_H, UP2_OROW, P8UP2T_ZZ, UP2_N);
    p8up2_member_fill(eX + P8UP2T_XO, P8UP2T_SX, UP2_N);
    memcpy(X, eX, nx), memcpy(Z, eZ, nz);
    unsigned int crc = 0xFFFFFFFFu;
    for (int i = 0; i < UP2_N; i++)
        for (long q = 0; q < UP2_CB; q++)
            for (long y = 0; y < 2 * UP2_H; y++) {
                int8_t *row = eZ + (long)i * P8UP2T_SZ + P8UP2T_ZO + q * UP2_OPL + (1 + y) * UP2_OPITCH + 8;
                for (long b = 0; b < UP2_OROW; b++)
                    row[b] = p8up2_ref(eX + (long)i * P8UP2T_SX + P8UP2T_XO, q, y, b / 8, b % 8);
                if (i == 0)
                    crc = p8up2_crc32(crc, (const unsigned char *)row, UP2_OROW);
            }
    const long crc_bad = ~crc != P8UP2T_CRC0;
    if (crc_bad)
        printf("[p8up2] image 0: the reference crc32 %08x differs from the layer file's %08x\n", ~crc, P8UP2T_CRC0);
    fail += crc_bad;
    p8up2_member_poison(Z + P8UP2T_ZO, P8UP2T_SZ, UP2_N, 0x55);

    p8up2_member_launch(X + P8UP2T_XO, Z + P8UP2T_ZO, NULL, 1); /* a plain launch (image 0): loads kernel and plan */
    long bi, bo, f;
    p8up2_cmp(Z, eZ, 1, &bi, &bo, &f);
    printf("[p8up2] layer %d plain launch, image 0: %ld bad interior bytes, %ld bad other bytes\n", P8UP2T_LAYER, bi,
           bo);
    fail += bi + bo;

    __Runtime_plan_image_buffer(X, (size_t)P8UP2T_SX);
    __Runtime_plan_image_buffer(Z, (size_t)P8UP2T_SZ);
    double us = 0;
    for (int pass = 0; pass < UP2_PASSES; pass++) {
        p8up2_member_poison(Z + P8UP2T_ZO, P8UP2T_SZ, UP2_N, 0x55 + pass);
        XTime t0, t1;
        XTime_GetTime(&t0);
        p8up2_member_launch(X + P8UP2T_XO, Z + P8UP2T_ZO, NULL, UP2_N);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / UP2_N;
        long ni, no, nf;
        p8up2_cmp(Z, eZ, UP2_N, &ni, &no, &nf);
        const long mc = p8up2_member_check(X + P8UP2T_XO, P8UP2T_SX, Z + P8UP2T_ZO, P8UP2T_SZ, UP2_N);
        const long xbad = memcmp(X, eX, nx) != 0;
        printf("[p8up2] layer %d N=%d pass %d: %.1f us/image; bad bytes: output interior %ld, other %ld, member check "
               "%ld; input buffer %s",
               P8UP2T_LAYER, UP2_N, pass, a, ni, no, mc, xbad ? "CHANGED" : "unchanged");
        if (nf >= 0) {
            const long o = nf % P8UP2T_SZ;
            printf("; first bad byte: image %ld, plane %ld, row %ld, byte %ld", nf / P8UP2T_SZ, o / UP2_OPL,
                   o % UP2_OPL / UP2_OPITCH, o % UP2_OPITCH);
        }
        printf("\n");
        fail += ni + no + mc + xbad;
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY p8up2 layer %d N=%d: %.1f us per image (mean of passes 1-%d)\n", P8UP2T_LAYER, UP2_N,
           us / (UP2_PASSES - 1), UP2_PASSES - 1);
    printf("GOLDEN %s: p8up2 layer %d N=%d (%d planes %d x %d -> %d x %d), %d passes, every byte of both buffers "
           "checked (crc mismatches %ld)\n",
           fail ? "FAIL" : "PASS", P8UP2T_LAYER, UP2_N, UP2_CB, UP2_H, UP2_W, 2 * UP2_H, 2 * UP2_W, UP2_PASSES,
           crc_bad);
    return fail ? 1 : 0;
}
#endif
