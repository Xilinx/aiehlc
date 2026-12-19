/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * prog2: two different generated YOLO layers in ONE program on ONE partition (columns P2_COL0 .. + 3), alternating
 * per batch: layer 59 (p8_cv_r_kernel.cc, layer_p8) and layer 43 (p8w_kernel.cc, layer_p8w), each on its own P8
 * batch buffers in place (#pragma aie_layout), 20 images per launch group (__Runtime_plan_image_group).
 *   layer 59: P [n][32 planes][42][48][8] -> Q planes 0..15 (Q planes 16..31 a concat partner)
 *   layer 43: X [n][64 planes][22][24][8] -> Z planes 0..31 (Z planes 32..127 concat partners)
 * Image i = the layer's input with its interior rows rotated (59: 7 i of 40, 43: 3 i of 20; a 1x1 conv maps row to
 * row), as p8_chain_r_test.cc / p8w_test.cc. Sequence: one plain launch of each (image 0), then P2_ROUNDS rounds
 * of 59, 43 (every launch after a switch), then P2_REPEAT rounds of 59, 59, 43, 43 (half the launches repeat the
 * kernel). Checked after EVERY launch: every byte of all four batch buffers (the layer's output interiors against
 * the expected outputs; borders, pitch padding, partners, gaps between images, both inputs and the other layer's
 * output unchanged); output interiors poisoned before each launch.
 * Build (one core ELF for both kernels, mode word):
 *   source script/aiehlc.sh --aie-version 5 --single-elf --runtime-source-file app/kernelonly/yolo/gen/prog2_test.cc
 * #pragma kernel_program_disjoint (default; --define P2_SHARED=1 drops it): the two plans get disjoint MemTile / shim
 * resources, so a switch rewrites neither tile program and layer 43's kept weights stay in their MemTiles.
 * --define P2_PROF=1: the runtime's launch sub-timers (__Runtime_launch_prof_*: route, BD / lock / channel writes,
 * mode word, go locks, starts; the wait for the array apart), per layer and launch kind (after a switch / repeat).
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
#if !(defined(P2_SHARED) && P2_SHARED) /* --define P2_SHARED=1: the members share MemTile / shim plan resources */
#pragma kernel_program_disjoint
#endif
#if defined(P2_DIAG) && P2_DIAG
#pragma aie_debug_level(AIE_DEBUG_LOG)
#endif
#ifndef P2_COL0
#define P2_COL0 7
#endif
#ifndef P2_N
#define P2_N 20
#endif
#ifndef P2_ROUNDS
#define P2_ROUNDS 4
#endif
#ifndef P2_REPEAT
#define P2_REPEAT 2
#endif
#ifndef P2_GN /* images per launch group after the plain launches (1: every launch a plain one, image 0) */
#define P2_GN P2_N
#endif

#include "cv2_data.h"      // cv2_w: layer 59's packed weights
#include "p8_chain_data.h" // p8_in / p8_ref1: layer 59's input and expected output
#include "p8w_data.h"      // p8w_in / p8w_ref / p8w_w: layer 43
#include "p8_cv_r_kernel.cc"
#include "p8w_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange_layer_p8(int arg, const void *src, void *dst);
void aiehlc_plan_arrange_layer_p8w(int arg, const void *src, void *dst);
#endif
#if defined(P2_PROF) && P2_PROF
void __Runtime_launch_prof_enable(int on);
int __Runtime_launch_prof_get(unsigned long long *ticks, unsigned int *calls, int n);
void __Runtime_host_split_wait_ticks(unsigned long long *ticks, unsigned int *calls);
#if defined(P2_TRACE) && P2_TRACE /* with EXTRA_DEFS=-DAIEHLC_LP_TRACE: the timed calls of one launch, gaps */
int __Runtime_launch_prof_trace(int *cat, unsigned long long *t0, unsigned long long *t1, int max, int reset);
static void p2_trace_print(const char *what, unsigned long long a, unsigned long long b) {
    static int cat[512];
    static unsigned long long t0[512], t1[512];
    const int n = __Runtime_launch_prof_trace(cat, t0, t1, 512, 1);
    /* each call's time plus the host time since the previous timed call, by the call's category; the tail after
       the last call (the launch entry's own steps) as -1 */
    double by[16] = {0}, tail = 0, bd_pre = 0; /* bd_pre: BD writes before the kernel launch call (the shim BDs) */
    int launched = 0;
    unsigned long long prev = a;
    for (int i = 0; i <= n; i++) {
        const unsigned long long end = i < n ? t1[i] : b;
        const double d = end > prev ? 1e6 * (double)(end - prev) / COUNTS_PER_SECOND : 0.0;
        if (i < n && cat[i] == 4)
            launched = 1;
        if (i < n && cat[i] == 2 && !launched)
            bd_pre += d;
        if (i < n && cat[i] >= 0 && cat[i] < 16)
            by[cat[i]] += d;
        else
            tail += d;
        if (end > prev)
            prev = end;
    }
    static const char *nm[16] = {"elf", "route", "bdcfg", "cache", "start", "klog", "note", "lock",
                                 "chan", "mode", "go", "ctrl", "io", "prog", "?", "?"};
    printf("[prog2 trace] %s: %d timed calls, %.1f us; by category (call + host time before it):", what, n,
           1e6 * (double)(b - a) / COUNTS_PER_SECOND);
    for (int c = 0; c < 16; c++)
        if (by[c] >= 0.05)
            printf(" %s %.1f", nm[c], by[c]);
    printf(" tail %.1f (bdcfg before the kernel launch call, the shim BDs: %.1f)\n", tail, bd_pre);
}
#endif
#define P2_NC 15 /* the runtime's 14 categories + the wait for the array */
static void p2_prof_now(unsigned long long *t) {
    unsigned int c[P2_NC];
    __Runtime_launch_prof_get(t, c, P2_NC - 1);
    __Runtime_host_split_wait_ticks(&t[P2_NC - 1], c);
}
#endif

