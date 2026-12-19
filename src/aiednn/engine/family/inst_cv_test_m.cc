/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Member copy of inst_cv_test.cc (net_gen3): the same test, split into the member API used by a chain.
 *   <F>_member_init()                          once: weights (arranged), expected output of every image
 *   <F>_member_fill(x, sx, n)                  the input images of the layer (image i at x + i * sx), CB planes
 *   <F>_member_poison(z, sz, n, v)             the interiors of the CO output planes of n images := v
 *   <F>_member_launch(x, z, res, n)            one group of n images (res unused: no fused add in this family)
 *   <F>_member_check(x, sx, z, sz, n)          bad bytes of the CO output planes (x unused: the expected output is
 *                                              the layer's golden rotated per image)
 * The member API is what a chain (net_gen3.py, NET_CHAIN) calls; main() exists only when NET_CHAIN is not defined.
 * net_gen3 prefixes every file-scope name of a member copy (L<n>_), so two members of one family share one TU.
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

#include "inst_data.h"   /* inst_w, inst_x, inst_ref */
#include "inst_params.h" /* INST_S, INST_S1, INST_ZP_IN, INST_ZP_OUT, inst_p */
#include "inst_cv_kernel.cc"

#if INST_CB != INST_D_CB || INST_CO != INST_D_CO || INST_NR != INST_D_NR || INST_W != INST_D_W || INST_ACT != INST_D_ACT
#error "the --define geometry differs from the layer data (regenerate with inst_gen_data.py / defs.py)"
#endif
#if (INST_CO - INST_WP) % (INST_MESH - 1) != 0
#error "the output window step is not an integer: CO - WP must be a multiple of MESH - 1"
#endif
#if INST_IPX != INST_W * 8 || INST_PITCH != ((INST_W + 2 + 7) / 8) * 8 * 8 || INST_PLANE != (INST_NR + 2) * INST_PITCH || INST_BASE != INST_PITCH + 8
#error "the buffer-position defines differ from the window arithmetic of inst_cv_kernel.cc"
#endif

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

/* INST_CO_REAL / INST_PAD_VAL (inst_gen_data.py, INST_CO_PAD): planes [INST_CO_REAL, INST_CO) are zero-weight pad
   planes whose interior must equal INST_PAD_VAL; the others are the layer's real planes (checked against the golden). */
#ifndef INST_CO_REAL
#define INST_CO_REAL INST_CO
#define INST_PAD_VAL 0
#endif
#define INST_PLN INST_PLANE
#define INST_PIT INST_PITCH
#define INST_IN_B (INST_CB * INST_PLN)
#define INST_ROW(i, r) (((r) + INST_ROT_STEP * (i)) % INST_NR)

static int8_t *g_w;
static int8_t *g_expQ; /* expected output: the CO planes of every image, [n][CO][PLN] */

static void inst_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
#ifdef NET_CHAIN /* a chain: one spare column left of the mesh grants the control spine (as the old chain) */
    aieMesh mesh = device.partition({INST_COL0 - 1, INST_COL0 + INST_MESH - 1, INST_ROW0, INST_ROW1}, INST_MESH, INST_MESH);
#else
    aieMesh mesh = device.partition({INST_COL0, INST_COL0 + INST_MESH - 1, INST_ROW0, INST_ROW1}, INST_MESH, INST_MESH);
#endif
    layer_inst<<<mesh>>>(x, g_w, z);
}

/* one P8 image: `planes` planes of value zp, then planes [p0, p1) of src ([planes][rows][pitch] in P8 form),
   interior rows rotated by rot. planes = 0 leaves the planes as they are. */
static void inst_fill(int8_t *img, long planes, int zp, const int8_t *src, long p0, long p1, int rot) {
    memset(img, zp, planes * INST_PLN);
    for (long q = p0; q < p1; q++)
        for (long r = 0; r < INST_NR; r++)
            memcpy(img + q * INST_PLN + (1 + r) * INST_PIT + 8, src + q * INST_PLN + (1 + INST_ROW(rot, r)) * INST_PIT + 8,
                   INST_IPX);
}

