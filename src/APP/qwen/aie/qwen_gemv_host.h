/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Host side of qwen_gemv.cc: a self test of one launch (4096 rows x 4096 K, M = 4) against the
 * scalar reference (the math of qw_matmul_cpu), with timing. The kernel uses none of it.
 ******************************************************************************/
#ifndef QWEN_GEMV_HOST_H
#define QWEN_GEMV_HOST_H
#include "xil_cache.h"
#include "xiltimer.h"
#include "xtimer_config.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void __Runtime_ctrl_high_throughput_enable(int on);
void __Runtime_ctrl_pmap_enable(int on);
void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_phase_cycles(unsigned long long *cyc, unsigned int *calls); /* kload, bdcfg, coreen, startio */
void __Runtime_wait_io_cycles(unsigned long long *cycles, unsigned int *calls);
// w / x laid out in DDR in the order the plan's shim BDs stream them (generated into aiehlc_plan.h)
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
int aiehlc_plan_arrange_group(int arg, int n, const void *src, long src_bytes, void *dst);
#define AIEHLC_PLAN_GROUP_REGION(arg) 0L
#endif

#ifdef QG_K /* (aiehlc --define / AIEHLC_DEFINES: the kernel's K) */
#define QGH_K QG_K
#else
#define QGH_K 4096
#endif
#define QGH_M 4
#if defined(QG_U) && defined(QG_MR) && defined(QG_MC) /* a launch of QG_MR x QG_MC x QG_U row blocks */
#define QGH_ROWS (QG_MR * QG_MC * QG_U * 16)
#else
#define QGH_ROWS 4096
#endif
#define QGH_CB 8704
#define QGH_WBYTES ((size_t)QGH_ROWS / 16 * (QGH_K / 1024) * QGH_CB)
#define QGH_XB (QGH_M * QGH_K + QGH_M * (QGH_K / 64) * 4)

static uint32_t qgh_rng(uint32_t *s) {
    *s ^= *s << 13, *s ^= *s >> 17, *s ^= *s << 5;
    return *s;
}

static float qgh_bf16(const uint8_t *p) {
    uint32_t u = (uint32_t)p[1] << 24 | (uint32_t)p[0] << 16;
    float f;
    memcpy(&f, &u, 4);
    return f;
}

/* x layout: two halves of 32 K groups, each [32][4][M][16] int8 then [32][M] fp32 scales */
static int8_t *qgh_xt(int8_t *xb, int g) { return xb + (g / 32) * 8704 + (g % 32) * 256; }
static float *qgh_xs(int8_t *xb, int g) { return (float *)(xb + (g / 32) * 8704 + 8192) + (g % 32) * QGH_M; }

/* reference: y[m][row] for M tokens (w as logical chunks [rb][kc][8704]), the kernel's math in the same order */
static void qgh_ref(const uint8_t *w, int8_t *xb, float *y) {
    for (int rb = 0; rb < QGH_ROWS / 16; rb++)
        for (int m = 0; m < QGH_M; m++)
            for (int n = 0; n < 16; n++) {
                float acc = 0;
                for (int g = 0; g < QGH_K / 64; g++) {
                    const uint8_t *ch = w + ((size_t)rb * (QGH_K / 1024) + g / 16) * QGH_CB, *wt = ch + (g % 16) * 512;
                    int32_t d = 0;
                    for (int k = 0; k < 64; k++) {
                        const int e = (k % 16) * 16 + n, b = wt[(k / 16) * 128 + e / 2];
                        const int v = (e & 1) ? (b >> 4) : (b & 15);
                        d += (v >= 8 ? v - 16 : v) * qgh_xt(xb, g)[(k / 16) * 64 + m * 16 + k % 16];
                    }
                    acc += (float)d * (qgh_bf16(ch + 8192 + (g % 16) * 32 + 2 * n) * qgh_xs(xb, g)[m]);
                }
                y[(size_t)m * QGH_ROWS + rb * 16 + n] = acc;
            }
}

