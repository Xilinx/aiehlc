// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// hip2aie x86 emulation of the HIP device model -- just enough of <hip/hip_runtime.h> to compile a HIP
// GEMM translation unit with a host compiler and RUN its kernels on the CPU, so hip2aie can observe what a
// kernel does instead of guessing it from the text:
//
//   * every HIP thread of a block is a fiber (hipemu_rt.cpp); __syncthreads() is a block barrier, and a
//     matrix-core instruction (MFMA) is a wave-wide rendezvous: the 64 lanes deposit their operands and the
//     last lane computes the whole wave's result, exactly as the instruction's lane layout defines it;
//   * __shared__ arrays live in their own section (hipemu_lds), so an access can be told apart as LDS;
//   * the translation unit is compiled with -fsanitize=thread WITHOUT the TSan runtime: every load and store
//     calls __tsan_readN / __tsan_writeN, which hipemu_rt.cpp implements as the access recorder.
//
// Host API calls compile (they map onto malloc / memcpy) but hip2aie never runs the user's main(): it
// generates a harness that executes one launch statement copied from the source.
#ifndef HIP2AIE_HIP_RUNTIME_H
#define HIP2AIE_HIP_RUNTIME_H

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>

#define __HIP_PLATFORM_HIPEMU__ 1

struct dim3 {
    unsigned x, y, z;
    constexpr dim3(unsigned x_ = 1, unsigned y_ = 1, unsigned z_ = 1) : x(x_), y(y_), z(z_) {}
};

// ---- device-side model ---------------------------------------------------------------------------------
extern dim3 hipemu_threadIdx, hipemu_blockIdx, hipemu_blockDim, hipemu_gridDim;
#define threadIdx hipemu_threadIdx
#define blockIdx hipemu_blockIdx
#define blockDim hipemu_blockDim
#define gridDim hipemu_gridDim
#define warpSize 64

#define __global__
#define __device__
#define __host__
#define __forceinline__ inline
#define __launch_bounds__(...)
#define __shared__ static __attribute__((section("hipemu_lds")))

void hipemu_syncthreads();
#define __syncthreads() hipemu_syncthreads()

typedef int hipemu_i32x16 __attribute__((ext_vector_type(16)));
typedef int hipemu_i32x4 __attribute__((ext_vector_type(4)));
hipemu_i32x16 hipemu_mfma_i32_32x32x8i8(int a, int b, hipemu_i32x16 c, int cbsz, int abid, int blgp);
hipemu_i32x4 hipemu_mfma_i32_16x16x16i8(int a, int b, hipemu_i32x4 c, int cbsz, int abid, int blgp);
int hipemu_sdot4(int a, int b, int c, bool clamp);
#define __builtin_amdgcn_mfma_i32_32x32x8i8 hipemu_mfma_i32_32x32x8i8
#define __builtin_amdgcn_mfma_i32_16x16x16i8 hipemu_mfma_i32_16x16x16i8
#define __builtin_amdgcn_sdot4 hipemu_sdot4

// Floating point: bf16 as HIP's __hip_bfloat16 (16 bits, RNE conversion from float), fp16 as clang's native
// _Float16 (HIP's __half), and the fp32-accumulating matrix instructions (lane layouts checked on an MI210).
#include "hip_fp_types.h"
typedef short hipemu_s16x4 __attribute__((ext_vector_type(4)));
typedef _Float16 hipemu_f16x4 __attribute__((ext_vector_type(4)));
typedef float hipemu_f32x16 __attribute__((ext_vector_type(16)));
hipemu_f32x16 hipemu_mfma_f32_32x32x8bf16_1k(hipemu_s16x4 a, hipemu_s16x4 b, hipemu_f32x16 c, int, int, int);
hipemu_f32x16 hipemu_mfma_f32_32x32x8f16(hipemu_f16x4 a, hipemu_f16x4 b, hipemu_f32x16 c, int, int, int);
hipemu_f32x16 hipemu_mfma_f32_32x32x2f32(float a, float b, hipemu_f32x16 c, int, int, int);
#define __builtin_amdgcn_mfma_f32_32x32x8bf16_1k hipemu_mfma_f32_32x32x8bf16_1k
#define __builtin_amdgcn_mfma_f32_32x32x8f16 hipemu_mfma_f32_32x32x8f16
#define __builtin_amdgcn_mfma_f32_32x32x2f32 hipemu_mfma_f32_32x32x2f32

// ---- launch --------------------------------------------------------------------------------------------
void hipemu_launch_impl(dim3 grid, dim3 block, const std::function<void()> &body);
template <class... P, class... Arg> void hipemu_launch(void (*k)(P...), dim3 grid, dim3 block, Arg... a) {
    hipemu_launch_impl(grid, block, [=]() { k((P)a...); });
}
#define hipLaunchKernelGGL(kernel, grid, block, shm, stream, ...) hipemu_launch(kernel, grid, block, __VA_ARGS__)

// ---- host API (compiles; maps onto the CPU) ------------------------------------------------------------
typedef int hipError_t;
typedef void *hipEvent_t;
typedef void *hipStream_t;
enum { hipSuccess = 0, hipMemcpyHostToDevice = 1, hipMemcpyDeviceToHost = 2, hipMemcpyDeviceToDevice = 3 };
struct hipDeviceProp_t {
    char name[256];
    char gcnArchName[256];
    int multiProcessorCount;
    int clockRate;
};
static inline const char *hipGetErrorString(hipError_t) { return "hipemu"; }
static inline hipError_t hipGetLastError() { return hipSuccess; }
static inline hipError_t hipDeviceSynchronize() { return hipSuccess; }
static inline hipError_t hipGetDeviceProperties(hipDeviceProp_t *p, int) {
    memset(p, 0, sizeof(*p));
    strcpy(p->name, "hipemu");
    strcpy(p->gcnArchName, "x86");
    p->multiProcessorCount = 1;
    p->clockRate = 1000000;
    return hipSuccess;
}
template <class T> static inline hipError_t hipMalloc(T **p, size_t n) {
    *p = (T *)aligned_alloc(64, (n + 63) / 64 * 64);
    return hipSuccess;
}
static inline hipError_t hipFree(void *p) {
    free(p);
    return hipSuccess;
}
static inline hipError_t hipMemcpy(void *d, const void *s, size_t n, int) {
    memcpy(d, s, n);
    return hipSuccess;
}
static inline hipError_t hipMemset(void *d, int v, size_t n) {
    memset(d, v, n);
    return hipSuccess;
}
static inline hipError_t hipEventCreate(hipEvent_t *e) {
    *e = nullptr;
    return hipSuccess;
}
static inline hipError_t hipEventDestroy(hipEvent_t) { return hipSuccess; }
static inline hipError_t hipEventRecord(hipEvent_t, hipStream_t = nullptr) { return hipSuccess; }
static inline hipError_t hipEventSynchronize(hipEvent_t) { return hipSuccess; }
static inline hipError_t hipEventElapsedTime(float *ms, hipEvent_t, hipEvent_t) {
    *ms = 1.0f;
    return hipSuccess;
}

// ---- harness side (hipemu_rt.cpp) ----------------------------------------------------------------------
// Register a buffer the recorder watches (name, base, bytes); trace output goes to the file given to
// hipemu_trace_open. Only accesses made while a launch runs are recorded.
void hipemu_watch(const char *name, const void *base, size_t bytes, int elem_bytes);
void hipemu_trace_open(const char *path);
void hipemu_trace_close();
// CPU functions (no HIP threads): record the accesses made by f() as one block / one phase.
void hipemu_run_cpu(const std::function<void()> &f);

#endif
