// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// int8 GEMM in CUDA on an NVIDIA GPU (written and measured on a Quadro P2000, Pascal sm_61), the same
// operation as the AIE gemm_plan (example/tileprogram/ccode/gemm_plan) and the HIP ladder
// (example/hip2aie/hip/gemm_hip.cpp):
//
//     C[M x N] = (int8) (A[M x K] . B[N x K]^T)      int32 accumulation, low byte out
//
// A and B are row-major with K contiguous ("TN" GEMM); data, sampling, rule and crc32 come from
// gplan_ref.h, so a GOLDEN line here, on the MI210 and on the AIE board describe the same numbers.
//
// Pascal has no tensor cores: its int8 engine is __dp4a (4 int8 products + an int32 add per lane per
// clock, the fp32 FMA rate x 4 MACs). The optimization ladder (tutorial/cuda2aie/README.md):
//   v0  naive: one thread per output, scalar loop over K
//   v1  shared-memory tiling: 32 x 32 output block, K staged through shared memory in 32-wide chunks
//   v2  register blocking 4 x 4 + __dp4a: 64 x 64 block, 256 threads
//   v3  gemm_dp<128, 128, 1>: 8 x 8 outputs per thread, operands as packed int32 columns in shared memory
//       (k4-major), 128-bit shared loads, 64 __dp4a per 4 loads
//   v4  gemm_dp<128, 128, 2>: v3 + double-buffered shared memory (the next chunk is fetched into registers
//       during this chunk's __dp4a, one barrier per chunk)
//   v5  gemm_dp<64, 128, 2>: half the block rows (twice the blocks, for shapes with few of them)
//
// Build / run:   nvcc -O3 -arch=sm_61 gemm_cuda.cu -o gemm_cuda
//                ./gemm_cuda [version|all] [M N K]          (default all, 4096 4096 4096)
#include <cuda_runtime.h>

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
            fprintf(stderr, "CUDA error %s at %s:%d\n", cudaGetErrorString(e_), __FILE__, __LINE__);                   \
            exit(2);                                                                                                   \
        }                                                                                                              \
    } while (0)

// ---------------------------------------------------------------------------------------------------------
// v0: naive -- one thread per C element
// ---------------------------------------------------------------------------------------------------------
__global__ void gemm_v0(const int8_t *A, const int8_t *B, int8_t *C, int M, int N, int K) {
    const int j = blockIdx.x * blockDim.x + threadIdx.x; // column of C (row of B)
    const int i = blockIdx.y * blockDim.y + threadIdx.y; // row of C
    if (i >= M || j >= N)
        return;
    int acc = 0;
    for (int k = 0; k < K; k++)
        acc += (int)A[(size_t)i * K + k] * (int)B[(size_t)j * K + k];
    C[(size_t)i * N + j] = (int8_t)acc;
}

// ---------------------------------------------------------------------------------------------------------
// v1: shared-memory tiling -- a 32 x 32 block of C; A and B tiles of 32 x 32 staged through shared memory
// ---------------------------------------------------------------------------------------------------------
#define V1_T 32
__global__ void gemm_v1(const int8_t *A, const int8_t *B, int8_t *C, int M, int N, int K) {
    __shared__ int8_t As[V1_T][V1_T + 4];
    __shared__ int8_t Bs[V1_T][V1_T + 4];
    const int tx = threadIdx.x, ty = threadIdx.y; // 32 x 8 threads, 4 rows each
    const int i0 = blockIdx.y * V1_T, j0 = blockIdx.x * V1_T;
    int acc[4] = {0, 0, 0, 0};
    for (int k0 = 0; k0 < K; k0 += V1_T) {
        for (int r = ty; r < V1_T; r += 8) {
            As[r][tx] = A[(size_t)(i0 + r) * K + k0 + tx];
            Bs[r][tx] = B[(size_t)(j0 + r) * K + k0 + tx];
        }
        __syncthreads();
        for (int k = 0; k < V1_T; k++)
            for (int q = 0; q < 4; q++)
                acc[q] += (int)As[ty + 8 * q][k] * (int)Bs[tx][k];
        __syncthreads();
    }
    for (int q = 0; q < 4; q++)
        C[(size_t)(i0 + ty + 8 * q) * N + j0 + tx] = (int8_t)acc[q];
}

