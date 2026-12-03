// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// cuda2aie x86 emulation of <cuda_bf16.h>: __nv_bfloat16 is the same 16-bit type as hip2aie's __hip_bfloat16
// (conversion from float rounds to nearest even). Arithmetic goes through float (__bfloat162float).
#ifndef CUDA2AIE_CUDA_BF16_H
#define CUDA2AIE_CUDA_BF16_H
#include "hip/hip_fp_types.h"

typedef __hip_bfloat16 __nv_bfloat16;
typedef __hip_bfloat16 nv_bfloat16;
static inline __nv_bfloat16 __float2bfloat16_rn(float f) { return __float2bfloat16(f); }
#endif
