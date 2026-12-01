// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// Floating point GEMMs on the MI210 (gfx90a), the inputs of hip2aie's float translations:
//   C[M x N] = A[M x K] . B[N x K]^T, fp32 accumulation, in four dtypes (gplan_ref.h names):
//     bf16  bf16 in, bf16 out (round to nearest even)      fp16  fp16 in, fp16 out
//     bf32  bf16 in, fp32 out                              fp32  fp32 in, fp32 out
// Two kernels per dtype:
//   v0  one thread per output (the scalar loop hip2aie keeps at --level scalar); the conversions are HIP's
//       own intrinsics (__bfloat162float, __float2half, ...), which hip2aie maps to AIE casts
//   mf  64 x 64 block, 4 waves of 32 x 32, K in 32-element chunks staged through LDS (rows padded by 8
//       elements), the fp32-accumulating matrix cores: v_mfma_f32_32x32x8bf16_1k / _32x32x8f16 / _32x32x2f32
// Same data, sampling and crc32 as every gemm_plan / hip2aie run (gplan_ref.h), so GOLDEN lines compare
// across the MI210, the CPU and the AIE.
//
//   hipcc -O3 --offload-arch=gfx90a gemm_hip_fp.cpp -o gemm_hip_fp && ./gemm_hip_fp [M N K]
#include <hip/hip_bf16.h>
#include <hip/hip_fp16.h>
#include <hip/hip_runtime.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../../tileprogram/ccode/gemm_plan/gplan_ref.h"

