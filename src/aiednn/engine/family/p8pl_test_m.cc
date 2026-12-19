/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Member copy of p8pl_test.cc (net_gen3): the same test, split into the member API used by a chain.
 *   p8pl_member_init()                         once (nothing to arrange: the pool has no weights)
 *   p8pl_member_fill(x, sx, n)                 the input images (standalone: the derived test images)
 *   p8pl_member_poison(z, sz, n, v)            the output interiors of n images := v
 *   p8pl_member_launch(x, z, res, n)           one group of n images; x = the buffer base (planes 0..31 are the input),
 *                                              z = the PLANE pointer of the output (buffer base + OUT_PLANE planes):
 *                                              the kernel's z pragma addresses the buffer base, so the member
 *                                              subtracts OUT_PLANE * plane bytes. res unused (no fused add).
 *   p8pl_member_check(x, sx, z, sz, n)         bad output bytes; the reference is computed from each image's input
 *                                              interior at x (in a chain the input is the previous member's output)
 * main() exists only when NET_CHAIN is not defined. net_gen3 prefixes every file-scope name of a member copy.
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
#ifndef P8PL_LAYER
#define P8PL_LAYER 44
#endif
#ifndef P8PL_COL0
#define P8PL_COL0 7
#endif
#ifndef P8PL_N
#define P8PL_N 20
#endif
#define P8PL_PASSES 4

#include "p8pl_kernel.cc"
#include "p8pl_data.h" /* p8pl_x0: base image (layer 44 input, [32][22][24][8]); p8pl_crc[3][20]: numpy crc32 */

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);

#define P8PL_XB 540672L                            /* buffer 34: 128 planes x 4224 B */
#define P8PL_S ((P8PL_XB + 2 * 16384 + 63) & ~63L) /* image stride: 573,440 */
#define P8PL_PLANE 4224L
#define P8PL_ZP (-2)                              /* buffer 34 zero point (cat71) */
#define P8PL_INT (P8PL_CB * P8PL_H * P8PL_H * 8L) /* output interior of one image: 102,400 B */
#define P8PL_KIDX (P8PL_K == 5 ? 0 : P8PL_K == 9 ? 1 : 2)
#define P8PL_OUTB (P8PL_OUT_PLANE * P8PL_PLANE)   /* bytes from the buffer base to the output planes */

static void p8pl_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
#ifdef NET_CHAIN /* a chain: one spare column left of the mesh grants the control spine (as the old chain) */
    aieMesh mesh = device.partition({P8PL_COL0 - 1, P8PL_COL0 + 3, 0, 6}, 4, 4);
#else
    aieMesh mesh = device.partition({P8PL_COL0, P8PL_COL0 + 3, 0, 6}, 4, 4);
#endif
    layer_p8pl<<<mesh>>>(x, z);
}

static uint32_t s_rng = 12345u;
static int8_t p8pl_rand(void) { return (int8_t)((s_rng = s_rng * 1664525u + 1013904223u) >> 24); }

/* image i: planes 0..31 = the base interior rolled by (5 i, 7 i, 11 i) over (plane, row, px); planes 32..127 random */
static void p8pl_make(int i, int8_t *img) {
    const int8_t *base = (const int8_t *)p8pl_x0;
    const int dcb = (5 * i) % P8PL_CB, dy = (7 * i) % P8PL_H, dx = (11 * i) % P8PL_H;
    memset(img, P8PL_ZP, P8PL_XB), memset(img + P8PL_XB, 0x5A, P8PL_S - P8PL_XB);
    for (int q = 0; q < 32; q++)
        for (int y = 0; y < P8PL_H; y++)
            for (int x = 0; x < P8PL_H; x++)
                memcpy(img + q * P8PL_PLANE + (y + 1) * 192 + (x + 1) * 8,
                       base + ((q + dcb) % P8PL_CB) * P8PL_PLANE + ((y + dy) % P8PL_H + 1) * 192 +
                           ((x + dx) % P8PL_H + 1) * 8,
                       8);
    for (int q = 32; q < 128; q++)
        for (int y = 0; y < P8PL_H; y++)
            for (int x = 0; x < P8PL_H; x++)
                for (int c = 0; c < 8; c++)
                    img[q * P8PL_PLANE + (y + 1) * 192 + (x + 1) * 8 + c] = p8pl_rand();
}

