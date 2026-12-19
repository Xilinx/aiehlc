// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// gemm_plan_host.h -- the host side of the 2 x 8 shared-operand GEMM (gemm_plan_body.cc): test data and
// reference (gplan_ref.h), host packing into mmul operand order, the DDR layout the plan's shim BDs read
// (aiehlc_plan_arrange), the timed persistent launches, the AIE clock measurement and the golden check.
// Included at the end of gemm_plan_body.cc: it uses the knobs and sizes of gemm_plan_config.cc and gemm_ka_run().
#ifndef GEMM_PLAN_HOST_H
#define GEMM_PLAN_HOST_H

// Host element types: int8, the bf16 / fp16 bit pattern, or float (gplan_ref.h: data, sampling, reference,
// crc32). Peak MAC / cycle / core: int8 one mac_8x8_8x8 (512), bf16 / fp16 two mac_4x8_8x8 (256), fp32 one
// mac_4x8_8x4_fp32 per cycle (128; the instruction's MACs -- the core's emulated fp32 path, see README).
#include "simplegemm_peak.h" // XTime, gp_ms, stdio / stdlib / string
#include "gplan_ref.h"
#if GP_DTYPE == 1
typedef int8_t gp_elem_t;
#define GP_REF_DTYPE GPREF_INT8
#define GP_MAC_PER_CYC 512
#elif GP_DTYPE == 5
typedef float gp_elem_t;
#define GP_REF_DTYPE GPREF_FP32
#define GP_MAC_PER_CYC 128
#else
typedef uint16_t gp_elem_t;
#define GP_REF_DTYPE (GP_DTYPE == 2 ? GPREF_BF16 : GP_DTYPE == 3 ? GPREF_FP16 : GPREF_BF32)
#define GP_MAC_PER_CYC 256
#endif
#if GP_DTYPE == 5
#define GP_PACK_BR 4 /* the microkernel's mmul block rows (A) / columns (B) */
#else
#define GP_PACK_BR 8
#endif

// [rows][K] row-major -> every (br x GP_KCE) chunk's elements in mmul operand order, placed where the
// chunk's DMA reads them (row r0 + p / GP_KCE, column k0 + p % GP_KCE for chunk element p). Blocks of
// BR rows x 8 k (BR = GP_PACK_BR: 8, or 4 for fp32's mmul<4, 8, 4>):
// kn = 0: [mi][kb][BR row][8 k] (A); kn = 1: [ni][kb][8 k][BR row] (B, its rows are C's columns).
static void ka_pack(const gp_elem_t *src, gp_elem_t *dst, long rows, long K, int br, int kn) {
    const int kb = GP_KCE / 8, BR = GP_PACK_BR;
    for (long r0 = 0; r0 < rows; r0 += br)
        for (long k0 = 0; k0 < K; k0 += GP_KCE)
            for (int ti = 0; ti < br / BR; ti++)
                for (int ki = 0; ki < kb; ki++)
                    for (int u = 0; u < (kn ? 8 : BR); u++)
                        for (int v = 0; v < (kn ? BR : 8); v++) {
                            const long r = r0 + ti * BR + (kn ? v : u), k = k0 + ki * 8 + (kn ? u : v);
                            const long p = (long)(ti * kb + ki) * (BR * 8) + u * (kn ? BR : 8) + v;
                            dst[(r0 + p / GP_KCE) * K + k0 + p % GP_KCE] = src[r * K + k];
                        }
}

// A / B laid out in DDR in the order the plan's shim BDs stream them: aiehlc_plan_arrange, generated from
// the plan into aiehlc_plan.h (the front end parses this file before the plan exists: a declaration).
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif
// Always-on runtime counter (aie_runtime.c): host time spent in wait_io, in XTime ticks. Per launch it is the
// device time after the last start_io; the rest of the launch is the host-side launch cost.
void __Runtime_host_split_wait_ticks(unsigned long long *ticks, unsigned int *calls);

