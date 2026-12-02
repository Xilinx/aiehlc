// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// cuda2aie x86 emulation of the CUDA device model -- just enough of <cuda_runtime.h> to compile a CUDA GEMM
// translation unit with a host compiler and RUN its kernels on the CPU, on the same fiber runtime as
// hip2aie (src/frontend/hip2aie/emu/hipemu_rt.cpp):
//
//   * every CUDA thread of a block is a fiber; __syncthreads() is a block barrier; a warp is 32 lanes, and a
//     warp-collective (__shfl*_sync, __ballot_sync, __syncwarp) is a rendezvous of the warp's live lanes;
//   * __shared__ arrays live in their own section, so an access can be told apart as shared memory;
//   * __dp4a is counted (the int8 dot product of sm_61+), wmma (<mma.h>) runs whole tiles per lane;
//   * the translation unit is compiled with -fsanitize=thread WITHOUT the TSan runtime: every load and store
//     is reported to the access recorder.
//
// Host API calls compile (malloc / memcpy) but cuda2aie never runs the user's main(): it rewrites every
// `kernel<<<grid, block>>>(args)` into a plain call and executes one launch statement copied from the source.
#ifndef CUDA2AIE_CUDA_RUNTIME_H
#define CUDA2AIE_CUDA_RUNTIME_H

#include "hip/hip_runtime.h" // the shared device model: dim3, threadIdx.., __shared__, __syncthreads, launch

#undef warpSize
static constexpr int warpSize = 32; // a built-in variable in CUDA (not a macro: cudaDeviceProp has the field)
#define __CUDACC_EMU__ 1
#define __align__(n) __attribute__((aligned(n)))
#define __noinline__ __attribute__((noinline))
#define __constant__
#define __managed__

// ---- the warp ------------------------------------------------------------------------------------------
void hipemu_set_warp(int lanes);
uint32_t hipemu_warp_exchange(uint32_t v, int src);
// device primitives are always inlined so the trace's call sites (hipemu_rt.cpp "site" events) land on the
// user's line, not on this header's
#define CUDAEMU_INL static inline __attribute__((always_inline))
int hipemu_lane();
static int cudaemu_warp_init_ = (hipemu_set_warp(32), 0);

template <class T> CUDAEMU_INL T cudaemu_shfl_(T v, int src) {
    static_assert(sizeof(T) == 4, "cuda2aie: 32-bit shuffles only");
    uint32_t u;
    memcpy(&u, &v, 4);
    u = hipemu_warp_exchange(u, src);
    memcpy(&v, &u, 4);
    return v;
}
// lane arithmetic within a segment of `width` lanes (CUDA's rules: out-of-segment sources keep the own value)
template <class T> CUDAEMU_INL T __shfl_sync(unsigned, T v, int src, int width = warpSize) {
    const int l = hipemu_lane(), base = l / width * width;
    return cudaemu_shfl_(v, base + ((src % width) + width) % width);
}
template <class T> CUDAEMU_INL T __shfl_up_sync(unsigned, T v, unsigned d, int width = warpSize) {
    const int l = hipemu_lane(), base = l / width * width;
    return cudaemu_shfl_(v, l - (int)d >= base ? l - (int)d : l);
}
template <class T> CUDAEMU_INL T __shfl_down_sync(unsigned, T v, unsigned d, int width = warpSize) {
    const int l = hipemu_lane(), base = l / width * width;
    return cudaemu_shfl_(v, l + (int)d < base + width ? l + (int)d : l);
}
template <class T> CUDAEMU_INL T __shfl_xor_sync(unsigned, T v, int m, int width = warpSize) {
    const int l = hipemu_lane(), base = l / width * width, s = l ^ m;
    return cudaemu_shfl_(v, s >= base && s < base + width ? s : l);
}
CUDAEMU_INL unsigned __ballot_sync(unsigned, int p) { return hipemu_warp_exchange(p != 0, -2); }
CUDAEMU_INL int __any_sync(unsigned m, int p) { return __ballot_sync(m, p) != 0; }
CUDAEMU_INL int __all_sync(unsigned m, int p) { return __ballot_sync(m, !p) == 0; }
CUDAEMU_INL void __syncwarp(unsigned = 0xffffffffu) { (void)hipemu_warp_exchange(0, -1); }
static inline unsigned __activemask() { return 0xffffffffu; }

// ---- vector types --------------------------------------------------------------------------------------
#define CUDAEMU_VEC2(T, n, A)                                                                                          \
    struct __attribute__((aligned(A))) n##2 { T x, y; };                                                               \
    static inline n##2 make_##n##2(T x, T y) { return n##2 {x, y}; }
#define CUDAEMU_VEC4(T, n, A)                                                                                          \
    struct __attribute__((aligned(A))) n##4 { T x, y, z, w; };                                                         \
    static inline n##4 make_##n##4(T x, T y, T z, T w) { return n##4 {x, y, z, w}; }
