// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// The floating point GEMMs as plain scalar C -- inputs of hip2aie's CPU path in four dtypes (gplan_ref.h names):
//
//     C[M x N] = A[M x K] . B[N x K]^T, fp32 accumulation
//     gemm_cpu_bf16  __bf16 in, __bf16 out (round to nearest even)    gemm_cpu_fp16  _Float16 in and out
//     gemm_cpu_bf32  __bf16 in, float out                              gemm_cpu_fp32  float in and out
//
// Same data, sampling and crc32 as the HIP versions (../hip/gemm_hip_fp.cpp) and the AIE gemm_plan dtypes.
// hip2aie keeps these statements at --level scalar (the types become the AIE core's bfloat16 / float16) and
// lifts them to aie::mmul at --level plan.
//
// Build / run on x86 (clang: __bf16 / _Float16 arithmetic):  clang -O3 -o gemm_cpu_fp gemm_cpu_fp.c && ./gemm_cpu_fp
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../tileprogram/ccode/gemm_plan/gplan_ref.h"

void gemm_cpu_bf16(const __bf16 *A, const __bf16 *B, __bf16 *C, int M, int N, int K) {
    for (int i = 0; i < M; i++)
        for (int j = 0; j < N; j++) {
            float acc = 0.0f;
            for (int k = 0; k < K; k++)
                acc += (float)A[i * K + k] * (float)B[j * K + k];
            C[i * N + j] = (__bf16)acc;
        }
}

void gemm_cpu_fp16(const _Float16 *A, const _Float16 *B, _Float16 *C, int M, int N, int K) {
    for (int i = 0; i < M; i++)
        for (int j = 0; j < N; j++) {
            float acc = 0.0f;
            for (int k = 0; k < K; k++)
                acc += (float)A[i * K + k] * (float)B[j * K + k];
            C[i * N + j] = (_Float16)acc;
        }
}

void gemm_cpu_bf32(const __bf16 *A, const __bf16 *B, float *C, int M, int N, int K) {
    for (int i = 0; i < M; i++)
        for (int j = 0; j < N; j++) {
            float acc = 0.0f;
            for (int k = 0; k < K; k++)
                acc += (float)A[i * K + k] * (float)B[j * K + k];
            C[i * N + j] = acc;
        }
}

void gemm_cpu_fp32(const float *A, const float *B, float *C, int M, int N, int K) {
    for (int i = 0; i < M; i++)
        for (int j = 0; j < N; j++) {
            float acc = 0.0f;
            for (int k = 0; k < K; k++)
                acc += A[i * K + k] * B[j * K + k];
            C[i * N + j] = acc;
        }
}

typedef struct {
    const unsigned char *C;
    long N, ob;
    uint32_t crc;
} got_ctx;

static int32_t got_fn(void *vctx, long i, long j) {
    got_ctx *x = (got_ctx *)vctx;
    uint32_t g = 0;
    memcpy(&g, x->C + (i * x->N + j) * x->ob, x->ob);
    x->crc = x->ob == 2 ? gpref_crc32_u16le(x->crc, (uint16_t)g) : gpref_crc32_u32le(x->crc, g);
    return (int32_t)g;
}

int main(int argc, char **argv) {
    long M = 4096, N = 512, K = 2560;
    if (argc > 3) {
        M = atol(argv[1]);
        N = atol(argv[2]);
        K = atol(argv[3]);
    }
    for (int dt = GPREF_BF16; dt <= GPREF_FP32; dt++) {
        const long ib = gpref_in_bytes(dt), ob = gpref_out_bytes(dt);
        void *A = malloc(M * K * ib), *B = malloc(N * K * ib), *C = malloc(M * N * ob);
        gpref_init(dt, A, B, M, N, K);
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        if (dt == GPREF_BF16)
            gemm_cpu_bf16(A, B, C, (int)M, (int)N, (int)K);
        else if (dt == GPREF_FP16)
            gemm_cpu_fp16(A, B, C, (int)M, (int)N, (int)K);
        else if (dt == GPREF_BF32)
            gemm_cpu_bf32(A, B, C, (int)M, (int)N, (int)K);
        else
            gemm_cpu_fp32(A, B, C, (int)M, (int)N, (int)K);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        const double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
        got_ctx gx = {(const unsigned char *)C, N, ob, 0xFFFFFFFFu};
        const gpref_res_t r = gpref_check(dt, A, B, M, N, K, got_fn, &gx);
        printf("PERF SUMMARY gemm_cpu_%s %.3f ms %.3f GFLOPS\n", gpref_dtype(dt), ms, 2.0 * M * N * K / (ms * 1e6));
        printf("GOLDEN %s shape=%ldx%ldx%ld dtype=%s checked=%ld bad=%ld in_crc=%08x ref_crc=%08x out_crc=%08x\n",
               r.pass ? "PASS" : "FAIL", M, N, K, gpref_dtype(dt), r.checked, r.bad,
               (unsigned)gpref_in_crc(dt, A, B, M, N, K), (unsigned)r.ref_crc, (unsigned)(gx.crc ^ 0xFFFFFFFFu));
        free(A);
        free(B);
        free(C);
    }
    return 0;
}