/* the expected interior of one image: clipped max pool (window P8PL_K) of its input interior, [32][20][20][8] */
static void p8pl_ref(const int8_t *img, int8_t *dst) {
    const int h = P8PL_HALF;
    for (int cb = 0; cb < P8PL_CB; cb++) {
        const int8_t *xp = img + cb * P8PL_PLANE;
        for (int y = 0; y < P8PL_H; y++)
            for (int px = 0; px < P8PL_H; px++)
                for (int c = 0; c < 8; c++) {
                    int m = -128;
                    for (int yy = y - h; yy <= y + h; yy++)
                        for (int xx = px - h; xx <= px + h; xx++)
                            if (yy >= 0 && yy < P8PL_H && xx >= 0 && xx < P8PL_H) {
                                const int v = xp[((yy + 1) * 24 + xx + 1) * 8 + c];
                                m = v > m ? v : m;
                            }
                    dst[((cb * P8PL_H + y) * P8PL_H + px) * 8 + c] = (int8_t)m;
                }
    }
}

static unsigned int p8pl_crc32(const unsigned char *p, long n) {
    unsigned int c = 0xFFFFFFFFu;
    for (long i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? (c >> 1) ^ 0xEDB88320u : c >> 1;
    }
    return ~c;
}

/* the expected whole image: pre-state with the output planes' interiors := the reference interior */
static void p8pl_expect(const int8_t *pre, const int8_t *ref, int8_t *dst) {
    memcpy(dst, pre, P8PL_S);
    for (int q = 0; q < P8PL_CB; q++)
        for (int y = 0; y < P8PL_H; y++)
            memcpy(dst + (P8PL_OUT_PLANE + q) * P8PL_PLANE + (y + 1) * 192 + 8,
                   ref + (q * P8PL_H + y) * P8PL_H * 8, P8PL_H * 8);
}

/* differing bytes of n images: inside the output interior / elsewhere; the first bad byte is reported */
static void p8pl_cmp(const int8_t *got, const int8_t *want, long n, long *bad_in, long *bad_out, long *first) {
    *bad_in = *bad_out = 0, *first = -1;
    for (long b = 0; b < n * P8PL_S; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % P8PL_S, q = o / P8PL_PLANE, r = o % P8PL_PLANE / 192, px = o % 192 / 8;
        const int in = o < P8PL_XB && q >= P8PL_OUT_PLANE && q < P8PL_OUT_PLANE + P8PL_CB && r >= 1 && r <= P8PL_H &&
                       px >= 1 && px <= P8PL_H;
        if (*first < 0)
            *first = b;
        ++*(in ? bad_in : bad_out);
    }
}

/* ---- member API ---- */
static int p8pl_member_init(void) { return 0; }

static void p8pl_member_fill(int8_t *x, long sx, int n) {
    for (int i = 0; i < n; i++)
        p8pl_make(i, x + (long)i * sx);
}

static void p8pl_member_poison(int8_t *z, long sz, int n, int v) {
    int8_t *zb = z - P8PL_OUTB;
    for (int i = 0; i < n; i++)
        for (int q = 0; q < P8PL_CB; q++)
            for (int y = 0; y < P8PL_H; y++)
                memset(zb + (long)i * sz + (P8PL_OUT_PLANE + q) * P8PL_PLANE + (y + 1) * 192 + 8, v, P8PL_H * 8);
}

static int p8pl_member_launch(int8_t *x, int8_t *z, int8_t *res, int n) {
    (void)res; /* the pool has no fused add */
    __Runtime_plan_image_group(n); /* n <= 1: a plain launch */
    p8pl_run(x, z - P8PL_OUTB);
    return 0;
}

