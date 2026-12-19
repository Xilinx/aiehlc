// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// ws16conv3x3.cc -- weight-stationary int8 3x3 convolution (stride 1, pad 1), 16 output channels per core, on 16
// cores, kernel-only (kernel: src/aiednn/engine/conv2d/conv3x3_ws16.cc). Shapes (--define):
//   (a) default            56 x 56 x 64 -> 64   (W16_H=56 W16_CI=64 W16_CO=64): 4 x 4 mesh, 83.2 % at N 32
//   (b) W16_H=14 W16_CI=256 W16_CO=256          14 x 14 x 256 -> 256: 2 x 8 mesh, 80.3 % at N 32
//   W16_N=<images per call> (default 32)
// Build (from the worktree root): source <Vitis>/settings64.sh;
//   AIEHLC_DM_MIN_STACK=2048 source script/aiehlc.sh --aie-version 5 --runtime-source-file
//   $PWD/example/aiednn/m3conv/ws16conv3x3.cc [--define W16_H=14 --define W16_CI=256 --define W16_CO=256]
// Run: USERNAME=<user> BOARDNAME=<board> PALIP=<board host> python3 script/test/apppaltest.py -y --netload
//   --lock-wait 1800 aout/worklocal/build/host
// The timed call (kitbench kb_t0 / kb_t1) is one launch: the N images' input rows DDR -> MemTile -> cores, the outputs
// cores -> DDR, the weights MemTile -> cores (DDR -> MemTile only in the 2 warm-up calls, {.keep}). Not timed: the host
// packing (w16_pack_x / w16_pack_w, aiehlc_plan_arrange), the output de-tiling (w16_got) and the check.
#include "../../../src/aiednn/engine/conv2d/conv3x3_ws16.cc"
#include "kitbench.h"

int main() {
    const int N = W16_N;
    const long xb = (long)N * W16_H * W16_W * W16_CI, wb = (long)W16_CO * 9 * W16_CI, xpb = w16_xp_bytes(N),
               wpb = w16_w_bytes(), zb = w16_z_bytes();
    int8_t *X = (int8_t *)malloc(xb), *Wt = (int8_t *)malloc(wb);
    int8_t *Xp = (int8_t *)malloc(xpb), *Wp = (int8_t *)malloc(wpb);
    int8_t *x2 = (int8_t *)__Runtime_alloc_uncached(2 * xpb), *w2 = (int8_t *)__Runtime_alloc_uncached(2 * wpb);
    int8_t *zt = (int8_t *)__Runtime_alloc_uncached(zb);
    if (!X || !Wt || !Xp || !Wp || !x2 || !w2 || !zt) {
        printf("W16 ERROR alloc\n");
        return 2;
    }
    kb_fill_i8(X, xb, 1);
    kb_fill_i8(Wt, wb, 2);
    w16_pack_x(X, Xp, N);
    w16_pack_w(Wt, Wp);
    aiehlc_plan_arrange(0, Xp, x2);
    aiehlc_plan_arrange(1, Wp, w2);
    memset(zt, 0, zb);
    __Runtime_buffer_device_written(zt, zb);
    printf("=== ws16conv3x3: N=%d %dx%dx%d -> %d, weight-stationary 16 co / core, %d x %d mesh ===\n", N, W16_H, W16_W,
           W16_CI, W16_CO, W16_MR, W16_MC);
    char name[64];
    snprintf(name, sizeof name, "ws16conv3x3_%dx%dx%d_%d", W16_H, W16_W, W16_CI, W16_CO);
    kb_t kb;
    kb_begin(&kb, name, (double)N * W16_H * W16_W * W16_CI * W16_CO * 9, N, 16, 512);
    const int calls = kb_total_calls();
    for (int it = 0; it < calls; it++) {
        if (it == calls - 1) { // the checked output is written by the last call
            memset(zt, 0x5A, zb);
            __Runtime_buffer_device_written(zt, zb);
        }
        kb_t0(&kb);
        w16_run(x2, w2, zt);
        kb_t1(&kb);
    }
    kb_end(&kb);
    w16_zt = zt;
    const int ok = kb_check_conv2d_i8(X, Wt, N, W16_H, W16_W, W16_CI, W16_CO, 3, 3, 1, 1, W16_SHIFT, w16_got, NULL);
    return ok ? 0 : 1;
}