// AIE array clock, measured in the run: the shim PL-module Timer_Low (AIE cycles, the partition's first
// column) against the A78 generic timer (CNTPCT, COUNTS_PER_SECOND), median of 3 windows of 20 ms
// (arthur/tasks/2026-11-09_core-clock-pin). 0 when the timer does not move (not readable).
#define GP_AIE_ARRAY_BASE 0x20000000000ULL
#define GP_AIE_COL_SHIFT 25
#define GP_PL_TIMER_LOW 0x340F8ULL
#define GP_SHIM_COL 2ULL
static double gp_aie_clock(void) {
    double w[3];
#if defined(__aarch64__) && !defined(__AIESIM__) && !defined(__linux__)
    volatile uint32_t *tl =
        (volatile uint32_t *)(uintptr_t)(GP_AIE_ARRAY_BASE + (GP_SHIM_COL << GP_AIE_COL_SHIFT) + GP_PL_TIMER_LOW);
    for (int r = 0; r < 3; r++) {
        XTime x0, x1, x2;
        XTime_GetTime(&x0);
        const uint32_t c0 = *tl;
        do
            XTime_GetTime(&x1);
        while (gp_ms(x0, x1) < 20.0);
        const uint32_t c1 = *tl;
        XTime_GetTime(&x2);
        w[r] = (double)(uint32_t)(c1 - c0) / (gp_ms(x0, x2) * 1e3);
    }
#else
    for (int r = 0; r < 3; r++)
        w[r] = 0;
#endif
    const double lo = w[0] < w[1] ? w[0] : w[1], hi = w[0] < w[1] ? w[1] : w[0];
    return w[2] < lo ? lo : (w[2] > hi ? hi : w[2]);
}

// aiehlchj-90 lesson #2: __Runtime_alloc_uncached over 2 MB used to fall back to cached memory silently.
// Check every 2 MB block of the buffer in the BSP's level-2 table (low 4 GB): it must be Normal NC.
#if defined(__aarch64__) && !defined(__AIESIM__) && !defined(__linux__) && __has_include("xil_mmu.h")
#include "xil_mmu.h"
extern "C" INTPTR MMUTableL2;
#define GP_HAVE_MMU 1
#endif
static int gp_uncached(const void *p, size_t bytes) {
#ifdef GP_HAVE_MMU
    const uint64_t blk = 0x200000ULL, lo = (uint64_t)(uintptr_t)p, hi = lo + bytes;
    if (!p || hi > 0x100000000ULL)
        return 0;
    for (uint64_t b = lo / blk; b < (hi + blk - 1) / blk; b++)
        if (((uint64_t)(&MMUTableL2)[b] & ~0x0000FFFFFFE00000ULL) != (uint64_t)NORM_NONCACHE)
            return 0;
    return 1;
#else
    (void)p;
    (void)bytes;
    return 0;
#endif
}

// golden: C as the cores wrote it (tile-major, output_tile_major) -> element (i, j); out_crc over the
// board's values in the sample order (int8: 1 byte, bf16 / fp16: 2 bytes, bf32 / fp32: 4 bytes little-endian)
typedef struct {
    const void *Ct;
    uint32_t crc;
} gp_got_ctx;
static int32_t gp_got(void *vctx, long i, long jj) {
    gp_got_ctx *x = (gp_got_ctx *)vctx;
    const long R = SH_TILES, blk = KA_TM * KA_TN, nti = KA_TN / 8, rr = i % KA_TM;
#if GP_LAYOUT == 1
    const long h = i / (KA_M / 2), s = (i % (KA_M / 2)) / KA_TM;
    const long nt2 = SH_NT2, sj = jj / (KA_TN * nt2), nt = (jj % (KA_TN * nt2)) / KA_TN, cj = jj % KA_TN;
    const long pn = sj % GP_HW_COLS, pm = 2 * h + sj / GP_HW_COLS;
#else
    const long pm = i / (KA_M / GP_HW_ROWS), s = (i % (KA_M / GP_HW_ROWS)) / KA_TM, nt2 = 1, nt = 0;
    const long pn = jj / KA_TN, cj = jj % KA_TN;
#endif
#if GP_DTYPE == 1
    const long q = ((rr / 8) * nti + cj / 8) * 64 + (rr % 8) * 8 + cj % 8;
#else /* float tiles: [mi][ni][BR m][BR n] blocks */
    (void)nti;
    const long BR = GP_PACK_BR;
    const long q = ((rr / BR) * (KA_TN / BR) + cj / BR) * (BR * BR) + (rr % BR) * BR + cj % BR;
#endif
    const long e = ((pm * GP_HW_COLS + pn) * R + s * nt2 + nt) * blk + q;
#if GP_OES == 4
    const uint32_t g = ((const uint32_t *)x->Ct)[e];
    x->crc = gpref_crc32_u32le(x->crc, g);
    return (int32_t)g;
#elif GP_OES == 2
    const uint16_t g = ((const uint16_t *)x->Ct)[e];
    x->crc = gpref_crc32_u16le(x->crc, g);
    return (int32_t)g;
#else
    const int8_t g = ((const int8_t *)x->Ct)[e];
    const uint8_t gb = (uint8_t)g;
    x->crc = gpref_crc32_upd(x->crc, &gb, 1);
    return (int32_t)g;
#endif
}

