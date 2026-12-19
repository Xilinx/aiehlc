/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// aiednn micro-kernel: block-local steps of the 3x3 stride-1 band conv template kernels
// (src/aiednn/engine/conv2d/conv3x3_band_kernel.cc). They work on blocks already in core memory: no load_buffer, no
// DMA, no layer constant; sizes are arguments. Macros, so the kernel text is the statement sequence itself.
// The AIE API (chess) or src/mlir/runtime/aie_api_x86emu.h (x86) is included first.
#ifndef AIEDNN_MICRO_CONV3X3_BAND_H
#define AIEDNN_MICRO_CONV3X3_BAND_H

/* N bytes (a multiple of 32) from SRC to DST, both 32-byte aligned */
#define AIEDNN_C3_COPY(DST, SRC, N)                                                                                    \
    for (int k = 0; k < (N); k += 32)                                                                                  \
        aie::store_v((DST) + k, aie::load_v<32>((SRC) + k));

/* bytes [A, B) of DST := 0 (the slack behind a band row: the overhang of the last 8-px tile reads it) */
#define AIEDNN_C3_ZERO(DST, A, B)                                                                                      \
    for (int k = (A); k < (B); k += 32)                                                                                \
        aie::store_v((DST) + k, aie::zeros<int8_t, 32>());

/* requantize the 64-lane accumulator RR of one 8-px tile with the plane constants PK into DST (64 bytes): two
   32-lane halves (4 px x 8 channels each); EPT is the epilogue policy (conv_epilogue.h) */
#define AIEDNN_C3_REQ(EPT, RR, PK, DST)                                                                                \
    for (int hh = 0; hh < 2; hh++)                                                                                     \
        aie::store_v((DST) + hh * 32, EPT::requant(RR.extract<32>(hh), PK));

/* the fused add of one plane row SC (N bytes, requantized and activated) with the addend row AR, in place */
#define AIEDNN_C3_ADDROW(EPT, SC, AR, N, AK)                                                                           \
    for (int i = 0; i < (N); i += 32)                                                                                  \
        aie::store_v((SC) + i, EPT::add(aie::load_v<32>((SC) + i), aie::load_v<32>((AR) + i), AK));

#endif // AIEDNN_MICRO_CONV3X3_BAND_H
