// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// gemm_engine at C[4096 x 4096] = A[4096 x 4096] . B[4096 x 4096]^T, int8, on the 4 x 4 mesh: one instance has
// N = 2 x 4 x 64 = 512, so the GEMM is 8 launches of the 4096 x 512 x 4096 instance, one 512-row slice of B (and of C)
// each, A laid out once (../../common/gemm_nslice_host.h). B changes every launch, so the instance does not keep it
// (GT_KEEP 0). A 4 x 32 mesh (N 4096 in one launch) is not used: every column would read all of A (~600 GB/s at the
// peak), and aiehlc does not build that mesh. The program is ../gemm_template.cc (README.md: measured figures).
#define GP_M 4096
#define GP_N 512
#define GP_K 4096
#define GP_HW_COLS 4
#define GT_RING 8 /* (4096 / 128) x (4096 / 128) = 1024 chunks per column stream, in pairs of 8 buffers */
#define GT_KEEP 0
#define GT_NSLICES 8
#include "../gemm_template.cc"
