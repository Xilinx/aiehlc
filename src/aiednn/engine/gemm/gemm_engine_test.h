/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Host side of the single-member program of the family gemm_engine (gemm_engine_test.cc; the family's data
// generator gemm_engine_gen_data.py copies this file next to the program): one `matmul` layer of a network
// description, C[M x N] = A[M x K] . B[N x K]^T, int8 in, int32 accumulate, the low byte of every sum out.
//
// What it does (the host driver of app/kernelonly/gemm_plan/common/gemm_plan_host.h, int8 only, with the layer's
// own data instead of generated test data): A and B of the layer file packed into mmul operand order, laid out in
// DDR where the plan's shim BDs read them (the generated aiehlc_plan_arrange), GEF_LAUNCHES timed persistent
// launches, the AIE array clock measured in the run, and EVERY byte of C (tile-major, #pragma output_tile_major)
// compared with the golden output the generator computed in numpy.
//
// The program defines (gemm_engine_layer.cc): GEF_M, GEF_N, GEF_K, GEF_MCOLS, GEF_RING, GEF_KEEP, GEF_PARTS,
// GEF_LAYER; the data (gemm_engine_data.h): gef_a [M][K], gef_b [N][K], gef_gold [M][N]; the launch: gef_run().
#ifndef AIEDNN_GEMM_ENGINE_TEST_H
#define AIEDNN_GEMM_ENGINE_TEST_H

#include "xil_cache.h"
#include "xiltimer.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GEF_TM 64  /* rows of an A / B chunk and of an output tile */
#define GEF_KC 128 /* K bytes of a chunk */
#define GEF_MESH_ROWS 4
#define GEF_MAC_PER_CYC 512 /* one mac_8x8_8x8 per core and cycle: the int8 peak */

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_buffer_device_written(void *ptr, size_t size);
// host time spent in wait_io (XTime ticks): per launch the device time after the last start_io
void __Runtime_host_split_wait_ticks(unsigned long long *ticks, unsigned int *calls);
// A / B in the order the plan's shim BDs stream them: generated from the dataflow plan into aiehlc_plan.h (the
// front end parses this file before the plan exists: a declaration)
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

static double gef_ms(XTime t0, XTime t1) { return t1 > t0 ? 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND : 0.0; }

// [rows][K] row-major -> every (64 x 128) chunk's elements in mmul operand order, placed where the chunk's DMA
// reads them (ka_pack of gemm_plan_host.h). Blocks of 8 rows x 8 k:
// kn = 0: [mi][kb][8 row][8 k] (A); kn = 1: [ni][kb][8 k][8 row] (B, its rows are C's columns).
static void gef_pack(const int8_t *src, int8_t *dst, long rows, long K, int kn) {
    const int kb = GEF_KC / 8;
    for (long r0 = 0; r0 < rows; r0 += GEF_TM)
        for (long k0 = 0; k0 < K; k0 += GEF_KC)
            for (int ti = 0; ti < GEF_TM / 8; ti++)
                for (int ki = 0; ki < kb; ki++)
                    for (int u = 0; u < 8; u++)
                        for (int v = 0; v < 8; v++) {
                            const long r = r0 + ti * 8 + (kn ? v : u), k = k0 + ki * 8 + (kn ? u : v);
                            const long p = (long)(ti * kb + ki) * 64 + u * 8 + v;
                            dst[(r0 + p / GEF_KC) * K + k0 + p % GEF_KC] = src[r * K + k];
                        }
}

// AIE array clock in MHz, measured in the run: the shim PL-module Timer_Low of the partition's first column
// against the A78 generic timer, median of 3 windows of 20 ms. 0 when the timer does not move.
#define GEF_AIE_ARRAY_BASE 0x20000000000ULL
#define GEF_AIE_COL_SHIFT 25
#define GEF_PL_TIMER_LOW 0x340F8ULL
static double gef_aie_clock(unsigned long long col) {
    double w[3];
    volatile uint32_t *tl =
        (volatile uint32_t *)(uintptr_t)(GEF_AIE_ARRAY_BASE + (col << GEF_AIE_COL_SHIFT) + GEF_PL_TIMER_LOW);
    for (int r = 0; r < 3; r++) {
        XTime x0, x1, x2;
        XTime_GetTime(&x0);
        const uint32_t c0 = *tl;
        do
            XTime_GetTime(&x1);
        while (gef_ms(x0, x1) < 20.0);
        const uint32_t c1 = *tl;
        XTime_GetTime(&x2);
        w[r] = (double)(uint32_t)(c1 - c0) / (gef_ms(x0, x2) * 1e3);
    }
    const double lo = w[0] < w[1] ? w[0] : w[1], hi = w[0] < w[1] ? w[1] : w[0];
    return w[2] < lo ? lo : (w[2] > hi ? hi : w[2]);
}

// Element (i, j) of C in the buffer the cores wrote (tile-major; gp_got of gemm_plan_host.h, the 2 x 8 layout):
// core (pm, pn) computes A strip pm >> 1 x B strip pn + MCOLS (pm & 1); its tiles follow each other, a tile is
// [mi][ni][8 m][8 n].
static long gef_c_index(long i, long j) {
    const long R = GEF_M / 2 / GEF_TM, blk = GEF_TM * GEF_TM, rr = i % GEF_TM;
    const long h = i / (GEF_M / 2), s = (i % (GEF_M / 2)) / GEF_TM;
    const long sj = j / GEF_TM, cj = j % GEF_TM;
    const long pn = sj % GEF_MCOLS, pm = 2 * h + sj / GEF_MCOLS;
    const long q = ((rr / 8) * (GEF_TM / 8) + cj / 8) * 64 + (rr % 8) * 8 + cj % 8;
    return ((pm * GEF_MCOLS + pn) * R + s) * blk + q;
}

// The whole test: returns 0 on GOLDEN PASS. run(A, B, C) is one launch of the instance; col = the partition's
// first column (the clock is read there).
static int gef_main(void (*run)(int8_t *, int8_t *, int8_t *), int launches, unsigned long long col, const int8_t *a,
                    const int8_t *b, const int8_t *gold) {
    const long M = GEF_M, N = GEF_N, K = GEF_K;
    const size_t abytes = (size_t)M * K, bbytes = (size_t)N * K, cbytes = (size_t)M * N;
    printf("=== gemm_engine %s: C[%ld x %ld] = A[%ld x %ld] . B^T, int8, low byte out; gemm_engine<%ld, %ld, %ld, "
           "%d, %d, %d, %d> on a %d x %d mesh, %d launches ===\n",
           GEF_LAYER, M, N, M, K, M, N, K, GEF_MCOLS, GEF_RING, GEF_KEEP, GEF_PARTS, GEF_MESH_ROWS, GEF_MCOLS,
           launches);
    int8_t *Ap = (int8_t *)malloc(abytes), *Bp = (int8_t *)malloc(bbytes);
    int8_t *A2 = (int8_t *)__Runtime_alloc_uncached(abytes), *B2 = (int8_t *)__Runtime_alloc_uncached(bbytes);
    int8_t *Ct = (int8_t *)__Runtime_alloc_uncached(cbytes);
    double *lms = (double *)malloc(sizeof(double) * launches), *wms = (double *)malloc(sizeof(double) * launches);
    if (launches < 2 || !Ap || !Bp || !A2 || !B2 || !Ct || !lms || !wms) {
        printf("GOLDEN FAIL: gemm_engine %s: out of memory (A %zu B %zu C %zu bytes) or fewer than 2 launches\n",
               GEF_LAYER, abytes, bbytes, cbytes);
        return 2;
    }
    gef_pack(a, Ap, M, K, 0); // outside the timed launches, as in gemm_plan
    gef_pack(b, Bp, N, K, 1);
    aiehlc_plan_arrange(0, Ap, A2);
    aiehlc_plan_arrange(1, Bp, B2);
    free(Ap);
    free(Bp);
    memset(Ct, 0, cbytes);
    __Runtime_buffer_device_written(Ct, cbytes);
    double clk = 0;
    for (int it = 0; it < launches; it++) {
        if (it == launches - 1) { // sentinel: the checked C is written by the last launch
            memset(Ct, 0xA5, cbytes);
            __Runtime_buffer_device_written(Ct, cbytes);
        }
        XTime t0, t1;
        unsigned long long wt0 = 0, wt1 = 0;
        unsigned int wn = 0;
        __Runtime_host_split_wait_ticks(&wt0, &wn);
        XTime_GetTime(&t0);
        run(A2, B2, Ct);
        XTime_GetTime(&t1);
        __Runtime_host_split_wait_ticks(&wt1, &wn);
        lms[it] = gef_ms(t0, t1);
        wms[it] = gef_ms(0, (XTime)(wt1 - wt0));
        if (it == 0) // the array is up and clocked: measure its clock
            clk = gef_aie_clock(col);
    }
    const double mac = (double)M * N * K;
    const double peak_ms = clk > 0 ? mac / (GEF_MESH_ROWS * GEF_MCOLS * (double)GEF_MAC_PER_CYC * clk * 1e6) * 1e3 : 0;
    for (int it = 0; it < launches; it++)
        printf("[gemm_engine] launch %d: end to end %.3f ms (%.2f %% of the peak) | wait_io %.3f ms | host %.3f ms\n",
               it + 1, lms[it], peak_ms > 0 ? 100.0 * peak_ms / lms[it] : 0.0, wms[it], lms[it] - wms[it]);
    const int ns = launches - 1; // steady: median of launches 2 .. N (launch 1 also loads the kernel)
    double *st = lms + 1;
    for (int x = 1; x < ns; x++)
        for (int y = x; y > 0 && st[y] < st[y - 1]; y--) {
            const double tt = st[y];
            st[y] = st[y - 1];
            st[y - 1] = tt;
        }
    const double med = ns % 2 ? st[ns / 2] : 0.5 * (st[ns / 2 - 1] + st[ns / 2]);
    printf("PERF SUMMARY gemm_engine %s %ldx%ldx%ld: steady %.3f ms per launch (median of launches 2-%d, %.2f %% of "
           "the %d-core int8 peak @ %.1f MHz, %.3f GMAC), best %.3f ms (%.2f %%)\n",
           GEF_LAYER, M, N, K, med, launches, peak_ms > 0 ? 100.0 * peak_ms / med : 0.0, GEF_MESH_ROWS * GEF_MCOLS, clk,
           mac / 1e9, st[0], peak_ms > 0 ? 100.0 * peak_ms / st[0] : 0.0);
    Xil_DCacheInvalidateRange((UINTPTR)Ct, cbytes);
    long bad = 0;
    for (long i = 0; i < M; i++)
        for (long j = 0; j < N; j++) {
            const int8_t got = Ct[gef_c_index(i, j)], want = gold[i * N + j];
            if (got != want && bad++ == 0)
                printf("MISMATCH first C[%ld][%ld]: got %d want %d\n", i, j, (int)got, (int)want);
        }
    printf("GOLDEN %s: gemm_engine %s %ldx%ldx%ld, %d launches, every byte of C checked (%ld), bad bytes %ld\n",
           bad ? "FAIL" : "PASS", GEF_LAYER, M, N, K, launches, M * N, bad);
    return bad ? 1 : 0;
}

#endif // AIEDNN_GEMM_ENGINE_TEST_H