#define HIP_CHECK(x)                                                                                                   \
    do {                                                                                                               \
        hipError_t e_ = (x);                                                                                           \
        if (e_ != hipSuccess) {                                                                                        \
            printf("HIP error %s at %s:%d\n", hipGetErrorString(e_), __FILE__, __LINE__);                              \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

typedef short s16x4 __attribute__((ext_vector_type(4)));
typedef _Float16 f16x4 __attribute__((ext_vector_type(4)));
typedef float f32x16 __attribute__((ext_vector_type(16)));

// ---------------------------------------------------------------------------------------------------------
// v0: one thread per output
// ---------------------------------------------------------------------------------------------------------
__global__ void gemm_v0_bf16(const __hip_bfloat16 *A, const __hip_bfloat16 *B, __hip_bfloat16 *C, int M, int N, int K) {
    const int j = blockIdx.x * blockDim.x + threadIdx.x;
    const int i = blockIdx.y * blockDim.y + threadIdx.y;
    if (i >= M || j >= N)
        return;
    float acc = 0.0f;
    for (int k = 0; k < K; k++)
        acc += __bfloat162float(A[(size_t)i * K + k]) * __bfloat162float(B[(size_t)j * K + k]);
    C[(size_t)i * N + j] = __float2bfloat16(acc);
}

__global__ void gemm_v0_fp16(const __half *A, const __half *B, __half *C, int M, int N, int K) {
    const int j = blockIdx.x * blockDim.x + threadIdx.x;
    const int i = blockIdx.y * blockDim.y + threadIdx.y;
    if (i >= M || j >= N)
        return;
    float acc = 0.0f;
    for (int k = 0; k < K; k++)
        acc += __half2float(A[(size_t)i * K + k]) * __half2float(B[(size_t)j * K + k]);
    C[(size_t)i * N + j] = __float2half(acc);
}

__global__ void gemm_v0_bf32(const __hip_bfloat16 *A, const __hip_bfloat16 *B, float *C, int M, int N, int K) {
    const int j = blockIdx.x * blockDim.x + threadIdx.x;
    const int i = blockIdx.y * blockDim.y + threadIdx.y;
    if (i >= M || j >= N)
        return;
    float acc = 0.0f;
    for (int k = 0; k < K; k++)
        acc += __bfloat162float(A[(size_t)i * K + k]) * __bfloat162float(B[(size_t)j * K + k]);
    C[(size_t)i * N + j] = acc;
}

__global__ void gemm_v0_fp32(const float *A, const float *B, float *C, int M, int N, int K) {
    const int j = blockIdx.x * blockDim.x + threadIdx.x;
    const int i = blockIdx.y * blockDim.y + threadIdx.y;
    if (i >= M || j >= N)
        return;
    float acc = 0.0f;
    for (int k = 0; k < K; k++)
        acc += A[(size_t)i * K + k] * B[(size_t)j * K + k];
    C[(size_t)i * N + j] = acc;
}

// ---------------------------------------------------------------------------------------------------------
// mf: matrix cores. One wave computes 32 x 32 of C. MFMA operands (lane l, checked on an MI210):
//   32x32x8 (bf16 / f16): A[l % 32][4 (l / 32) + j], B[4 (l / 32) + j][l % 32], j = 0 .. 3
//   32x32x2 (f32):        A[l % 32][l / 32],         B[l / 32][l % 32]
// B is stored N x K, so B[k][n] of the instruction is Bs[n][k] in LDS: both operands read a row of LDS.
// D lane l register v = row 8 (v / 4) + 4 (l / 32) + v % 4, column l % 32.
// ---------------------------------------------------------------------------------------------------------
#define FP_BK 32
#define FP_LD (FP_BK + 8)

__device__ __forceinline__ void mf_chunk(const __hip_bfloat16 *wa, const __hip_bfloat16 *wb, int lane, f32x16 &acc) {
    const short *a = reinterpret_cast<const short *>(wa) + (lane % 32) * FP_LD + 4 * (lane / 32);
    const short *b = reinterpret_cast<const short *>(wb) + (lane % 32) * FP_LD + 4 * (lane / 32);
    for (int s = 0; s < FP_BK; s += 8) {
        s16x4 va, vb;
        for (int j = 0; j < 4; j++) {
            va[j] = a[s + j];
            vb[j] = b[s + j];
        }
        acc = __builtin_amdgcn_mfma_f32_32x32x8bf16_1k(va, vb, acc, 0, 0, 0);
    }
}
__device__ __forceinline__ void mf_chunk(const __half *wa, const __half *wb, int lane, f32x16 &acc) {
    const _Float16 *a = reinterpret_cast<const _Float16 *>(wa) + (lane % 32) * FP_LD + 4 * (lane / 32);
    const _Float16 *b = reinterpret_cast<const _Float16 *>(wb) + (lane % 32) * FP_LD + 4 * (lane / 32);
    for (int s = 0; s < FP_BK; s += 8) {
        f16x4 va, vb;
        for (int j = 0; j < 4; j++) {
            va[j] = a[s + j];
            vb[j] = b[s + j];
        }
        acc = __builtin_amdgcn_mfma_f32_32x32x8f16(va, vb, acc, 0, 0, 0);
    }
}
__device__ __forceinline__ void mf_chunk(const float *wa, const float *wb, int lane, f32x16 &acc) {
    const float *a = wa + (lane % 32) * FP_LD + lane / 32, *b = wb + (lane % 32) * FP_LD + lane / 32;
    for (int s = 0; s < FP_BK; s += 2)
        acc = __builtin_amdgcn_mfma_f32_32x32x2f32(a[s], b[s], acc, 0, 0, 0);
}
__device__ __forceinline__ void put(__hip_bfloat16 *p, float v) { *p = __float2bfloat16(v); }
__device__ __forceinline__ void put(__half *p, float v) { *p = __float2half(v); }
__device__ __forceinline__ void put(float *p, float v) { *p = v; }

template <class T, class TO>
__global__ void __launch_bounds__(256) gemm_fp_mf(const T *A, const T *B, TO *C, int M, int N, int K) {
    __shared__ T As[64 * FP_LD];
    __shared__ T Bs[64 * FP_LD];
    const int t = threadIdx.x, lane = t % 64, w = t / 64, wm = w / 2, wn = w % 2;
    const int i0 = blockIdx.y * 64, j0 = blockIdx.x * 64;
    f32x16 acc;
    for (int v = 0; v < 16; v++)
        acc[v] = 0.0f;
    for (int k0 = 0; k0 < K; k0 += FP_BK) {
        for (int e = t; e < 64 * FP_BK; e += 256) {
            const int r = e / FP_BK, c = e % FP_BK;
            As[r * FP_LD + c] = A[(size_t)(i0 + r) * K + k0 + c];
            Bs[r * FP_LD + c] = B[(size_t)(j0 + r) * K + k0 + c];
        }
        __syncthreads();
        mf_chunk(As + wm * 32 * FP_LD, Bs + wn * 32 * FP_LD, lane, acc);
        __syncthreads();
    }
    for (int v = 0; v < 16; v++) {
        const int row = i0 + wm * 32 + 8 * (v / 4) + 4 * (lane / 32) + v % 4, col = j0 + wn * 32 + lane % 32;
        put(C + (size_t)row * N + col, acc[v]);
    }
}

// ---------------------------------------------------------------------------------------------------------
// host
// ---------------------------------------------------------------------------------------------------------
struct Variant {
    const char *name;
    int dtype; // gplan_ref.h GPREF_*
    int mf;    // 0 = v0, 1 = matrix cores
};
static const Variant VARIANTS[] = {
    {"bf16_v0", GPREF_BF16, 0}, {"bf16_mf", GPREF_BF16, 1}, {"fp16_v0", GPREF_FP16, 0}, {"fp16_mf", GPREF_FP16, 1},
    {"bf32_v0", GPREF_BF32, 0}, {"bf32_mf", GPREF_BF32, 1}, {"fp32_v0", GPREF_FP32, 0}, {"fp32_mf", GPREF_FP32, 1},
};

// One launch of variant `which`; the arguments are plain variables (hip2aie binds them by name).
static void launch(int which, void *Ab, void *Bb, void *Cb, int M, int N, int K) {
    __hip_bfloat16 *Abf = (__hip_bfloat16 *)Ab, *Bbf = (__hip_bfloat16 *)Bb, *Cbf = (__hip_bfloat16 *)Cb;
    __half *Ah = (__half *)Ab, *Bh = (__half *)Bb, *Ch = (__half *)Cb;
    float *Af = (float *)Ab, *Bf = (float *)Bb, *Cf = (float *)Cb;
    switch (which) {
    case 0:
        hipLaunchKernelGGL(gemm_v0_bf16, dim3(N / 16, M / 16), dim3(16, 16), 0, 0, Abf, Bbf, Cbf, M, N, K);
        break;
    case 1:
        hipLaunchKernelGGL((gemm_fp_mf<__hip_bfloat16, __hip_bfloat16>), dim3(N / 64, M / 64), dim3(256), 0, 0, Abf,
                           Bbf, Cbf, M, N, K);
        break;
    case 2:
        hipLaunchKernelGGL(gemm_v0_fp16, dim3(N / 16, M / 16), dim3(16, 16), 0, 0, Ah, Bh, Ch, M, N, K);
        break;
    case 3:
        hipLaunchKernelGGL((gemm_fp_mf<__half, __half>), dim3(N / 64, M / 64), dim3(256), 0, 0, Ah, Bh, Ch, M, N, K);
        break;
    case 4:
        hipLaunchKernelGGL(gemm_v0_bf32, dim3(N / 16, M / 16), dim3(16, 16), 0, 0, Abf, Bbf, Cf, M, N, K);
        break;
    case 5:
        hipLaunchKernelGGL((gemm_fp_mf<__hip_bfloat16, float>), dim3(N / 64, M / 64), dim3(256), 0, 0, Abf, Bbf, Cf, M,
                           N, K);
        break;
    case 6:
        hipLaunchKernelGGL(gemm_v0_fp32, dim3(N / 16, M / 16), dim3(16, 16), 0, 0, Af, Bf, Cf, M, N, K);
        break;
    case 7:
        hipLaunchKernelGGL((gemm_fp_mf<float, float>), dim3(N / 64, M / 64), dim3(256), 0, 0, Af, Bf, Cf, M, N, K);
        break;
    }
}

struct GotCtx {
    const unsigned char *C;
    long N, ob;
    uint32_t crc;
};
static int32_t got_fn(void *v, long i, long j) {
    GotCtx *g = (GotCtx *)v;
    const unsigned char *p = g->C + (i * g->N + j) * g->ob;
    uint32_t x = 0;
    memcpy(&x, p, g->ob);
    g->crc = g->ob == 2 ? gpref_crc32_u16le(g->crc, (uint16_t)x) : gpref_crc32_u32le(g->crc, x);
    return (int32_t)x;
}

int main(int argc, char **argv) {
    const long M = argc > 3 ? atol(argv[1]) : 4096, N = argc > 3 ? atol(argv[2]) : 512,
               K = argc > 3 ? atol(argv[3]) : 2560;
    // MI210 dense matrix-core peaks: bf16 / fp16 181.0 TFLOPS, fp32 45.3 TFLOPS (104 CUs x 1.7 GHz)
    const double peak[] = {0, 181.0e12, 181.0e12, 181.0e12, 45.3e12};
    for (int which = 0; which < 8; which++) {
        const Variant &V = VARIANTS[which];
        const long ib = gpref_in_bytes(V.dtype), ob = gpref_out_bytes(V.dtype);
        std::vector<unsigned char> A(M * K * ib), B(N * K * ib), C(M * N * ob);
        gpref_init(V.dtype, A.data(), B.data(), M, N, K);
        void *dA, *dB, *dC;
        HIP_CHECK(hipMalloc(&dA, A.size()));
        HIP_CHECK(hipMalloc(&dB, B.size()));
        HIP_CHECK(hipMalloc(&dC, C.size()));
        HIP_CHECK(hipMemcpy(dA, A.data(), A.size(), hipMemcpyHostToDevice));
        HIP_CHECK(hipMemcpy(dB, B.data(), B.size(), hipMemcpyHostToDevice));
        for (int w = 0; w < 3; w++)
            launch(which, dA, dB, dC, (int)M, (int)N, (int)K);
        HIP_CHECK(hipDeviceSynchronize());
        hipEvent_t e0, e1;
        HIP_CHECK(hipEventCreate(&e0));
        HIP_CHECK(hipEventCreate(&e1));
        const int iters = V.mf ? 20 : 3;
        std::vector<float> ms(iters);
        for (int it = 0; it < iters; it++) {
            HIP_CHECK(hipEventRecord(e0));
            launch(which, dA, dB, dC, (int)M, (int)N, (int)K);
            HIP_CHECK(hipEventRecord(e1));
            HIP_CHECK(hipEventSynchronize(e1));
            HIP_CHECK(hipEventElapsedTime(&ms[it], e0, e1));
        }
        std::sort(ms.begin(), ms.end());
        const double med = ms[iters / 2], flops = 2.0 * M * N * K;
        HIP_CHECK(hipMemcpy(C.data(), dC, C.size(), hipMemcpyDeviceToHost));
        GotCtx g = {C.data(), N, ob, 0xFFFFFFFFu};
        const gpref_res_t r = gpref_check(V.dtype, A.data(), B.data(), M, N, K, got_fn, &g);
        printf("PERF SUMMARY %s %.3f ms median (%.2f %% of the %s matrix-core peak)\n", V.name, med,
               100.0 * flops / (med * 1e-3) / peak[V.dtype], V.dtype == GPREF_FP32 ? "fp32" : "16-bit");
        printf("GOLDEN %s %s shape=%ldx%ldx%ld dtype=%s checked=%ld bad=%ld in_crc=%08x ref_crc=%08x out_crc=%08x\n",
               r.pass ? "PASS" : "FAIL", V.name, M, N, K, gpref_dtype(V.dtype), r.checked, r.bad,
               (unsigned)gpref_in_crc(V.dtype, A.data(), B.data(), M, N, K), (unsigned)r.ref_crc,
               (unsigned)(g.crc ^ 0xFFFFFFFFu));
        HIP_CHECK(hipFree(dA));
        HIP_CHECK(hipFree(dB));
        HIP_CHECK(hipFree(dC));
    }
    return 0;
}
