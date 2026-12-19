// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// gemm_generic_host.h -- the host side of the generic-path GEMM (gemm_generic_body.cc, steps 0-2): host packing
// into mmul operand order, the timed launches and the golden check. Included at the end of gemm_generic_body.cc.
#ifndef GEMM_GENERIC_HOST_H
#define GEMM_GENERIC_HOST_H

// [rows][K] row-major -> every (br x KA_KC) chunk's bytes in mmul operand order, placed where the
// chunk's DMA reads them. kn = 0: [mi][kb][8 row][8 k] (A); kn = 1: [ni][kb][8 k][8 row] (B).
static void ka_pack(const int8_t *src, int8_t *dst, long rows, long K, int br, int kn) {
    const int kb = KA_KC / 8;
    for (long r0 = 0; r0 < rows; r0 += br)
        for (long k0 = 0; k0 < K; k0 += KA_KC)
            for (int ti = 0; ti < br / 8; ti++)
                for (int ki = 0; ki < kb; ki++)
                    for (int u = 0; u < 8; u++)
                        for (int v = 0; v < 8; v++) {
                            const long r = r0 + ti * 8 + (kn ? v : u), k = k0 + ki * 8 + (kn ? u : v);
                            const long p = (long)(ti * kb + ki) * 64 + u * 8 + v;
                            dst[(r0 + p / KA_KC) * K + k0 + p % KA_KC] = src[r * K + k];
                        }
}

#ifndef GEMM_AIE_MHZ
#define GEMM_AIE_MHZ 1250.0 /* VEK385 array clock */
#endif
#ifndef GEN_ITERS
#define GEN_ITERS 4
#endif

static int gemm_generic_main(void) { // main() is in gemm_generic_body.cc: aiehlc looks for it in the source text
    const long M = KA_M, N = KA_N, K = KA_K, R = KA_R, blk = KA_TM * KA_TN, nti = KA_TN / 8;
    printf("=== gemm_gen (vector %d, launch knobs %d): C[%ld x %ld] = A[%ld x %ld] . B^T, int8, %.3f GMAC ===\n",
           GEN_VECTOR, GEN_LAUNCH, M, N, M, K, (double)M * N * K / 1e9);
    int8_t *A = (int8_t *)malloc(M * K), *B = (int8_t *)malloc(N * K);
#if GEN_LAUNCH
    int8_t *Ap = (int8_t *)__Runtime_alloc_uncached(M * K), *Bp = (int8_t *)__Runtime_alloc_uncached(N * K);
#else
    int8_t *Ap = (int8_t *)__Runtime_Alloc(M * K), *Bp = (int8_t *)__Runtime_Alloc(N * K);
#endif
#if GEN_LAUNCH /* C non-cacheable: the per-launch output coherence is a barrier, not a 2 MB invalidate */
    int8_t *Ct = (int8_t *)__Runtime_alloc_uncached(M * N);
#else
    int8_t *Ct = (int8_t *)__Runtime_Alloc(M * N);
#endif
    gp_init(A, B, M, N, K);
    ka_pack(A, Ap, M, K, KA_TM, 0);
    ka_pack(B, Bp, N, K, KA_TN, 1);
    memset(Ct, 0, M * N);
#if GEN_LAUNCH
    __Runtime_buffer_device_written(Ct, M * N);
#endif
    const double peak_ms = (double)M * N * K / (GP_HW_ROWS * GP_HW_COLS * 512.0 * GEMM_AIE_MHZ * 1e6) * 1e3;
    printf("[gemm_gen] ideal (%d x 512 MAC/cycle @ %.0f MHz) %.4f ms\n", GP_HW_ROWS * GP_HW_COLS, GEMM_AIE_MHZ,
           peak_ms);
    double sum = 0, best = 1e30;
    for (int it = 0; it < GEN_ITERS; it++) {
        XTime t0, t1;
        XTime_GetTime(&t0);
        gemm_gen_run(Ap, Bp, Ct);
        XTime_GetTime(&t1);
        const double ms = gp_ms(t0, t1);
        printf("[gemm_gen] call %d: end to end %.3f ms -> %.3f %% of peak\n", it, ms, 100.0 * peak_ms / ms);
        if (it > 0) {
            sum += ms;
            best = ms < best ? ms : best;
        }
    }
    printf("PERF SUMMARY gemm_gen steady %.3f ms mean (%.3f %% of peak), best %.3f ms (%.3f %%)\n",
           sum / (GEN_ITERS - 1), 100.0 * peak_ms * (GEN_ITERS - 1) / sum, best, 100.0 * peak_ms / best);
    Xil_DCacheInvalidateRange((UINTPTR)Ct, M * N);
    long bad = 0, checked = 0;
    for (long i = 0; i < M; i += 7) {
        const long pm = i / (M / GP_HW_ROWS), s = (i % (M / GP_HW_ROWS)) / KA_TM, rr = i % KA_TM;
        for (long jj = 0; jj < N; jj += 3) {
            const long pn = jj / KA_TN, cj = jj % KA_TN;
            const long q = ((rr / 8) * nti + cj / 8) * 64 + (rr % 8) * 8 + cj % 8; // byte of the tile the core wrote
#if GEN_LAUNCH /* #pragma output_tile_major: tile after tile */
            const int8_t got = Ct[((pm * GP_HW_COLS + pn) * R + s) * blk + q];
#else /* the tile's bytes land as a 64 x 64 block of row-major C */
            const int8_t got = Ct[((pm * R + s) * KA_TM + q / KA_TN) * N + pn * KA_TN + q % KA_TN];
#endif
            int acc = 0;
            for (long k = 0; k < K; k++)
                acc += A[i * K + k] * B[jj * K + k];
            if (got != (int8_t)acc && ++bad <= 8)
                printf("MISMATCH C[%ld][%ld] core (%ld,%ld) tile %ld: got %d want %d\n", i, jj, pm, pn, s, got,
                       (int8_t)acc);
            checked++;
        }
    }
    printf("%s: %ld / %ld checked outputs match\n", bad ? "GOLDEN FAIL" : "GOLDEN PASS", checked - bad, checked);
    return bad != 0;
}

#endif // GEMM_GENERIC_HOST_H
