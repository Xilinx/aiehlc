// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// Floating point GEMMs in CUDA, the inputs of cuda2aie's float translations (measured on a Quadro P2000,
// Pascal sm_61):
//   C[M x N] = A[M x K] . B[N x K]^T, fp32 accumulation, in four dtypes (gplan_ref.h names):
//     bf16  bf16 in, bf16 out (round to nearest even)      fp16  fp16 in, fp16 out
//     bf32  bf16 in, fp32 out                              fp32  fp32 in, fp32 out
// Three kernels per dtype:
//   v0  one thread per output (the scalar loop cuda2aie keeps at --level scalar); the conversions are CUDA's
//       own intrinsics (__bfloat162float, __float2half, ...), which cuda2aie maps to AIE casts
//   sg  the SGEMM a Pascal GPU wants: 128 x 128 block, 8 x 8 outputs per thread, K in chunks of 8 staged
//       k-major through double-buffered shared memory (16-bit inputs widened to fp32 on the way in: Pascal
//       has no fast 16-bit arithmetic), fp32 FMA on the CUDA cores
//   wm  tensor cores through nvcuda::wmma (m16n16k16, fp32 accumulate): 64 x 64 block, 4 warps of 32 x 32,
//       K chunks of 32 through shared memory. Needs sm_70 (fp16) / sm_80 (bf16): skipped on the P2000, run by
//       cuda2aie's emulation
// Same data, sampling and crc32 as every gemm_plan / hip2aie / cuda2aie run (gplan_ref.h).
//
//   nvcc -O3 -arch=sm_61 gemm_cuda_fp.cu -o gemm_cuda_fp && ./gemm_cuda_fp [M N K]
#include <cuda_bf16.h>
#include <cuda_fp16.h>
#include <cuda_runtime.h>
#include <mma.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../../tileprogram/ccode/gemm_plan/gplan_ref.h"

