/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Host side of the single-member program of the family decode_engine (decode_engine_test.cc; the family's data
// generator decode_engine_gen_data.py copies this file next to the program): one `decode_gemv` layer of a network
// description -- y[4][R] fp32 = W[R][K] (int4, bf16 scale per row and 64 K) . x[4][K] (int8, fp32 scale per token
// and 64 K) -- as ONE GEMV launch of the decode kernel template.
//
// What it does (the self test of app/kernelonly/qwen/common/qwen_gemv_host.h with the layer's own data instead
// of random data): w and x laid out in DDR where the plan's shim BDs read them (the generated
// aiehlc_plan_arrange; x behind a zeroed launch header = GEMV mode), DGF_LAUNCHES timed persistent launches, and
// EVERY value of y compared with the golden the generator computed in numpy. The kernel accumulates in the
// core's accfloat, so the rule is the self test's: |y - golden| <= 1e-3 x (|golden| + 1e-3).
//
// The program defines (decode_engine_layer.cc): DGF_K, DGF_U, DGF_ROWS, DGF_LAYER; the data
// (decode_engine_data.h): dgf_w (chunks), dgf_x (halves), dgf_gold (fp32 [4][R]); the launch: dgf_run().
#ifndef AIEDNN_DECODE_ENGINE_TEST_H
#define AIEDNN_DECODE_ENGINE_TEST_H

#include "xil_cache.h"
#include "xiltimer.h"
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DGF_M 4          /* tokens per launch */
#define DGF_X_COPIES 16L /* x: a copy per broadcast stream (at most 16) */

void *__Runtime_alloc_uncached(size_t bytes);
// w / x in the order the plan's shim BDs stream them (generated from the dataflow plan into aiehlc_plan.h)
#include "aiehlc_plan_api.h"

// The whole test: returns 0 on GOLDEN PASS. run(w, x, y) is one launch of the instance.
static int dgf_main(void (*run)(int8_t *, int8_t *, int8_t *), int launches, const uint8_t *w, size_t wbytes,
                    const uint8_t *xdata, size_t xdbytes, const uint8_t *gold) {
    const long R = DGF_ROWS, K = DGF_K;
    const size_t xb = (size_t)AIE_LAUNCH_HEADER_REGION + xdbytes, ybytes = (size_t)R * DGF_M * 4;
    printf(
        "=== decode_engine %s: y[%d][%ld] = W[%ld x %ld] int4 . x int8, fp32 out; decode_engine<1, %ld, 4, 4, %d, 0> "
        "on a 4 x 4 mesh, %d launches ===\n",
        DGF_LAYER, DGF_M, R, R, K, K, DGF_U, launches);
    // 16 KB aligned, as the application lays its weights out
    uint8_t *wd = (uint8_t *)(((uintptr_t)__Runtime_alloc_uncached(wbytes + 16384) + 16383) & ~(uintptr_t)16383);
    int8_t *x = (int8_t *)calloc(1, xb); // the launch header's region stays zero: mode GEMV
    int8_t *xd = (int8_t *)__Runtime_alloc_uncached(DGF_X_COPIES * xb);
    int8_t *y = (int8_t *)__Runtime_alloc_uncached(ybytes);
    double *lms = (double *)malloc(sizeof(double) * launches);
    if (launches < 2 || !wd || !x || !xd || !y || !lms) {
        printf("GOLDEN FAIL: decode_engine %s: out of memory (w %zu x %zu y %zu bytes) or fewer than 2 launches\n",
               DGF_LAYER, wbytes, xb, ybytes);
        return 2;
    }
    memcpy(x + AIE_LAUNCH_HEADER_REGION, xdata, xdbytes);
    aiehlc_plan_arrange(0, w, wd);
    aiehlc_plan_arrange(1, x, xd);
    for (int it = 0; it < launches; it++) {
        memset(y, it == launches - 1 ? 0x5A : 0, ybytes); // sentinel: the checked y is written by the last launch
        XTime t0, t1;
        XTime_GetTime(&t0);
        run((int8_t *)wd, xd, y);
        XTime_GetTime(&t1);
        lms[it] = (double)(t1 - t0) * 1000.0 / COUNTS_PER_SECOND;
    }
    for (int it = 0; it < launches; it++) // (printed after the launches: a console line between two would be timed)
        printf("[decode_engine] launch %d: %.3f ms\n", it + 1, lms[it]);
    const int ns = launches - 1; // steady: median of launches 2 .. N (launch 1 also loads the kernel)
    double *st = lms + 1;
    for (int a = 1; a < ns; a++)
        for (int b = a; b > 0 && st[b] < st[b - 1]; b--) {
            const double tt = st[b];
            st[b] = st[b - 1];
            st[b - 1] = tt;
        }
    const double med = ns % 2 ? st[ns / 2] : 0.5 * (st[ns / 2 - 1] + st[ns / 2]);
    printf("PERF SUMMARY decode_engine %s %ldx%ld M=%d: steady %.3f ms per launch (median of launches 2-%d), best "
           "%.3f ms (%.2f GB/s of int4 weights)\n",
           DGF_LAYER, R, K, DGF_M, med, launches, st[0], (double)wbytes / (st[0] * 1e6));
    Xil_DCacheInvalidateRange((UINTPTR)y, ybytes);
    // y is [row block][M][16] (the kernel's store order); the golden [M][R]
    const float *yf = (const float *)y;
    double maxe = 0, maxr = 0;
    long bad = 0;
    for (long rb = 0; rb < R / 16; rb++)
        for (int m = 0; m < DGF_M; m++)
            for (int n = 0; n < 16; n++) {
                float r;
                memcpy(&r, gold + ((size_t)m * R + rb * 16 + n) * 4, 4);
                const float a = yf[((size_t)rb * DGF_M + m) * 16 + n];
                const double e = fabs((double)a - r), rel = e / (fabs(r) + 1e-3);
                maxe = e > maxe ? e : maxe;
                maxr = rel > maxr ? rel : maxr;
                if (!(rel <= 1e-3) && bad++ == 0)
                    printf("MISMATCH first y[%d][%ld]: got %g want %g\n", m, rb * 16 + n, (double)a, (double)r);
            }
    printf("GOLDEN %s: decode_engine %s %ldx%ld M=%d, %d launches, every value of y checked (%ld), max abs err "
           "%.4g, max rel %.3g, %ld outside 1e-3\n",
           bad ? "FAIL" : "PASS", DGF_LAYER, R, K, DGF_M, launches, R * DGF_M, maxe, maxr, bad);
    return bad ? 1 : 0;
}

#endif // AIEDNN_DECODE_ENGINE_TEST_H