/* interiors of planes [p0, p1) := value v (poison) */
static void inst_poison(int8_t *img, long p0, long p1, int v) {
    for (long q = p0; q < p1; q++)
        for (long r = 0; r < INST_NR; r++)
            memset(img + q * INST_PLN + (1 + r) * INST_PIT + 8, v, INST_IPX);
}

/* differing bytes of n images (stride s) against the expected images; interior vs everything else */
static void inst_cmp(const int8_t *got, const int8_t *want, long s, long n, long planes, long *bad_in, long *bad_out) {
    for (long b = 0; b < n * s; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % s, rr = o % INST_PLN / INST_PIT, px = o % INST_PIT / 8;
        const int interior = o < planes * INST_PLN && rr >= 1 && rr <= INST_NR && px >= 1 && px <= INST_W;
        ++*(interior ? bad_in : bad_out);
    }
}

/* differing interior bytes of planes [p0, p1) of n images (stride s): got vs want, or vs the constant v if want is NULL */
static long inst_bad_planes(const int8_t *got, const int8_t *want, int v, long s, long n, long p0, long p1) {
    long bad = 0;
    for (long i = 0; i < n; i++)
        for (long q = p0; q < p1; q++)
            for (long r = 0; r < INST_NR; r++)
                for (long c = 0; c < INST_IPX; c++) {
                    const long o = i * s + q * INST_PLN + (1 + r) * INST_PIT + 8 + c;
                    if (got[o] != (want ? want[o] : (int8_t)v))
                        bad++;
                }
    return bad;
}

/* ---- member API ---- */
static int inst_cv_member_init(void) {
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)INST_MESH * INST_WBLK);
    if (!g_w)
        return 1;
    aiehlc_plan_arrange(1, inst_w, g_w);
    g_expQ = (int8_t *)malloc((size_t)INST_N * INST_CO * INST_PLN);
    if (!g_expQ)
        return 1;
#ifdef NET_CHAIN /* a chain: the header holds the golden of every image (net_gen3 chain_goldens, propagated) */
    memcpy(g_expQ, inst_ref, (size_t)INST_N * INST_CO * INST_PLN);
#else
    for (int i = 0; i < INST_N; i++)
        inst_fill(g_expQ + (long)i * INST_CO * INST_PLN, INST_CO, INST_ZP_OUT, inst_ref, 0, INST_CO, i);
#endif
    return 0;
}

static void inst_cv_member_fill(int8_t *x, long sx, int n) {
    for (int i = 0; i < n; i++)
        inst_fill(x + (long)i * sx, INST_CB, INST_ZP_IN, inst_x, 0, INST_CB, i);
}

static void inst_cv_member_poison(int8_t *z, long sz, int n, int v) {
    for (int i = 0; i < n; i++)
        inst_poison(z + (long)i * sz, 0, INST_CO, v);
}

static int inst_cv_member_launch(int8_t *x, int8_t *z, int8_t *res, int n) {
    (void)res; /* the 1x1 conv without the fused add */
    __Runtime_plan_image_group(n); /* n <= 1: a plain launch */
    inst_run(x, z);
    return 0;
}

static long inst_cv_member_check(const int8_t *x, long sx, const int8_t *z, long sz, int n) {
    (void)x, (void)sx; /* the expected output is the layer's golden (data), rotated per image */
    long bad = 0;
    for (int i = 0; i < n; i++) {
        const int8_t *want = g_expQ + (long)i * INST_CO * INST_PLN, *got = z + (long)i * sz;
        for (long b = 0; b < (long)INST_CO * INST_PLN; b++)
            bad += got[b] != want[b];
    }
    return bad;
}

