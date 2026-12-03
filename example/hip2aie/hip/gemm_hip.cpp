// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// int8 GEMM in ROCm HIP on the AMD Instinct MI210 (gfx90a), the same operation as the AIE
// gemm_plan (example/tileprogram/ccode/gemm_plan):
//
//     C[M x N] = (int8) (A[M x K] . B[N x K]^T)      int32 accumulation, low byte out
//
// A and B are row-major with K contiguous ("TN" GEMM); data, sampling, rule and crc32 come from
// gplan_ref.h, so a GOLDEN line here and on the AIE board describe the same numbers.
//
// The optimization ladder (tutorial/hip2aie/README.md). Each version is one kernel:
//   v0  naive: one thread per output, scalar loop over K
//   v1  shared-memory tiling: 32 x 32 output block, K staged through LDS in 32-wide chunks
//   v2  register blocking + dot4: each thread computes 4 x 4 outputs with v_dot4_i32_i8
//   v3  MFMA: v_mfma_i32_32x32x8i8 (matrix cores), 128 x 128 block, 4 waves of 64 x 64
//   v4..v9  the same templated MFMA kernel (gemm_mf<BM, BN, BK, STAGES>) at other block / chunk / buffering
//       points: double-buffered LDS and its occupancy cost, smaller blocks for shapes with few blocks
//
// Build / run:   hipcc -O3 --offload-arch=gfx90a gemm_hip.cpp -o gemm_hip
//                ./gemm_hip [version|all] [M N K]          (default all, 8192 8192 8192)
#include <hip/hip_runtime.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../../tileprogram/ccode/gemm_plan/gplan_ref.h"

#define HIP_CHECK(x)                                                                                                   \
    do {                                                                                                               \
        hipError_t e_ = (x);                                                                                           \
        if (e_ != hipSuccess) {                                                                                        \
            fprintf(stderr, "HIP error %s at %s:%d\n", hipGetErrorString(e_), __FILE__, __LINE__);                     \
            exit(2);                                                                                                   \
        }                                                                                                              \
    } while (0)

typedef int int32x16 __attribute__((ext_vector_type(16)));
typedef int int32x4 __attribute__((ext_vector_type(4)));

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
// v1: shared-memory tiling -- a 32 x 32 block of C; A and B tiles of 32 x 32 staged through LDS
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
// v2: register blocking + dot4 -- 64 x 64 block, 256 threads, each 4 x 4 outputs; K chunk 32 bytes;
// v_dot4_i32_i8 multiplies 4 int8 pairs and adds them to an int32 in one instruction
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
                    acc[p][q] = __builtin_amdgcn_sdot4(a[p], b[q], acc[p][q], false);
        }
        __syncthreads();
    }
    for (int p = 0; p < 4; p++)
        for (int q = 0; q < 4; q++)
            C[(size_t)(i0 + ty + 16 * p) * N + j0 + tx + 16 * q] = (int8_t)acc[p][q];
}

// ---------------------------------------------------------------------------------------------------------
// MFMA helpers. v_mfma_i32_32x32x8i8: a wave (64 lanes) multiplies a 32 x 8 A block by an 8 x 32 B block
// into a 32 x 32 int32 accumulator (16 registers per lane).
//   A operand, lane l: 4 int8 of row l % 32, MFMA k = 4 (l / 32) .. +3
//   B operand, lane l: 4 int8 of column l % 32, MFMA k = 4 (l / 32) .. +3
//   C, lane l, register v: row 8 (v / 4) + 4 (l / 32) + v % 4, column l % 32
// The sum over k does not care which global k each MFMA k slot carries, as long as A and B agree. Lane
// half h = l / 32 therefore takes 32 CONSECUTIVE bytes of its row (k = 32 h .. 32 h + 31) and feeds them as
// 8 MFMA steps of 4: two 16-byte LDS reads per row cover a whole 64-wide K chunk.
// ---------------------------------------------------------------------------------------------------------
// MF_PAD: LDS rows are padded by 16 B (BK 64 -> 80-B stride: b128 reads of 8 consecutive rows hit 8 different
// bank groups). MF_BK is the K multiple the host checks for the MFMA versions.
#define MF_BK 64
#define MF_PAD 16

