/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Member copy of inst_c3q_test.cc (net_gen3): the same test, split into the member API used by a chain.
 *   <F>_member_init()                          once: weights (arranged)
 *   <F>_member_fill(x, sx, n)                  the input images of the layer (image i at x + i * sx)
 *   <F>_member_poison(z, sz, n, v)             the interiors of the CO output planes of n images := v
 *   <F>_member_launch(x, z, res, n)            one group of n images; res = the addend (ADD=1 members only)
 *                                              INST3_RH > 1: one group launch per row part (pointers shifted by
 *                                              part x NR rows); INST3_ADD + INST3_RBC: no weight argument
 *   <F>_member_check(x, sx, z, sz, n)          bad bytes of the output images (x unused: the expected output
 *                                              is the layer's golden per image)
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

#include "inst_data.h"   /* inst_w, inst_xs, inst_refs (+ inst_as with INST3_ADD) */
#include "inst_params.h" /* INST_S, INST_S1, INST_ZP_IN, INST_ZP_OUT, inst_p */
#include "inst_c3q_kernel.cc"

/* row parts: the image runs as INST3_RH launches of INST3_NR rows each, in place (the buffer pointers of part k are
   k * NR rows down); INST3_PLANE stays the image's plane stride. A literal of the member (net_gen3 writes it). */
#ifndef INST3_RH
#define INST3_RH 1
#endif
#if INST3_RH > 1
#define INST3_TNR (INST3_NR * INST3_RH) /* the image's interior rows: the poison and the checks */
#else
#define INST3_TNR INST3_NR
#endif
#if INST3_CB != INST3_D_CB || INST3_CO != INST3_D_CO || INST3_TNR != INST3_D_NR || INST3_W != INST3_D_W || INST3_ACT != INST3_D_ACT
#error "the --define geometry differs from the layer data (regenerate with inst_c3_gen_data.py / defs.py)"
#endif
#if !defined(NET_CHAIN) && INST3_CB != INST3_CO
#error "the standalone main of this copy needs CO == CB (a chain member may have CO != CB: layer 116)"
#endif
#if INST3_PITCH != 8 * (((INST3_W + 2 + 7) / 8) * 8) || INST3_PLANE != (INST3_TNR + 2) * INST3_PITCH
#error "the P8 pitch / plane defines differ from the window arithmetic"
#endif
#if INST3_IPX != 8 * INST3_W || INST3_IPX2 != 8 * (INST3_W + 2) || INST3_BASE != INST3_PITCH + 8
#error "the row / origin defines differ from the window arithmetic"
#endif
#if INST3_NROW * INST3_MESH != INST3_NR || INST3_OPC * INST3_MESH != INST3_CO
#error "rows and planes must split over the mesh"
#endif
#if (INST3_NROW % INST3_ROWB) != 0
#error "the output block rows must divide the core's rows (INST3_ROWB)"
#endif

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define INST3_IMG (INST3_CB * INST3_PLANE)
#define INST3_OIMG (INST3_CO * INST3_PLANE) /* an output image: CO planes (CO != CB for layer 116) */
#define INST3_SP (INST3_IMG + INST3_GAP)

static int8_t *g_w;

static void inst3_run(int8_t *x, int8_t *z, int8_t *res) {
    aieSetDevice(0);
    aieArray device;
#ifdef NET_CHAIN /* a chain: one spare column left of the mesh grants the control spine (as the old chain) */
    aieMesh mesh = device.partition({INST3_COL0 - 1, INST3_COL0 + INST3_MESH - 1, INST3_ROW0, INST3_ROW1}, INST3_MESH,
                                    INST3_MESH);
#else
    aieMesh mesh = device.partition({INST3_COL0, INST3_COL0 + INST3_MESH - 1, INST3_ROW0, INST3_ROW1}, INST3_MESH,
                                    INST3_MESH);
#endif
#if INST3_ADD && INST3_RBC /* the weights are kernel constants (no w argument) */
    layer_inst3<<<mesh>>>(x, res, z);
#elif INST3_ADD
    layer_inst3<<<mesh>>>(x, g_w, res, z);
#else
    (void)res;
    layer_inst3<<<mesh>>>(x, g_w, z);
#endif
}

/* interiors (rows 1..NR, px 1..W) of planes [0, planes) := v (poison) */
static void inst3_poison(int8_t *img, long planes, int v) {
    for (long q = 0; q < planes; q++)
        for (long r = 0; r < INST3_TNR; r++)
            memset(img + q * INST3_PLANE + (1 + r) * INST3_PITCH + 8, v, INST3_IPX);
}

/* differing bytes of n images (stride s) against the expected images; interior vs everything else */
static void inst3_cmp(const int8_t *got, const int8_t *want, long s, long n, long planes, long *bad_in, long *bad_out) {
    for (long b = 0; b < n * s; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % s, rr = o % INST3_PLANE / INST3_PITCH, px = o % INST3_PITCH / 8;
        const int interior = o < planes * INST3_PLANE && rr >= 1 && rr <= INST3_TNR && px >= 1 && px <= INST3_W;
        ++*(interior ? bad_in : bad_out);
    }
}

/* ---- member API ---- */
static int inst_c3q_member_init(void) {
#if INST3_ADD && INST3_RBC
#if !defined(INST3_D_RBC)
#error "INST3_RBC needs the data of inst_c3q_gen_data.py with INST3_RBC set (inst_wc in inst_params.h)"
#endif
    g_w = NULL;
#else
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)INST3_MESH * INST3_WCOL);
    if (!g_w)
        return 1;
    aiehlc_plan_arrange(1, inst_w, g_w);
