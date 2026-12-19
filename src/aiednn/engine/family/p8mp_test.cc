/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Test and chain member of the k x k stride-1 max pool family p8mp (p8mp_kernel.cc): one file, the member API of a
 * chain (net_gen3 / net_gen4) and, when NET_CHAIN is not defined, the standalone main() of a single layer.
 *   p8mp_member_init()                 nothing to prepare (the kernel has no weights)
 *   p8mp_member_fill(x, sx, n)         the layer's input planes of n images: image i = image 0 (chain_in, the layer
 *                                      file's input) with interior row r := row (r + 7 i) % H, borders = zero point
 *                                      (the chain's rotation rule)
 *   p8mp_member_poison(z, sz, n, v)    the interiors of the layer's output planes of n images := v
 *   p8mp_member_launch(x, z, res, n)   one launch group of n images (res unused: no fused add)
 *   p8mp_member_check(x, sx, z, sz, n) bad bytes of the output interiors against the clipped max pool of the input
 *                                      at x (valid for any upstream input)
 * x / z are the pointers of the layer's FIRST input / output plane of image 0 (buffer base + plane offset x plane
 * bytes; the SPPF pools read and write planes of ONE buffer); sx / sz the image strides. The geometry is the
 * kernel's literal defines (MP_*) and the macros of the layer's inst_params.h (P8MPT_*): nothing here names a layer
 * or a network.
 * Standalone: the buffer(s) with all their planes (the buffer table's count), every interior random, the layer's
 * input planes from the layer file; every byte of every image is checked in every pass (output interior = the
 * reference, everything else unchanged), and image 0's reference has the crc32 of the layer file's output
 * (P8MPT_CRC0, numpy).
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
#ifndef MP_COL0
#define MP_COL0 7
#endif
#ifndef MP_N
#define MP_N 20
#endif
#ifndef MP_PASSES
#define MP_PASSES 4
#endif

#include "p8mp_kernel.cc"
#include "inst_params.h" /* P8MPT_LAYER, _ZP, _XZ, _ZZ, _XBP, _ZBP, _SAME, _IN_PLANE, _OUT_PLANE, _CRC0 */
#include "inst_data.h"   /* chain_in: the layer's input planes of image 0 */

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);

#define P8MPT_XB (P8MPT_XBP * (long)MP_PLANE)         /* one image of the input buffer */
#define P8MPT_ZB (P8MPT_ZBP * (long)MP_PLANE)         /* one image of the output buffer */
#define P8MPT_SX ((P8MPT_XB + 2 * 16384 + 63) & ~63L) /* image strides (the engine's guard) */
#define P8MPT_SZ ((P8MPT_ZB + 2 * 16384 + 63) & ~63L)
#define P8MPT_XO (P8MPT_IN_PLANE * (long)MP_PLANE) /* the layer's first plane in its buffer */
#define P8MPT_ZO (P8MPT_OUT_PLANE * (long)MP_PLANE)
#define P8MPT_INT (MP_CB * (long)MP_H * MP_ROW) /* output interior bytes of one image */

static void p8mp_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
#ifdef NET_CHAIN /* a chain: one spare column left of the mesh grants the control spine */
    aieMesh mesh = device.partition({MP_COL0 - 1, MP_COL0 + 3, 0, 6}, 4, 4);
#else
    aieMesh mesh = device.partition({MP_COL0, MP_COL0 + 3, 0, 6}, 4, 4);
#endif
    layer_mp<<<mesh>>>(x, z);
}

/* the expected interior of the layer's planes of one image: the clipped max pool of the input interior at X,
 * [MP_CB][MP_H][MP_W][8] */
static void p8mp_ref(const int8_t *X, int8_t *dst) {
    const int h = MP_HALF;
    for (long q = 0; q < MP_CB; q++) {
        const int8_t *xp = X + q * MP_PLANE;
        for (int y = 0; y < MP_H; y++)
            for (int px = 0; px < MP_W; px++)
                for (int c = 0; c < 8; c++) {
                    int m = -128;
                    for (int yy = y - h; yy <= y + h; yy++)
                        for (int xx = px - h; xx <= px + h; xx++)
                            if (yy >= 0 && yy < MP_H && xx >= 0 && xx < MP_W) {
                                const int v = xp[(yy + 1) * MP_PITCH + (xx + 1) * 8 + c];
                                m = v > m ? v : m;
                            }
                    dst[((q * MP_H + y) * MP_W + px) * 8 + c] = (int8_t)m;
                }
    }
}

