/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * One YOLO engine 1x1 conv layer (inst_cv_kernel.cc) on the engine's P8 batch buffers, for any layer of its kind.
 * The layer's data come from inst_data.h / inst_params.h (inst_gen_data.py <layer>); the geometry and the test
 * knobs come from --define (inst2/defs.py <layer> prints them). Nothing layer-specific is written here.
 *   P  [n images][INST_CB planes][P8 rows][P8 px][8]   the layer's input, images INST_PLANE*CB + INST_GAP apart
 *   Q  [n images][INST_CB planes]                      planes 0 .. INST_CO-1 = the layer's output, the rest a
 *                                                      concat partner the host writes (here: the input's planes)
 * Each launch of the batch runs the n images in ONE host launch (__Runtime_plan_image_group). Image i is the layer's
 * input with its interior rows rotated by INST_ROT_STEP * i (a 1x1 conv maps row to row). Every pass checks every
 * byte of P and Q (interiors against the expected output, borders / pitch / concat partner / gap unchanged).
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

#ifdef INST_LPROF /* probe: the runtime's host time by category of ONE more call of n images, after the timed passes */
void __Runtime_launch_prof_enable(int on);
int __Runtime_launch_prof_get(unsigned long long *ticks, unsigned int *calls, int n);
void __Runtime_host_split_wait_ticks(unsigned long long *ticks, unsigned int *calls);
#define INST_LP_NC 15 /* the runtime's 14 categories + the wait for the array */
static void inst_lprof_now(unsigned long long *t, unsigned int *c) {
    __Runtime_launch_prof_get(t, c, INST_LP_NC - 1);
    __Runtime_host_split_wait_ticks(&t[INST_LP_NC - 1], &c[INST_LP_NC - 1]);
}
static void inst_lprof_print(const unsigned long long *a, const unsigned int *ca, double call_us) {
    static const char *nm[INST_LP_NC] = {"elf", "route", "bdcfg", "cache", "start", "klog", "note", "lock",
                                         "chan", "mode", "go",    "ctrl",  "io",    "prog", "wait"};
    unsigned long long b[INST_LP_NC];
    unsigned int cb[INST_LP_NC];
    inst_lprof_now(b, cb);
    printf("[lprof] one call of %d images: %.1f us; us (calls) by category:", INST_N, call_us);
    for (int i = 0; i < INST_LP_NC; i++)
        if (cb[i] != ca[i])
            printf(" %s %.1f (%u)", nm[i], 1e6 * (double)(b[i] - a[i]) / COUNTS_PER_SECOND, cb[i] - ca[i]);
    printf(" -- start includes wait\n");
}
#endif

static void inst_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({INST_COL0, INST_COL0 + INST_MESH - 1, INST_ROW0, INST_ROW1}, INST_MESH, INST_MESH);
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

int main() {
    const long SP = INST_IN_B + INST_GAP;
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)INST_MESH * INST_WBLK);
    aiehlc_plan_arrange(1, inst_w, g_w);
    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)INST_N * SP);
    int8_t *Q = (int8_t *)__Runtime_alloc_uncached((size_t)INST_N * SP);
    int8_t *eP = (int8_t *)malloc((size_t)INST_N * SP), *eQ = (int8_t *)malloc((size_t)INST_N * SP);
    if (!P || !Q || !eP || !eQ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    memset(eP, 0x5A, (size_t)INST_N * SP), memset(eQ, 0x5A, (size_t)INST_N * SP);
    for (int i = 0; i < INST_N; i++) {
        int8_t *p = eP + i * SP, *q = eQ + i * SP;
        inst_fill(p, INST_CB, INST_ZP_IN, inst_x, 0, INST_CB, i);
        inst_fill(q, INST_CB, INST_ZP_OUT, inst_x, INST_CO, INST_CB, i); /* concat partner: planes CO..CB-1 */
        inst_fill(q, 0, 0, inst_ref, 0, INST_CO, i);                    /* expected output: planes 0..CO-1 */
    }
    memcpy(P, eP, (size_t)INST_N * SP), memcpy(Q, eQ, (size_t)INST_N * SP);
    for (int i = 0; i < INST_N; i++)
        inst_poison(Q + i * SP, 0, INST_CO, 0x55);

    inst_run(P, Q); // the first launch is a plain one (image 0): it loads the kernel and the plan
    long b1 = 0, b0 = 0;
    inst_cmp(Q, eQ, SP, 1, INST_CO, &b1, &b0);
    printf("[inst] layer %d, plain launch, image 0: %ld bad interior bytes, %ld bad other bytes\n", INST_LAYER, b1, b0);
    long fail = b1 + b0;

    __Runtime_plan_image_buffer(P, (size_t)SP);
    __Runtime_plan_image_buffer(Q, (size_t)SP);
    double us = 0, usum = 0;
    for (int pass = 0; pass < INST_PASSES; pass++) {
        for (int i = 0; i < INST_N; i++)
            inst_poison(Q + i * SP, 0, INST_CO, 0x55);
        XTime t0, t1;
        XTime_GetTime(&t0);
        __Runtime_plan_image_group(INST_N);
        inst_run(P, Q); // n images of the layer
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / INST_N;
        long qi = 0, qo = 0, pi = 0, po = 0;
        inst_cmp(P, eP, SP, INST_N, INST_CB, &pi, &po);
        inst_cmp(Q, eQ, SP, INST_N, INST_CB, &qi, &qo);
        printf("[inst] layer %d N=%d pass %d: %.1f us/image; bad bytes: Q interior %ld, Q other %ld, P %ld\n",
               INST_LAYER, INST_N, pass, a, qi, qo, pi + po);
        const long br = inst_bad_planes(Q, eQ, 0, SP, INST_N, 0, INST_CO_REAL);
        const long bp = inst_bad_planes(Q, NULL, INST_PAD_VAL, SP, INST_N, INST_CO_REAL, INST_CO);
        printf("[inst] layer %d pass %d: real planes 0..%d bad %ld, pad planes %d..%d bad %ld (value %d)\n", INST_LAYER,
               pass, INST_CO_REAL - 1, br, INST_CO_REAL, INST_CO - 1, bp, INST_PAD_VAL);
        fail += pi + po + qi + qo + (INST_CO > INST_CO_REAL ? bp : 0);
#ifdef INST_STAMPO /* the kernel's cycle totals of invocation INST_STAMPO, in the first 32 output bytes of every core of the next image */
        if (pass == 0 && INST_STAMPO < INST_N)
            for (int pm = 0; pm < INST_MESH; pm++)
                for (int pn = 0; pn < INST_MESH; pn++) {
                    unsigned v[32];
                    memcpy(v, Q + (long)INST_STAMPO * SP + (long)INST_WB(pm) * INST_PLN + (long)(1 + INST_NROW * pn) * INST_PIT + 8, 128);
                    printf("[stamp] core pm %d pn %d: TOT %u GAP %u XLD %u WLD %u MAC %u LUT %u ZST %u ZCM %u\n", pm, pn, v[0],
                           v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
                    printf("[stamp] core pm %d pn %d: input waits:", pm, pn);
                    for (int k = 8; k < 32; k++)
                        printf(" %u", v[k]);
                    printf("\n");
                }
#endif
        if (pass >= 1)
            us += a, usum += 1;
    }
#ifdef INST_LPROF
    {
        unsigned long long la[INST_LP_NC];
        unsigned int lc[INST_LP_NC];
        XTime t0, t1;
        __Runtime_launch_prof_enable(1);
        inst_lprof_now(la, lc);
        XTime_GetTime(&t0);
        __Runtime_plan_image_group(INST_N);
        inst_run(P, Q);
        XTime_GetTime(&t1);
        __Runtime_launch_prof_enable(0);
        inst_lprof_print(la, lc, 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND);
    }
#endif
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY inst_cv layer=%d N=%d: %.1f us per image (mean of passes 1-%d)\n", INST_LAYER, INST_N,
           us / usum, INST_PASSES - 1);
    printf("GOLDEN %s: inst_cv layer %d N=%d, %d passes, every byte of P / Q checked\n", fail ? "FAIL" : "PASS",
           INST_LAYER, INST_N, INST_PASSES);
    return fail ? 1 : 0;
}
