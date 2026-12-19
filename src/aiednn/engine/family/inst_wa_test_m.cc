/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Member copy of inst_wa_test.cc (wide 1x1 with the fused residual add, INSTW_ADD=1): the same test, split into the
 * member API used by a chain (the add rider is the `res` argument).
 *   <F>_member_init()                          once: weights (arranged), expected output of every image
 *   <F>_member_fill(x, sx, n)                  the input images of the layer (image i at x + i * sx)
 *   <F>_member_fill_res(res, sr, n)            the addend images (image i at res + i * sr; planes 0..CO-1 = the addend)
 *   <F>_member_poison(z, sz, n, v)             the output planes of n images := v
 *   <F>_member_launch(x, z, res, n)            one group of n images: x = conv input, res = addend, z = output
 *   <F>_member_check(x, sx, z, sz, n)          bad bytes of the output planes (x unused: the expected output is the data's)
 * main() exists only when NET_CHAIN is not defined (standalone regression: the same checks as inst_wa_test.cc).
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

#include "inst_w_data.h"   /* inst_w, inst_x, inst_ref, inst_add */
#include "inst_w_params.h" /* INSTW_S, INSTW_S1, INSTW_ZP_IN, INSTW_ZP_OUT, inst_p */
#include "inst_wa_kernel.cc"
#if INSTW_QFORM != INSTW_D_QFORM
#error "INSTW_QFORM differs from the weight order of the data (regenerate with INSTW_QFORM=... inst_wa_gen_data.py)"
#endif

#if INSTW_CB != INSTW_D_CB || INSTW_CO != INSTW_D_CO || INSTW_NR != INSTW_D_NR || INSTW_W != INSTW_D_W || INSTW_ACT != INSTW_D_ACT
#error "the --define geometry differs from the layer data (regenerate with inst_wa_gen_data.py / defs.py)"
#endif
#if INSTW_IPX != INSTW_W * 8 || INSTW_PITCH != ((INSTW_W + 2 + 7) / 8) * 8 * 8 || INSTW_PLANE != (INSTW_NR + 2) * INSTW_PITCH || INSTW_BASE != INSTW_PITCH + 8
#error "the buffer-position defines differ from the arithmetic of inst_wa_kernel.cc"
#endif

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define INSTW_PLN INSTW_PLANE
/* planes of one Q image: the output needs CO planes (CO > CB: no concat partner, the image is CO planes) */
#define INSTW_QP (INSTW_CO > INSTW_CB ? INSTW_CO : INSTW_CB)
#define INSTW_PIT INSTW_PITCH
#define INSTW_ROW(i, r) (((r) + INSTW_ROT_STEP * (i)) % INSTW_NR)

static int8_t *g_w;
static int8_t *g_expQ; /* expected output: the CO planes of every image, [n][CO][PLN] */

static void inst_run(int8_t *x, int8_t *z, int8_t *rs) {
    aieSetDevice(0);
    aieArray device;
#ifdef NET_CHAIN /* a chain: one spare column left of the mesh grants the control spine (as the old chain) */
    aieMesh mesh = device.partition({INSTW_COL0 - 1, INSTW_COL0 + INSTW_MESH - 1, INSTW_ROW0, INSTW_ROW1}, INSTW_MESH, INSTW_MESH);
#else
    aieMesh mesh = device.partition({INSTW_COL0, INSTW_COL0 + INSTW_MESH - 1, INSTW_ROW0, INSTW_ROW1}, INSTW_MESH, INSTW_MESH);
#endif
#if INSTW_ADD
    layer_instw<<<mesh>>>(x, g_w, rs, z);
#else
    (void)rs;
    layer_instw<<<mesh>>>(x, g_w, z);
#endif
}

/* one P8 image: `planes` planes of value zp, then planes [p0, p1) of src ([planes][rows][pitch] in P8 form),
   interior rows rotated by rot. planes = 0 leaves the planes as they are. */
static void inst_fill(int8_t *img, long planes, int zp, const int8_t *src, long p0, long p1, int rot) {
    memset(img, zp, planes * INSTW_PLN);
    for (long q = p0; q < p1; q++)
        for (long r = 0; r < INSTW_NR; r++)
            memcpy(img + q * INSTW_PLN + (1 + r) * INSTW_PIT + 8, src + q * INSTW_PLN + (1 + INSTW_ROW(rot, r)) * INSTW_PIT + 8,
                   INSTW_IPX);
}

/* interiors of planes [p0, p1) := value v (poison) */
static void inst_poison(int8_t *img, long p0, long p1, int v) {
    for (long q = p0; q < p1; q++)
        for (long r = 0; r < INSTW_NR; r++)
            memset(img + q * INSTW_PLN + (1 + r) * INSTW_PIT + 8, v, INSTW_IPX);
}

/* differing bytes of n images (stride s) against the expected images; interior vs everything else */
static void inst_cmp(const int8_t *got, const int8_t *want, long s, long n, long planes, long *bad_in, long *bad_out) {
    for (long b = 0; b < n * s; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % s, rr = o % INSTW_PLN / INSTW_PIT, px = o % INSTW_PIT / 8;
        const int interior = o < planes * INSTW_PLN && rr >= 1 && rr <= INSTW_NR && px >= 1 && px <= INSTW_W;
        ++*(interior ? bad_in : bad_out);
    }
}

/* ---- member API ---- */
static int inst_wa_member_init(void) {
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)INSTW_MESH * INSTW_WTOT);
    if (!g_w)
        return 1;
    aiehlc_plan_arrange(1, inst_w, g_w);
    g_expQ = (int8_t *)malloc((size_t)INSTW_N * INSTW_CO * INSTW_PLN);
    if (!g_expQ)
        return 1;
