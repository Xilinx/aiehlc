/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Two generated layers chained through the YOLO engine's own P8 batch buffers, no host copy between them
 * (p8_cv_kernel.cc, #pragma aie_layout; doc/design/dmaphop_dataflow_plan.md "Tensor layout").
 *   P  [n images][32 planes][42][48][8]  layer 59's input (P8, zero-point borders), images P_STRIDE apart
 *   Q  [n images][32 planes][42][48][8]  planes 0..15 = layer 1's output, 16..31 a concat partner the host writes
 *   R  [n images][16 planes][42][48][8]  layer 2's output
 * layer 1 = YOLO layer 59 (P -> Q planes 0..15), layer 2 = the same kernel and weights reading all of Q (-> R):
 * the weights are {.keep} (loaded once), so the second layer cannot take other weights in this kernel.
 * Each layer runs the n images of a batch in ONE host launch (__Runtime_plan_image_group): the input shim BD walks
 * a launch's P8 rows in place and iterates over the images, each core's output block is one packet that one
 * shim BD places into the P8 buffer, iterating over the images too. Image i = the layer's input with its 40
 * interior rows rotated by 7 i (a 1x1 conv maps row to row). Checked every pass: every byte of every image of
 * P, Q and R (interiors against the expected outputs, borders / pitch padding / concat partner / the gap between
 * images unchanged), Q's and R's interiors poisoned before each pass.
 *   source script/aiehlc.sh --aie-version 5 --runtime-source-file app/kernelonly/yolo/gen/p8_chain_test.cc
 ******************************************************************************/
#include "unistd.h"
#include "xil_cache.h"
#include "xiltimer.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef S3_STAMP
#define S3_STAMP 0
#endif
#if S3_STAMP /* klog stamps of the kernel (p8_cv_r_s2_kernel.cc) need the kernel log switch */
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN | AIE_KERNEL_CONFIG_TRACE)
#else
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#endif
#ifdef P8_DIAG
#pragma aie_debug_level(AIE_DEBUG_LOG)
#endif
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel
#ifndef P8_COL0
#define P8_COL0 7
#endif
#ifndef P8_N
#define P8_N 20
#endif
#define P8_PASSES 4

#include "cv2_data.h"   /* cv2_w: the layer's packed weights */
#include "p8_chain_data.h"
#include "p8_cv_r_s2_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
#ifdef S1_LPROF /* per-call runtime split of layer 1 (aie_runtime.c RT_LP_* categories, XTime ticks) */
void __Runtime_launch_prof_enable(int on);
int __Runtime_launch_prof_get(unsigned long long *ticks, unsigned int *calls, int n);
#ifdef S1_LPTRACE /* + EXTRA_DEFS=-DAIEHLC_LP_TRACE: every top-level timed runtime call of the pass-2 layer-1 call */
int __Runtime_launch_prof_trace(int *cat, unsigned long long *t0, unsigned long long *t1, int max, int reset);
static int g_tc[512];
static unsigned long long g_t0[512], g_t1[512];
#endif
static const char *k_lp_name[] = {"elf", "route", "bdcfg", "cache", "start+wait", "klog", "note", "lock", "chan",
                                  "mode", "go", "ctrl", "io", "prog"};
#endif
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define P8_PLANE 16128L            /* 42 rows x 48 px x 8 ch */
#define P8_IN_B (32 * P8_PLANE)    /* P and Q: 32 planes */
#define P8_OUT_B (16 * P8_PLANE)   /* R: 16 planes */
#define P8_GAP 4096L               /* between images: must stay untouched */
#define P8_ROT(i, r) (((r) + 7 * (i)) % 40) /* image i's interior row r is the layer's row ROT */

static int8_t *g_w;

static void p8_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({P8_COL0, P8_COL0 + 3, 0, 6}, 4, 4);
    layer_p8<<<mesh>>>(x, g_w, z);
}

/* one P8 image: `planes` planes of value zp, then interior rows from src ([planes][42][48][8], rows rotated) */
static void p8_fill(int8_t *img, long planes, int zp, const int8_t *src, long p0, long p1, int rot) {
    memset(img, zp, planes * P8_PLANE);
    for (long q = p0; q < p1; q++)
        for (long r = 0; r < 40; r++)
            memcpy(img + q * P8_PLANE + (1 + r) * 384 + 8, src + q * P8_PLANE + (1 + P8_ROT(rot, r)) * 384 + 8, 320);
}

