/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * YOLO engine layer 43 (model.9.cv1: 1x1 conv 512 -> 256 on 20 x 20, requant only) as a compiler-generated kernel on
 * its OWN partition (columns CV43_COL0 .. CV43_COL0 + 3, runtime mesh id CV43_MESH_ID), reading and writing the
 * engine's P8 batch buffers IN PLACE: the kernel of p8w_kernel.cc (#pragma aie_layout), no host copy.
 * The engine's layer 42 writes buffer 33 blocks 0..63 (x: the whole buffer); layer 43 writes planes 0..31 of
 * buffer 34 (z); planes 32..127 of buffer 34 are concat partners that must stay untouched.
 *
 * Two entries (engine: eng/host.cc, row of layer 43 in its generated-layer table):
 *   ye_gen_cv43_launch(x, z)            one image (the plan's first launch must be this one)
 *   ye_gen_cv43_group(x, xs, z, zs, n)  n images in ONE launch group: image i at x + i * xs and z + i * zs
 * The weights (p8w_data.h: p8w_w, the test arrangement of wf_test.cc) and the layer's constants (p8w_params.h) are
 * packed for this kernel once, at the first launch, and kept in the library (first version: no weight argument).
 *
 * Columns 11..14 need a 36-column PDI (AIEHLC_PALMYRA_COLS=36 at library build time, the 2MC palmyra PDI).
 * No main(): aiehlc archives libye_gen_cv43.a (app/kernelonly/yolo/gen/build_gen_cv.sh cv43 <out dir>).
 ******************************************************************************/
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel
#ifndef CV43_COL0
#define CV43_COL0 11    /* first column of the partition (the engine's is 2..6, the layer-59 library's 7..10) */
#endif
#ifndef CV43_MESH_ID
#define CV43_MESH_ID 7  /* runtime partition id (the engine's is 0, the upsample library's 5, layer 59's 6) */
#endif

#include "p8w_data.h"   /* p8w_w (weights), p8w_in / p8w_ref unused here */
#include "p8w_kernel.cc" // layer_p8w; its prologue is p8w_params.h (p8w_b, p8w_m)

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
#if __has_include("aiehlc_plan.h") // aiehlc_plan_arrange(arg, src, dst): the DDR order of stream arg
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

static int8_t *g_cv43_w; // the weights in the plan's DDR order, made at the first launch

/* the test arrangement (p8w_test.cc): output group pm, its 8 planes repeated for the 5 rows of each band */
static void cv43_prepare(void) {
    if (g_cv43_w)
        return;
    const int nblk = 4 * 40; /* 4 groups x (5 rows x 8 planes) blocks of 4096 B */
    int8_t *wrep = (int8_t *)malloc((size_t)nblk * 4096);
    for (int pm = 0; pm < 4; pm++)
        for (int r = 0; r < 5; r++)
            for (int j = 0; j < 8; j++)
                memcpy(wrep + ((long)pm * 40 + r * 8 + j) * 4096, &p8w_w[(pm * 8 + j) * 4096], 4096);
    g_cv43_w = (int8_t *)__Runtime_alloc_uncached((size_t)nblk * 4096);
    aiehlc_plan_arrange(1, wrep, g_cv43_w);
    free(wrep);
}

#ifdef CV43_TIMERS /* -DCV43_TIMERS: the partition and launch split of each call, read by the engine (YE_GEN_TIMERS) */
#include "xiltimer.h"
double ye_gen_cv43_us[2];
#define CV43_T(i) XTime tt_##i; XTime_GetTime(&tt_##i)
#define CV43_ADD(k, a, b) ye_gen_cv43_us[k] += 1e6 * (double)((b) - (a)) / COUNTS_PER_SECOND
#endif
static void cv43_run(int8_t *x, int8_t *z) {
#ifdef CV43_TIMERS
    CV43_T(0);
#endif
    aieSetDevice(0);
    aieArray device;
    device.nextMeshId = CV43_MESH_ID;
    aieMesh mesh = device.partition({CV43_COL0, CV43_COL0 + 3, 0, 6}, 4, 4);
#ifdef CV43_TIMERS
    CV43_T(1);
#endif
    layer_p8w<<<mesh>>>(x, g_cv43_w, z);
#ifdef CV43_TIMERS
    CV43_T(2);
    CV43_ADD(0, tt_0, tt_1);
    CV43_ADD(1, tt_1, tt_2);
#endif
}

// One image: x = the whole input buffer 33 image (64 planes), z = the output buffer 34 image (planes 0..31 written).
void ye_gen_cv43_launch(int8_t *x, int8_t *z) {
    cv43_prepare();
    cv43_run(x, z);
}

// n images in one launch group: image i reads x + i * xs and writes z + i * zs (the engine's batch buffers,
// one stride apart). The group state is set for this launch only and cleared after it.
void ye_gen_cv43_group(int8_t *x, long xs, int8_t *z, long zs, int n) {
    cv43_prepare();
    __Runtime_plan_image_buffer(NULL, 0);
    __Runtime_plan_image_buffer(x, (size_t)xs);
    __Runtime_plan_image_buffer(z, (size_t)zs);
    __Runtime_plan_image_group(n);
    cv43_run(x, z);
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
}