/* ---- member API ---- */
static int p8mp_member_init(void) { return 0; }

static void p8mp_member_fill(int8_t *x, long sx, int n) {
    for (int i = 0; i < n; i++)
        for (long q = 0; q < MP_CB; q++) {
            int8_t *pl = x + (long)i * sx + q * MP_PLANE;
            memset(pl, P8MPT_ZP, MP_PLANE);
            for (long r = 0; r < MP_H; r++)
                memcpy(pl + (1 + r) * MP_PITCH + 8,
                       (const int8_t *)chain_in + q * MP_PLANE + (1 + (r + 7L * i) % MP_H) * MP_PITCH + 8, MP_ROW);
        }
}

static void p8mp_member_poison(int8_t *z, long sz, int n, int v) {
    for (int i = 0; i < n; i++)
        for (long q = 0; q < MP_CB; q++)
            for (long y = 1; y <= MP_H; y++)
                memset(z + (long)i * sz + q * MP_PLANE + y * MP_PITCH + 8, v, MP_ROW);
}

static int p8mp_member_launch(int8_t *x, int8_t *z, int8_t *res, int n) {
    (void)res;                     /* no fused add */
    __Runtime_plan_image_group(n); /* n <= 1: a plain launch */
    p8mp_run(x, z);
    return 0;
}

static long p8mp_member_check(const int8_t *x, long sx, const int8_t *z, long sz, int n) {
    int8_t *ref = (int8_t *)malloc((size_t)P8MPT_INT);
    long bad = 0;
    if (!ref)
        return -1;
    for (int i = 0; i < n; i++) {
        p8mp_ref(x + (long)i * sx, ref);
        for (long q = 0; q < MP_CB; q++)
            for (long y = 0; y < MP_H; y++) {
                const int8_t *got = z + (long)i * sz + q * MP_PLANE + (y + 1) * MP_PITCH + 8;
                const int8_t *want = ref + (q * MP_H + y) * MP_ROW;
                for (long b = 0; b < MP_ROW; b++)
                    bad += got[b] != want[b];
            }
    }
    free(ref);
    return bad;
}

#ifndef NET_CHAIN
static uint32_t p8mp_rng = 12345u;
static int8_t p8mp_rand(void) { return (int8_t)((p8mp_rng = p8mp_rng * 1664525u + 1013904223u) >> 24); }

/* n images of a whole buffer: borders = the buffer's zero point, random interiors, the gap between images 0x5A */
static void p8mp_background(int8_t *b, long s, long planes, int zp, int n) {
    for (int i = 0; i < n; i++) {
        int8_t *B = b + (long)i * s;
        memset(B, zp, planes * MP_PLANE), memset(B + planes * MP_PLANE, 0x5A, s - planes * MP_PLANE);
        for (long q = 0; q < planes; q++)
            for (long r = 1; r <= MP_H; r++)
                for (long k = 0; k < MP_ROW; k++)
                    B[q * MP_PLANE + r * MP_PITCH + 8 + k] = p8mp_rand();
    }
}

static unsigned int p8mp_crc32(const unsigned char *p, long n) {
    unsigned int c = 0xFFFFFFFFu;
    for (long i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? (c >> 1) ^ 0xEDB88320u : c >> 1;
    }
    return ~c;
}

/* differing bytes of n images of the output buffer: inside the layer's output interior / elsewhere */
static void p8mp_cmp(const int8_t *got, const int8_t *want, long n, long *bad_in, long *bad_out, long *first) {
    *bad_in = *bad_out = 0, *first = -1;
    for (long b = 0; b < n * P8MPT_SZ; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % P8MPT_SZ, q = o / MP_PLANE - P8MPT_OUT_PLANE, r = o % MP_PLANE / MP_PITCH,
                   px = o % MP_PITCH / 8;
        const int in = o < P8MPT_ZB && q >= 0 && q < MP_CB && r >= 1 && r <= MP_H && px >= 1 && px <= MP_W;
        if (*first < 0)
            *first = b;
        ++*(in ? bad_in : bad_out);
    }
}

