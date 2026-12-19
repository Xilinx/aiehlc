// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// decode_engine_test: the single-member program of the family decode_engine -- ONE `decode_gemv` layer of a network
// description (y[4][R] fp32 = W[R][K] int4 with bf16 row scales . x[4][K] int8 with fp32 scales) as one GEMV launch
// of the kernel template decode_engine<MODES, KDIM, MROWS, MCOLS, UB, CMAJ> (decode_engine.cc), GEMV mode only
// (MODES = 1) on a 4 x 4 mesh.
//
// The family is registered by its description file alone (decode_engine.template.json, "registered": "scan"): the
// single-member generator net_gen2.py copies this file and decode_engine.cc into the member directory, and the
// family's data generator decode_engine_gen_data.py writes beside them
//   decode_engine_layer.cc   the instance: DGF_K / DGF_U / DGF_ROWS
//   decode_engine_data.h     the layer's weights and x in the kernel's layout, the golden y
//   decode_engine_test.h     the host side (DDR layout, timed launches, the check of every value of y)
// The pragmas and the launch are those of the Qwen application's 4 x 4 mesh (app/kernelonly/qwen/qwen_common.cc);
// the application itself -- the persistent kernel driven launch by launch, the attention mode -- is not a layer.
// Build defines: DGF_LAUNCHES (timed launches, default 8), DGF_PCOL (the partition's first column, default 2),
// DGF_FLOW_N (the flow's image count; not read: one launch computes the layer's 4 tokens).
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma control_plan_op_control_packet
#pragma control_packet_mode(aot)
#pragma KERNELCONFIGOFFLOAD
#pragma persistent_kernel

#ifndef DGF_LAUNCHES
#define DGF_LAUNCHES 8
#endif
#ifndef DGF_PCOL
#define DGF_PCOL 2 /* the control-packet column; the mesh is right of it */
#endif
// the instance (plain defines: template arguments are folded from the source text)
#include "decode_engine_layer.cc"
// the template
#include "decode_engine.cc"

void __Runtime_ctrl_high_throughput_enable(int on);
void __Runtime_ctrl_pmap_enable(int on);

// One launch: the partition (the control-packet column + the 4 x 4 mesh) and the instance, GEMV mode only.
static void dgf_run(int8_t *w, int8_t *x, int8_t *y) {
    __Runtime_ctrl_high_throughput_enable(1);
    __Runtime_ctrl_pmap_enable(0);
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({DGF_PCOL, DGF_PCOL + 4, 0, 6}, 4, 4);
    decode_engine<1, DGF_K, 4, 4, DGF_U, 0><<<mesh>>>(w, x, y);
}

#include "decode_engine_data.h"
#include "decode_engine_test.h"
int main() { return dgf_main(dgf_run, DGF_LAUNCHES, dgf_w, sizeof dgf_w, dgf_x, sizeof dgf_x, dgf_gold); }