CUDAEMU_VEC2(signed char, char, 2)
CUDAEMU_VEC4(signed char, char, 4)
CUDAEMU_VEC2(unsigned char, uchar, 2)
CUDAEMU_VEC4(unsigned char, uchar, 4)
CUDAEMU_VEC2(short, short, 4)
CUDAEMU_VEC4(short, short, 8)
CUDAEMU_VEC2(int, int, 8)
CUDAEMU_VEC4(int, int, 16)
CUDAEMU_VEC2(unsigned, uint, 8)
CUDAEMU_VEC4(unsigned, uint, 16)
CUDAEMU_VEC2(float, float, 8)
CUDAEMU_VEC4(float, float, 16)
#undef CUDAEMU_VEC2
#undef CUDAEMU_VEC4

// ---- device intrinsics -----------------------------------------------------------------------------------
int hipemu_dp4a(int a, int b, int c);
CUDAEMU_INL int __dp4a(int a, int b, int c) { return hipemu_dp4a(a, b, c); }
CUDAEMU_INL int __dp4a(char4 a, char4 b, int c) {
    int x, y;
    memcpy(&x, &a, 4);
    memcpy(&y, &b, 4);
    return hipemu_dp4a(x, y, c);
}
template <class T> CUDAEMU_INL T __ldg(const T *p) { return *p; }
template <class T> CUDAEMU_INL T atomicAdd(T *p, T v) { // fibers never preempt: a plain add is atomic
    T o = *p;
    *p = o + v;
    return o;
}
static inline float __fmaf_rn(float a, float b, float c) { return __builtin_fmaf(a, b, c); }
static inline float __int2float_rn(int x) { return (float)x; }
static inline int __float2int_rn(float x) { return (int)__builtin_rintf(x); }

// ---- host API (compiles; maps onto the CPU) ------------------------------------------------------------
typedef int cudaError_t;
typedef void *cudaEvent_t;
typedef void *cudaStream_t;
enum { cudaSuccess = 0 };
enum cudaMemcpyKind {
    cudaMemcpyHostToHost = 0,
    cudaMemcpyHostToDevice = 1,
    cudaMemcpyDeviceToHost = 2,
    cudaMemcpyDeviceToDevice = 3,
    cudaMemcpyDefault = 4
};
enum cudaDeviceAttr { cudaDevAttrClockRate = 13, cudaDevAttrMultiProcessorCount = 16 };
struct cudaDeviceProp {
    char name[256];
    int major, minor;
    int multiProcessorCount;
    int clockRate;
    size_t sharedMemPerBlock, totalGlobalMem;
    int warpSize;
};
static inline const char *cudaGetErrorString(cudaError_t) { return "cudaemu"; }
static inline cudaError_t cudaGetLastError() { return cudaSuccess; }
static inline cudaError_t cudaPeekAtLastError() { return cudaSuccess; }
static inline cudaError_t cudaDeviceSynchronize() { return cudaSuccess; }
static inline cudaError_t cudaSetDevice(int) { return cudaSuccess; }
static inline cudaError_t cudaGetDeviceProperties(cudaDeviceProp *p, int) {
    memset(p, 0, sizeof(*p));
    strcpy(p->name, "cudaemu");
    p->major = 6;
    p->minor = 1;
    p->multiProcessorCount = 1;
    p->clockRate = 1000000;
    p->sharedMemPerBlock = 48 * 1024;
    p->warpSize = 32;
    return cudaSuccess;
}
static inline cudaError_t cudaDeviceGetAttribute(int *v, cudaDeviceAttr a, int) {
    *v = a == cudaDevAttrClockRate ? 1000000 : 1;
    return cudaSuccess;
}
template <class T> static inline cudaError_t cudaMalloc(T **p, size_t n) {
    *p = (T *)aligned_alloc(64, (n + 63) / 64 * 64);
    return cudaSuccess;
}
template <class T> static inline cudaError_t cudaMallocHost(T **p, size_t n) { return cudaMalloc(p, n); }
static inline cudaError_t cudaFree(void *p) {
    free(p);
    return cudaSuccess;
}
static inline cudaError_t cudaFreeHost(void *p) { return cudaFree(p); }
static inline cudaError_t cudaMemcpy(void *d, const void *s, size_t n, cudaMemcpyKind) {
    memcpy(d, s, n);
    return cudaSuccess;
}
static inline cudaError_t cudaMemset(void *d, int v, size_t n) {
    memset(d, v, n);
    return cudaSuccess;
}
static inline cudaError_t cudaEventCreate(cudaEvent_t *e) {
    *e = nullptr;
    return cudaSuccess;
}
static inline cudaError_t cudaEventDestroy(cudaEvent_t) { return cudaSuccess; }
static inline cudaError_t cudaEventRecord(cudaEvent_t, cudaStream_t = nullptr) { return cudaSuccess; }
static inline cudaError_t cudaEventSynchronize(cudaEvent_t) { return cudaSuccess; }
static inline cudaError_t cudaEventElapsedTime(float *ms, cudaEvent_t, cudaEvent_t) {
    *ms = 1.0f;
    return cudaSuccess;
}
static inline cudaError_t cudaStreamCreate(cudaStream_t *s) {
    *s = nullptr;
    return cudaSuccess;
}
static inline cudaError_t cudaStreamSynchronize(cudaStream_t) { return cudaSuccess; }
static inline cudaError_t cudaFuncSetAttribute(const void *, int, int) { return cudaSuccess; }

#include "cuda_bf16.h"
#include "cuda_fp16.h"

#endif
