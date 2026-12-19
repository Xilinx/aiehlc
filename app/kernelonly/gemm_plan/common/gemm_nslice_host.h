// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// gemm_nslice_host.h -- host driver for a GEMM wider than one instance: C[M x N] = A[M x K] . B[N x K]^T with
// N = GT_NSLICES x GP_N, run as GT_NSLICES launches of the SAME gemm_engine instance (its N is GP_N), one B slice
// and one C slice per launch, A laid out once. One "GEMM" is the GT_NSLICES launches; GP_LAUNCHES GEMMs are timed
// and the steady figure is the median of GEMMs 2 .. GP_LAUNCHES. The instance must not keep B across launches
// (GT_KEEP 0): every launch brings its own B slice.
//
// Uses the helpers of gemm_plan_host.h (packing, DDR layout, AIE clock, uncached check, C tile map).
#ifndef GEMM_NSLICE_HOST_H
#define GEMM_NSLICE_HOST_H

#if GT_KEEP
#error "gemm_nslice_host.h: GT_NSLICES launches use different B slices -- build the instance with GT_KEEP 0"
#endif

typedef struct {
    int8_t **C; // the C slices as the cores wrote them (tile-major)
    uint32_t crc;
} gp_nslice_ctx;
// element (i, j) of the whole C: slice j / GP_N, column j % GP_N of that slice (gp_got: one instance's tile map)
static int32_t gp_nslice_got(void *vctx, long i, long j) {
    gp_nslice_ctx *x = (gp_nslice_ctx *)vctx;
    gp_got_ctx g = {(const void *)x->C[j / GP_N], x->crc};
    const int32_t v = gp_got(&g, i, j % GP_N);
    x->crc = g.crc;
    return v;
}