static int gemm_plan_main(void) { // main() is in gemm_plan_body.cc: aiehlc looks for it in the source text
    const long M = GP_M, N = GP_N, K = GP_K;
    const int launches = GP_LAUNCHES;
    const char *dts = gpref_dtype(GP_REF_DTYPE);
    printf("=== gemm_plan: C[%ld x %ld] = A[%ld x %ld] . B^T, %s, 2 x 8 shared operands from the dmaphop "
           "dataflow plan, %.3f GMAC, %d tiles / core, %d K chunks, B keep %d, mesh %d x %d, layout %d ===\n",
           M, N, M, K, dts, (double)M * N * K / 1e9, (int)SH_TILES, (int)SH_NK, (int)(GP_KEEP), GP_HW_ROWS, GP_HW_COLS,
           GP_LAYOUT);
    const size_t abytes = (size_t)M * K * GP_ES, bbytes = (size_t)N * K * GP_ES, cbytes = (size_t)M * N * GP_OES;
    gp_elem_t *A = (gp_elem_t *)malloc(abytes), *B = (gp_elem_t *)malloc(bbytes);
    gp_elem_t *Ap = (gp_elem_t *)malloc(abytes), *Bp = (gp_elem_t *)malloc(bbytes);
    int8_t *A2 = (int8_t *)__Runtime_alloc_uncached(abytes), *B2 = (int8_t *)__Runtime_alloc_uncached(bbytes);
    // C non-cacheable: every launch ends with the output made coherent for the CPU, which on a cached
    // buffer is an invalidate of all of C; on a non-cacheable one it is a barrier
    int8_t *Ct = (int8_t *)__Runtime_alloc_uncached(cbytes);
    if (!Ct)
        Ct = (int8_t *)__Runtime_Alloc(cbytes);
    if (!A || !B || !Ap || !Bp || !A2 || !B2 || !Ct) {
        printf("GPLAN ERROR alloc failed (A %zu B %zu C %zu bytes)\n", abytes, bbytes, cbytes);
        return 2;
    }
    const int unc = gp_uncached(A2, abytes) && gp_uncached(B2, bbytes) && gp_uncached(Ct, cbytes);
    printf("UNCACHED ok=%d A=%d B=%d C=%d (A %zu B %zu C %zu bytes)\n", unc, gp_uncached(A2, abytes),
           gp_uncached(B2, bbytes), gp_uncached(Ct, cbytes), abytes, bbytes, cbytes);
    gpref_init(GP_REF_DTYPE, A, B, M, N, K);
#if defined(GP_A_SRC_KM) || defined(GP_B_SRC_KN)
    // The source (hip2aie) kept A as K x M / B as K x N: the host transposes it into the ports' [M][K] / [N][K]
    // once, outside the timed launches -- an element transpose is not a DMA operation.
    {
        gp_elem_t *T = (gp_elem_t *)malloc((M > N ? M : N) * K * sizeof(gp_elem_t));
#ifdef GP_A_SRC_KM
        for (long r = 0; r < M; r++) /* the source's K x M A ... */
            for (long q = 0; q < K; q++)
                T[q * M + r] = A[r * K + q];
        for (long q = 0; q < K; q++) /* ... transposed by the host */
            for (long r = 0; r < M; r++)
                A[r * K + q] = T[q * M + r];
#endif
#ifdef GP_B_SRC_KN
        for (long r = 0; r < N; r++)
            for (long q = 0; q < K; q++)
                T[q * N + r] = B[r * K + q];
        for (long q = 0; q < K; q++)
            for (long r = 0; r < N; r++)
                B[r * K + q] = T[q * N + r];
#endif
        free(T);
    }
#endif
    const uint32_t in_crc = gpref_in_crc(GP_REF_DTYPE, A, B, M, N, K);
    // A / B pre-pack on the host, outside the timed launches (a GAP: .1.3 moves it to BDs or counts it)
    ka_pack(A, Ap, M, K, KA_TM, 0);
    ka_pack(B, Bp, N, K, KA_TN, 1);
    aiehlc_plan_arrange(0, Ap, A2);
    aiehlc_plan_arrange(1, Bp, B2);
    free(Ap);
    free(Bp);
    memset(Ct, 0, cbytes);
    __Runtime_buffer_device_written(Ct, cbytes);
    double *lms = (double *)malloc(sizeof(double) * launches);
    double *wms = (double *)malloc(sizeof(double) * launches);
    double aie_clk = 0;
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
        gemm_ka_run(A2, B2, Ct);
        XTime_GetTime(&t1);
        __Runtime_host_split_wait_ticks(&wt1, &wn);
        lms[it] = gp_ms(t0, t1);
        wms[it] = gp_ms(0, (XTime)(wt1 - wt0));
        if (it == 0) { // the array is up and clocked: measure its clock
            aie_clk = gp_aie_clock();
            printf("GPLAN where=%s dtype=%s shape=%ldx%ldx%ld aie_mhz=%.1f clk_src=%s\n", "board", dts, M, N, K,
                   aie_clk, aie_clk > 0 ? "shim_timer/cntpct" : "none");
        }
    }
    const double theory_ms =
        aie_clk > 0 ? (double)M * N * K / (GP_HW_ROWS * GP_HW_COLS * (double)GP_MAC_PER_CYC * aie_clk * 1e6) * 1e3 : 0;
    for (int it = 0; it < launches; it++)
        printf("[gemm_plan] call %d: end to end %.3f ms -> %.2f %% of theory | wait_io %.3f ms -> %.2f %% | "
               "host launch %.3f ms\n",
               it + 1, lms[it], theory_ms > 0 ? 100.0 * theory_ms / lms[it] : 0.0, wms[it],
               theory_ms > 0 && wms[it] > 0 ? 100.0 * theory_ms / wms[it] : 0.0, lms[it] - wms[it]);
    // steady: median of launches 2 .. N (launch 1 also loads the kernel)
    const int ns = launches - 1;
    double *st = lms + 1;
    for (int a = 1; a < ns; a++)
        for (int b = a; b > 0 && st[b] < st[b - 1]; b--) {
            const double tt = st[b];
            st[b] = st[b - 1];
            st[b - 1] = tt;
        }
    const double med = ns % 2 ? st[ns / 2] : 0.5 * (st[ns / 2 - 1] + st[ns / 2]);
    printf("STEADY mode=persistent launches=%d median_us=%.1f\n", launches, med * 1e3);
    printf("[gemm_plan] theory %d x %d MAC/cycle @ %.1f MHz = %.1f us -> steady %.2f %% of theory\n",
           GP_HW_ROWS * GP_HW_COLS, GP_MAC_PER_CYC, aie_clk, theory_ms * 1e3,
           theory_ms > 0 ? 100.0 * theory_ms / med : 0.0);
    printf("PERF SUMMARY gemm_plan steady %.3f ms median (%.2f %% of peak @ %.0f MHz), best %.3f ms (%.2f %%)\n", med,
           theory_ms > 0 ? 100.0 * theory_ms / med : 0.0, aie_clk, st[0],
           theory_ms > 0 ? 100.0 * theory_ms / st[0] : 0.0);
    Xil_DCacheInvalidateRange((UINTPTR)Ct, cbytes);
    gp_got_ctx gx = {(const void *)Ct, 0xFFFFFFFFu};
    const gpref_res_t r = gpref_check(GP_REF_DTYPE, A, B, M, N, K, gp_got, &gx);
    const uint32_t out_crc = gx.crc ^ 0xFFFFFFFFu;
