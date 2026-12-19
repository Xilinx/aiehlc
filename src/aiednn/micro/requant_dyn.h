// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// requant_dyn.h -- requant.h's exact requantize with the two shifts as run-time
// values, for a generic kernel body that serves several layers (stage S3,
// src/aiednn/engine/gen/net_generic.py): the layer's shifts are then a row of the body's
// parameter table, not template arguments.
//
//   int32 accumulator --(>> s1, round, saturate to int16)--> t1
//   t1 * mv            (per-lane int16 multiplier, int32 product)
//   product --(>> s2, round, saturate to int8)--> int8 output      (s2 = S - S1)
//
// Same operations in the same order as requant_s8<N, S, S1>; with constant
// arguments the two compile to the same code. Caller contract as requant.h
// (rounding positive_inf, saturation on). Domain: 1 <= s1 <= 31, 1 <= s2 <= 31
// (not checked at run time: the generator checks every row it writes).
#ifndef AIEDNN_MICRO_REQUANT_DYN_H
#define AIEDNN_MICRO_REQUANT_DYN_H

#include <stdint.h>

namespace aiednn {
namespace micro {

template <int N>
__attribute__((always_inline)) inline aie::vector<int8_t, N> requant_s8_dyn(const aie::accum<acc32, N> &acc,
                                                                             const aie::vector<int16_t, N> &mv,
                                                                             const int s1, const int s2) {
    const aie::vector<int16_t, N> t1 = acc.template to_vector<int16_t>(s1);
    const aie::accum<acc32, N> pr = aie::mul(t1, mv);
    return pr.template to_vector<int8_t>(s2);
}

} // namespace micro
} // namespace aiednn

#endif // AIEDNN_MICRO_REQUANT_DYN_H