// ---------------------------------------------------------------------------------------------------------
// v2: register blocking + __dp4a -- 64 x 64 block, 256 threads, each 4 x 4 outputs; K chunk 32 bytes;
// __dp4a multiplies 4 int8 pairs and adds them to an int32 in one instruction
// ---------------------------------------------------------------------------------------------------------
#define V2_T 64
#define V2_KC 32
__global__ void gemm_v2(const int8_t *A, const int8_t *B, int8_t *C, int M, int N, int K) {
    __shared__ int As[V2_T][V2_KC / 4 + 1]; // 4 int8 packed per int, +1 against bank conflicts
    __shared__ int Bs[V2_T][V2_KC / 4 + 1];
    const int t = threadIdx.x, tx = t % 16, ty = t / 16;
    const int i0 = blockIdx.y * V2_T, j0 = blockIdx.x * V2_T;
    int acc[4][4] = {};
    for (int k0 = 0; k0 < K; k0 += V2_KC) {
        // 64 rows x 8 ints of A and of B: 512 ints each, 2 per thread
        for (int e = t; e < V2_T * V2_KC / 4; e += 256) {
            const int r = e / (V2_KC / 4), c = e % (V2_KC / 4);
            As[r][c] = *(const int *)(A + (size_t)(i0 + r) * K + k0 + 4 * c);
            Bs[r][c] = *(const int *)(B + (size_t)(j0 + r) * K + k0 + 4 * c);
        }
        __syncthreads();
        for (int c = 0; c < V2_KC / 4; c++) {
            int a[4], b[4];
            for (int q = 0; q < 4; q++) {
                a[q] = As[ty + 16 * q][c];
                b[q] = Bs[tx + 16 * q][c];
            }
            for (int p = 0; p < 4; p++)
                for (int q = 0; q < 4; q++)
                    acc[p][q] = __dp4a(a[p], b[q], acc[p][q]);
        }
        __syncthreads();
    }
    for (int p = 0; p < 4; p++)
        for (int q = 0; q < 4; q++)
            C[(size_t)(i0 + ty + 16 * p) * N + j0 + tx + 16 * q] = (int8_t)acc[p][q];
}

// ---------------------------------------------------------------------------------------------------------
// v3 .. v5: one templated __dp4a kernel. Block BM x 128, 256 threads as 16 x 16; thread (tx, ty) owns rows
// {ty * TM / 2 + p, BM / 2 + ty * TM / 2 + p} and columns {tx * 4 + q, 64 + tx * 4 + q} (TM = BM / 16, two
// halves so a warp's 128-bit shared reads are conflict-free). K in chunks of DP_KC = 32 bytes = 8 packed
// int32 per row.
// Shared layout is k4-major: As[k4][row] holds the 4 bytes A[row][4 k4 .. 4 k4 + 3] as one int32, so a
// thread reads its TM rows' operand for one k4 with TM / 4 int4 loads and its 8 columns' with 2 -- then
// does TM x 8 __dp4a. Rows are padded by 4 int32 (the transposing stores of the two row halves of a warp
// land in different banks; 528-byte rows keep 16-byte alignment).
//   STAGES = 1: load chunk, barrier, __dp4a, barrier (v3)
//   STAGES = 2: two buffers; the next chunk's global loads are issued before this chunk's __dp4a and stored
//               to the other buffer after them -- one barrier per chunk (v4, v5)
// ---------------------------------------------------------------------------------------------------------
#define DP_KC 32
#define DP_BN 128
#define DP_PAD 4