#endif
    return 0;
}

static void inst_c3q_member_fill(int8_t *x, long sx, int n) {
    for (int i = 0; i < n; i++)
        memcpy(x + (long)i * sx, inst_xs + (long)i * INST3_IMG, INST3_IMG);
}

static void inst_c3q_member_poison(int8_t *z, long sz, int n, int v) {
    for (int i = 0; i < n; i++)
        inst3_poison(z + (long)i * sz, INST3_CO, v);
}

static int inst_c3q_member_launch(int8_t *x, int8_t *z, int8_t *res, int n) {
#if INST3_RH > 1 /* one launch (group) per row part; the registered image ranges cover the shifted pointers */
    for (int part = 0; part < INST3_RH; part++) {
        const long off = (long)part * INST3_NR * INST3_PITCH;
        __Runtime_plan_image_group(n);
        inst3_run(x + off, z + off, res ? res + off : NULL);
    }
#else
    __Runtime_plan_image_group(n); /* n <= 1: a plain launch */
    inst3_run(x, z, res);
#endif
    return 0;
}

static long inst_c3q_member_check(const int8_t *x, long sx, const int8_t *z, long sz, int n) {
    (void)x, (void)sx; /* the expected output is the layer's golden (data) of each image */
    long bad = 0;
    for (int i = 0; i < n; i++) {
        const int8_t *want = inst_refs + (long)i * INST3_OIMG, *got = z + (long)i * sz;
        long bi = 0, shown = 0;
        for (long b = 0; b < (long)INST3_OIMG; b++) {
            if (got[b] == want[b])
                continue;
            bi++;
#ifdef NET_CHAIN /* diagnostic: the first mismatches of the first two images (plane, row, column) */
            if (i < 2 && shown < 4) {
                const long o = b % INST3_PLANE;
                printf("[diag] img %d plane %ld row %ld col %ld got %d want %d\n", i, b / INST3_PLANE, o / INST3_PITCH,
                       o % INST3_PITCH, got[b], want[b]);
                shown++;
            }
#endif
        }
        bad += bi;
#ifdef NET_CHAIN
        printf("[diag] img %d bad %ld\n", i, bi);
#endif
    }
    return bad;
}

