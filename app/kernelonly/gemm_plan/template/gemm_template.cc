// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// How to use an aiednn kernel template: the int8 GEMM template gemm_engine (src/aiednn/engine/gemm/gemm_engine.cc)
// instantiated for one shape and launched from a complete program (README.md in this folder).
//
// This file is the program; the shape folders (gemm_512/, gemm_1024/, gemm_4096/) are the build entries: each sets
// GP_M / GP_N / GP_K / GP_HW_COLS / GT_RING and includes this file. aiehlc resolves quoted includes from the entry's
// folder, so the paths below are written from a shape folder (../../common = app/kernelonly/gemm_plan/common).
//
// Three things make a template program:
//   1. the pragmas of the build (how the kernel is loaded and launched) -- the same as step 7 of this example;
//   2. #include the template's .cc: aiehlc splices it into this source and instantiates gemm_engine<...> for every
//      <<<mesh>>> launch of it, on the source text (template arguments may be integers or #defines);
//   3. the host program: data, DDR layout, launches, check -- here the gemm_plan host driver (../../common).
//
// Build and run one shape: bash app/kernelonly/gemm_plan/template/gemm_1024/run.sh -board vek385-6 -host gomphus6
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma control_plan_op_control_packet
#pragma control_packet_mode(aot)
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel

// The shape and the knobs: GP_M / GP_N / GP_K / GP_HW_COLS (set by the shape folder's entry; gemm_plan_config.cc
// defaults 7680 x 512 x 2560 on 4 x 4) and the template's dataflow knobs below. Template arguments are folded from the
// source's #defines as text (not through #if chains), so the knobs are plain defines; the host driver sees the same
// values.
#ifndef GT_RING
#define GT_RING 10 /* A's MemTile ring: must divide (M / 128) x (K / 128) / 2, e.g. 8 for 4096 x 512 x 4096 */
#endif
#ifndef GT_KEEP
#define GT_KEEP 1 /* B weight-resident in the MemTiles (its slice N / columns x K must fit 512 KB) */
#endif
#ifndef GT_PARTS
#define GT_PARTS 2 /* bank-split chunks */
#endif
#define GP_RING GT_RING
#define GP_KEEP GT_KEEP
#define GP_PARTS GT_PARTS
#include "../../common/gemm_plan_config.cc"

// 2. the template (kernel only: aie::load_buffer / store_buffer with the dataflow options)
#include "../../../../../src/aiednn/engine/gemm/gemm_engine.cc"

void __Runtime_ctrl_high_throughput_enable(int on);
void __Runtime_ctrl_pmap_enable(int on);
void __Runtime_buffer_device_written(void *ptr, size_t size);
void *__Runtime_alloc_uncached(size_t bytes);

// One launch: the partition (the control-packet column + the 4 x GP_HW_COLS mesh) and the instance.
static void gemm_ka_run(int8_t *A, int8_t *B, int8_t *C) {
    __Runtime_ctrl_high_throughput_enable(1);
    __Runtime_ctrl_pmap_enable(0);
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({GP_PART_START, GP_PART_START + GP_HW_COLS, 0, 6}, GP_HW_ROWS, GP_HW_COLS);
    gemm_engine<GP_M, GP_N, GP_K, GP_HW_COLS, GT_RING, GT_KEEP, GT_PARTS><<<mesh>>>(A, B, C);
}

// 3. the host program (main): data, packing, aiehlc_plan_arrange, timed launches, AIE clock, golden check
#include "../../common/gemm_plan_host.h"
#ifdef GT_NSLICES /* a GEMM wider than the instance: GT_NSLICES launches, one B / C slice each */
#include "../../common/gemm_nslice_host.h"
int main() { return gemm_nslice_main(); }
#else
int main() { return gemm_plan_main(); }
#endif