#ifdef NET_CHAIN /* a chain: the header holds the golden of every image (net_gen3 chain_goldens, propagated) */
    memcpy(g_expQ, inst_ref, (size_t)INSTW_N * INSTW_CO * INSTW_PLN);
#else
    for (int i = 0; i < INSTW_N; i++)
        inst_fill(g_expQ + (long)i * INSTW_CO * INSTW_PLN, INSTW_CO, INSTW_ZP_OUT, inst_ref, 0, INSTW_CO, i);
#endif
    return 0;
}

static void inst_wa_member_fill(int8_t *x, long sx, int n) {
    for (int i = 0; i < n; i++)
        inst_fill(x + (long)i * sx, INSTW_CB, INSTW_ZP_IN, inst_x, 0, INSTW_CB, i);
}

/* the addend of image i: planes 0..CO-1 = the layer's addend (rotated like the input), the rest zero */
static void inst_wa_member_fill_res(int8_t *res, long sr, int n) {
    for (int i = 0; i < n; i++)
        inst_fill(res + (long)i * sr, INSTW_QP, 0, inst_add, 0, INSTW_CO, i);
}

static void inst_wa_member_poison(int8_t *z, long sz, int n, int v) {
    for (int i = 0; i < n; i++)
        inst_poison(z + (long)i * sz, 0, INSTW_CO, v);
}

static int inst_wa_member_launch(int8_t *x, int8_t *z, int8_t *res, int n) {
    __Runtime_plan_image_group(n); /* n <= 1: a plain launch */
    inst_run(x, z, res);
    return 0;
}

static long inst_wa_member_check(const int8_t *x, long sx, const int8_t *z, long sz, int n) {
    (void)x, (void)sx; /* the expected output is the layer's golden (data), not a function of the input here */
    long bad = 0;
    for (int i = 0; i < n; i++) {
        const int8_t *want = g_expQ + (long)i * INSTW_CO * INSTW_PLN, *got = z + (long)i * sz;
        for (long b = 0; b < (long)INSTW_CO * INSTW_PLN; b++)
            bad += got[b] != want[b];
    }
    return bad;
}