void __Runtime_plan_ahead(int launches);
static int gemm_nslice_main(void) {
    // Every launch runs on its own: by default the runtime prepares the next launches of a persistent plan ahead
    // (channel starts queued while this one runs), and a streamed B slice then still came from the previous
    // launch's address (8 % of C wrong, measured 2026-12-09). A runtime image group (one host call, the shim
    // BDs stepping by one slice) reached 84 % but stepped only C, not B (B's BD iteration walks a launch's
    // chunks) -- not used.
    __Runtime_plan_ahead(1);
    const long M = GP_M, NS = GP_N, K = GP_K, S = GT_NSLICES, N = NS * S;
    const int reps = GP_LAUNCHES;
    const char *dts = gpref_dtype(GP_REF_DTYPE);
    printf("=== gemm_engine: C[%ld x %ld] = A[%ld x %ld] . B^T, %s, as %ld launches of the %ld x %ld x %ld instance "
           "(4 x %d mesh), %.3f GMAC ===\n",
           M, N, M, K, dts, S, M, NS, K, GP_HW_COLS, (double)M * N * K / 1e9);
    const size_t abytes = (size_t)M * K * GP_ES, sbytes = (size_t)NS * K * GP_ES, cbytes = (size_t)M * NS * GP_OES;
    gp_elem_t *A = (gp_elem_t *)malloc(abytes), *B = (gp_elem_t *)malloc(sbytes * S);
    gp_elem_t *Ap = (gp_elem_t *)malloc(abytes), *Bp = (gp_elem_t *)malloc(sbytes);
    int8_t *A2 = (int8_t *)__Runtime_alloc_uncached(abytes);
    // the B slices back to back (slice s at s x sbytes), the C slices likewise
    int8_t *Ball = (int8_t *)__Runtime_alloc_uncached(sbytes * S),
           *Call = (int8_t *)__Runtime_alloc_uncached(cbytes * S);
    int8_t *B2[GT_NSLICES], *C2[GT_NSLICES];
    int ok = A && B && Ap && Bp && A2 && Ball && Call && gp_uncached(Ball, sbytes * S) && gp_uncached(Call, cbytes * S);
    for (long s = 0; s < S; s++)
        B2[s] = Ball + s * sbytes, C2[s] = Call + s * cbytes;
    if (!ok || !gp_uncached(A2, abytes)) {
        printf("GPLAN ERROR alloc failed or not uncached (A %zu, B slice %zu, C slice %zu bytes)\n", abytes, sbytes,
               cbytes);
        return 2;
    }
    gpref_init(GP_REF_DTYPE, A, B, M, N, K);
    const uint32_t in_crc = gpref_in_crc(GP_REF_DTYPE, A, B, M, N, K);
    // A once; B slice s = rows s * NS .. of B ([N][K] row-major), each in the instance's DDR layout
    ka_pack(A, Ap, M, K, KA_TM, 0);
    aiehlc_plan_arrange(0, Ap, A2);
    for (long s = 0; s < S; s++) {
        ka_pack(B + s * NS * K, Bp, NS, K, KA_TN, 1);
        aiehlc_plan_arrange(1, Bp, B2[s]);
        memset(C2[s], 0, cbytes);
        __Runtime_buffer_device_written(C2[s], cbytes);
    }
    free(Ap);
    free(Bp);
    double *gms = (double *)malloc(sizeof(double) * reps);
    double aie_clk = 0;
    for (int it = 0; it < reps; it++) {
        if (it == reps - 1) // sentinel: the checked C is written by the last GEMM
            for (long s = 0; s < S; s++) {
                memset(C2[s], 0xA5, cbytes);
                __Runtime_buffer_device_written(C2[s], cbytes);
            }
        XTime t0, t1;
        XTime_GetTime(&t0);
        for (long s = 0; s < S; s++)
            gemm_ka_run(A2, B2[s], C2[s]);
        XTime_GetTime(&t1);
        gms[it] = gp_ms(t0, t1);
        if (it == 0) {
            aie_clk = gp_aie_clock();
            printf("GPLAN where=board dtype=%s shape=%ldx%ldx%ld aie_mhz=%.1f clk_src=%s\n", dts, M, N, K, aie_clk,
                   aie_clk > 0 ? "shim_timer/cntpct" : "none");
        }
    }
    const double theory_ms =
        aie_clk > 0 ? (double)M * N * K / (GP_HW_ROWS * GP_HW_COLS * (double)GP_MAC_PER_CYC * aie_clk * 1e6) * 1e3 : 0;
    for (int it = 0; it < reps; it++)
        printf("[gemm_engine] GEMM %d (%ld launches): %.3f ms -> %.2f %% of theory\n", it + 1, S, gms[it],
               theory_ms > 0 ? 100.0 * theory_ms / gms[it] : 0.0);
    const int ns = reps - 1; // GEMM 1 also loads the kernel
    double *st = gms + 1;
    for (int a = 1; a < ns; a++)
        for (int b = a; b > 0 && st[b] < st[b - 1]; b--) {
            const double tt = st[b];
            st[b] = st[b - 1];
            st[b - 1] = tt;
        }
    const double med = ns % 2 ? st[ns / 2] : 0.5 * (st[ns / 2 - 1] + st[ns / 2]);
    printf("STEADY mode=persistent gemms=%d launches_per_gemm=%ld median_us=%.1f\n", reps, S, med * 1e3);
    printf("PERF SUMMARY gemm_plan steady %.3f ms median (%.2f %% of peak @ %.0f MHz), best %.3f ms (%.2f %%)\n", med,
           theory_ms > 0 ? 100.0 * theory_ms / med : 0.0, aie_clk, st[0],
           theory_ms > 0 ? 100.0 * theory_ms / st[0] : 0.0);
    for (long s = 0; s < S; s++)
        Xil_DCacheInvalidateRange((UINTPTR)C2[s], cbytes);
    gp_nslice_ctx gx = {C2, 0xFFFFFFFFu};
    const gpref_res_t r = gpref_check(GP_REF_DTYPE, A, B, M, N, K, gp_nslice_got, &gx);
    if (r.bad)
        printf("MISMATCH first C[%ld][%ld]: got %d want %d (rule %s)\n", r.first_bad_i, r.first_bad_j, (int)r.first_got,
               (int)r.first_want, gpref_rule(GP_REF_DTYPE));
    printf("GOLDEN %s shape=%ldx%ldx%ld dtype=%s launch=%d checked=%ld bad=%ld in_crc=%08x ref_crc=%08x out_crc=%08x\n",
           r.pass ? "PASS" : "FAIL", M, N, K, dts, reps * (int)S, r.checked, r.bad, (unsigned)in_crc,
           (unsigned)r.ref_crc, (unsigned)(gx.crc ^ 0xFFFFFFFFu));
    return r.pass ? 0 : 1;
}

#endif // GEMM_NSLICE_HOST_H
