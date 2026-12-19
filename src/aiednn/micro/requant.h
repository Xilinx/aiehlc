// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// requant.h -- the exact requantize epilogue of the YOLO generated kernels
// (app/kernelonly/yolo/gen/inst_{cv,c3,c3q,w,wa,wp,s2q,s2g,s2v}_kernel.cc):
//
//   int32 accumulator --(>> S1, round, saturate to int16)--> t1
//   t1 * mv            (per-lane int16 multiplier, int32 product)
//   product --(>> (S - S1), round, saturate to int8)--> int8 output
//
// The arithmetic and the order of the operations are those of the sites above
// (site list and side-by-side in the T8 step 1 notes (t8a/NOTES.md, outside the repo)); this header only names them. No load, no
// store, no DMA: the caller keeps its own tile, store and loop logic.
//
// Caller contract (every family already does this in its prologue):
//   aie::set_rounding(aie::rounding_mode::positive_inf);   // round half toward +inf
//   aie::set_saturation(aie::saturation_mode::saturate);   // clamp, never wrap
// The AIE API's global accumulator tag acc32 must be visible (on x86 it comes
// from src/mlir/runtime/aie_api_x86emu.h, which the caller includes first).
//
// S and S1 are template parameters: every generated kernel takes them from a
// layer constant (INST_S / INSTW_S / S2Q_S ... from the *_params.h headers) that
// is a plain integer, so they are compile-time at every site. Domain (static
// asserted): 1 <= S1 <= 31 and 1 <= S - S1 <= 31. The generator values are
// S1 in 5..10 and S - S1 in 12..17 (see src/aiednn/micro/README.md).
#ifndef AIEDNN_MICRO_REQUANT_H
#define AIEDNN_MICRO_REQUANT_H

#include <stdint.h>

namespace aiednn {
namespace micro {

// N lanes, both widths the generated kernels use. mv is the per-lane multiplier
// (int16), acc the accumulator (acc32 tag). Returns N int8 lanes.
template <int N, int S, int S1>
__attribute__((always_inline)) inline aie::vector<int8_t, N> requant_s8(const aie::accum<acc32, N> &acc,
                                                                         const aie::vector<int16_t, N> &mv) {
    static_assert(S1 >= 1 && S1 <= 31, "requant: S1 must be in 1..31");
    static_assert(S - S1 >= 1 && S - S1 <= 31, "requant: S - S1 must be in 1..31");
    const aie::vector<int16_t, N> t1 = acc.template to_vector<int16_t>(S1);
    const aie::accum<acc32, N> pr = aie::mul(t1, mv);
    return pr.template to_vector<int8_t>(S - S1);
}

// 64 lanes: the cv / w / wa / wp / s2q / s2g / s2v epilogue (one int8 row tile).
template <int S, int S1>
__attribute__((always_inline)) inline aie::vector<int8_t, 64> requant_s8_64(const aie::accum<acc32, 64> &acc,
                                                                             const aie::vector<int16_t, 64> &mv) {
    return requant_s8<64, S, S1>(acc, mv);
}

// 32 lanes: the c3 / c3q epilogue (one 32-byte half of a 64-lane tile, 4 px x 8 ch).
template <int S, int S1>
__attribute__((always_inline)) inline aie::vector<int8_t, 32> requant_s8_32(const aie::accum<acc32, 32> &acc,
                                                                             const aie::vector<int16_t, 32> &mv) {
    return requant_s8<32, S, S1>(acc, mv);
}

} // namespace micro
} // namespace aiednn

#endif // AIEDNN_MICRO_REQUANT_H