template <int BM, int STAGES>
__global__ void __launch_bounds__(256) gemm_dp(const int8_t *A, const int8_t *B, int8_t *C, int M, int N, int K) {
    constexpr int TM = BM / 16, K4 = DP_KC / 4;
    constexpr int AROW = BM + DP_PAD, BROW = DP_BN + DP_PAD;
    __shared__ __align__(16) int As[STAGES][K4][AROW];
    __shared__ __align__(16) int Bs[STAGES][K4][BROW];
    const int t = threadIdx.x, tx = t % 16, ty = t / 16;
    const int i0 = blockIdx.y * BM, j0 = blockIdx.x * DP_BN;
    // global -> shared: A chunk = BM rows x 32 B = BM * 2 int4; thread t moves row t / 2 (x BM / 128), half t % 2
    const int lr = t / 2, lh = t % 2;
    int acc[TM][8];
#pragma unroll
    for (int p = 0; p < TM; p++)
#pragma unroll
        for (int q = 0; q < 8; q++)
            acc[p][q] = 0;
    int4 ra[BM / 128 > 0 ? BM / 128 : 1], rb;
    auto fetch = [&](int k0) {
#pragma unroll
        for (int s = 0; s < BM / 128; s++)
            ra[s] = *(const int4 *)(A + (size_t)(i0 + lr + 128 * s) * K + k0 + 16 * lh);
        if (BM == 64) {
            if (t < 128)
                ra[0] = *(const int4 *)(A + (size_t)(i0 + lr) * K + k0 + 16 * lh);
        }
        rb = *(const int4 *)(B + (size_t)(j0 + lr) * K + k0 + 16 * lh);
    };
    auto stash = [&](int buf) {
#pragma unroll
        for (int s = 0; s < BM / 128; s++) {
            As[buf][4 * lh + 0][lr + 128 * s] = ra[s].x;
            As[buf][4 * lh + 1][lr + 128 * s] = ra[s].y;
            As[buf][4 * lh + 2][lr + 128 * s] = ra[s].z;
            As[buf][4 * lh + 3][lr + 128 * s] = ra[s].w;
        }
        if (BM == 64 && t < 128) {
            As[buf][4 * lh + 0][lr] = ra[0].x;
            As[buf][4 * lh + 1][lr] = ra[0].y;
            As[buf][4 * lh + 2][lr] = ra[0].z;
            As[buf][4 * lh + 3][lr] = ra[0].w;
        }
        Bs[buf][4 * lh + 0][lr] = rb.x;
        Bs[buf][4 * lh + 1][lr] = rb.y;
        Bs[buf][4 * lh + 2][lr] = rb.z;
        Bs[buf][4 * lh + 3][lr] = rb.w;
    };
    auto compute = [&](int buf) {
#pragma unroll
        for (int k4 = 0; k4 < K4; k4++) {
            int a[TM], b[8];
#pragma unroll
            for (int h = 0; h < 2; h++) {
                const int *ap = &As[buf][k4][h * BM / 2 + ty * TM / 2];
                if (TM == 8) { // 4 rows per half: one 128-bit load
                    const int4 x = *(const int4 *)ap;
                    a[h * TM / 2 + 0] = x.x;
                    a[h * TM / 2 + 1] = x.y;
                    a[h * TM / 2 + 2] = x.z;
                    a[h * TM / 2 + 3] = x.w;
                } else { // 2 rows per half: one 64-bit load
                    const int2 x = *(const int2 *)ap;
                    a[h * TM / 2 + 0] = x.x;
                    a[h * TM / 2 + 1] = x.y;
                }
                const int4 y = *(const int4 *)&Bs[buf][k4][h * 64 + tx * 4];
                b[4 * h + 0] = y.x;
                b[4 * h + 1] = y.y;
                b[4 * h + 2] = y.z;
                b[4 * h + 3] = y.w;
            }
#pragma unroll
            for (int p = 0; p < TM; p++)
#pragma unroll
                for (int q = 0; q < 8; q++)
                    acc[p][q] = __dp4a(a[p], b[q], acc[p][q]);
        }
    };
    const int nk = K / DP_KC;
    fetch(0);
    stash(0);
    __syncthreads();
    for (int kc = 0; kc < nk; kc++) {
        const int cur = STAGES == 2 ? kc % 2 : 0;
        if (STAGES == 2 && kc + 1 < nk)
            fetch((kc + 1) * DP_KC);
        compute(cur);
        if (STAGES == 2) {
            if (kc + 1 < nk)
                stash(cur ^ 1);
            __syncthreads();
        } else if (kc + 1 < nk) {
            __syncthreads();
            fetch((kc + 1) * DP_KC);
            stash(0);
            __syncthreads();
        }
    }
    // epilogue: low byte of each accumulator, 4 consecutive columns as one 32-bit store
#pragma unroll
    for (int p = 0; p < TM; p++) {
        const int row = i0 + (p < TM / 2 ? ty * TM / 2 + p : BM / 2 + ty * TM / 2 + p - TM / 2);
#pragma unroll
        for (int h = 0; h < 2; h++) {
            const int col = j0 + h * 64 + tx * 4;
            char4 v = make_char4((signed char)acc[p][4 * h], (signed char)acc[p][4 * h + 1],
                                 (signed char)acc[p][4 * h + 2], (signed char)acc[p][4 * h + 3]);
            *(char4 *)(C + (size_t)row * N + col) = v;
        }
    }
}

