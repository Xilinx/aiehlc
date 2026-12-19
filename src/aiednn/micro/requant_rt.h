// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// requant_rt.h -- the requantize epilogue of requant.h with the two shifts as RUN-TIME values, and the object a
// generated kernel in the shape-data form reads its layer's values from.
//
// Why: a member of a generated network is a family template compiled with its layer's constants. Two members of
// one shape (same template arguments) then differ in a few program words only -- the shifts S, S1 (template
// arguments of requant.h), the constants of a fused add -- and in their parameter table. In the shape-data form
// (src/aiednn/engine/gen/net_member.py, AIEDNN_SHAPE_DATA) the kernel takes all of them from one object,
// `aiednn_inst_par`, so the members of a shape are ONE program text and a program of several members holds the
// text once (aiehlc --single-elf, "instance data"): a switch between them loads no core program.
//
// The arithmetic and its order are requant.h's (same rounding / saturation contract of the caller); only where
// the shifts come from differs. The kernel reads the object once, into locals, before its loops: the shifts are
// loop-invariant register values, as the immediates of requant.h are.
//
// Domain (checked by the generator, not here): 1 <= s1 <= 31, 1 <= s2 = S - S1 <= 31.
#ifndef AIEDNN_MICRO_REQUANT_RT_H
#define AIEDNN_MICRO_REQUANT_RT_H

#include <stdint.h>

// The layer's values of a member in the shape-data form. p: the per-column parameter table (bias, multiplier,
// activation table: the family's inst_p layout); s, s1: the requantize shifts; add_*: the constants of a fused
// residual add (0 when the member has none).
struct aiednn_inst_par {
    const int8_t *p;
    int32_t s, s1;
    int32_t add_av, add_aa, add_c, add_sh;
};

namespace aiednn {
namespace micro {

template <int N>
__attribute__((always_inline)) inline aie::vector<int8_t, N>
requant_s8_rt(const int s1, const int s2, const aie::accum<acc32, N> &acc, const aie::vector<int16_t, N> &mv) {
    const aie::vector<int16_t, N> t1 = acc.template to_vector<int16_t>(s1);
    const aie::accum<acc32, N> pr = aie::mul(t1, mv);
    return pr.template to_vector<int8_t>(s2);
}

// 64 lanes (one int8 row tile) and 32 lanes (one half of a tile): requant_s8_64 / requant_s8_32 of requant.h
__attribute__((always_inline)) inline aie::vector<int8_t, 64>
requant_s8_64_rt(const int s1, const int s2, const aie::accum<acc32, 64> &acc, const aie::vector<int16_t, 64> &mv) {
    return requant_s8_rt<64>(s1, s2, acc, mv);
}
__attribute__((always_inline)) inline aie::vector<int8_t, 32>
requant_s8_32_rt(const int s1, const int s2, const aie::accum<acc32, 32> &acc, const aie::vector<int16_t, 32> &mv) {
    return requant_s8_rt<32>(s1, s2, acc, mv);
}

} // namespace micro
} // namespace aiednn

#endif // AIEDNN_MICRO_REQUANT_RT_H