/* interiors of planes [p0, p1) := value v (poison) */
static void p8_poison(int8_t *img, long p0, long p1, int v) {
    for (long q = p0; q < p1; q++)
        for (long r = 0; r < 40; r++)
            memset(img + q * P8_PLANE + (1 + r) * 384 + 8, v, 320);
}

/* differing bytes of n images (stride s) against the expected images; interior vs everything else */
static void p8_cmp(const int8_t *got, const int8_t *want, long s, long n, long planes, long *bad_in, long *bad_out) {
    for (long b = 0; b < n * s; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % s, q = o / P8_PLANE, rr = o % P8_PLANE / 384, px = o % 384 / 8;
        const int interior = o < planes * P8_PLANE && rr >= 1 && rr <= 40 && px >= 1 && px <= 40;
        ++*(interior ? bad_in : bad_out);
        (void)q;
    }
}

int main() {
    const long SP = P8_IN_B + P8_GAP, SR = P8_OUT_B + P8_GAP;
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)4 * 8192 * 4);
    aiehlc_plan_arrange(1, cv2_w, g_w);
    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)P8_N * SP);
    int8_t *Q = (int8_t *)__Runtime_alloc_uncached((size_t)P8_N * SP);
    int8_t *R = (int8_t *)__Runtime_alloc_uncached((size_t)P8_N * SR);
    int8_t *eP = (int8_t *)malloc((size_t)P8_N * SP), *eQ = (int8_t *)malloc((size_t)P8_N * SP);
    int8_t *eR = (int8_t *)malloc((size_t)P8_N * SR);
    if (!P || !Q || !R || !eP || !eQ || !eR) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    memset(eP, 0x5A, (size_t)P8_N * SP), memset(eQ, 0x5A, (size_t)P8_N * SP), memset(eR, 0x5A, (size_t)P8_N * SR);
    for (int i = 0; i < P8_N; i++) {
        int8_t *p = eP + i * SP, *q = eQ + i * SP, *r = eR + i * SR;
        p8_fill(p, 32, P8_ZP_IN, p8_in, 0, 32, i);
        p8_fill(q, 32, P8_ZP_OUT, p8_in, 16, 32, i);   /* concat partner: planes 16..31 */
        p8_fill(q, 0, 0, p8_ref1, 0, 16, i);           /* expected layer 1 output: planes 0..15 */
        memset(r, P8_ZP_OUT, P8_OUT_B);
        for (long pl = 0; pl < 16; pl++)               /* expected layer 2 output */
            for (long y = 0; y < 40; y++)
                memcpy(r + pl * P8_PLANE + (1 + y) * 384 + 8, p8_ref2 + (pl * 40 + P8_ROT(i, y)) * 320, 320);
    }
    memcpy(P, eP, (size_t)P8_N * SP), memcpy(Q, eQ, (size_t)P8_N * SP), memcpy(R, eR, (size_t)P8_N * SR);
    for (int i = 0; i < P8_N; i++)
        p8_poison(Q + i * SP, 0, 16, 0x55), p8_poison(R + i * SR, 0, 16, 0x55);

    p8_run(P, Q); // the first launch is a plain one (image 0): it loads the kernel and the plan
    long b1 = 0, b0 = 0;
    p8_cmp(Q, eQ, SP, 1, 16, &b1, &b0);
#ifdef P8_DIAG /* where the image-0 output landed: bad bytes per (plane, row), and where expected rows are */
    for (long q = 0; q < 32; q++) {
        printf("[p8diag] plane %2ld:", q);
        for (long y = 0; y < 42; y++) {
            long n = 0;
            for (long x = 0; x < 384; x++)
                n += Q[q * P8_PLANE + y * 384 + x] != eQ[q * P8_PLANE + y * 384 + x];
            printf(" %ld", n);
        }
        printf("\n");
    }
    for (long q = 0; q < 16; q += 5)
        for (long y = 1; y <= 40; y += 13) {
            const int8_t *want = eQ + q * P8_PLANE + y * 384 + 8;
            long at = -1;
            for (long o = 0; o + 320 <= SP && at < 0; o++)
                if (!memcmp(Q + o, want, 64))
                    at = o;
            printf("[p8diag] expected plane %ld row %ld px 1..8 found at %ld (plane %ld row %ld byte %ld)\n", q, y, at,
                   at / P8_PLANE, at % P8_PLANE / 384, at % 384);
        }
    return 1; /* the diagnostic build stops after the plain launch */