#ifndef NET_CHAIN
int main() {
    if (inst_c3q_member_init()) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)INST3_N * INST3_SP);
    int8_t *Q = (int8_t *)__Runtime_alloc_uncached((size_t)INST3_N * INST3_SP);
    int8_t *eP = (int8_t *)malloc((size_t)INST3_N * INST3_SP), *eQ = (int8_t *)malloc((size_t)INST3_N * INST3_SP);
#if INST3_ADD /* the addend images: a third input, same geometry as P (read in place) */
    int8_t *RS = (int8_t *)__Runtime_alloc_uncached((size_t)INST3_N * INST3_SP);
    int8_t *eRS = (int8_t *)malloc((size_t)INST3_N * INST3_SP);
    if (!RS || !eRS) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    memset(eRS, 0x5A, (size_t)INST3_N * INST3_SP);
    for (int i = 0; i < INST3_N; i++)
        memcpy(eRS + (long)i * INST3_SP, inst_as + (long)i * INST3_IMG, INST3_IMG);
    memcpy(RS, eRS, (size_t)INST3_N * INST3_SP);
#else
    int8_t *RS = NULL;
    int8_t *eRS = NULL;
#endif
    if (!P || !Q || !eP || !eQ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    memset(eP, 0x5A, (size_t)INST3_N * INST3_SP), memset(eQ, 0x5A, (size_t)INST3_N * INST3_SP);
    inst_c3q_member_fill(eP, INST3_SP, INST3_N);
    for (int i = 0; i < INST3_N; i++)
        memcpy(eQ + (long)i * INST3_SP, inst_refs + (long)i * INST3_IMG, INST3_IMG);
    memcpy(P, eP, (size_t)INST3_N * INST3_SP), memcpy(Q, eQ, (size_t)INST3_N * INST3_SP);
    inst_c3q_member_poison(Q, INST3_SP, INST3_N, 0x55);

    inst_c3q_member_launch(P, Q, RS, 1); // the first launch is a plain one (image 0): it loads the kernel and the plan
    long b1 = 0, b0 = 0;
    inst3_cmp(Q, eQ, INST3_SP, 1, INST3_CO, &b1, &b0);
    printf("[inst3] layer %d, plain launch, image 0: %ld bad interior bytes, %ld bad other bytes\n", INST_LAYER, b1, b0);
    long fail = b1 + b0;

    __Runtime_plan_image_buffer(P, (size_t)INST3_SP);
    __Runtime_plan_image_buffer(Q, (size_t)INST3_SP);
#if INST3_ADD
    __Runtime_plan_image_buffer(RS, (size_t)INST3_SP);
#endif
    double us = 0;
    for (int pass = 0; pass < INST3_PASSES; pass++) {
        inst_c3q_member_poison(Q, INST3_SP, INST3_N, 0x55);
        XTime t0, t1;
        XTime_GetTime(&t0);
        inst_c3q_member_launch(P, Q, RS, INST3_N); // N images of the layer
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / INST3_N;
        long qi = 0, qo = 0, pi = 0, po = 0;
        inst3_cmp(P, eP, INST3_SP, INST3_N, INST3_CB, &pi, &po);
        inst3_cmp(Q, eQ, INST3_SP, INST3_N, INST3_CO, &qi, &qo);
        printf("[inst3] layer %d N=%d pass %d: %.1f us/image; bad bytes: Q interior %ld, Q other %ld, P %ld\n",
               INST_LAYER, INST3_N, pass, a, qi, qo, pi + po);
        long ri = 0, ro = 0;
#if INST3_ADD
        inst3_cmp(RS, eRS, INST3_SP, INST3_N, INST3_CO, &ri, &ro);
#endif
        fail += pi + po + qi + qo + ri + ro;
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY inst_c3 layer=%d N=%d: %.1f us per image (mean of passes 1-%d)\n", INST_LAYER, INST3_N,
           us / (INST3_PASSES - 1), INST3_PASSES - 1);
    printf("GOLDEN %s: inst_c3 layer %d N=%d, %d passes, every byte of P / Q checked\n", fail ? "FAIL" : "PASS",
           INST_LAYER, INST3_N, INST3_PASSES);
    return fail ? 1 : 0;
}
#endif