#ifdef QGH_GROUP /* self-test of launch groups: QGH_GROUP launches per host call (needs -DQG_MR / -DQG_MC) */
void __Runtime_plan_group(int n, void *base, size_t image, size_t region);
void __Runtime_plan_out_ring(void *base, size_t bytes, int n);
static void qgh_ref(const uint8_t *w, int8_t *xb, float *y);
static int qg_grouptest(void (*run)(int8_t *, int8_t *, int8_t *)) {
    const int n = QGH_GROUP, cores = QG_MR * QG_MC, U = QGH_ROWS / 16 / cores, launches = 12;
    const size_t YB = (size_t)QGH_ROWS * QGH_M * 4;
    uint8_t *w = (uint8_t *)malloc((size_t)n * QGH_WBYTES);
    uint8_t *w1 = (uint8_t *)(((uintptr_t)__Runtime_alloc_uncached(QGH_WBYTES + 16384) + 16383) & ~(uintptr_t)16383);
    uint8_t *wg =
        (uint8_t *)(((uintptr_t)__Runtime_alloc_uncached((size_t)n * QGH_WBYTES + 16384) + 16383) & ~(uintptr_t)16383);
    int8_t *x = (int8_t *)malloc(QGH_XB), *xd = (int8_t *)__Runtime_alloc_uncached(16 * QGH_XB);
    int8_t *y = (int8_t *)__Runtime_alloc_uncached((size_t)n * YB);
    float *ref = (float *)malloc((size_t)n * YB);
    uint32_t s = 4321;
    for (size_t i = 0; i < (size_t)n * QGH_WBYTES; i++)
        w[i] = (uint8_t)qgh_rng(&s);
    for (size_t c = 0; c < (size_t)n * QGH_WBYTES / QGH_CB; c++)
        for (int j = 0; j < 256; j++)
            w[c * QGH_CB + 8192 + 2 * j] = (uint8_t)(qgh_rng(&s) & 0x7F), w[c * QGH_CB + 8192 + 2 * j + 1] = 0x3C;
    for (int g = 0; g < QGH_K / 64; g++) {
        for (int i = 0; i < 4 * QGH_M * 16; i++)
            qgh_xt(x, g)[i] = (int8_t)(qgh_rng(&s) % 255 - 127);
        for (int m = 0; m < QGH_M; m++)
            qgh_xs(x, g)[m] = 0.001f * (1 + (int)(qgh_rng(&s) % 100));
    }
    for (int i = 0; i < n; i++)
        qgh_ref(w + (size_t)i * QGH_WBYTES, x, ref + (size_t)i * QGH_ROWS * QGH_M);
    /* a buffer per group size: the first k launches' weights as a group of k (k = 1: a plain launch) */
    uint8_t *wk[5] = {0, w1, 0, 0, 0};
    aiehlc_plan_arrange(0, w, w1);
    for (int k = 2; k <= n; k++) {
        wk[k] = (uint8_t *)(((uintptr_t)__Runtime_alloc_uncached((size_t)k * QGH_WBYTES + 16384) + 16383) &
                            ~(uintptr_t)16383);
        if (aiehlc_plan_arrange_group(0, k, w, (long)QGH_WBYTES, wk[k])) {
            printf("GOLDEN FAIL: the plan has no group form for the weights\n");
            return 1;
        }
    }
    (void)wg;
    aiehlc_plan_arrange(1, x, xd);
    const int R = 2 * n; /* the ring: two host calls */
    int8_t *yr = (int8_t *)__Runtime_alloc_uncached((size_t)R * YB);
    __Runtime_plan_out_ring(yr, YB, R);
    run((int8_t *)w1, xd, yr); /* the first launch starts the cores: a plain one (ring part 0) */
    long phase = 1, bad = 0;
    double best = 1e9, sum = 0, maxe = 0;
#ifdef QGH_GROUP_MIX /* host calls of mixed sizes, as the engine makes them */
    static const int pat[] = {4, 4, 3, 1, 2, 1, 4, 1, 1, 2, 1, 1, 3, 1, 4, 4, 4, 1};
    const int npat = (int)(sizeof pat / sizeof pat[0]);
#else
    const int pat[] = {n}, npat = 1;
#endif
    int calls = 0;
    for (int it = 0; it < launches * (npat > 1 ? 3 : 1); it++) {
        const int k = pat[it % npat] > n ? n : pat[it % npat];
        XTime t0, t1;
        XTime_GetTime(&t0);
        if (k > 1) {
            __Runtime_plan_group(k, wk[k], QGH_WBYTES, (size_t)AIEHLC_PLAN_GROUP_REGION(0));
            run((int8_t *)wk[k], xd, yr);
            __Runtime_plan_group(0, 0, 0, 0);
        } else
            run((int8_t *)w1, xd, yr);
        XTime_GetTime(&t1);
        const double ms = (double)(t1 - t0) * 1000.0 / COUNTS_PER_SECOND / k;
        if (npat == 1)
            printf("[qwen_gemv] group %d: %.3f ms per launch\n", it, ms);
        sum += ms, best = ms < best ? ms : best, calls++;
        const float *yf = (const float *)yr;
        long badc = 0;
        for (int i = 0; i < k; i++) { /* launch i of the call: ring part (phase + i) % R of every core's area */
            const int part = (int)((phase + i) % R);
            for (int rb = 0; rb < QGH_ROWS / 16; rb++)
                for (int m = 0; m < QGH_M; m++)
                    for (int q = 0; q < 16; q++) {
                        const size_t rbx = (size_t)((rb / U) * R + part) * U + rb % U;
                        const float a = yf[(rbx * QGH_M + m) * 16 + q],
                                    r = ref[(size_t)i * QGH_ROWS * QGH_M + (size_t)m * QGH_ROWS + rb * 16 + q];
                        const double e = fabs((double)a - r);
                        maxe = e > maxe ? e : maxe;
                        badc += e > 1e-3 * (fabs(r) + 1e-2);
                    }
        }
        if (badc)
            printf("[qwen_gemv] call %d (size %d, phase %ld): %ld values wrong\n", it, k, phase, badc);
        bad += badc;
        phase += k;
    }
    sum = sum / calls * launches;
    printf("PERF SUMMARY qwen_gemv groups of %d: steady %.3f ms per launch mean, best %.3f ms (%.2f GB/s of int4 "
           "weights)\n",
           n, sum / launches, best, (double)QGH_WBYTES / (best * 1e6));
    printf("GOLDEN %s: qwen_gemv groups of %d, %d x %d x M=%d, max abs err %.4g, %ld outside tolerance\n",
           bad ? "FAIL" : "PASS", n, QGH_ROWS, QGH_K, QGH_M, maxe, bad);
    return bad ? 1 : 0;
}
#endif