#ifndef NET_CHAIN
int main() {
    if (inst_wa_member_init()) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    const long SP = (long)INSTW_QP * INSTW_PLN + INSTW_GAP;
    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)INSTW_N * SP);
    int8_t *Q = (int8_t *)__Runtime_alloc_uncached((size_t)INSTW_N * SP);
    int8_t *RS = (int8_t *)__Runtime_alloc_uncached((size_t)INSTW_N * SP);
    int8_t *eP = (int8_t *)malloc((size_t)INSTW_N * SP), *eQ = (int8_t *)malloc((size_t)INSTW_N * SP);
    int8_t *eRS = (int8_t *)malloc((size_t)INSTW_N * SP);
    if (!P || !Q || !RS || !eP || !eQ || !eRS) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    memset(eP, 0x5A, (size_t)INSTW_N * SP), memset(eQ, 0x5A, (size_t)INSTW_N * SP);
    inst_wa_member_fill(eP, SP, INSTW_N);
    inst_wa_member_fill_res(eRS, SP, INSTW_N);
    for (int i = 0; i < INSTW_N; i++) {
        int8_t *q = eQ + i * SP;
        inst_fill(q, INSTW_QP, INSTW_ZP_OUT, inst_x, INSTW_CO, INSTW_CB, i); /* concat partner: planes CO..CB-1 */
        memcpy(q, g_expQ + (long)i * INSTW_CO * INSTW_PLN, (size_t)INSTW_CO * INSTW_PLN); /* expected output: planes 0..CO-1 */
    }
    memcpy(P, eP, (size_t)INSTW_N * SP), memcpy(Q, eQ, (size_t)INSTW_N * SP), memcpy(RS, eRS, (size_t)INSTW_N * SP);
    inst_wa_member_poison(Q, SP, INSTW_N, 0x55);

    inst_wa_member_launch(P, Q, RS, 1); // the first launch is a plain one (image 0): it loads the kernel and the plan
    long b1 = 0, b0 = 0, r1 = 0, r0 = 0;
    inst_cmp(Q, eQ, SP, 1, INSTW_CO, &b1, &b0);
    inst_cmp(RS, eRS, SP, 1, INSTW_QP, &r1, &r0);
    printf("[inst] layer %d, plain launch, image 0: %ld bad interior bytes, %ld bad other bytes, addend changed %ld\n",
           INSTW_LAYER, b1, b0, r1 + r0);
    long fail = b1 + b0 + r1 + r0;

    __Runtime_plan_image_buffer(P, (size_t)SP);
    __Runtime_plan_image_buffer(Q, (size_t)SP);
    __Runtime_plan_image_buffer(RS, (size_t)SP);
    double us = 0, usum = 0;
    for (int pass = 0; pass < INSTW_PASSES; pass++) {
        inst_wa_member_poison(Q, SP, INSTW_N, 0x55);
        XTime t0, t1;
        XTime_GetTime(&t0);
        inst_wa_member_launch(P, Q, RS, INSTW_N); // n images of the layer
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / INSTW_N;
        long qi = 0, qo = 0, pi = 0, po = 0, ai = 0, ao = 0;
        inst_cmp(P, eP, SP, INSTW_N, INSTW_CB, &pi, &po);
        inst_cmp(Q, eQ, SP, INSTW_N, INSTW_QP, &qi, &qo);
        inst_cmp(RS, eRS, SP, INSTW_N, INSTW_QP, &ai, &ao);
        const long mc = inst_wa_member_check(P, SP, Q, SP, INSTW_N);
        printf("[inst] layer %d N=%d pass %d: %.1f us/image; bad bytes: Q interior %ld, Q other %ld, P %ld, addend %ld, member check %ld\n",
               INSTW_LAYER, INSTW_N, pass, a, qi, qo, pi + po, ai + ao, mc);
        fail += pi + po + qi + qo + ai + ao + mc;
        if (pass >= 1)
            us += a, usum += 1;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY inst_wa layer=%d N=%d: %.1f us per image (mean of passes 1-%d)\n", INSTW_LAYER, INSTW_N,
           us / usum, INSTW_PASSES - 1);
    printf("GOLDEN %s: inst_wa layer %d N=%d, %d passes, every byte of P / Q / addend checked\n", fail ? "FAIL" : "PASS",
           INSTW_LAYER, INSTW_N, INSTW_PASSES);
    return fail ? 1 : 0;
}
#endif
