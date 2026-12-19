/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * A YOLO engine layer run by a compiler-generated kernel (plan L5,
 * doc/design/program_scope.md section 15): the 2x nearest upsample of yolo26m
 * (layer 57, `up88`, 512 x 20 x 20 -> 512 x 40 x 40) as a kernel-only kernel on
 * its OWN partition (mesh on columns YG_COL0 .. YG_COL0 + 3), built as a library and
 * linked into the engine. The engine launches it image by image while its own
 * partition still runs the layer that produces the input (eng/host.cc, YE_GEN_UP).
 *
 * The tensors are the engine's buffers as they are ("P8": [CB][H + 2][row
 * pitch] int8, 8 channels per pixel, a 1-pixel zero-point border, rows padded
 * to a multiple of 64 bytes):
 *     z[cb][r][p] = x[cb][(r + 1) / 2][(p + 1) / 2]
 * Channel blocks by the linear core index (mesh row * 4 + mesh column), YG_PPC
 * planes per core. The input is broadcast along the mesh row, YG_LP planes per
 * block (a core uses the blocks that are its own and only receives the others), so a
 * row's stream reads the tensor in its own order; a core's output planes lie back
 * to back, so the tile-major output is the tensor's own order too. No host copy.
 *
 * No main(): aiehlc archives libye_gen_up.a (app/kernelonly/yolo/gen/build_gen.sh).
 ******************************************************************************/
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel
#define YG_CB 64 // channel blocks (C / 8)
#define YG_H 20 // input rows = input pixels per row (without the border)
#define YG_IP 24 // input row pitch, pixels
#define YG_OP 48 // output row pitch, pixels
#define YG_LP 4 // planes per load
#define YG_SR 21 // output rows per store
#ifndef YG_COL0
#define YG_COL0 7 // first column of the partition = first mesh column (no control spine: MMIO configuration)
#endif
#define YG_MESH_ID 5 // runtime partition id (the engine's is 0)
#define YG_IR (YG_H + 2)     // input rows per plane
#define YG_IB (YG_IP * 8)    // bytes per input row
#define YG_OR (2 * YG_H + 2) // output rows per plane
#define YG_OB (YG_OP * 8)    // bytes per output row
#define YG_PPC (YG_CB / 16)  // planes per core
#define OPTS_ROW {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 2}

#include "ye_gen_up_kernel.cc"

// One image: x = the input planes ([YG_CB][YG_IR][YG_IB]), z = the output planes ([YG_CB][YG_OR][YG_OB]), both in
// the engine's buffers. The first call sets up the partition and loads the (persistent) kernel.
void ye_gen_up_launch(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    device.nextMeshId = YG_MESH_ID;
    aieMesh mesh = device.partition({YG_COL0, YG_COL0 + 3, 0, 6}, 4, 4);
    layer_up<<<mesh>>>(x, z);
}
// the geometry this library was built for (the engine refuses another layer shape)
void ye_gen_up_geometry(int *cb, int *in_plane, int *out_plane) {
    *cb = YG_CB, *in_plane = YG_IR * YG_IB, *out_plane = YG_OR * YG_OB;
}
