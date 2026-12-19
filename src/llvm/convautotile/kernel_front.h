/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Tensor-form kernels: the block-load programming model with typed tensors.
 *
 *   using Ifm = aie::tensor<int8_t, 224, 224, 3>;
 *   template <int OH_T = 7, int OW_T = 28, int OC_T = 16>
 *   __global__ aie::autotune<OH_T, {7, 14, 28}, OW_T, {14, 28, 56}, OC_T, {16, 32}>
 *   void conv2d(aie::in<Ifm> x_t, aie::in<Wgt> w_t, aie::out<Ofm> y_t) {
 *       auto w = aie::load_buffer(w_t, {...}, {...}, {.reuse = N});
 *       auto x = aie::load_buffer(x_t, {oh0 * S - P, ...}, {...}, {.pad = aie::pad_value::zero});
 *       auto y = aie::store_buffer(y_t, {...}, {...});
 *       ... x(i, j, c) ... y(i, j, k) = aie::saturate<int8_t>(acc);
 *   }   // x released, y committed at the end of their scope
 *   ...
 *   auto in = aie::alloc<Ifm>();  conv2d<<<mesh>>>(in, wt, out);
 *
 * lowerTensorForm rewrites such a source into the kernel-only form
 * (kernel_trace.h) that inferKernelOnly derives and verifies the DMA of:
 *
 *   1. the kernel is traced in its OWN coordinates (pass A, traceLogical):
 *      out-of-tensor blocks without .pad, data used without load / after its
 *      scope, {.reuse} vs the stores made while the block is held, ...;
 *   2. the traced footprint fixes the DDR layout: zero border = how far the
 *      .pad loads reach outside the tensor, channel dim aligned to 4 bytes;
 *   3. the kernel is rewritten into that staged layout (offsets shifted by the
 *      border, channel extent aligned, block views, explicit release / commit)
 *      and checked again by inferKernelOnly (pass B);
 *   4. aie::autotune: every candidate is lowered and checked the same way, and
 *      the legal one the convautotile cost model ranks fastest is kept;
 *   5. host: aie::tensor / aie::alloc, and each launch stages its inputs into
 *      the padded / aligned layout before the DMA reads them.
 *
 * Source lines are preserved, so every diagnostic names the user's line.
 * Design: doc/design/op_mapping_programming_model.md, "Tensor form".
 ******************************************************************************/
#pragma once

#include "memtile_view.h"
#include <map>
#include <string>
#include <vector>

namespace convautotile {

struct TensorFormResult {
    bool found = false; // the source has a tensor-form __global__ kernel
    bool ok = true;
    std::vector<std::string> errors, notes;
    std::string report;
};

// Lower every tensor-form kernel of `src` (in place) into the kernel-only form.
TensorFormResult lowerTensorForm(std::string &src, const std::string &srcDir, const std::string &srcName);

// Host side of a MemTile-resident chain (simplechain_memtile.cc):
//   int8_t *t8 = (int8_t *)__Runtime_AllocMemTile(M * N);    // no DDR behind it
//   matmul<<<mesh>>>(A, B, t8, M, N, K);  mul2<<<mesh>>>(t8, B, D, M, N, K);
// A launch argument may also be `t8 + <constant>` (a band of the tensor, convchain_p1.cc).
// The allocations, the launches in program order, and every other host
// mention of a resident tensor (a host read / write: illegal, there is no DDR
// copy to read). trace_routing.h analyzeMemTileChain checks the chain.
struct MemTileAlloc {
    std::string var, bytesExpr;
    long bytes = -1; // -1: not an integer constant expression
    int line = 0;
    int elem_bytes = 1; // of the pointer type it is cast to ((uint8_t *) 1, (uint16_t *) 2, (int32_t *) 4):
                        // a launch argument `t8 + n` is n * elem_bytes bytes into the tensor
};
struct HostLaunch {
    std::string kernel;
    int line = 0;
    std::vector<std::string> args;
};
struct HostUse {
    std::string var, text; // text: the source line
    int line = 0;
};
struct MemTileHost {
    bool found = false; // some __Runtime_AllocMemTile(...) is assigned to a variable
    std::vector<MemTileAlloc> allocs;
    std::vector<HostLaunch> launches; // every kernel<<<...>>>(...) in source order
    std::vector<HostUse> uses;        // host reads / writes of a resident tensor
    // M1.3.2.1.2: v = __Runtime_MemTileView(t8, eb, off, iter_wrap, iter_step, ndims, w0, s0, ...)
    // (memtile_view.h); a launch argument `v` reads the view's MemTile MM2S stream.
    std::vector<aiehlc_mtview::View> views;
    std::vector<std::pair<int, std::string>> view_errors; // (line, why): a call the front end cannot read
};
MemTileHost scanMemTileHost(const std::string &src, const std::map<std::string, std::string> &macros);

} // namespace convautotile
