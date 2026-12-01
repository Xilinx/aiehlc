/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// qwen small-M int4 GEMM on the 4 x 4 mesh: one launch is y[4096 rows][M] = W[4096 x 4096] . x[M x 4096]
// with W in the qwen blob's Q4G64 layout (src/APP/qwen/engine/qwen_blob.h): per row block of 16 rows,
// 4 chunks of 16 K-groups (64 K each), a chunk = 16 x 512 B int4 tiles then 16 x 32 B bf16 row scales.
// Core c (mesh row-major) owns row blocks c * QG_U .. c * QG_U + QG_U - 1: its weights are one contiguous
// range, streamed once. x (M tokens, int8 per 64 with a float scale) is held by every core, in two halves of
// 32 K groups each: int8 tiles [32 groups][4][M][16] (8192 B), then the scales [32 groups][M] fp32 (512 B).
// y per row block: [M][16] fp32. The math is qw_matmul_cpu's: per group int32 sum, times w_scale x x_scale.
// The qwen_gemv kernel and its launch function, no main(): aiehlc archives it as libqwen_gemv_lib.a, which the
// qwen board app links (build steps: src/APP/qwen/README.md).
#include "qwen_gemv_host.h"
#include "qwen_gemv_kernel.cc"

/* cores of the mesh: core c writes y's row blocks c x (256 / cores) .. -- what a y ring is indexed by */
extern "C" int qwen_gemv_cores(void) { return QG_MR * QG_MC; }

/* x for one launch, as the plan reads it: one prepared copy `x` (QG_XB bytes) put where the plan's shim BDs read
 * it (the generated aiehlc_plan_arrange, operand 1: a copy per broadcast stream -- the mesh shape decides how many).
 * `dst` holds QG_XMAX_COPIES x QG_XB bytes. Returns the bytes written (what the caller flushes). */
#define QG_XMAX_COPIES 16
extern "C" int qwen_gemv_put_x(const int8_t *x, int8_t *dst) {
    static int bytes = 0;
    if (!bytes) { /* the copy count: arrange a marked source into a marked buffer once and see what it wrote */
        static int8_t probe_src[QG_XB], probe_dst[QG_XMAX_COPIES * QG_XB];
        memset(probe_src, 0x5A, sizeof probe_src);
        memset(probe_dst, (int8_t)0xA5, sizeof probe_dst);
        aiehlc_plan_arrange(1, probe_src, probe_dst);
        int n = 0;
        while (n < QG_XMAX_COPIES && probe_dst[n * QG_XB] == 0x5A && probe_dst[n * QG_XB + QG_XB - 1] == 0x5A)
            n++;
        bytes = n * QG_XB;
    }
    aiehlc_plan_arrange(1, x, dst);
    return bytes;
}

/* n consecutive launches of one matrix in one host call: w is the group's weights in aiehlc_plan_arrange_group's
 * layout (the blob's launch group), x the same for all, y a ring of launches (__Runtime_plan_out_ring). The very
 * first launch of the library must be a plain one (it starts the cores). */
void __Runtime_plan_group(int n, void *base, size_t image, size_t region);
extern "C" void qwen_gemv_launch_group(int8_t *w, int8_t *x, int8_t *y, int n) {
    __Runtime_plan_group(n, w, (size_t)QG_NCH * QG_CB, (size_t)AIEHLC_PLAN_GROUP_REGION(0));
    qwen_gemv_launch(w, x, y);
    __Runtime_plan_group(0, 0, 0, 0);
}
