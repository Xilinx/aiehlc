/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// tutorial/perfoptmize step 6: + {.parts = 2}: each chunk's two row halves in different core memory banks, the
// two readers walking them in opposite order (fewer bank conflicts).
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma control_plan_op_control_packet
#pragma control_packet_mode(aot)
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel
#define GP_RING 2
#define GP_KEEP true
#define GP_PARTS 2
#include "../common/gemm_plan_body.cc"