#define CUDA_CHECK(x)                                                                                                  \
    do {                                                                                                               \
        cudaError_t e_ = (x);                                                                                          \
        if (e_ != cudaSuccess) {                                                                                       \
            printf("CUDA error %s at %s:%d\n", cudaGetErrorString(e_), __FILE__, __LINE__);                            \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

// ---------------------------------------------------------------------------------------------------------
// v0: one thread per output
// ---------------------------------------------------------------------------------------------------------
__global__ void gemm_v0_bf16(const __nv_bfloat16 *A, const __nv_bfloat16 *B, __nv_bfloat16 *C, int M, int N, int K) {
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

__global__ void gemm_v0_bf32(const __nv_bfloat16 *A, const __nv_bfloat16 *B, float *C, int M, int N, int K) {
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
// sg: 128 x 128 block, 256 threads as 16 x 16; thread (tx, ty) owns rows {ty * 4 + p, 64 + ty * 4 + p} and
// columns {tx * 4 + q, 64 + tx * 4 + q} (two halves: a warp's 128-bit shared reads are conflict-free).
// K chunk SG_BK = 8: thread t brings 4 consecutive k of row t / 2 of A and of B (one 16- or 8-byte load),
// widened to fp32 and stored k-major (As[k][row], rows padded by 4) so the compute reads 8 rows of one k with
// two float4 loads, then 64 FMAs. Double-buffered: the next chunk's loads are in flight during the FMAs.
// ---------------------------------------------------------------------------------------------------------
#define SG_BM 128
#define SG_BK 8
#define SG_LD (SG_BM + 4)

__device__ __forceinline__ void load4(const float *p, float (&v)[4]) {
    const float4 x = *(const float4 *)p;
    v[0] = x.x;
    v[1] = x.y;
    v[2] = x.z;
    v[3] = x.w;
}
__device__ __forceinline__ void load4(const __half *p, float (&v)[4]) {
    const uint2 x = *(const uint2 *)p;
    __half h[4];
    memcpy(h, &x, 8);
    for (int q = 0; q < 4; q++)
        v[q] = __half2float(h[q]);
}
__device__ __forceinline__ void load4(const __nv_bfloat16 *p, float (&v)[4]) {
    const uint2 x = *(const uint2 *)p;
    __nv_bfloat16 h[4];
    memcpy(h, &x, 8);
    for (int q = 0; q < 4; q++)
        v[q] = __bfloat162float(h[q]);
}
__device__ __forceinline__ void put(__nv_bfloat16 *p, float v) { *p = __float2bfloat16(v); }
__device__ __forceinline__ void put(__half *p, float v) { *p = __float2half(v); }
__device__ __forceinline__ void put(float *p, float v) { *p = v; }

template <class T, class TO>
__global__ void __launch_bounds__(256) gemm_sg(const T *A, const T *B, TO *C, int M, int N, int K) {
    __shared__ __align__(16) float As[2][SG_BK][SG_LD];
    __shared__ __align__(16) float Bs[2][SG_BK][SG_LD];
    const int t = threadIdx.x, tx = t % 16, ty = t / 16, lr = t / 2, lk = 4 * (t % 2);
    const int i0 = blockIdx.y * SG_BM, j0 = blockIdx.x * SG_BM;
    float acc[8][8];
#pragma unroll
    for (int p = 0; p < 8; p++)
#pragma unroll
        for (int q = 0; q < 8; q++)
            acc[p][q] = 0.0f;
    float ra[4], rb[4];
    auto fetch = [&](int k0) {
        load4(A + (size_t)(i0 + lr) * K + k0 + lk, ra);
        load4(B + (size_t)(j0 + lr) * K + k0 + lk, rb);
    };
    auto stash = [&](int buf) {
#pragma unroll
        for (int q = 0; q < 4; q++) {
            As[buf][lk + q][lr] = ra[q];
            Bs[buf][lk + q][lr] = rb[q];
        }
    };
    const int nk = K / SG_BK;
    fetch(0);
    stash(0);
    __syncthreads();
    for (int kc = 0; kc < nk; kc++) {
        const int cur = kc % 2;
        if (kc + 1 < nk)
            fetch((kc + 1) * SG_BK);
#pragma unroll
        for (int k = 0; k < SG_BK; k++) {
            float a[8], b[8];
            const float4 a0 = *(const float4 *)&As[cur][k][ty * 4], a1 = *(const float4 *)&As[cur][k][64 + ty * 4];
            const float4 b0 = *(const float4 *)&Bs[cur][k][tx * 4], b1 = *(const float4 *)&Bs[cur][k][64 + tx * 4];
            a[0] = a0.x, a[1] = a0.y, a[2] = a0.z, a[3] = a0.w, a[4] = a1.x, a[5] = a1.y, a[6] = a1.z, a[7] = a1.w;
            b[0] = b0.x, b[1] = b0.y, b[2] = b0.z, b[3] = b0.w, b[4] = b1.x, b[5] = b1.y, b[6] = b1.z, b[7] = b1.w;
#pragma unroll
            for (int p = 0; p < 8; p++)
#pragma unroll
                for (int q = 0; q < 8; q++)
                    acc[p][q] += a[p] * b[q];
        }
        if (kc + 1 < nk)
            stash(cur ^ 1);
        __syncthreads();
    }
#pragma unroll
    for (int p = 0; p < 8; p++) {
        const int row = i0 + (p < 4 ? ty * 4 + p : 64 + ty * 4 + p - 4);
#pragma unroll
        for (int q = 0; q < 8; q++)
            put(C + (size_t)row * N + j0 + (q < 4 ? tx * 4 + q : 64 + tx * 4 + q - 4), acc[p][q]);
    }
}

// ---------------------------------------------------------------------------------------------------------
// wm: tensor cores (sm_70+ fp16, sm_80+ bf16). 64 x 64 block, 4 warps in 2 x 2, each 32 x 32 = 2 x 2 wmma
// tiles of 16 x 16; K in chunks of 32 through shared memory (rows padded by 8 elements). B is stored N x K,
// so the instruction's B (K x N) is B^T: a col_major matrix_b fragment reads Bs rows directly.
// ---------------------------------------------------------------------------------------------------------
#define WM_BK 32
#define WM_LD (WM_BK + 8)

template <class T, class TO>
__global__ void __launch_bounds__(128) gemm_wm(const T *A, const T *B, TO *C, int M, int N, int K) {
#if !defined(__CUDA_ARCH__) || __CUDA_ARCH__ >= 800
    using namespace nvcuda;
    __shared__ __align__(32) T As[64 * WM_LD];
    __shared__ __align__(32) T Bs[64 * WM_LD];
    __shared__ __align__(32) float Cs[4][16 * 16];
    const int t = threadIdx.x, w = t / 32, lane = t % 32, wm_ = w / 2, wn = w % 2;
    const int i0 = blockIdx.y * 64, j0 = blockIdx.x * 64;
    wmma::fragment<wmma::accumulator, 16, 16, 16, float> acc[2][2];
    for (int p = 0; p < 2; p++)
        for (int q = 0; q < 2; q++)
            wmma::fill_fragment(acc[p][q], 0.0f);
    for (int k0 = 0; k0 < K; k0 += WM_BK) {
        for (int e = t; e < 64 * WM_BK; e += 128) {
            const int r = e / WM_BK, c = e % WM_BK;
            As[r * WM_LD + c] = A[(size_t)(i0 + r) * K + k0 + c];
            Bs[r * WM_LD + c] = B[(size_t)(j0 + r) * K + k0 + c];
        }
        __syncthreads();
        for (int kk = 0; kk < WM_BK; kk += 16) {
            wmma::fragment<wmma::matrix_a, 16, 16, 16, T, wmma::row_major> fa[2];
            wmma::fragment<wmma::matrix_b, 16, 16, 16, T, wmma::col_major> fb[2];
            for (int p = 0; p < 2; p++)
                wmma::load_matrix_sync(fa[p], As + (wm_ * 32 + 16 * p) * WM_LD + kk, WM_LD);
            for (int q = 0; q < 2; q++)
                wmma::load_matrix_sync(fb[q], Bs + (wn * 32 + 16 * q) * WM_LD + kk, WM_LD);
            for (int p = 0; p < 2; p++)
                for (int q = 0; q < 2; q++)
                    wmma::mma_sync(acc[p][q], fa[p], fb[q], acc[p][q]);
        }
        __syncthreads();
    }
    // fp32 tiles out through shared memory, converted to C's type (round to nearest even)
    for (int p = 0; p < 2; p++)
        for (int q = 0; q < 2; q++) {
            wmma::store_matrix_sync(Cs[w], acc[p][q], 16, wmma::mem_row_major);
            __syncwarp();
            for (int e = lane; e < 256; e += 32) {
                const int r = i0 + wm_ * 32 + 16 * p + e / 16, c = j0 + wn * 32 + 16 * q + e % 16;
                put(C + (size_t)r * N + c, Cs[w][e]);
            }
            __syncwarp();
        }
#endif
}

// ---------------------------------------------------------------------------------------------------------
// host
// ---------------------------------------------------------------------------------------------------------
struct Variant {
    const char *name;
    int dtype; // gplan_ref.h GPREF_*
    int kind;  // 0 = v0, 1 = sg, 2 = wm
    int arch;  // minimum sm (major * 10 + minor)
};
static const Variant VARIANTS[] = {
    {"bf16_v0", GPREF_BF16, 0, 0},  {"bf16_sg", GPREF_BF16, 1, 0}, {"bf16_wm", GPREF_BF16, 2, 80},
    {"fp16_v0", GPREF_FP16, 0, 0},  {"fp16_sg", GPREF_FP16, 1, 0}, {"fp16_wm", GPREF_FP16, 2, 70},
    {"bf32_v0", GPREF_BF32, 0, 0},  {"bf32_sg", GPREF_BF32, 1, 0}, {"bf32_wm", GPREF_BF32, 2, 80},
    {"fp32_v0", GPREF_FP32, 0, 0},  {"fp32_sg", GPREF_FP32, 1, 0},
};

// One launch of variant `which`; the arguments are plain variables (cuda2aie binds them by name).
static void launch(int which, void *Ab, void *Bb, void *Cb, int M, int N, int K) {
    __nv_bfloat16 *Abf = (__nv_bfloat16 *)Ab, *Bbf = (__nv_bfloat16 *)Bb, *Cbf = (__nv_bfloat16 *)Cb;
    __half *Ah = (__half *)Ab, *Bh = (__half *)Bb, *Ch = (__half *)Cb;
    float *Af = (float *)Ab, *Bf = (float *)Bb, *Cf = (float *)Cb;
    switch (which) {
    case 0:
        gemm_v0_bf16<<<dim3(N / 16, M / 16), dim3(16, 16)>>>(Abf, Bbf, Cbf, M, N, K);
        break;
    case 1:
        gemm_sg<__nv_bfloat16, __nv_bfloat16><<<dim3(N / 128, M / 128), dim3(256)>>>(Abf, Bbf, Cbf, M, N, K);
        break;
    case 2:
        gemm_wm<__nv_bfloat16, __nv_bfloat16><<<dim3(N / 64, M / 64), dim3(128)>>>(Abf, Bbf, Cbf, M, N, K);
        break;
    case 3:
        gemm_v0_fp16<<<dim3(N / 16, M / 16), dim3(16, 16)>>>(Ah, Bh, Ch, M, N, K);
        break;
    case 4:
        gemm_sg<__half, __half><<<dim3(N / 128, M / 128), dim3(256)>>>(Ah, Bh, Ch, M, N, K);
        break;
    case 5:
        gemm_wm<__half, __half><<<dim3(N / 64, M / 64), dim3(128)>>>(Ah, Bh, Ch, M, N, K);
        break;
    case 6:
        gemm_v0_bf32<<<dim3(N / 16, M / 16), dim3(16, 16)>>>(Abf, Bbf, Cf, M, N, K);
        break;
    case 7:
        gemm_sg<__nv_bfloat16, float><<<dim3(N / 128, M / 128), dim3(256)>>>(Abf, Bbf, Cf, M, N, K);
        break;
    case 8:
        gemm_wm<__nv_bfloat16, float><<<dim3(N / 64, M / 64), dim3(128)>>>(Abf, Bbf, Cf, M, N, K);
        break;
    case 9:
        gemm_v0_fp32<<<dim3(N / 16, M / 16), dim3(16, 16)>>>(Af, Bf, Cf, M, N, K);
        break;
    case 10:
        gemm_sg<float, float><<<dim3(N / 128, M / 128), dim3(256)>>>(Af, Bf, Cf, M, N, K);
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
    const char *only = argc == 2 ? argv[1] : (argc > 4 ? argv[4] : nullptr);
    cudaDeviceProp prop;
    CUDA_CHECK(cudaGetDeviceProperties(&prop, 0));
    int clk_khz = 0;
    CUDA_CHECK(cudaDeviceGetAttribute(&clk_khz, cudaDevAttrClockRate, 0));
    // fp32 FMA peak: 128 lanes / clock / SM on sm_61 (2 FLOP each). Pascal's 16-bit arithmetic is 1/64 rate,
    // so the CUDA-core kernels of every dtype compute in fp32 and are measured against this peak.
    const double peak = prop.multiProcessorCount * 128.0 * 2 * clk_khz * 1e3;
    const int sm = prop.major * 10 + prop.minor;
    printf("=== CUDA float GEMMs on %s (sm_%d): %d SMs @ %.0f MHz, fp32 FMA peak %.2f TFLOPS ===\n", prop.name, sm,
           prop.multiProcessorCount, clk_khz / 1e3, peak / 1e12);
    for (int which = 0; which < (int)(sizeof(VARIANTS) / sizeof(VARIANTS[0])); which++) {
        const Variant &V = VARIANTS[which];
        if (only && strcmp(only, V.name) != 0)
            continue;
        if (sm < V.arch) {
            printf("%s skipped: needs sm_%d (this GPU is sm_%d)\n", V.name, V.arch, sm);
            continue;
        }
        const long ib = gpref_in_bytes(V.dtype), ob = gpref_out_bytes(V.dtype);
        std::vector<unsigned char> A(M * K * ib), B(N * K * ib), C(M * N * ob);
        gpref_init(V.dtype, A.data(), B.data(), M, N, K);
        void *dA, *dB, *dC;
        CUDA_CHECK(cudaMalloc(&dA, A.size()));
        CUDA_CHECK(cudaMalloc(&dB, B.size()));
        CUDA_CHECK(cudaMalloc(&dC, C.size()));
        CUDA_CHECK(cudaMemcpy(dA, A.data(), A.size(), cudaMemcpyHostToDevice));
        CUDA_CHECK(cudaMemcpy(dB, B.data(), B.size(), cudaMemcpyHostToDevice));
        for (int w = 0; w < 3; w++)
            launch(which, dA, dB, dC, (int)M, (int)N, (int)K);
        CUDA_CHECK(cudaGetLastError());
        CUDA_CHECK(cudaDeviceSynchronize());
        cudaEvent_t e0, e1;
        CUDA_CHECK(cudaEventCreate(&e0));
        CUDA_CHECK(cudaEventCreate(&e1));
        const int iters = V.kind ? 20 : 3;
        std::vector<float> ms(iters);
        for (int it = 0; it < iters; it++) {
            CUDA_CHECK(cudaEventRecord(e0));
            launch(which, dA, dB, dC, (int)M, (int)N, (int)K);
            CUDA_CHECK(cudaEventRecord(e1));
            CUDA_CHECK(cudaEventSynchronize(e1));
            CUDA_CHECK(cudaEventElapsedTime(&ms[it], e0, e1));
        }
        std::sort(ms.begin(), ms.end());
        const double med = ms[iters / 2], flops = 2.0 * M * N * K;
        CUDA_CHECK(cudaMemcpy(C.data(), dC, C.size(), cudaMemcpyDeviceToHost));
        GotCtx g = {C.data(), N, ob, 0xFFFFFFFFu};
        const gpref_res_t r = gpref_check(V.dtype, A.data(), B.data(), M, N, K, got_fn, &g);
        printf("PERF SUMMARY %s %.3f ms median %.3f TFLOPS (%.2f %% of the fp32 FMA peak)\n", V.name, med,
               flops / (med * 1e-3) / 1e12, 100.0 * flops / (med * 1e-3) / peak);
        printf("GOLDEN %s %s shape=%ldx%ldx%ld dtype=%s checked=%ld bad=%ld in_crc=%08x ref_crc=%08x out_crc=%08x\n",
               r.pass ? "PASS" : "FAIL", V.name, M, N, K, gpref_dtype(V.dtype), r.checked, r.bad,
               (unsigned)gpref_in_crc(V.dtype, A.data(), B.data(), M, N, K), (unsigned)r.ref_crc,
               (unsigned)(g.crc ^ 0xFFFFFFFFu));
        CUDA_CHECK(cudaEventDestroy(e0));
        CUDA_CHECK(cudaEventDestroy(e1));
        CUDA_CHECK(cudaFree(dA));
        CUDA_CHECK(cudaFree(dB));
        CUDA_CHECK(cudaFree(dC));
    }
    return 0;
}