/* layer 59 geometry (p8_chain_r_test.cc) */
#define A_PLANE 16128L
#define A_IN_B (32 * A_PLANE)
#define A_GAP 4096L
#define A_S (A_IN_B + A_GAP) /* P and Q image stride */
#define A_ROT(i, r) (((r) + 7 * (i)) % 40)
/* layer 43 geometry (p8w_test.cc) */
#define B_PLANE 4224L
#define B_IN_B (64 * B_PLANE)
#define B_OUT_B (128 * B_PLANE)
#define B_GUARD 16384L
#define B_SI ((B_IN_B + 2 * B_GUARD + 63) & ~63L)
#define B_SO ((B_OUT_B + 2 * B_GUARD + 63) & ~63L)
#define B_ZP_IN (-121)
#define B_ZP_OUT (-2)
#define B_ROT(i, r) (((r) + 3 * (i)) % 20)

static int8_t *g_wa, *g_wb;

static void p2_run(int k, int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({P2_COL0, P2_COL0 + 3, 0, 6}, 4, 4);
    if (k == 0)
        layer_p8<<<mesh>>>(x, g_wa, z);
    else
        layer_p8w<<<mesh>>>(x, g_wb, z);
}

/* ---- layer 59 images ---- */
static void a_fill(int8_t *img, long planes, int zp, const int8_t *src, long p0, long p1, int rot) {
    memset(img, zp, planes * A_PLANE);
    for (long q = p0; q < p1; q++)
        for (long r = 0; r < 40; r++)
            memcpy(img + q * A_PLANE + (1 + r) * 384 + 8, src + q * A_PLANE + (1 + A_ROT(rot, r)) * 384 + 8, 320);
}
static void a_poison(int8_t *img, int v) {
    for (long q = 0; q < 16; q++)
        for (long r = 0; r < 40; r++)
            memset(img + q * A_PLANE + (1 + r) * 384 + 8, v, 320);
}
/* ---- layer 43 images ---- */
static void b_make_in(int8_t *img, int i) {
    memset(img, 0x5A, B_SI);
    memset(img, B_ZP_IN, B_IN_B);
    for (long q = 0; q < 64; q++)
        for (long r = 0; r < 20; r++)
            memcpy(img + q * B_PLANE + (1 + r) * 192 + 8, p8w_in + q * B_PLANE + (1 + B_ROT(i, r)) * 192 + 8, 160);
}
static void b_make_out(int8_t *img, int i) {
    memset(img, 0x5A, B_SO);
    for (long q = 0; q < 128; q++)
        memset(img + q * B_PLANE, q < 32 ? B_ZP_OUT : (int)(0x33 + q), B_PLANE);
    for (long q = 0; q < 32; q++)
        for (long r = 0; r < 20; r++)
            memcpy(img + q * B_PLANE + (1 + r) * 192 + 8, p8w_ref + q * B_PLANE + (1 + B_ROT(i, r)) * 192 + 8, 160);
}
static void b_poison(int8_t *img, int v) {
    for (long q = 0; q < 32; q++)
        for (long r = 0; r < 20; r++)
            memset(img + q * B_PLANE + (1 + r) * 192 + 8, v, 160);
}

