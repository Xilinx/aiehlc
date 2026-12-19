// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// gemm_engine at C[1024 x 1024] = A[1024 x 1024] . B[1024 x 1024]^T, int8, on a 4 x 8 mesh (N = 2 x columns x 64).
// The program is ../gemm_template.cc; this entry only picks the shape and A's ring (README.md: measured figures).
#define GP_M 1024
#define GP_N 1024
#define GP_K 1024
#define GP_HW_COLS 8
#define GT_RING 8 /* (M / 128) x (K / 128) chunks per column stream, divided in pairs of RING buffers */
#include "../gemm_template.cc"
