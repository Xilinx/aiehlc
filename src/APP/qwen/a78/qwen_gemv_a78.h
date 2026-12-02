/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* The qwen weight matmul on the A78 cores instead of the AIE: y[t][rows] = W . x[t][cols], W int4 (Q4G64), x int8
 * per 64, with NEON dot products, the row blocks split over the engine's worker cores (qw_model.par). The same
 * integer sums as the reference (qw_matmul_cpu); the fp32 scaled sum is added in the same order, unfused.
 * It reads the blob the CPU way (qw_q4_chunk): a blob without launch groups or DDR zones (the 4 x 4 mesh's). */
#ifndef QWEN_GEMV_A78_H
#define QWEN_GEMV_A78_H
#include "qwen_engine.h"
#ifdef __cplusplus
extern "C" {
#endif

#define QW_A78_COLS 4 /* token columns computed per pass over a row block's weights */

/* a qw_matmul_fn; ctx: the qw_model (its par runs the parts; NULL par: one core) */
void qw_matmul_a78(void *ctx, const qw_mat *w, const float *x, int n, float *y);
/* one matrix on random tokens against qw_matmul_cpu, timed for 1 and QW_A78_COLS columns; prints QW A78 lines.
 * Returns 0 when the results agree. */
int qw_a78_check(qw_model *m, const qw_mat *w, double (*now)(void));

#ifdef __cplusplus
}
#endif
#endif
