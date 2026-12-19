/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Member copy of inst_add_test.cc (the element-wise add launch, the second launch of a two-launch layer): the same
 * test, split into the member API used by a chain.
 *   <F>_member_init()                          nothing to prepare (the kernel has no weights)
 *   <F>_member_fill(x, sx, n)                  the conv-leg tensor of n images (image i at x + i * sx; ADD_CO planes)
 *   <F>_member_fill_res(res, sr, n)            the addend of n images (image i at res + i * sr)
 *   <F>_member_poison(z, sz, n, v)             the interiors of n output images := v
 *   <F>_member_launch(x, z, res, n)            one group of n images: z = x + res (x = conv-leg tensor, res = addend)
 *   <F>_member_check(x, sx, z, sz, n)          bad bytes of the ADD_BUF bytes of n output images (x unused)
 * main() exists only when NET_CHAIN is not defined (standalone regression: the same checks as inst_add_test.cc).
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

#define ADD_COL0 7
#define ADD_PASSES 4

#include "inst_add_params.h" /* ADD_AV, ADD_AA, ADD_AC, ADD_SH, ADD_D_NR, ADD_D_W, ADD_D_CO */
#include "inst_add_data.h"   /* inst_add_v, inst_add_a, inst_add_ref (P8 image 0) */
#include "inst_add_kernel.cc"

#if ADD_NR != ADD_D_NR || ADD_W != ADD_D_W || ADD_CO != ADD_D_CO
#error "the --define geometry differs from the layer data (regenerate with inst_add_gen_data.py / inst_add_defs.py)"
#endif
#if ADD_IPX != ADD_W * 8 || ADD_PITCH != ((ADD_W + 2 + 7) / 8) * 8 * 8 || ADD_PLANE != (ADD_NR + 2) * ADD_PITCH || ADD_BASE != ADD_PITCH + 8
#error "the buffer-position defines differ from the arithmetic of inst_add_kernel.cc"
#endif

#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#endif

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);

#define ADD_BUF ((size_t)ADD_CO * ADD_PLANE)                  /* one buffer of one image */
#define ADD_SZ ((ADD_BUF + 2 * 16384 + 63) & ~63L)            /* image stride (engine: GUARD 16384) */

static int8_t *g_expZ; /* expected output of every image: ADD_BUF bytes each */

static void add_run(int8_t *v, int8_t *z, int8_t *a) {
    aieSetDevice(0);
    aieArray device;
#ifdef NET_CHAIN /* a chain: one spare column left of the mesh grants the control spine (as the old chain) */
    aieMesh mesh = device.partition({ADD_COL0 - 1, ADD_COL0 + 3, 0, 6}, 4, 4);
#else
    aieMesh mesh = device.partition({ADD_COL0, ADD_COL0 + 3, 0, 6}, 4, 4);
#endif
    layer_add<<<mesh>>>(v, a, z);
}

/* image i: the base image with its interior rows rotated by 7 i (the borders and the gap are the base's) */
static int add_rot(int i, int r) { return (r + 7 * i) % ADD_NR; }

static void add_image(int8_t *dst, const int8_t *src, int i) {
    memcpy(dst, src, ADD_BUF);
    for (long q = 0; q < ADD_CO; q++)
        for (long r = 0; r < ADD_NR; r++)
            memcpy(dst + q * ADD_PLANE + (1 + r) * ADD_PITCH + 8,
                   src + q * ADD_PLANE + (1 + add_rot(i, r)) * ADD_PITCH + 8, ADD_IPX);
}

/* interiors of n images (stride s) := v */
static void add_poison(int8_t *Z, long s, int v, int n) {
    for (int i = 0; i < n; i++)
        for (long q = 0; q < ADD_CO; q++)
            for (long r = 1; r <= ADD_NR; r++)
                memset(Z + i * s + q * ADD_PLANE + r * ADD_PITCH + 8, v, ADD_IPX);
}

/* differing bytes of n images (stride ADD_SZ): interior of the planes vs everything else */
static void add_cmp(const int8_t *got, const int8_t *want, long n, long *bad_in, long *bad_out) {
    for (long b = 0; b < n * ADD_SZ; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % ADD_SZ, rr = o % ADD_PLANE / ADD_PITCH, px = o % ADD_PITCH / 8;
        ++*(o < (long)ADD_BUF && rr >= 1 && rr <= ADD_NR && px >= 1 && px <= ADD_W ? bad_in : bad_out);
    }
}

/* ---- member API ---- */
static int inst_add_member_init(void) {
    g_expZ = (int8_t *)malloc((size_t)ADD_N * ADD_BUF);
    if (!g_expZ)
        return 1;
#ifdef NET_CHAIN /* a chain: the header holds the golden of every image (net_gen3 chain_goldens, propagated) */
    memcpy(g_expZ, inst_add_ref, (size_t)ADD_N * ADD_BUF);
#else
    for (int i = 0; i < ADD_N; i++)
        add_image(g_expZ + (long)i * ADD_BUF, inst_add_ref, i);
#endif
    return 0;
}