// ---------------------------------------------------------------------------------------------------------
// host
// ---------------------------------------------------------------------------------------------------------
struct Version {
    const char *name;
    const char *what;
    int bm, bn; // block tile (shape divisibility)
    int kc;     // K multiple
};
static const Version kVersions[] = {
    {"v0", "naive, one thread per output", 16, 16, 1},
    {"v1", "shared tiling 32 x 32", 32, 32, 32},
    {"v2", "register blocking 4 x 4 + dp4a", 64, 64, 32},
    {"v3", "8 x 8 per thread, k4-major shared, 128 x 128", 128, 128, 32},
    {"v4", "v3 + double-buffered shared memory", 128, 128, 32},
    {"v5", "64 x 128 block, double-buffered", 64, 128, 32},
};

// One plain launch statement per version (cuda2aie reads these: --kernel picks one by its callee).
static void launch(int v, const int8_t *A, const int8_t *B, int8_t *C, int M, int N, int K) {
    switch (v) {
    case 0:
        gemm_v0<<<dim3(N / 16, M / 16), dim3(16, 16)>>>(A, B, C, M, N, K);
        break;
    case 1:
        gemm_v1<<<dim3(N / 32, M / 32), dim3(32, 8)>>>(A, B, C, M, N, K);
        break;
    case 2:
        gemm_v2<<<dim3(N / 64, M / 64), dim3(256)>>>(A, B, C, M, N, K);
        break;
    case 3:
        gemm_dp<128, 1><<<dim3(N / 128, M / 128), dim3(256)>>>(A, B, C, M, N, K);
        break;
    case 4:
        gemm_dp<128, 2><<<dim3(N / 128, M / 128), dim3(256)>>>(A, B, C, M, N, K);
        break;
    case 5:
        gemm_dp<64, 2><<<dim3(N / 128, M / 64), dim3(256)>>>(A, B, C, M, N, K);
        break;
    }
}

struct GotCtx {
    const int8_t *C;
    long N;
    uint32_t crc;
};
static int32_t got_fn(void *vctx, long i, long j) {
    GotCtx *x = (GotCtx *)vctx;
    const int8_t g = x->C[i * x->N + j];
    const uint8_t gb = (uint8_t)g;
    x->crc = gpref_crc32_upd(x->crc, &gb, 1);
    return g;
}

