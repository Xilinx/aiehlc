/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Plan search for kernel-only kernels, inside the compiler.
 *
 *   #pragma kernel_autotune(TR, 4, 8, 16, 32)     // TR: a macro the kernels use (block rows, ...)
 *
 * The pragma line becomes `#define TR <best>`. For every candidate value (the product over several
 * pragmas) the compiler does what a build would do with that value up to the kernel analysis: fuses
 * (aie_fuse), traces every kernel-only kernel on the launch mesh, and takes each port's block sequence.
 * A candidate is ILLEGAL when the analysis or the fusion proof fails or the port buffers do not fit the
 * core's data memory; the legal ones are ranked by a launch cost model over what the trace gives for any
 * operator kind: blocks per core (a lock handshake and a DMA turn each), bytes through the shim input
 * streams and bytes written back. The model does not know the kernel's compute time; it is the same
 * work for every candidate, so it does not change the ranking. Constants: calibrated on palmyra-14
 * (doc/design/kernel_program.md "Plan search"), override with
 * AIEHLC_KTUNE_PARAMS="fixed=..,blk=..,in=..,out=.." (us, us per block, us per KB, us per KB).
 * `--define TR=8` (a #define of the macro before the pragma) fixes the value; the pragma is then dropped.
 ******************************************************************************/
#pragma once

#include <string>

namespace convautotile {

// Returns false with `err` set on an error (no legal candidate, bad pragma). `log` gets the ranking.
bool applyKernelAutotune(std::string &src, const std::string &srcDir, const std::string &srcName, std::string &log,
                         std::string &err);

} // namespace convautotile