#endif
    printf("[p8] plain launch, image 0: layer 1 %ld bad interior bytes, %ld bad other bytes\n", b1, b0);
    long fail = b1 + b0;

    __Runtime_plan_image_buffer(P, (size_t)SP);
    __Runtime_plan_image_buffer(Q, (size_t)SP);
    __Runtime_plan_image_buffer(R, (size_t)SR);
    double us1 = 0, us2 = 0;
    for (int pass = 0; pass < P8_PASSES; pass++) {
        for (int i = 0; i < P8_N; i++)
            p8_poison(Q + i * SP, 0, 16, 0x55), p8_poison(R + i * SR, 0, 16, 0x55);
        XTime t0, t1, t2;
        XTime_GetTime(&t0);
        __Runtime_plan_image_group(P8_N);
#ifdef S1_LPROF
        unsigned long long lp0[16] = {0}, lp1[16] = {0};
        unsigned int lc0[16] = {0}, lc1[16] = {0};
        __Runtime_launch_prof_enable(1);
        const int nlp = __Runtime_launch_prof_get(lp0, lc0, 16);
#endif
        p8_run(P, Q); // layer 1: P -> Q planes 0..15, n images
        XTime_GetTime(&t1);
#ifdef S1_REPEAT /* the engine case: the same layer again right after itself, same buffers (P -> Q, same values) */
        {
            XTime r0, r1;
            XTime_GetTime(&r0);
            p8_run(P, Q);
            XTime_GetTime(&r1);
            printf("[p8] N=%d pass %d: layer 1 again on the same buffers %.1f us/image (call %.1f us)\n", P8_N, pass,
                   1e6 * (double)(r1 - r0) / COUNTS_PER_SECOND / P8_N, 1e6 * (double)(r1 - r0) / COUNTS_PER_SECOND);
            t0 = r1 - (t1 - t0), t1 = r1; /* layer 1 / layer 2 times stay their own calls */
        }
#endif
#ifdef S1_LPROF
        __Runtime_launch_prof_get(lp1, lc1, 16);
        __Runtime_launch_prof_enable(0);
#ifdef S1_LPTRACE
        {
            const int nt = __Runtime_launch_prof_trace(g_tc, g_t0, g_t1, 512, 1);
            if (pass == 2)
                for (int k = 0; k < nt; k++)
                    printf("[lptrace] %3d %-10s at %7.2f us len %6.2f us gap-before %6.2f us\n", k, k_lp_name[g_tc[k]],
                           1e6 * (double)(g_t0[k] - t0) / COUNTS_PER_SECOND,
                           1e6 * (double)(g_t1[k] - g_t0[k]) / COUNTS_PER_SECOND,
                           1e6 * (double)(g_t0[k] - (k ? g_t1[k - 1] : t0)) / COUNTS_PER_SECOND);
        }
#endif
        printf("[lprof] pass %d layer 1 call %.1f us:", pass, 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND);
        for (int k = 0; k < nlp && k < 14; k++)
            if (lp1[k] != lp0[k])
                printf(" %s %.1f us (%u)", k_lp_name[k], 1e6 * (double)(lp1[k] - lp0[k]) / COUNTS_PER_SECOND,
                       lc1[k] - lc0[k]);
        printf("\n");
#endif
        p8_run(Q, R); // layer 2: Q (as layer 1 left it) -> R, n images
        XTime_GetTime(&t2);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / P8_N,
                     b = 1e6 * (double)(t2 - t1) / COUNTS_PER_SECOND / P8_N;
        long pi = 0, po = 0, qi = 0, qo = 0, ri = 0, ro = 0;
        p8_cmp(P, eP, SP, P8_N, 32, &pi, &po);
        p8_cmp(Q, eQ, SP, P8_N, 16, &qi, &qo);
        p8_cmp(R, eR, SR, P8_N, 16, &ri, &ro);
        printf("[p8] N=%d pass %d: layer 1 %.1f us/image, layer 2 %.1f us/image; bad bytes: Q interior %ld, Q other "
               "%ld, R interior %ld, R other %ld, P %ld\n",
               P8_N, pass, a, b, qi, qo, ri, ro, pi + po);
        fail += pi + po + qi + qo + ri + ro;
        if (pass >= 1)
            us1 += a, us2 += b;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY p8_chain N=%d: layer 1 %.1f us per image, layer 2 %.1f us per image (mean of passes 1-%d)\n",
           P8_N, us1 / (P8_PASSES - 1), us2 / (P8_PASSES - 1), P8_PASSES - 1);
    printf("GOLDEN %s: p8_chain N=%d, %d passes, every byte of P / Q / R checked\n", fail ? "FAIL" : "PASS", P8_N,
           P8_PASSES);
    return fail ? 1 : 0;
}