#ifndef NET_CHAIN
int main() {
    if (inst_cv_member_init()) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    const long SP = INST_IN_B + INST_GAP;
    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)INST_N * SP);
    int8_t *Q = (int8_t *)__Runtime_alloc_uncached((size_t)INST_N * SP);
    int8_t *eP = (int8_t *)malloc((size_t)INST_N * SP), *eQ = (int8_t *)malloc((size_t)INST_N * SP);
    if (!P || !Q || !eP || !eQ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    memset(eP, 0x5A, (size_t)INST_N * SP), memset(eQ, 0x5A, (size_t)INST_N * SP);
    inst_cv_member_fill(eP, SP, INST_N);
    for (int i = 0; i < INST_N; i++) {
        int8_t *q = eQ + i * SP;
        inst_fill(q, INST_CB, INST_ZP_OUT, inst_x, INST_CO, INST_CB, i); /* concat partner: planes CO..CB-1 */
        memcpy(q, g_expQ + (long)i * INST_CO * INST_PLN, (size_t)INST_CO * INST_PLN); /* expected output: planes 0..CO-1 */
    }
    memcpy(P, eP, (size_t)INST_N * SP), memcpy(Q, eQ, (size_t)INST_N * SP);
    inst_cv_member_poison(Q, SP, INST_N, 0x55);

    inst_cv_member_launch(P, Q, NULL, 1); // the first launch is a plain one (image 0): it loads the kernel and the plan
    long b1 = 0, b0 = 0;
    inst_cmp(Q, eQ, SP, 1, INST_CO, &b1, &b0);
    printf("[inst] layer %d, plain launch, image 0: %ld bad interior bytes, %ld bad other bytes\n", INST_LAYER, b1, b0);
    long fail = b1 + b0;

    __Runtime_plan_image_buffer(P, (size_t)SP);
    __Runtime_plan_image_buffer(Q, (size_t)SP);
    double us = 0, usum = 0;
    for (int pass = 0; pass < INST_PASSES; pass++) {
        inst_cv_member_poison(Q, SP, INST_N, 0x55);
        XTime t0, t1;
        XTime_GetTime(&t0);
        inst_cv_member_launch(P, Q, NULL, INST_N); // n images of the layer
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / INST_N;
        long qi = 0, qo = 0, pi = 0, po = 0;
        inst_cmp(P, eP, SP, INST_N, INST_CB, &pi, &po);
        inst_cmp(Q, eQ, SP, INST_N, INST_CB, &qi, &qo);
        const long mc = inst_cv_member_check(P, SP, Q, SP, INST_N);
        printf("[inst] layer %d N=%d pass %d: %.1f us/image; bad bytes: Q interior %ld, Q other %ld, P %ld, member check %ld\n",
               INST_LAYER, INST_N, pass, a, qi, qo, pi + po, mc);
        const long br = inst_bad_planes(Q, eQ, 0, SP, INST_N, 0, INST_CO_REAL);
        const long bp = inst_bad_planes(Q, NULL, INST_PAD_VAL, SP, INST_N, INST_CO_REAL, INST_CO);
        printf("[inst] layer %d pass %d: real planes 0..%d bad %ld, pad planes %d..%d bad %ld (value %d)\n", INST_LAYER,
               pass, INST_CO_REAL - 1, br, INST_CO_REAL, INST_CO - 1, bp, INST_PAD_VAL);
        fail += pi + po + qi + qo + mc + (INST_CO > INST_CO_REAL ? bp : 0);
        if (pass >= 1)
            us += a, usum += 1;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY inst_cv layer=%d N=%d: %.1f us per image (mean of passes 1-%d)\n", INST_LAYER, INST_N,
           us / usum, INST_PASSES - 1);
    printf("GOLDEN %s: inst_cv layer %d N=%d, %d passes, every byte of P / Q checked\n", fail ? "FAIL" : "PASS",
           INST_LAYER, INST_N, INST_PASSES);
    return fail ? 1 : 0;
}
#endif
