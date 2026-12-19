// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// gemm_engine at C[512 x 512] = A[512 x 512] . B[512 x 512]^T, int8, on a 4 x 4 mesh (N = 2 x columns x 64).
// The program is ../gemm_template.cc; this entry only picks the shape and A's ring (README.md: measured figures).
#define GP_M 512
#define GP_N 512
#define GP_K 512
#define GP_HW_COLS 4
#define GT_RING 8 /* (M / 128) x (K / 128) chunks per column stream, divided in pairs of RING buffers */
#include "../gemm_template.cc"
