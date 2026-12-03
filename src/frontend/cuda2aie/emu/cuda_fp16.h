// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// cuda2aie x86 emulation of <cuda_fp16.h>: __half is clang's native _Float16 (IEEE half, conversions round to
// nearest even, as the GPU's cvt.rn and the AIE's conv_even). Only what a GEMM kernel uses.
#ifndef CUDA2AIE_CUDA_FP16_H
#define CUDA2AIE_CUDA_FP16_H
#include "hip/hip_fp_types.h" // __half, __half2float, __float2half

static inline __half __float2half_rn(float f) { return (__half)f; }
static inline __half __hadd(__half a, __half b) { return (__half)((float)a + (float)b); }
static inline __half __hsub(__half a, __half b) { return (__half)((float)a - (float)b); }
static inline __half __hmul(__half a, __half b) { return (__half)((float)a * (float)b); }
static inline __half __hfma(__half a, __half b, __half c) {
    return (__half)__builtin_fmaf((float)a, (float)b, (float)c);
}
struct __attribute__((aligned(4))) __half2 {
    __half x, y;
};
static inline __half2 __floats2half2_rn(float a, float b) { return __half2{(__half)a, (__half)b}; }
static inline float __low2float(__half2 h) { return (float)h.x; }
static inline float __high2float(__half2 h) { return (float)h.y; }
#endif