template <int BK>
__device__ __forceinline__ void mfma_chunk(const int8_t *__restrict__ as, const int8_t *__restrict__ bs, int lane,
                                           int32x16 (&acc)[2][2], int MT, int NT) {
    // as: this wave's first A row in LDS, bs: its first B row (row stride BK + 16); MT x NT tiles of 32 x 32.
    // Lane half h takes bytes [h BK/2, (h+1) BK/2) of its row = BK/8 MFMA steps of 4 bytes.
    constexpr int LD = BK + MF_PAD, NV = BK / 32; // 16-B LDS reads per row and lane
    const int r = lane % 32, h = lane / 32;
    int32x4 af[2][NV], bf[2][NV];
    for (int mt = 0; mt < MT; mt++)
        for (int q = 0; q < NV; q++)
            af[mt][q] = *(const int32x4 *)(as + (mt * 32 + r) * LD + h * (BK / 2) + 16 * q);
    for (int nt = 0; nt < NT; nt++)
        for (int q = 0; q < NV; q++)
            bf[nt][q] = *(const int32x4 *)(bs + (nt * 32 + r) * LD + h * (BK / 2) + 16 * q);
    for (int s = 0; s < BK / 8; s++)
        for (int mt = 0; mt < MT; mt++)
            for (int nt = 0; nt < NT; nt++)
                acc[mt][nt] = __builtin_amdgcn_mfma_i32_32x32x8i8(af[mt][s / 4][s % 4], bf[nt][s / 4][s % 4],
                                                                  acc[mt][nt], 0, 0, 0);
}

__device__ __forceinline__ void mfma_store(int8_t *C, int N, int row0, int col0, int lane, int32x16 (&acc)[2][2],
                                           int MT, int NT) {
    const int c = lane % 32, h = lane / 32;
    for (int mt = 0; mt < MT; mt++)
        for (int nt = 0; nt < NT; nt++)
            for (int v = 0; v < 16; v++) {
                const int row = row0 + mt * 32 + 8 * (v / 4) + 4 * h + v % 4;
                C[(size_t)row * N + col0 + nt * 32 + c] = (int8_t)acc[mt][nt][v];
            }
}

