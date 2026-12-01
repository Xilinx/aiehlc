// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// The int8 GEMM as plain scalar C -- the input of hip2aie's CPU path (tutorial/hip2aie, milestone C).
//
//     C[M x N] = (int8) (A[M x K] . B[N x K]^T)      int32 accumulation, low byte out
//
// Same operation, data and check as the HIP version (../hip/gemm_hip.cpp) and the AIE gemm_plan, so the
// GOLDEN lines of all three compare. gemm_cpu_bkn takes B as K x N instead (B not transposed): hip2aie
// reads the layout from what the code does and lets the host transpose B for the AIE.
//
// Build / run on x86:  cc -O3 -o gemm_cpu gemm_cpu.c && ./gemm_cpu [M N K]
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "../../tileprogram/ccode/gemm_plan/gplan_ref.h"

void gemm_cpu(const int8_t *A, const int8_t *B, int8_t *C, int M, int N, int K) {
    for (int i = 0; i < M; i++)
        for (int j = 0; j < N; j++) {
            int acc = 0;
            for (int k = 0; k < K; k++)
                acc += A[i * K + k] * B[j * K + k];
            C[i * N + j] = (int8_t)acc;
        }
}

void gemm_cpu_bkn(const int8_t *A, const int8_t *Bkn, int8_t *C, int M, int N, int K) {
    for (int i = 0; i < M; i++)
        for (int j = 0; j < N; j++) {
            int32_t sum = 0;
            for (int k = 0; k < K; k++)
                sum += (int32_t)A[i * K + k] * (int32_t)Bkn[k * N + j];
            C[i * N + j] = (int8_t)sum;
        }
}

typedef struct {
    const int8_t *C;
    long N;
    uint32_t crc;
} got_ctx;

static int32_t got_fn(void *vctx, long i, long j) {
    got_ctx *x = (got_ctx *)vctx;
    const int8_t g = x->C[i * x->N + j];
    const uint8_t gb = (uint8_t)g;
    x->crc = gpref_crc32_upd(x->crc, &gb, 1);
    return g;
}

int main(int argc, char **argv) {
    long M = 7680, N = 512, K = 2560;
    if (argc > 3) {
        M = atol(argv[1]);
        N = atol(argv[2]);
        K = atol(argv[3]);
    }
    int8_t *A = (int8_t *)malloc(M * K), *B = (int8_t *)malloc(N * K), *C = (int8_t *)malloc(M * N);
    gpref_init_i8(A, B, M, N, K);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    gemm_cpu(A, B, C, (int)M, (int)N, (int)K);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    got_ctx gx = {C, N, 0xFFFFFFFFu};
    const gpref_res_t r = gpref_check(GPREF_INT8, A, B, M, N, K, got_fn, &gx);
    printf("PERF SUMMARY gemm_cpu %.3f ms %.3f GOPS\n", ms, 2.0 * M * N * K / (ms * 1e6));
    printf("GOLDEN %s shape=%ldx%ldx%ld dtype=int8 checked=%ld bad=%ld ref_crc=%08x out_crc=%08x\n",
           r.pass ? "PASS" : "FAIL", M, N, K, r.checked, r.bad, (unsigned)r.ref_crc, (unsigned)(gx.crc ^ 0xFFFFFFFFu));
    free(A);
    free(B);
    free(C);
    return r.pass ? 0 : 1;
}