#if GP_DTYPE == 2 && defined(GP_DEBUG_MAP) /* debug: which outputs are right, per row 0 / 7 / 64 / 2048 */
    {
        const long rows[] = {0, 7, 64, 2048};
        for (int ri = 0; ri < 4; ri++) {
            char map[129];
            for (long j = 0; j < 128; j++) {
                const uint16_t w = gpref_ref_bf16((const uint16_t *)A, (const uint16_t *)B, K, rows[ri], j);
                map[j] = gpref_bf16_ok((uint16_t)gp_got(&gx, rows[ri], j), w) ? '.' : 'x';
            }
            map[128] = 0;
            printf("GPDBG row %ld cols 0..127: %s\n", rows[ri], map);
        }
        for (long i = 0; i < 128; i += 8) { /* 8 x 8 blocks of tiles 0 and 1 (rows 0..127), columns 0..63 */
            char m[9];
            for (long jb = 0; jb < 8; jb++) {
                int ok = 1;
                for (long u = 0; u < 8; u++)
                    for (long v = 0; v < 8; v++)
                        ok &= gpref_bf16_ok(
                            (uint16_t)gp_got(&gx, i + u, jb * 8 + v),
                            gpref_ref_bf16((const uint16_t *)A, (const uint16_t *)B, K, i + u, jb * 8 + v));
                m[jb] = ok ? '.' : 'x';
            }
            m[8] = 0;
            printf("GPDBG blocks rows %3ld..%3ld: %s\n", i, i + 7, m);
        }
        for (long q = 0; q < 12; q++) { /* where in tile 0 does the value at row 0 / 8, column 16 + 4q belong? */
            const long gi = q < 6 ? 0 : 8, gj = 16 + 4 * (q % 6) + (q < 6 ? 0 : -16);
            const uint16_t g = (uint16_t)gp_got(&gx, gi, gj);
            long fi = -1, fj = -1, n = 0;
            for (long i = 0; i < 64; i++)
                for (long j = 0; j < 64; j++)
                    if (gpref_ref_bf16((const uint16_t *)A, (const uint16_t *)B, K, i, j) == g && n++ == 0)
                        fi = i, fj = j;
            printf("GPDBG got C[%ld][%ld] = %f equals ref C[%ld][%ld] (%ld matches in tile 0)\n", gi, gj, gpref_bf2f(g),
                   fi, fj, n);
        }
        for (long j = 0; j < 64; j += 8)
            printf("GPDBG C[0][%ld] got %f want %f\n", j, gpref_bf2f((uint16_t)gp_got(&gx, 0, j)),
                   gpref_bf2f(gpref_ref_bf16((const uint16_t *)A, (const uint16_t *)B, K, 0, j)));
    }
#endif
    if (r.bad)
        printf("MISMATCH first C[%ld][%ld]: got %d want %d (rule %s)\n", r.first_bad_i, r.first_bad_j, (int)r.first_got,
               (int)r.first_want, gpref_rule(GP_REF_DTYPE));
    if (GP_REF_DTYPE == GPREF_BF32 || GP_REF_DTYPE == GPREF_FP32)
        printf("GPLAN err_ratio=%.4f (max |got - ref| / tolerance, rule %s)\n", r.err_ratio, gpref_rule(GP_REF_DTYPE));
    printf("GOLDEN %s shape=%ldx%ldx%ld dtype=%s launch=%d checked=%ld bad=%ld in_crc=%08x ref_crc=%08x out_crc=%08x\n",
           r.pass ? "PASS" : "FAIL", M, N, K, dts, launches, r.checked, r.bad, (unsigned)in_crc, (unsigned)r.ref_crc,
           (unsigned)out_crc);
    return r.pass ? 0 : 1;
}

#endif // GEMM_PLAN_HOST_H