static long p8pl_member_check(const int8_t *x, long sx, const int8_t *z, long sz, int n) {
    const int8_t *zb = z - P8PL_OUTB;
    int8_t *ref = (int8_t *)malloc((size_t)P8PL_INT);
    long bad = 0;
    if (!ref)
        return -1;
    for (int i = 0; i < n; i++) {
        p8pl_ref(x + (long)i * sx, ref);
        for (int q = 0; q < P8PL_CB; q++)
            for (int y = 0; y < P8PL_H; y++) {
                const int8_t *got = zb + (long)i * sz + (P8PL_OUT_PLANE + q) * P8PL_PLANE + (y + 1) * 192 + 8;
                const int8_t *want = ref + (q * P8PL_H + y) * P8PL_H * 8;
                for (int b = 0; b < P8PL_H * 8; b++)
                    bad += got[b] != want[b];
            }
    }
    free(ref);
    return bad;
}

#ifndef NET_CHAIN
int main() {
    if (p8pl_member_init()) {
        printf("GOLDEN FAIL: init\n");
        return 1;
    }
    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)P8PL_N * P8PL_S); /* the P8 batch buffer */
    int8_t *pre = (int8_t *)malloc((size_t)P8PL_N * P8PL_S);
    int8_t *eP = (int8_t *)malloc((size_t)P8PL_N * P8PL_S);
    int8_t *ref = (int8_t *)malloc((size_t)P8PL_INT);
    if (!P || !pre || !eP || !ref) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    long fail = 0, crc_bad = 0;
    p8pl_member_fill(pre, P8PL_S, P8PL_N);
    for (int i = 0; i < P8PL_N; i++) {
        p8pl_ref(pre + (long)i * P8PL_S, ref);
        if (p8pl_crc32((const unsigned char *)ref, P8PL_INT) != p8pl_crc[P8PL_KIDX][i]) {
            crc_bad++;
            printf("[p8pl] image %d: reference crc32 differs from the numpy value\n", i);
        }
        p8pl_expect(pre + (long)i * P8PL_S, ref, eP + (long)i * P8PL_S);
    }
    fail += crc_bad;
    memcpy(P, pre, (size_t)P8PL_N * P8PL_S);
    p8pl_member_poison(P + P8PL_OUTB, P8PL_S, P8PL_N, 0x55);

    p8pl_member_launch(P, P + P8PL_OUTB, NULL, 1); /* the first launch is a plain one (image 0): it loads the kernel and the plan */
    long bi, bo, f;
    p8pl_cmp(P, eP, 1, &bi, &bo, &f);
    printf("[p8pl] layer %d plain launch, image 0: %ld bad interior bytes, %ld bad other bytes\n", P8PL_LAYER, bi, bo);
    fail += bi + bo;

    __Runtime_plan_image_buffer(P, (size_t)P8PL_S);
    double us = 0;
    for (int pass = 0; pass < P8PL_PASSES; pass++) {
        p8pl_member_poison(P + P8PL_OUTB, P8PL_S, P8PL_N, 0x55 + pass);
        XTime t0, t1;
        XTime_GetTime(&t0);
        p8pl_member_launch(P, P + P8PL_OUTB, NULL, P8PL_N);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / P8PL_N;
        long ni, no, nf;
        p8pl_cmp(P, eP, P8PL_N, &ni, &no, &nf);
        const long mc = p8pl_member_check(P, P8PL_S, P + P8PL_OUTB, P8PL_S, P8PL_N);
        printf("[p8pl] layer %d N=%d pass %d: %.1f us/image; bad bytes: output interior %ld, other %ld, member check %ld",
               P8PL_LAYER, P8PL_N, pass, a, ni, no, mc);
        if (nf >= 0 && (ni || no)) {
            const long o = nf % P8PL_S;
            printf("; first bad byte: image %ld, plane %ld, row %ld, byte %ld", nf / P8PL_S, o / P8PL_PLANE,
                   o % P8PL_PLANE / 192, o % 192);
        }
        printf("\n");
        fail += ni + no + mc;
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY p8pl layer %d N=%d: %.1f us per image (mean of passes 1-%d)\n", P8PL_LAYER, P8PL_N,
           us / (P8PL_PASSES - 1), P8PL_PASSES - 1);
    printf("GOLDEN %s: p8pl layer %d N=%d, %d passes, every byte of the P8 buffer checked (crc mismatches %ld)\n",
           fail ? "FAIL" : "PASS", P8PL_LAYER, P8PL_N, P8PL_PASSES, crc_bad);
    return fail ? 1 : 0;
}
#endif
