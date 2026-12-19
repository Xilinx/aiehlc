/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * YOLO engine layer 59 (model.13.m.0.cv1: 1x1 conv 256 -> 128, 40 x 40, SiLU) as a compiler-generated kernel on its
 * OWN partition (columns CV_COL0 .. CV_COL0 + 3), reading and writing the engine's P8 batch buffers IN PLACE:
 * the kernel of p8_cv_kernel.cc (#pragma aie_layout), no host copy. The engine's layer 58 writes buffer 44 blocks
 * 0..63; layer 59 reads blocks 32..63 of it (x), and writes blocks 0..15 of buffer 45 (z).
 *
 * Two entries (engine: eng/host.cc, -DYE_GEN_CV=59):
 *   ye_gen_cv59_launch(x, z)            one image (the plan's first launch must be this one)
 *   ye_gen_cv59_group(x, xs, z, zs, n)  n images in ONE launch group: image i at x + i * xs and z + i * zs
 * The weights and the layer's constants (cv2_data.h, cv2_params.h: layer59.npz) are packed for this kernel once, at
 * the first launch, and kept in the library (first version: no weight argument).
 *
 * No main(): aiehlc archives libye_gen_cv59.a (app/kernelonly/yolo/gen/build_gen_cv.sh).
 ******************************************************************************/
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel
#define CV_COL0 7   /* first column of the partition (the engine's own is columns 2..6) */
#define CV_MESH_ID 6 /* runtime partition id (the engine's is 0, the upsample library's 5) */

#include "cv2_data.h" /* cv2_w: the layer's packed weights (cv1_gen_data.py --cv2 from layer59.npz) */
/* RING_X: the input's MemTile ring depth (--define RING_X=N; default 4 = the ring-4 kernel of p8_cv_r_kernel.cc,
 * 1 = the ring-1 build the engine used before). The kernel is p8_cv_kernel.cc with that one parameter. */
#ifndef RING_X
#define RING_X 4
#endif
#include "p8_cv_r_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
#if __has_include("aiehlc_plan.h") // aiehlc_plan_arrange(arg, src, dst): the DDR order of stream arg (the library's
#include "aiehlc_plan.h"           // host.cc does not include it; the build directory has it)
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

static int8_t *g_cv_w; // the weights in the plan's DDR order (the kernel's w port), made at the first launch

static void cv_prepare(void) {
    if (g_cv_w)
        return;
    g_cv_w = (int8_t *)__Runtime_alloc_uncached((size_t)4 * 8192 * 4);
    aiehlc_plan_arrange(1, cv2_w, g_cv_w);
}

#ifdef CV_TIMERS /* -DCV_TIMERS: the partition and launch split of each call, read by the engine (YE_GEN_TIMERS) */
#include "xiltimer.h"
double ye_gen_cv59_us[2];
#define CV_T(i) XTime tt_##i; XTime_GetTime(&tt_##i)
#define CV_ADD(k, a, b) ye_gen_cv59_us[k] += 1e6 * (double)((b) - (a)) / COUNTS_PER_SECOND
#endif
static void cv_run(int8_t *x, int8_t *z) {
#ifdef CV_TIMERS
    CV_T(0);
#endif
    aieSetDevice(0);
    aieArray device;
    device.nextMeshId = CV_MESH_ID;
    aieMesh mesh = device.partition({CV_COL0, CV_COL0 + 3, 0, 6}, 4, 4);
#ifdef CV_TIMERS
    CV_T(1);
#endif
    layer_p8<<<mesh>>>(x, g_cv_w, z);
#ifdef CV_TIMERS
    CV_T(2);
    CV_ADD(0, tt_0, tt_1);
    CV_ADD(1, tt_1, tt_2);
#endif
}

// One image: x = planes 32..63 of the input buffer (as 32 planes), z = planes 0..15 of the output buffer.
void ye_gen_cv59_launch(int8_t *x, int8_t *z) {
    cv_prepare();
    cv_run(x, z);
}

// n images in one launch group: image i reads x + i * xs and writes z + i * zs (the engine's batch buffers,
// one stride apart). The group state is set for this launch only and cleared after it.
void ye_gen_cv59_group(int8_t *x, long xs, int8_t *z, long zs, int n) {
    cv_prepare();
    __Runtime_plan_image_buffer(NULL, 0);
    __Runtime_plan_image_buffer(x, (size_t)xs);
    __Runtime_plan_image_buffer(z, (size_t)zs);
    __Runtime_plan_image_group(n);
    cv_run(x, z);
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
}