static void inst_add_member_fill(int8_t *x, long sx, int n) {
    for (int i = 0; i < n; i++)
        add_image(x + (long)i * sx, inst_add_v, i);
}

static void inst_add_member_fill_res(int8_t *res, long sr, int n) {
    for (int i = 0; i < n; i++)
        add_image(res + (long)i * sr, inst_add_a, i);
}

static void inst_add_member_poison(int8_t *z, long sz, int n, int v) { add_poison(z, sz, v, n); }

static int inst_add_member_launch(int8_t *x, int8_t *z, int8_t *res, int n) {
    __Runtime_plan_image_group(n); /* n <= 1: a plain launch */
    add_run(x, z, res);
    return 0;
}

static long inst_add_member_check(const int8_t *x, long sx, const int8_t *z, long sz, int n) {
    (void)x, (void)sx; /* the expected output is the layer's golden (data) */
    long bad = 0;
    for (int i = 0; i < n; i++) {
        const int8_t *want = g_expZ + (long)i * ADD_BUF, *got = z + (long)i * sz;
        for (long b = 0; b < (long)ADD_BUF; b++)
            bad += got[b] != want[b];
    }
    return bad;
}

#ifndef NET_CHAIN
int main() {
    if (inst_add_member_init()) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    int8_t *V = (int8_t *)__Runtime_alloc_uncached((size_t)ADD_N * ADD_SZ);
    int8_t *RS = (int8_t *)__Runtime_alloc_uncached((size_t)ADD_N * ADD_SZ);
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)ADD_N * ADD_SZ);
    int8_t *eV = (int8_t *)malloc((size_t)ADD_N * ADD_SZ), *eRS = (int8_t *)malloc((size_t)ADD_N * ADD_SZ);
    int8_t *eZ = (int8_t *)malloc((size_t)ADD_N * ADD_SZ);
    if (!V || !RS || !Z || !eV || !eRS || !eZ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    /* the whole image (gap included) is compared in the standalone run: the gap is the test's 0x5A */
    inst_add_member_fill(eV, ADD_SZ, ADD_N);
    inst_add_member_fill_res(eRS, ADD_SZ, ADD_N);
    for (int i = 0; i < ADD_N; i++) {
        int8_t *z = eZ + i * ADD_SZ;
        memcpy(z, g_expZ + (long)i * ADD_BUF, ADD_BUF);
        memset(z + ADD_BUF, 0x5A, ADD_SZ - ADD_BUF);
        memset(eV + i * ADD_SZ + ADD_BUF, 0x5A, ADD_SZ - ADD_BUF);
        memset(eRS + i * ADD_SZ + ADD_BUF, 0x5A, ADD_SZ - ADD_BUF);
    }
    memcpy(V, eV, (size_t)ADD_N * ADD_SZ), memcpy(RS, eRS, (size_t)ADD_N * ADD_SZ), memcpy(Z, eZ, (size_t)ADD_N * ADD_SZ);
    inst_add_member_poison(Z, ADD_SZ, ADD_N, 0x55);

    inst_add_member_launch(V, Z, RS, 1); /* the first launch is a plain one (image 0): it loads the kernel and the plan */
    long zi = 0, zo = 0;
    add_cmp(Z, eZ, 1, &zi, &zo);
    printf("[add] plain launch, image 0: %ld bad interior bytes, %ld bad other bytes\n", zi, zo);
    long fail = zi + zo;

    __Runtime_plan_image_buffer(V, (size_t)ADD_SZ);
    __Runtime_plan_image_buffer(RS, (size_t)ADD_SZ);
    __Runtime_plan_image_buffer(Z, (size_t)ADD_SZ);
    double us = 0;
    for (int pass = 0; pass < ADD_PASSES; pass++) {
        inst_add_member_poison(Z, ADD_SZ, ADD_N, 0x55 + pass);
        XTime t0, t1;
        XTime_GetTime(&t0);
        inst_add_member_launch(V, Z, RS, ADD_N);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / ADD_N;
        zi = zo = 0;
        long vi = 0, vo = 0, ri = 0, ro = 0;
        add_cmp(Z, eZ, ADD_N, &zi, &zo);
        add_cmp(V, eV, ADD_N, &vi, &vo);
        add_cmp(RS, eRS, ADD_N, &ri, &ro);
        printf("[add] N=%d pass %d: %.1f us/image; bad bytes: Z interior %ld, Z other %ld, V %ld, RS %ld, member check %ld\n",
               ADD_N, pass, a, zi, zo, vi + vo, ri + ro, inst_add_member_check(V, ADD_SZ, Z, ADD_SZ, ADD_N));
        fail += zi + zo + vi + vo + ri + ro;
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY add N=%d: %.1f us per image (mean of passes 1-%d)\n", ADD_N, us / (ADD_PASSES - 1),
           ADD_PASSES - 1);
    printf("GOLDEN %s: add N=%d, %d passes, every byte of V / RS / Z checked\n", fail ? "FAIL" : "PASS", ADD_N,
           ADD_PASSES);
    return fail ? 1 : 0;
}
#endif
