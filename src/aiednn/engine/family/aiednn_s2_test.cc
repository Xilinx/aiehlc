/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// aiednn_s2: single member of the AIEDNN 3x3 stride-2 template (src/aiednn/engine/conv3x3_s2.py; kernels
// conv2d/conv3x3_s2_kernel.cc, conv3x3_s2_row_kernel.cc, conv3x3_s2_any_kernel.cc).
//
// The member's program is generated per layer: net_gen2.py copies this file into the member directory under the
// name the family's FAMILIES entry gives its test, and the family's data generator (aiednn_s2_gen_data.py) then
// writes the program over it -- the kernel prologue with the layer record, the template text verbatim, the launch
// with the instance's template arguments as literals and the self-checking main() of
// src/aiednn/engine/test/conv3x3_s2a_test.h. The launch arguments are literals of the layer, so there is no
// layer-independent text to keep here; a build of this file as it is means the generator did not run.
#error "aiednn_s2_test.cc: placeholder; aiednn_s2_gen_data.py <layerNNN.npz> <dir> writes the member's program"
