// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// gemm_engine_test: the single-member program of the family gemm_engine -- ONE `matmul` layer of a network
// description (C[M x N] = A[M x K] . B[N x K]^T, int8, the low byte of every int32 sum out) as an instance of the
// kernel template gemm_engine<MDIM, NDIM, KDIM, MCOLS, RING, KEEP, PARTS> (gemm_engine.cc).
//
// The family is registered by its description file alone (gemm_engine.template.json, "registered": "scan"): the
// single-member generator net_gen2.py copies this file and gemm_engine.cc into the member directory, and the
// family's data generator gemm_engine_gen_data.py writes beside them
//   gemm_engine_layer.cc   the instance: GEF_M / GEF_N / GEF_K / GEF_MCOLS / GEF_RING / GEF_KEEP / GEF_PARTS
//   gemm_engine_data.h     the layer's input, weight and golden output
//   gemm_engine_test.h     the host side (packing, DDR layout, timed launches, the check of every byte of C)
// The program is the one of app/kernelonly/gemm_plan/template/gemm_template.cc (same pragmas, same launch) with the
// layer's own data. Build defines: GEF_LAUNCHES (timed launches, default 8), GEF_PART_START (the partition's first
// column, default 2), GEF_FLOW_N (the flow's image count; not read: one launch computes all M rows).
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma control_plan_op_control_packet
#pragma control_packet_mode(aot)
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel

#ifndef GEF_LAUNCHES
#define GEF_LAUNCHES 8
#endif
#ifndef GEF_PART_START
#define GEF_PART_START 2 /* the control-packet column; the mesh is right of it */
#endif
// the instance (plain defines: template arguments are folded from the source text)
#include "gemm_engine_layer.cc"
// the template (kernel only: aie::load_buffer / store_buffer with the dataflow options)
#include "gemm_engine.cc"

void __Runtime_ctrl_high_throughput_enable(int on);
void __Runtime_ctrl_pmap_enable(int on);

// One launch: the partition (the control-packet column + the 4 x GEF_MCOLS mesh) and the instance.
static void gef_run(int8_t *A, int8_t *B, int8_t *C) {
    __Runtime_ctrl_high_throughput_enable(1);
    __Runtime_ctrl_pmap_enable(0);
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({GEF_PART_START, GEF_PART_START + GEF_MCOLS, 0, 6}, 4, GEF_MCOLS);
    gemm_engine<GEF_M, GEF_N, GEF_K, GEF_MCOLS, GEF_RING, GEF_KEEP, GEF_PARTS><<<mesh>>>(A, B, C);
}

#include "gemm_engine_data.h"
#include "gemm_engine_test.h"
int main() { return gef_main(gef_run, GEF_LAUNCHES, GEF_PART_START, gef_a, gef_b, gef_gold); }