/* differing bytes of n images (image 0 .. n-1) */
static long p2_cmp(const int8_t *got, const int8_t *want, long s, long n) {
    long bad = 0;
    for (long b = 0; b < n * s; b++)
        bad += got[b] != want[b];
    return bad;
}

static int8_t *P, *Q, *X, *Z, *eP, *eQ, *eX, *eZ;
static XTime g_lt0, g_lt1; /* the last launch's window */

/* one launch of kernel k over n images (n == 1: a plain launch), then every byte of the four buffers checked */
static long p2_launch(int k, int n, double *us) {
    for (int i = 0; i < n; i++)
        k == 0 ? a_poison(Q + i * A_S, 0x55) : b_poison(Z + i * B_SO, 0x55);
    XTime t0, t1;
    XTime_GetTime(&t0);
    if (n > 1)
        __Runtime_plan_image_group(n);
    if (k == 0)
        p2_run(0, P, Q);
    else
        p2_run(1, X, Z);
    if (n > 1)
        __Runtime_plan_image_group(0);
    XTime_GetTime(&t1);
    g_lt0 = t0, g_lt1 = t1;
    *us = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND;
    /* all images of all four buffers: the launch's output interiors against the expected output, everything else
       against its unchanged state (the other layer's output as its last launch left it = the expected output) */
    const long bp = p2_cmp(P, eP, A_S, P2_N), bx = p2_cmp(X, eX, B_SI, P2_N);
    const long bq = p2_cmp(Q, eQ, A_S, P2_N), bz = p2_cmp(Z, eZ, B_SO, P2_N);
    const long bad = bp + bq + bx + bz;
    if (bad)
        printf("[prog2] layer %d n=%d: bad bytes P %ld Q %ld X %ld Z %ld\n", k ? 43 : 59, n, bp, bq, bx, bz);
    return bad;
}