#ifndef QGH_LAUNCHES /* launches of the self-test (the first is the cold one) */
#define QGH_LAUNCHES 8
#endif
static int qg_selftest(void (*run)(int8_t *, int8_t *, int8_t *)) {
#ifdef QGH_GROUP
    return qg_grouptest(run);
#endif
    uint8_t *w = (uint8_t *)malloc(QGH_WBYTES), *wl = (uint8_t *)malloc(QGH_WBYTES);
    /* the plan's stream order; 16 KB aligned, so a plan with DDR zones (AIEHLC_PLAN_DDR_ZONES) finds each
     * column's pages on its DRAM channel */
#ifdef QGH_W_ADDR /* the weights at a given DDR address (e.g. in DDR_LOW1, where the engine's blob sits) */
    uint8_t *wd = (uint8_t *)(uintptr_t)(QGH_W_ADDR);
#else
    uint8_t *wd = (uint8_t *)(((uintptr_t)__Runtime_alloc_uncached(QGH_WBYTES + 16384) + 16383) & ~(uintptr_t)16383);
#endif
    int8_t *x = (int8_t *)malloc(QGH_XB),
           *xd = (int8_t *)__Runtime_alloc_uncached(16 * QGH_XB); /* x: a copy per broadcast stream (<= 16) */
    int8_t *y = (int8_t *)__Runtime_alloc_uncached((size_t)QGH_ROWS * QGH_M * 4);
    float *ref = (float *)malloc((size_t)QGH_ROWS * QGH_M * 4);
    uint32_t s = 12345;
    for (size_t i = 0; i < QGH_WBYTES; i++) /* logical chunks wl[rb][kc][8704] */
        wl[i] = (uint8_t)qgh_rng(&s);
    for (size_t c = 0; c < QGH_WBYTES / QGH_CB; c++) /* sane bf16 scales: 2^-7 .. 2^-6 */
        for (int j = 0; j < 256; j++) {
            const uint32_t m7 = qgh_rng(&s) & 0x7F;
            wl[c * QGH_CB + 8192 + 2 * j] = (uint8_t)m7;
            wl[c * QGH_CB + 8192 + 2 * j + 1] = (uint8_t)(0x3C); /* exponent 120: 2^-7 x (1 + m/128) */
        }
    memcpy(w, wl, QGH_WBYTES); /* the kernel takes the chunks as they are: w[row block][k chunk][8704] */
    for (int g = 0; g < QGH_K / 64; g++) {
        for (int i = 0; i < 4 * QGH_M * 16; i++)
            qgh_xt(x, g)[i] = (int8_t)(qgh_rng(&s) % 255 - 127);
        for (int m = 0; m < QGH_M; m++)
            qgh_xs(x, g)[m] = 0.001f * (1 + (int)(qgh_rng(&s) % 100));
    }
    qgh_ref(wl, x, ref);
    aiehlc_plan_arrange(0, w, wd);
#ifdef QGH_ALT_W /* a second copy of the weights: launches alternate the address, as the engine's do (every launch     \
                  * of a matrix reads the next 8.9 MB), to see what a changing weight address costs per launch */
