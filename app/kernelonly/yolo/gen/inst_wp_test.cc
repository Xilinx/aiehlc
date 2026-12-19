/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * One WIDE 1x1 conv layer run as P output PASSES of one kernel build (inst_wp_kernel.cc). Pass p computes the output
 * planes p*CO .. p*CO+CO-1 (CO = INSTW_CO planes = 8 * (channels per pass) / 8) from the whole input, with its own
 * weight stream (inst_wp_w, pass-major; the B / M / SiLU parameters are the front block of each column's stream) and
 * its own output base: the layer's output image holds all COF planes, pass p writes at p * CO * PLANE in each image.
 * Data: inst_wp_data.h / inst_wp_params.h (inst_wp_gen_data.py <layer> <dir>). Geometry from --define.
 *   P  [n images][INSTW_CB planes][P8 rows][P8 px][8]   the layer's input, images SP apart
 *   Q  [n images][max(CB, COF) planes]                  planes 0 .. COF-1 = the output, the rest a concat partner
 * Each pass is one host launch group of n images (__Runtime_plan_image_group); the image buffers registered for it
 * are P and that pass's Q base. Image i = the input with interior rows rotated by INSTW_ROT_STEP * i.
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

#include "inst_wp_data.h"   /* inst_wp_w (pass-major), inst_wp_x, inst_wp_ref */
#include "inst_wp_params.h" /* INSTW_S, INSTW_S1, INSTW_ZP_IN, INSTW_ZP_OUT, geometry of the data */
#include "inst_wp_kernel.cc"
#if INSTW_QFORM != INSTW_D_QFORM
#error "INSTW_QFORM differs from the weight order of the data (regenerate with INSTW_QFORM=... inst_wp_gen_data.py)"
#endif
#if INSTW_CB != INSTW_D_CB || INSTW_CO != INSTW_D_CO || INSTW_NR != INSTW_D_NR || INSTW_W != INSTW_D_W || INSTW_ACT != INSTW_D_ACT
#error "the --define geometry differs from the layer data (regenerate with inst_wp_gen_data.py / defs_p.py)"
#endif
#if INSTW_IPX != INSTW_W * 8 || INSTW_PITCH != ((INSTW_W + 2 + 7) / 8) * 8 * 8 || INSTW_PLANE != (INSTW_NR + 2) * INSTW_PITCH || INSTW_BASE != INSTW_PITCH + 8
#error "the buffer-position defines differ from the arithmetic of inst_wp_kernel.cc"
#endif

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
void __Runtime_plan_rearm(void);
#ifndef INSTW_REARM
#define INSTW_REARM 1
#endif
static int g_launches; /* launches so far (plain or group): every one after the first re-arms the plan */
static void inst_rearm(void) {
#if INSTW_REARM
    if (g_launches++ > 0)
        __Runtime_plan_rearm();
#else
    g_launches++;
#endif
}
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define INSTW_PLN INSTW_PLANE
#define INSTW_PIT INSTW_PITCH
#define INSTW_IN_B (INSTW_CB * INSTW_PLN)
#define INSTW_QP (INSTW_CB > INSTW_D_COF ? INSTW_CB : INSTW_D_COF) /* planes of one Q image */
#define INSTW_SP (INSTW_IN_B + INSTW_GAP)                          /* image stride of P */
#define INSTW_SQ (INSTW_QP * INSTW_PLN + INSTW_GAP)                /* image stride of Q */
#define INSTW_PB (INSTW_CO * INSTW_PLN)                            /* bytes of one pass in an image */
#define INSTW_ROW(i, r) (((r) + INSTW_ROT_STEP * (i)) % INSTW_NR)
#ifndef INSTW_RUN_PASSES
#define INSTW_RUN_PASSES INSTW_D_NPASS
#endif
#ifndef INSTW_REV /* diagnostic: 1 = passes in reverse order (the first launch after init is pass R-1) */
#define INSTW_REV 0
#endif
#define INSTW_PASS_AT(k) (INSTW_REV ? (R_ - 1 - (k)) : (k))
#define INSTW_WS (INSTW_MESH * INSTW_WTOT) /* bytes of one pass's arranged weights */

static int8_t *g_w[INSTW_D_NPASS];
static long R_;

static void inst_run(int8_t *x, int8_t *z, int8_t *w) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({INSTW_COL0, INSTW_COL0 + INSTW_MESH - 1, INSTW_ROW0, INSTW_ROW1}, INSTW_MESH, INSTW_MESH);
    layer_instw<<<mesh>>>(x, w, z);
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

/* differing bytes of n images of P (stride s, planes planes): interior vs everything else */
static void inst_cmp(const int8_t *got, const int8_t *want, long s, long n, long planes, long *bad_in, long *bad_out) {
    for (long b = 0; b < n * s; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % s, rr = o % INSTW_PLN / INSTW_PIT, px = o % INSTW_PIT / 8;
        const int interior = o < planes * INSTW_PLN && rr >= 1 && rr <= INSTW_NR && px >= 1 && px <= INSTW_W;
        ++*(interior ? bad_in : bad_out);
    }
}

/* every byte of the planes of one pass: got = Q + pass offset, want = expected Q + pass offset; n images, stride s.
   The first `show` differences are printed with their coordinates (pass, output plane, row, px, lane). */
static long inst_cmp_pass(const int8_t *got, const int8_t *want, long s, long n, int p, int show) {
    long bad = 0;
    for (long i = 0; i < n; i++)
        for (long b = 0; b < INSTW_PB; b++) {
            const int8_t g = got[i * s + b], w = want[i * s + b];
            if (g == w)
                continue;
            if (show > 0) {
                show--;
                printf("[inst] mismatch image %ld pass %d out plane %ld row %ld px %ld lane %ld: got %d want %d\n", i, p,
                       p * INSTW_CO + b / INSTW_PLN, (b % INSTW_PLN) / INSTW_PIT, (b % INSTW_PIT) / 8, b % 8, g, w);
            }
            bad++;
        }
    return bad;
}

int main() {
    const long N = INSTW_N;
    const long R = INSTW_RUN_PASSES;
    R_ = R;
#ifdef INSTW_SHARED_W /* diagnostic: one weight buffer, re-arranged to pass p before each pass's launch */
    g_w[0] = (int8_t *)__Runtime_alloc_uncached((size_t)INSTW_WS);
    for (long p = 1; p < R; p++)
        g_w[p] = g_w[0];
#else
    for (long p = 0; p < R; p++) {
        g_w[p] = (int8_t *)__Runtime_alloc_uncached((size_t)INSTW_WS);
        aiehlc_plan_arrange(1, inst_wp_w + p * INSTW_WS, g_w[p]);
    }
#endif
    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)N * INSTW_SP);
    int8_t *Q = (int8_t *)__Runtime_alloc_uncached((size_t)N * INSTW_SQ);
    int8_t *eP = (int8_t *)malloc((size_t)N * INSTW_SP), *eQ = (int8_t *)malloc((size_t)N * INSTW_SQ);
    if (!P || !Q || !eP || !eQ || !g_w[0]) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    for (long i = 0; i < N; i++) {
        int8_t *p = eP + i * INSTW_SP, *q = eQ + i * INSTW_SQ;
        inst_fill(p, INSTW_CB, INSTW_ZP_IN, inst_wp_x, 0, INSTW_CB, i);
        /* the output image: planes [COF, min(CB, QP)) are the concat partner (the input's planes), the rest zero point */
        inst_fill(q, INSTW_QP, INSTW_ZP_OUT, inst_wp_x, INSTW_D_COF, INSTW_CB < INSTW_QP ? INSTW_CB : INSTW_QP, i);
        inst_fill(q, 0, 0, inst_wp_ref, 0, INSTW_D_COF, i); /* expected output: planes 0..COF-1 */
    }
    memcpy(P, eP, (size_t)N * INSTW_SP), memcpy(Q, eQ, (size_t)N * INSTW_SQ);
    long fail = 0;

    /* warm-up: one plain launch per pass (image 0 only): loads the kernel, sets the plan, checks the pass */
    for (long k = 0; k < R; k++) {
        const long p = INSTW_PASS_AT(k);
        for (long i = 0; i < N; i++)
            inst_poison(Q + i * INSTW_SQ + p * INSTW_PB, 0, INSTW_CO, 0x55);
#ifdef INSTW_SHARED_W
        aiehlc_plan_arrange(1, inst_wp_w + p * INSTW_WS, g_w[0]);
#endif
        inst_rearm();
        inst_run(P, Q + p * INSTW_PB, g_w[p]);
        const long b = inst_cmp_pass(Q + p * INSTW_PB, eQ + p * INSTW_PB, INSTW_SQ, 1, (int)p, 3);
        printf("[inst] layer %d, plain launch, pass %ld, image 0: %ld bad bytes\n", INSTW_LAYER, p, b);
        fail += b;
    }

    double sum_us = 0, pass_us[INSTW_D_NPASS] = {0};
    long nrep = 0;
    for (int rep = 0; rep < INSTW_PASSES; rep++) {
        double rep_us = 0;
        long bad_rep = 0;
        for (long k = 0; k < R; k++) {
            const long p = INSTW_PASS_AT(k);
            for (long i = 0; i < N; i++)
                inst_poison(Q + i * INSTW_SQ + p * INSTW_PB, 0, INSTW_CO, 0x55);
            __Runtime_plan_image_buffer(NULL, 0);
            __Runtime_plan_image_buffer(P, (size_t)INSTW_SP);
            __Runtime_plan_image_buffer(Q + p * INSTW_PB, (size_t)INSTW_SQ);
            __Runtime_plan_image_group((int)N);
#ifdef INSTW_SHARED_W
            aiehlc_plan_arrange(1, inst_wp_w + p * INSTW_WS, g_w[0]);
#endif
            inst_rearm();
            XTime t0, t1;
            XTime_GetTime(&t0);
            inst_run(P, Q + p * INSTW_PB, g_w[p]); /* n images of pass p */
            XTime_GetTime(&t1);
            const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / N;
            const long b = inst_cmp_pass(Q + p * INSTW_PB, eQ + p * INSTW_PB, INSTW_SQ, N, (int)p, rep == 0 ? 3 : 0);
            bad_rep += b;
            rep_us += a;
            if (rep >= 1)
                pass_us[p] += a;
            printf("[inst] layer %d N=%ld rep %d pass %ld: %.1f us/image; bad bytes of its planes %ld\n", INSTW_LAYER, N, rep,
                   p, a, b);
        }
        __Runtime_plan_image_group(0);
        __Runtime_plan_image_buffer(NULL, 0);
        long pi = 0, po = 0;
        inst_cmp(P, eP, INSTW_SP, N, INSTW_CB, &pi, &po);
        printf("[inst] layer %d rep %d: sum over %ld passes %.1f us/image; bad bytes: passes %ld, P %ld\n", INSTW_LAYER, rep, R,
               rep_us, bad_rep, pi + po);
        fail += bad_rep + pi + po;
        if (rep >= 1) {
            sum_us += rep_us;
            nrep++;
        }
    }
    long qi = 0, qo = 0;
    if (R == INSTW_D_NPASS)
        inst_cmp(Q, eQ, INSTW_SQ, N, INSTW_QP, &qi, &qo);
    fail += qi + qo;
    printf("[inst] full output check (all planes, all bytes): %ld bad bytes\n", qi + qo);
    printf("PERF SUMMARY inst_wp layer=%d N=%ld passes=%ld: %.1f us per image (sum of passes, mean of reps 1-%d)\n",
           INSTW_LAYER, N, R, nrep ? sum_us / nrep : 0.0, INSTW_PASSES - 1);
    for (long p = 0; p < R; p++)
        printf("[inst] pass %ld: %.1f us per image (mean of reps 1-%d)\n", p, nrep ? pass_us[p] / nrep : 0.0, INSTW_PASSES - 1);
    if (R == INSTW_D_NPASS)
        printf("GOLDEN %s: inst_wp layer %d N=%ld, %ld passes, every byte of P / Q checked\n", fail ? "FAIL" : "PASS", INSTW_LAYER,
               N, R);
    else
        printf("PROBE %s: inst_wp layer %d N=%ld, passes 0..%ld of %d (planes %d..%d), every byte of those planes checked\n",
               fail ? "FAIL" : "PASS", INSTW_LAYER, N, R - 1, INSTW_D_NPASS, 0, (int)(R * INSTW_CO - 1));
    return fail ? 1 : 0;
}