int main() {
    g_wa = (int8_t *)__Runtime_alloc_uncached((size_t)4 * 8192 * 4);
    aiehlc_plan_arrange_layer_p8(1, cv2_w, g_wa);
    int8_t *wrep = (int8_t *)malloc((size_t)4 * P8W_WN * 4096);
    for (int pm = 0; pm < 4; pm++)
        for (int r = 0; r < P8W_WN / 8; r++)
            for (int j = 0; j < 8; j++)
                memcpy(wrep + ((long)pm * P8W_WN + r * 8 + j) * 4096, &p8w_w[(pm * 8 + j) * 4096], 4096);
    g_wb = (int8_t *)__Runtime_alloc_uncached((size_t)4 * P8W_WN * 4096);
    aiehlc_plan_arrange_layer_p8w(1, wrep, g_wb);
    free(wrep);

    P = (int8_t *)__Runtime_alloc_uncached((size_t)P2_N * A_S), Q = (int8_t *)__Runtime_alloc_uncached((size_t)P2_N * A_S);
    X = (int8_t *)__Runtime_alloc_uncached((size_t)P2_N * B_SI), Z = (int8_t *)__Runtime_alloc_uncached((size_t)P2_N * B_SO);
    eP = (int8_t *)malloc((size_t)P2_N * A_S), eQ = (int8_t *)malloc((size_t)P2_N * A_S);
    eX = (int8_t *)malloc((size_t)P2_N * B_SI), eZ = (int8_t *)malloc((size_t)P2_N * B_SO);
    if (!P || !Q || !X || !Z || !eP || !eQ || !eX || !eZ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    memset(eP, 0x5A, (size_t)P2_N * A_S), memset(eQ, 0x5A, (size_t)P2_N * A_S);
    for (int i = 0; i < P2_N; i++) {
        a_fill(eP + i * A_S, 32, P8_ZP_IN, p8_in, 0, 32, i);
        a_fill(eQ + i * A_S, 32, P8_ZP_OUT, p8_in, 16, 32, i); /* concat partner: planes 16..31 */
        a_fill(eQ + i * A_S, 0, 0, p8_ref1, 0, 16, i);         /* expected layer-59 output: planes 0..15 */
        b_make_in(eX + i * B_SI, i);
        b_make_out(eZ + i * B_SO, i);
    }
    memcpy(P, eP, (size_t)P2_N * A_S), memcpy(Q, eQ, (size_t)P2_N * A_S);
    memcpy(X, eX, (size_t)P2_N * B_SI), memcpy(Z, eZ, (size_t)P2_N * B_SO);
    /* p2_launch poisons the output interiors of the images a launch writes; the rest already hold the expected state */
    long fail = 0;
    double us;
    fail += p2_launch(0, 1, &us); // plain launches load the program and set up each plan (image 0)
    fail += p2_launch(1, 1, &us);
    printf("[prog2] plain launches (image 0 of each layer): %ld bad bytes\n", fail);

    __Runtime_plan_image_buffer(P, (size_t)A_S);
    __Runtime_plan_image_buffer(Q, (size_t)A_S);
    __Runtime_plan_image_buffer(X, (size_t)B_SI);
    __Runtime_plan_image_buffer(Z, (size_t)B_SO);
    /* [kind][layer]: kind 0 = after a switch, 1 = a repeat of the same kernel */
    double sum[2][2] = {{0, 0}, {0, 0}};
    int cnt[2][2] = {{0, 0}, {0, 0}};
#if defined(P2_PROF) && P2_PROF
    double prof[2][2][P2_NC];
    memset(prof, 0, sizeof(prof));
    __Runtime_launch_prof_enable(1);
#endif
    int last = 1, launches = 0;
    for (int r = 0; r < P2_ROUNDS + 2 * P2_REPEAT; r++) {
        /* rounds 0 .. P2_ROUNDS-1: 59, 43; then pairs 59, 59 / 43, 43 */
        const int rep = r >= P2_ROUNDS;
        for (int j = 0; j < 2; j++) {
            const int k = rep ? (r - P2_ROUNDS) % 2 : j;
            const int kind = k == last ? 1 : 0;
#if defined(P2_PROF) && P2_PROF
            unsigned long long q0[P2_NC], q1[P2_NC];
            p2_prof_now(q0);
#endif
            const long b = p2_launch(k, P2_GN, &us);
            fail += b;
            launches++;
#if defined(P2_TRACE) && P2_TRACE
            if (r == 1 || r == P2_ROUNDS + 1) {
                p2_trace_print(kind ? "repeat" : "after switch", g_lt0, g_lt1);
            } else
                __Runtime_launch_prof_trace(NULL, NULL, NULL, 0, 1);
#endif
#if defined(P2_PROF) && P2_PROF
            p2_prof_now(q1);
            if (r > 0 || rep)
                for (int t = 0; t < P2_NC; t++)
                    prof[kind][k][t] += 1e6 * (double)(long long)(q1[t] - q0[t]) / COUNTS_PER_SECOND;
#endif
            printf("[prog2] round %d layer %d (%s): %.1f us per group, %.2f us per image, %s\n", r, k ? 43 : 59,
                   kind ? "repeat" : "after switch", us, us / P2_GN, b ? "BAD" : "ok");
            if (r > 0 || rep)
                sum[kind][k] += us, cnt[kind][k]++;
            last = k;
        }
    }
    __Runtime_plan_image_buffer(NULL, 0);
    for (int k = 0; k < 2; k++)
        for (int kind = 0; kind < 2; kind++)
            if (cnt[kind][k])
                printf("PERF SUMMARY prog2 layer %d %s: %.1f us per group of %d, %.2f us per image (%d groups)\n",
                       k ? 43 : 59, kind ? "repeat" : "after switch", sum[kind][k] / cnt[kind][k], P2_GN,
                       sum[kind][k] / cnt[kind][k] / P2_GN, cnt[kind][k]);
#if defined(P2_PROF) && P2_PROF
    static const char *pn[P2_NC] = {"elf", "route", "bdcfg", "cache", "start", "klog", "note",
                                    "lock", "chan", "mode", "go", "ctrl", "io", "prog", "wait_io"};
    for (int k = 0; k < 2; k++)
        for (int kind = 0; kind < 2; kind++)
            if (cnt[kind][k]) {
                printf("PROF prog2 layer %d %s (us per group; start includes wait_io):", k ? 43 : 59,
                       kind ? "repeat" : "after switch");
                for (int t = 0; t < P2_NC; t++)
                    printf(" %s %.1f", pn[t], prof[kind][k][t] / cnt[kind][k]);
                {
                    double h = 0;
                    for (int t = 0; t < P2_NC - 1; t++)
                        h += prof[kind][k][t];
                    printf(" | not in a category %.1f", sum[kind][k] / cnt[kind][k] - h / cnt[kind][k]);
                }
                printf("\n");
            }
#endif
    printf("GOLDEN %s: prog2 layers 59 + 43 on one partition, %d launch groups of %d images, every byte of P / Q / X / Z "
           "checked after each\n",
           fail ? "FAIL" : "PASS", launches, P2_GN);
    return fail ? 1 : 0;
}