int main(int argc, char **argv) {
    int vsel = -1;
    long M = 4096, N = 4096, K = 4096;
    if (argc > 1 && strcmp(argv[1], "all") != 0)
        vsel = atoi(argv[1] + (argv[1][0] == 'v'));
    if (argc > 4) {
        M = atol(argv[2]);
        N = atol(argv[3]);
        K = atol(argv[4]);
    }
    cudaDeviceProp prop;
    CUDA_CHECK(cudaGetDeviceProperties(&prop, 0));
    int clk_khz = 0;
    CUDA_CHECK(cudaDeviceGetAttribute(&clk_khz, cudaDevAttrClockRate, 0));
    // sm_61 int8 rate: 128 __dp4a lanes / clock / SM x 4 MAC (the boost clock: a conservative peak)
    const double clk_ghz = clk_khz / 1e6, peak_tops = prop.multiProcessorCount * 128.0 * 4 * 2 * clk_ghz / 1e3;
    printf("=== CUDA int8 GEMM on %s (sm_%d%d): %d SMs @ %.0f MHz, int8 dp4a peak %.2f TOPS ===\n", prop.name,
           prop.major, prop.minor, prop.multiProcessorCount, clk_ghz * 1e3, peak_tops);
    printf("C[%ld x %ld] = A[%ld x %ld] . B[%ld x %ld]^T, %.2f G MAC\n", M, N, M, K, N, K, (double)M * N * K / 1e9);

    std::vector<int8_t> hA(M * K), hB(N * K), hC(M * N);
    gpref_init_i8(hA.data(), hB.data(), M, N, K);
    const uint32_t in_crc = gpref_in_crc(GPREF_INT8, hA.data(), hB.data(), M, N, K);
    int8_t *dA, *dB, *dC;
    CUDA_CHECK(cudaMalloc(&dA, M * K));
    CUDA_CHECK(cudaMalloc(&dB, N * K));
    CUDA_CHECK(cudaMalloc(&dC, M * N));
    CUDA_CHECK(cudaMemcpy(dA, hA.data(), M * K, cudaMemcpyHostToDevice));
    CUDA_CHECK(cudaMemcpy(dB, hB.data(), N * K, cudaMemcpyHostToDevice));

    int fails = 0;
    const int nv = (int)(sizeof(kVersions) / sizeof(kVersions[0]));
    for (int v = 0; v < nv; v++) {
        if (vsel >= 0 && v != vsel)
            continue;
        const Version &ver = kVersions[v];
        if (M % ver.bm || N % ver.bn || K % ver.kc) {
            printf("%s skipped: shape must be a multiple of %d x %d x %d\n", ver.name, ver.bm, ver.bn, ver.kc);
            continue;
        }
        const int iters = v <= 1 ? 3 : 20;
        CUDA_CHECK(cudaMemset(dC, 0x5A, M * N));
        launch(v, dA, dB, dC, M, N, K); // warm-up, and the output that is checked
        CUDA_CHECK(cudaGetLastError());
        CUDA_CHECK(cudaDeviceSynchronize());
        CUDA_CHECK(cudaMemcpy(hC.data(), dC, M * N, cudaMemcpyDeviceToHost));
        GotCtx gx = {hC.data(), N, 0xFFFFFFFFu};
        const gpref_res_t r = gpref_check(GPREF_INT8, hA.data(), hB.data(), M, N, K, got_fn, &gx);
        std::vector<float> ms(iters);
        cudaEvent_t e0, e1;
        CUDA_CHECK(cudaEventCreate(&e0));
        CUDA_CHECK(cudaEventCreate(&e1));
        for (int it = 0; it < (v <= 1 ? 1 : 5); it++) // clocks up before timing
            launch(v, dA, dB, dC, M, N, K);
        CUDA_CHECK(cudaDeviceSynchronize());
        for (int it = 0; it < iters; it++) {
            CUDA_CHECK(cudaEventRecord(e0));
            launch(v, dA, dB, dC, M, N, K);
            CUDA_CHECK(cudaEventRecord(e1));
            CUDA_CHECK(cudaEventSynchronize(e1));
            CUDA_CHECK(cudaEventElapsedTime(&ms[it], e0, e1));
        }
        std::sort(ms.begin(), ms.end());
        const double med = ms[iters / 2], tops = (double)M * N * K * 2 / (med * 1e-3) / 1e12;
        printf("[%s] %-46s median %9.3f ms  best %9.3f ms  %6.3f TOPS  %6.2f %% of peak\n", ver.name, ver.what, med,
               ms[0], tops, 100.0 * tops / peak_tops);
        if (r.bad)
            printf("[%s] MISMATCH first C[%ld][%ld]: got %d want %d\n", ver.name, r.first_bad_i, r.first_bad_j,
                   (int)r.first_got, (int)r.first_want);
        printf("GOLDEN %s %s shape=%ldx%ldx%ld dtype=int8 checked=%ld bad=%ld in_crc=%08x ref_crc=%08x out_crc=%08x\n",
               r.pass ? "PASS" : "FAIL", ver.name, M, N, K, r.checked, r.bad, (unsigned)in_crc, (unsigned)r.ref_crc,
               (unsigned)(gx.crc ^ 0xFFFFFFFFu));
        printf("PERF SUMMARY cuda_gemm %s %.3f ms %.3f TOPS %.2f %% of peak\n", ver.name, med, tops,
               100.0 * tops / peak_tops);
        fails += !r.pass;
        CUDA_CHECK(cudaEventDestroy(e0));
        CUDA_CHECK(cudaEventDestroy(e1));
    }
    CUDA_CHECK(cudaFree(dA));
    CUDA_CHECK(cudaFree(dB));
    CUDA_CHECK(cudaFree(dC));
    return fails ? 1 : 0;
}
