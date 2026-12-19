/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * YOLO engine max-pool layers 44 / 45 / 46 (windows 5 / 9 / 13) as one compiler-generated in-place kernel on its own
 * partition (columns POOL3_COL0 .. +3, runtime mesh id POOL3_MESH_ID), reading and writing the engine's P8 batch
 * buffer 34 in place (p8pool3_kernel.cc). No weights, no host copy.
 *   ye_gen_pool3_launch(x)            one image (the plan's first launch)
 *   ye_gen_pool3_group(x, xs, n)      n images in ONE launch group: image i at x + i * xs
 * No main(): build with app/kernelonly/yolo/gen/build_gen_pool3.sh (aiehlc archives libye_gen_pool3.a).
 * Columns 15..26 need the 36-column PDI (AIEHLC_PALMYRA_COLS=36 at library build time).
 ******************************************************************************/
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel
#ifndef POOL3_COL0
#define POOL3_COL0 15    /* first column of the partition (the engine's is 2..6, layer 59's 7..10, layer 43's 11..14) */
#endif
#ifndef POOL3_MESH_ID
#define POOL3_MESH_ID 8  /* runtime partition id (the engine's is 0, 5 / 6 / 7 the other generated layers) */
#endif
#include "p8pool3_kernel.cc"

void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);

static void pool3_run(int8_t *x) {
    aieSetDevice(0);
    aieArray device;
    device.nextMeshId = POOL3_MESH_ID;
    aieMesh mesh = device.partition({POOL3_COL0, POOL3_COL0 + 3, 0, 6}, 4, 4);
    layer_pool3<<<mesh>>>(x, x); /* the output is planes of the same buffer: layout offsets are from x */
}

// One image: x = buffer 34's image (planes 0..31 read, planes 32..127 written).
void ye_gen_pool3_launch(int8_t *x) {
    pool3_run(x);
}

// n images in one launch group: image i at x + i * xs (the engine's batch buffer, one stride apart).
void ye_gen_pool3_group(int8_t *x, long xs, int n) {
    __Runtime_plan_image_buffer(NULL, 0);
    __Runtime_plan_image_buffer(x, (size_t)xs); /* one range: input and all three outputs lie in buffer 34 */
    __Runtime_plan_image_group(n);
    pool3_run(x);
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
}