#ifdef QGH_W_ADDR
    uint8_t *wd2 = wd + ((QGH_WBYTES + 16383) & ~(size_t)16383);
#else
    uint8_t *wd2 = (uint8_t *)(((uintptr_t)__Runtime_alloc_uncached(QGH_WBYTES + 16384) + 16383) & ~(uintptr_t)16383);
#endif
    aiehlc_plan_arrange(0, w, wd2);
#endif
#ifdef QGH_W_ADDR
    Xil_DCacheFlushRange((INTPTR)wd, 2 * (QGH_WBYTES + 16384));
#endif
    aiehlc_plan_arrange(1, x, xd);
    const int launches = QGH_LAUNCHES;
    unsigned long long ph0[4] = {0, 0, 0, 0}, ph1[4] = {0, 0, 0, 0}, wio0 = 0, wio1 = 0;
    unsigned int phc[4], wioc;
    double first = 0, best = 1e9, sum = 0;
    for (int it = 0; it < launches; it++) {
        memset(y, 0, (size_t)QGH_ROWS * QGH_M * 4);
        XTime t0, t1;
        XTime_GetTime(&t0);
#ifdef QGH_ALT_W
        run((int8_t *)(it & 1 ? wd2 : wd), xd, y);
#else
        run((int8_t *)wd, xd, y);
#endif
        XTime_GetTime(&t1);
        const double ms = (double)(t1 - t0) * 1000.0 / COUNTS_PER_SECOND;
        printf("[qwen_gemv] launch %d: %.3f ms\n", it, ms);
        if (it == 0) { /* the phase counters after the first (cold) launch: the rest are steady launches */
            __Runtime_phase_cycles(ph0, phc);
            __Runtime_wait_io_cycles(&wio0, &wioc);
        }
        if (it == 0)
            first = ms;
        else
            sum += ms, best = ms < best ? ms : best;
    }
    __Runtime_phase_cycles(ph1, phc);
    __Runtime_wait_io_cycles(&wio1, &wioc);
    if (wio1 > wio0) { /* a --profiling build: PMU cycles per steady launch, by runtime phase */
        const double n = launches - 1;
        printf("[qwen_gemv] phases per steady launch (PMU cycles): kload %.0f bdcfg %.0f coreen %.0f startio %.0f "
               "wait_io %.0f\n",
               (ph1[0] - ph0[0]) / n, (ph1[1] - ph0[1]) / n, (ph1[2] - ph0[2]) / n, (ph1[3] - ph0[3]) / n,
               (wio1 - wio0) / n);
    }
    /* y is [row block][M][16] (store order); reference [M][row] */
    const float *yf = (const float *)y;
    double maxe = 0, maxr = 0;
    long bad = 0, bad16[QGH_ROWS / 16 / 16] = {0}; /* mismatches per 16 row blocks (where a wrong core's rows land) */
    for (int rb = 0; rb < QGH_ROWS / 16; rb++)
        for (int m = 0; m < QGH_M; m++)
            for (int n = 0; n < 16; n++) {
                const float a = yf[((size_t)rb * QGH_M + m) * 16 + n], r = ref[(size_t)m * QGH_ROWS + rb * 16 + n];
                const double e = fabs((double)a - r), rel = e / (fabs(r) + 1e-3);
                maxe = e > maxe ? e : maxe;
                if (rel > 1e-3)
                    bad++, bad16[rb / 16]++;
                maxr = rel > maxr ? rel : maxr;
            }
    const double gbs = (double)QGH_WBYTES / (best * 1e6);
    printf("PERF SUMMARY qwen_gemv first %.3f ms, steady %.3f ms mean, best %.3f ms (%.2f GB/s of int4 weights)\n",
           first, sum / (launches - 1), best, gbs);
    if (bad) {
        printf("[qwen_gemv] mismatches per 16 row blocks:");
        for (int i = 0; i < QGH_ROWS / 16 / 16; i++)
            printf(" %ld", bad16[i]);
        printf("\n");
    }
    printf("GOLDEN %s: qwen_gemv %d x %d x M=%d, max abs err %.4g, max rel %.3g, %ld outside 1e-3\n",
           bad ? "FAIL" : "PASS", QGH_ROWS, QGH_K, QGH_M, maxe, maxr, bad);
    return bad ? 1 : 0;
}
#endif