int main() {
    /* P8MPT_SAME: the layer reads and writes planes of one buffer (X and Z are the same memory) */
    const size_t nx = (size_t)MP_N * P8MPT_SX, nz = (size_t)MP_N * P8MPT_SZ;
    int8_t *X = (int8_t *)__Runtime_alloc_uncached(nx), *Z = P8MPT_SAME ? X : (int8_t *)__Runtime_alloc_uncached(nz);
    int8_t *eX = (int8_t *)malloc(nx), *eZ = P8MPT_SAME ? eX : (int8_t *)malloc(nz);
    int8_t *ref = (int8_t *)malloc((size_t)P8MPT_INT);
    if (!X || !Z || !eX || !eZ || !ref || p8mp_member_init()) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    long fail = 0, crc_bad = 0;
    /* the expected state: the buffers as filled, with the layer's output interior = the reference */
    p8mp_background(eX, P8MPT_SX, P8MPT_XBP, P8MPT_XZ, MP_N);
    if (!P8MPT_SAME)
        p8mp_background(eZ, P8MPT_SZ, P8MPT_ZBP, P8MPT_ZZ, MP_N);
    p8mp_member_fill(eX + P8MPT_XO, P8MPT_SX, MP_N);
    for (int i = 0; i < MP_N; i++) {
        p8mp_ref(eX + (long)i * P8MPT_SX + P8MPT_XO, ref);
        if (i == 0 && p8mp_crc32((const unsigned char *)ref, P8MPT_INT) != P8MPT_CRC0) {
            crc_bad++;
            printf("[p8mp] image 0: the reference crc32 differs from the layer file's %08x\n", P8MPT_CRC0);
        }
        for (long q = 0; q < MP_CB; q++)
            for (long y = 0; y < MP_H; y++)
                memcpy(eZ + (long)i * P8MPT_SZ + P8MPT_ZO + q * MP_PLANE + (1 + y) * MP_PITCH + 8,
                       ref + (q * MP_H + y) * MP_ROW, MP_ROW);
    }
    fail += crc_bad;
    memcpy(X, eX, nx);
    if (!P8MPT_SAME)
        memcpy(Z, eZ, nz);
    p8mp_member_poison(Z + P8MPT_ZO, P8MPT_SZ, MP_N, 0x55);

    p8mp_member_launch(X + P8MPT_XO, Z + P8MPT_ZO, NULL, 1); /* a plain launch (image 0): loads kernel and plan */
    long bi, bo, f;
    p8mp_cmp(Z, eZ, 1, &bi, &bo, &f);
    printf("[p8mp] layer %d plain launch, image 0: %ld bad interior bytes, %ld bad other bytes\n", P8MPT_LAYER, bi, bo);
    fail += bi + bo;

    __Runtime_plan_image_buffer(X, (size_t)P8MPT_SX);
    if (!P8MPT_SAME)
        __Runtime_plan_image_buffer(Z, (size_t)P8MPT_SZ);
    double us = 0;
    for (int pass = 0; pass < MP_PASSES; pass++) {
        p8mp_member_poison(Z + P8MPT_ZO, P8MPT_SZ, MP_N, 0x55 + pass);
        XTime t0, t1;
        XTime_GetTime(&t0);
        p8mp_member_launch(X + P8MPT_XO, Z + P8MPT_ZO, NULL, MP_N);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / MP_N;
        long ni, no, nf;
        p8mp_cmp(Z, eZ, MP_N, &ni, &no, &nf);
        const long mc = p8mp_member_check(X + P8MPT_XO, P8MPT_SX, Z + P8MPT_ZO, P8MPT_SZ, MP_N);
        const long xbad = !P8MPT_SAME && memcmp(X, eX, nx) != 0;
        printf("[p8mp] layer %d N=%d pass %d: %.1f us/image; bad bytes: output interior %ld, other %ld, member check "
               "%ld; input buffer %s",
               P8MPT_LAYER, MP_N, pass, a, ni, no, mc, xbad ? "CHANGED" : "unchanged");
        if (nf >= 0) {
            const long o = nf % P8MPT_SZ;
            printf("; first bad byte: image %ld, plane %ld, row %ld, byte %ld", nf / P8MPT_SZ, o / MP_PLANE,
                   o % MP_PLANE / MP_PITCH, o % MP_PITCH);
        }
        printf("\n");
        fail += ni + no + mc + xbad;
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY p8mp layer %d N=%d: %.1f us per image (mean of passes 1-%d)\n", P8MPT_LAYER, MP_N,
           us / (MP_PASSES - 1), MP_PASSES - 1);
    printf("GOLDEN %s: p8mp layer %d N=%d (%d planes %d x %d, window %d), %d passes, every byte of the buffer(s) "
           "checked (crc mismatches %ld)\n",
           fail ? "FAIL" : "PASS", P8MPT_LAYER, MP_N, MP_CB, MP_H, MP_W, MP_K, MP_PASSES, crc_bad);
    return fail ? 1 : 0;
}
#endif