// ---------------------------------------------------------------------------------------------------------
// v3 .. v6: one templated MFMA kernel. Block BM x BN, 256 threads = 4 waves in 2 x 2, each wave
// (BM / 2) x (BN / 2) = MT x NT tiles of 32 x 32 (MT, NT <= 2). K in chunks of BK bytes through LDS.
//   STAGES = 1: load chunk, barrier, MFMAs, barrier (v3)
//   STAGES = 2: two LDS buffers; the next chunk's global loads are issued before this chunk's MFMAs and
//               stored to the other buffer after them -- one barrier per chunk, latency behind the MFMAs
// LDS per block = STAGES x (BM + BN) x (BK + 16) bytes; the CU has 64 KB, so it also sets how many blocks
// share a CU (occupancy), which is the other way to hide memory latency.
// ---------------------------------------------------------------------------------------------------------
template <int BM, int BN, int BK, int STAGES>
__global__ void __launch_bounds__(256) gemm_mf(const int8_t *A, const int8_t *B, int8_t *C, int M, int N, int K) {
    constexpr int MT = BM / 64, NT = BN / 64, LD = BK + MF_PAD;
    constexpr int CPR = BK / 16;                                            // 16-B pieces per row
    constexpr int LA = (BM * CPR + 255) / 256, LB = (BN * CPR + 255) / 256; // per thread
    // A guard only where 256 threads do not split the pieces evenly: a runtime `if` around every load makes
    // the compiler wait for each load before the next (s_waitcnt vmcnt(0) per branch) -- the prefetch dies.
    constexpr bool GA = BM * CPR % 256 != 0, GB = BN * CPR % 256 != 0;
    __shared__ __attribute__((aligned(16))) int8_t As[STAGES][BM * LD];
    __shared__ __attribute__((aligned(16))) int8_t Bs[STAGES][BN * LD];
    const int t = threadIdx.x, lane = t % 64, w = t / 64, wm = w / 2, wn = w % 2;
    const int i0 = blockIdx.y * BM, j0 = blockIdx.x * BN;
    int32x16 acc[2][2];
    for (int a = 0; a < MT; a++)
        for (int b = 0; b < NT; b++)
            acc[a][b] = (int32x16){0};
    int32x4 ra[LA], rb[LB];
    auto gload = [&](int k0) {
        for (int q = 0; q < LA; q++) {
            const int e = t + 256 * q, r = e / CPR, c = (e % CPR) * 16;
            if (!GA || e < BM * CPR)
                ra[q] = *(const int32x4 *)(A + (size_t)(i0 + r) * K + k0 + c);
        }
        for (int q = 0; q < LB; q++) {
            const int e = t + 256 * q, r = e / CPR, c = (e % CPR) * 16;
            if (!GB || e < BN * CPR)
                rb[q] = *(const int32x4 *)(B + (size_t)(j0 + r) * K + k0 + c);
        }
    };
    auto sstore = [&](int buf) {
        for (int q = 0; q < LA; q++) {
            const int e = t + 256 * q, r = e / CPR, c = (e % CPR) * 16;
            if (!GA || e < BM * CPR)
                *(int32x4 *)(As[buf] + r * LD + c) = ra[q];
        }
        for (int q = 0; q < LB; q++) {
            const int e = t + 256 * q, r = e / CPR, c = (e % CPR) * 16;
            if (!GB || e < BN * CPR)
                *(int32x4 *)(Bs[buf] + r * LD + c) = rb[q];
        }
    };
    const int nk = K / BK;
    const int8_t *wa = nullptr, *wb = nullptr;
    if (STAGES == 1) {
        for (int kc = 0; kc < nk; kc++) {
            gload(kc * BK);
            sstore(0);
            __syncthreads();
            mfma_chunk<BK>(As[0] + wm * (BM / 2) * LD, Bs[0] + wn * (BN / 2) * LD, lane, acc, MT, NT);
            __syncthreads();
        }
    } else {
        gload(0);
        sstore(0);
        __syncthreads();
        for (int kc = 0; kc < nk; kc++) {
            const int cur = kc & 1;
            if (kc + 1 < nk)
                gload((kc + 1) * BK);
            wa = As[cur] + wm * (BM / 2) * LD;
            wb = Bs[cur] + wn * (BN / 2) * LD;
            mfma_chunk<BK>(wa, wb, lane, acc, MT, NT);
            if (kc + 1 < nk)
                sstore(cur ^ 1);
            __syncthreads();
        }
    }
    mfma_store(C, N, i0 + wm * (BM / 2), j0 + wn * (BN / 2), lane, acc, MT, NT);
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
// Version table: name, what, block rows / columns and the K multiple the shape must meet (MFMA: BK).
static const Version kVersions[] = {
    {"v0", "naive, one thread per output", 16, 16, 1},
    {"v1", "LDS tiling 32 x 32", 32, 32, 32},
    {"v2", "register blocking 4 x 4 + dot4", 64, 64, 32},
    {"v3", "MFMA 32x32x8, 128 x 128 block, BK 64", 128, 128, 64},
    {"v4", "v3 + double-buffered LDS (40 KB: 1 block/CU)", 128, 128, 64},
    {"v5", "double-buffered, BK 32 (24 KB: 2 blocks/CU)", 128, 128, 32},
    {"v6", "64 x 128 block (more blocks, small shapes)", 64, 128, 64},
    {"v7", "128 x 64 block", 128, 64, 64},
    {"v8", "64 x 128 block, BK 32 double-buffered", 64, 128, 32},
    {"v9", "128 x 128 block, BK 128", 128, 128, 128},
};

// One plain launch statement per version (hip2aie reads these: --kernel picks one by its callee).
static void launch(int v, const int8_t *A, const int8_t *B, int8_t *C, int M, int N, int K) {
    switch (v) {
    case 0:
        hipLaunchKernelGGL(gemm_v0, dim3(N / 16, M / 16), dim3(16, 16), 0, 0, A, B, C, M, N, K);
        break;
    case 1:
        hipLaunchKernelGGL(gemm_v1, dim3(N / 32, M / 32), dim3(32, 8), 0, 0, A, B, C, M, N, K);
        break;
    case 2:
        hipLaunchKernelGGL(gemm_v2, dim3(N / 64, M / 64), dim3(256), 0, 0, A, B, C, M, N, K);
        break;
    case 3:
        hipLaunchKernelGGL((gemm_mf<128, 128, 64, 1>), dim3(N / 128, M / 128), dim3(256), 0, 0, A, B, C, M, N, K);
        break;
    case 4:
        hipLaunchKernelGGL((gemm_mf<128, 128, 64, 2>), dim3(N / 128, M / 128), dim3(256), 0, 0, A, B, C, M, N, K);
        break;
    case 5:
        hipLaunchKernelGGL((gemm_mf<128, 128, 32, 2>), dim3(N / 128, M / 128), dim3(256), 0, 0, A, B, C, M, N, K);
        break;
    case 6:
        hipLaunchKernelGGL((gemm_mf<64, 128, 64, 1>), dim3(N / 128, M / 64), dim3(256), 0, 0, A, B, C, M, N, K);
        break;
    case 7:
        hipLaunchKernelGGL((gemm_mf<128, 64, 64, 1>), dim3(N / 64, M / 128), dim3(256), 0, 0, A, B, C, M, N, K);
        break;
    case 8:
        hipLaunchKernelGGL((gemm_mf<64, 128, 32, 2>), dim3(N / 128, M / 64), dim3(256), 0, 0, A, B, C, M, N, K);
        break;
    case 9:
        hipLaunchKernelGGL((gemm_mf<128, 128, 128, 1>), dim3(N / 128, M / 128), dim3(256), 0, 0, A, B, C, M, N, K);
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
    long M = 8192, N = 8192, K = 8192;
    if (argc > 1 && strcmp(argv[1], "all") != 0)
        vsel = atoi(argv[1] + (argv[1][0] == 'v'));
    if (argc > 4) {
        M = atol(argv[2]);
        N = atol(argv[3]);
        K = atol(argv[4]);
    }
    hipDeviceProp_t prop;
    HIP_CHECK(hipGetDeviceProperties(&prop, 0));
    // MI210 matrix-core int8 rate: 512 MAC / clock / CU (v_mfma_i32_32x32x8i8: 8192 MAC in 64 cycles x 4 SIMDs)
    const double clk_ghz = prop.clockRate / 1e6, peak_tops = prop.multiProcessorCount * 512.0 * 2 * clk_ghz / 1e3;
    printf("=== HIP int8 GEMM on %s (%s): %d CUs @ %.0f MHz, int8 matrix peak %.1f TOPS ===\n", prop.name,
           prop.gcnArchName, prop.multiProcessorCount, clk_ghz * 1e3, peak_tops);
    printf("C[%ld x %ld] = A[%ld x %ld] . B[%ld x %ld]^T, %.2f G MAC\n", M, N, M, K, N, K, (double)M * N * K / 1e9);

    std::vector<int8_t> hA(M * K), hB(N * K), hC(M * N);
    gpref_init_i8(hA.data(), hB.data(), M, N, K);
    const uint32_t in_crc = gpref_in_crc(GPREF_INT8, hA.data(), hB.data(), M, N, K);
    int8_t *dA, *dB, *dC;
    HIP_CHECK(hipMalloc(&dA, M * K));
    HIP_CHECK(hipMalloc(&dB, N * K));
    HIP_CHECK(hipMalloc(&dC, M * N));
    HIP_CHECK(hipMemcpy(dA, hA.data(), M * K, hipMemcpyHostToDevice));
    HIP_CHECK(hipMemcpy(dB, hB.data(), N * K, hipMemcpyHostToDevice));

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
        // the naive versions at full size take seconds per call: fewer repeats
        const double est_ms = (double)M * N * K * 2 / (peak_tops * 1e12) * 1e3;
        const int iters = v <= 1 ? 3 : (est_ms < 2 ? 50 : 10);
        HIP_CHECK(hipMemset(dC, 0x5A, M * N));
        launch(v, dA, dB, dC, M, N, K); // warm-up, and the output that is checked
        HIP_CHECK(hipGetLastError());
        HIP_CHECK(hipDeviceSynchronize());
        HIP_CHECK(hipMemcpy(hC.data(), dC, M * N, hipMemcpyDeviceToHost));
        GotCtx gx = {hC.data(), N, 0xFFFFFFFFu};
        const gpref_res_t r = gpref_check(GPREF_INT8, hA.data(), hB.data(), M, N, K, got_fn, &gx);
        std::vector<float> ms(iters);
        hipEvent_t e0, e1;
        HIP_CHECK(hipEventCreate(&e0));
        HIP_CHECK(hipEventCreate(&e1));
        for (int it = 0; it < (v <= 1 ? 1 : 5); it++) // clocks up before timing
            launch(v, dA, dB, dC, M, N, K);
        HIP_CHECK(hipDeviceSynchronize());
        for (int it = 0; it < iters; it++) {
            HIP_CHECK(hipEventRecord(e0));
            launch(v, dA, dB, dC, M, N, K);
            HIP_CHECK(hipEventRecord(e1));
            HIP_CHECK(hipEventSynchronize(e1));
            HIP_CHECK(hipEventElapsedTime(&ms[it], e0, e1));
        }
        std::sort(ms.begin(), ms.end());
        const double med = ms[iters / 2], tops = (double)M * N * K * 2 / (med * 1e-3) / 1e12;
        printf("[%s] %-40s median %9.3f ms  best %9.3f ms  %7.2f TOPS  %6.2f %% of peak\n", ver.name, ver.what, med,
               ms[0], tops, 100.0 * tops / peak_tops);
        if (r.bad)
            printf("[%s] MISMATCH first C[%ld][%ld]: got %d want %d\n", ver.name, r.first_bad_i, r.first_bad_j,
                   (int)r.first_got, (int)r.first_want);
        printf("GOLDEN %s %s shape=%ldx%ldx%ld dtype=int8 checked=%ld bad=%ld in_crc=%08x ref_crc=%08x out_crc=%08x\n",
               r.pass ? "PASS" : "FAIL", ver.name, M, N, K, r.checked, r.bad, (unsigned)in_crc, (unsigned)r.ref_crc,
               (unsigned)(gx.crc ^ 0xFFFFFFFFu));
        printf("PERF SUMMARY hip_gemm %s %.3f ms %.2f TOPS %.2f %% of peak\n", ver.name, med, tops,
               100.0 * tops / peak_tops);
        fails += !r.pass;
        HIP_CHECK(hipEventDestroy(e0));
        HIP_CHECK(hipEventDestroy(e1));
    }
    HIP_CHECK(hipFree(dA));
    HIP_CHECK(hipFree(dB));
    HIP_CHECK(hipFree(dC));
    return fails ? 1 : 0;
}
