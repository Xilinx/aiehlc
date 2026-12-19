/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Operator fusion of two kernel-only kernels, decided and proven by the compiler.
 *
 *   #pragma aie_fuse(conv, act)            // or aie_fuse(conv, act, name)
 *   __global__ void conv(... x, ... w, aie::port<output_window_int8 *, aie::shape<R, C>> t) { ... }
 *   __global__ void act (aie::port<input_window_int8 *, aie::shape<R, C>> t, ... lut, ... y) { ... }
 *
 * `conv` produces a tensor that `act` consumes. Launched one after the other the tensor travels core ->
 * DDR -> core. The fusion is legal when every core of the mesh loads, in `act`, exactly the blocks it
 * stored in `conv`, in the same order (the kernel analysis traces both kernels on the launch mesh and
 * gives each port's block sequence as an affine fit; the two fits must be equal) and the blocks a core
 * holds fit its data memory. Then the bodies run back to back in ONE kernel with the tensor in core
 * memory: block k stored by the producer is block k loaded by the consumer, so every byte the consumer
 * reads is the byte the producer wrote -- the fused kernel computes the same output as the two launches.
 * The bodies themselves are not changed, only the block calls on the fused tensor.
 *
 * The result is a plain kernel-only kernel `conv__act(x, w, lut, y)`; it goes through the kernel
 * analysis and the lowering like a hand-written one. When the proof fails the build stops and says which
 * condition does not hold.
 ******************************************************************************/
#pragma once

#include <string>
#include <vector>

namespace convautotile {

struct KernelFuseResult {
    bool found = false; // the source has an aie_fuse pragma
    bool ok = true;
    std::vector<std::string> errors;
    std::vector<std::string> notes;
};

// Fuse the kernels named by every `#pragma aie_fuse(producer, consumer[, name])` of `src` in place.
// No-op (found == false) for a source without the pragma.
KernelFuseResult fuseKernels(std::string &src, const std::string &srcDir, const std::string &srcName);

} // namespace convautotile
