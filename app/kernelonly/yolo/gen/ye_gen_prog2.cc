/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * YOLO engine layers 59 and 43 as ONE generated program on ONE partition (columns P2L_COL0 .. P2L_COL0 + 3, runtime
 * mesh id P2L_MESH_ID): the kernels of ye_gen_cv59.cc (p8_cv_r_kernel.cc, layer_p8) and ye_gen_cv43.cc
 * (p8w_kernel.cc, layer_p8w) in one source, built with --single-elf: one core ELF (a mode word selects the member),
 * one persistent plan per member, and #pragma kernel_program_disjoint -- the two plans hold disjoint MemTile / shim
 * resources, so a switch rewrites neither tile program and layer 43's kept weights stay in their MemTiles. Both
 * read and write the engine's P8 batch buffers in place (#pragma aie_layout), as the two one-layer libraries do.
 *
 * The entries have the names of the one-layer libraries (the engine's generated-layer table calls them; build the
 * engine with -DYE_GEN_PROG2 instead of -DYE_GEN_CV59 -DYE_GEN_CV43: both rows then share one plan context):
 *   ye_gen_cv59_launch(x, z) / ye_gen_cv59_group(x, xs, z, zs, n)
 *   ye_gen_cv43_launch(x, z) / ye_gen_cv43_group(x, xs, z, zs, n)
 * Each layer's first launch must be its plain one (image 0). Weights and constants as in the one-layer libraries.
 *
 * No main(): aiehlc archives libye_gen_prog2.a:
 *   GEN_ENTRIES="cv59 cv43" bash app/kernelonly/yolo/gen/build_gen_cv.sh prog2 <out dir> --single-elf
 * Standalone check of the same program (alternating per batch, every byte checked): gen/prog2_test.cc.
 ******************************************************************************/
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel
#pragma kernel_program_disjoint
#ifndef P2L_COL0
#define P2L_COL0 7    /* first column of the partition (the engine's own is columns 2..6) */
#endif
#ifndef P2L_MESH_ID
#define P2L_MESH_ID 6 /* runtime partition id (the engine's is 0) */
#endif

#include "cv2_data.h"  /* cv2_w: layer 59's packed weights */
#include "p8w_data.h"  /* p8w_w: layer 43's weights (p8w_in / p8w_ref unused here) */
#include "p8_cv_r_kernel.cc" // layer_p8 (layer 59); its prologue is cv2_params.h + aiehlc_lut8.h
#include "p8w_kernel.cc" // layer_p8w (layer 43); its prologue is p8w_params.h

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange_layer_p8(int arg, const void *src, void *dst);
void aiehlc_plan_arrange_layer_p8w(int arg, const void *src, void *dst);
#endif

static int8_t *g_p2l_w59, *g_p2l_w43; // the weights in each plan's DDR order, made at the first launch

static void p2l_prepare(void) {
    if (g_p2l_w59)
        return;
    g_p2l_w59 = (int8_t *)__Runtime_alloc_uncached((size_t)4 * 8192 * 4);
    aiehlc_plan_arrange_layer_p8(1, cv2_w, g_p2l_w59);
    const int nblk = 4 * 40; /* layer 43: 4 groups x (5 rows x 8 planes) blocks of 4096 B (p8w_test.cc) */
    int8_t *wrep = (int8_t *)malloc((size_t)nblk * 4096);
    for (int pm = 0; pm < 4; pm++)
        for (int r = 0; r < 5; r++)
            for (int j = 0; j < 8; j++)
                memcpy(wrep + ((long)pm * 40 + r * 8 + j) * 4096, &p8w_w[(pm * 8 + j) * 4096], 4096);
    g_p2l_w43 = (int8_t *)__Runtime_alloc_uncached((size_t)nblk * 4096);
    aiehlc_plan_arrange_layer_p8w(1, wrep, g_p2l_w43);
    free(wrep);
}

static void p2l_run(int k, int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    device.nextMeshId = P2L_MESH_ID;
    aieMesh mesh = device.partition({P2L_COL0, P2L_COL0 + 3, 0, 6}, 4, 4);
    if (k == 0)
        layer_p8<<<mesh>>>(x, g_p2l_w59, z);
    else
        layer_p8w<<<mesh>>>(x, g_p2l_w43, z);
}

static void p2l_group(int k, int8_t *x, long xs, int8_t *z, long zs, int n) {
    p2l_prepare();
    __Runtime_plan_image_buffer(NULL, 0);
    __Runtime_plan_image_buffer(x, (size_t)xs);
    __Runtime_plan_image_buffer(z, (size_t)zs);
    __Runtime_plan_image_group(n);
    p2l_run(k, x, z);
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
}

// Layer 59: x = planes 32..63 of the input buffer (as 32 planes), z = planes 0..15 of the output buffer.
void ye_gen_cv59_launch(int8_t *x, int8_t *z) {
    p2l_prepare();
    p2l_run(0, x, z);
}
void ye_gen_cv59_group(int8_t *x, long xs, int8_t *z, long zs, int n) { p2l_group(0, x, xs, z, zs, n); }

// Layer 43: x = the whole input buffer image (64 planes), z = the output buffer image (planes 0..31 written).
void ye_gen_cv43_launch(int8_t *x, int8_t *z) {
    p2l_prepare();
    p2l_run(1, x, z);
}
void ye_gen_cv43_group(int8_t *x, long xs, int8_t *z, long zs, int n) { p2l_group(1, x, xs, z, zs, n); }
