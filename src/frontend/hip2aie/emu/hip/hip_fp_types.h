// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// hip2aie x86 emulation of HIP's 16-bit floating point types (<hip/hip_bf16.h>, <hip/hip_fp16.h>):
// __hip_bfloat16 is 16 bits converted from float with round to nearest even (as the GPU's v_cvt and the AIE's
// conv_even rounding), __half is clang's native _Float16. Only what a GEMM kernel uses.
#ifndef HIP2AIE_HIP_FP_TYPES_H
#define HIP2AIE_HIP_FP_TYPES_H
#include <cstdint>
#include <cstring>

struct __hip_bfloat16 {
    unsigned short data;
};
typedef __hip_bfloat16 hip_bfloat16;
static inline float __bfloat162float(__hip_bfloat16 x) {
    const uint32_t u = (uint32_t)x.data << 16;
    float f;
    memcpy(&f, &u, 4);
    return f;
}
static inline __hip_bfloat16 __float2bfloat16(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    __hip_bfloat16 r;
    if ((u & 0x7f800000u) == 0x7f800000u && (u & 0x7fffffu))
        r.data = (unsigned short)((u >> 16) | 0x40);
    else
        r.data = (unsigned short)((u + 0x7fffu + ((u >> 16) & 1u)) >> 16);
    return r;
}
typedef _Float16 __half;
static inline float __half2float(__half h) { return (float)h; }
static inline __half __float2half(float f) { return (__half)f; }
#endif
