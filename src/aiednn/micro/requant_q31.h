// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// requant_q31.h -- the exact TVM / QNN requantize epilogue (fixed_point_multiply_per_axis) and the exact fused
// residual add of an int8 network quantized by TVM (ResNet-18: app/kernelonly/resnet18/gen_engine.py), as
// micro-kernels of the generated kernels. The arithmetic is the one of the hand-written engine
// (app/kernelonly/resnet18/eng/kernel.cc: req_acc, qmul, combine), which runs bit-exact on the board.
//
//   requant:  v = clamp(((acc * mult[c] + 2^(shift[c] + 30)) >> (shift[c] + 31)) + c0, 0, 255)      stored v - 128
//             mult in [2^30, 2^31) (31 bits), shift per channel: 64-bit product, ONE rounding.
//   add:      t = Q(v - szp, sl, sM, ss) + Q(res - rzr, rl, rM, rs);  out = clamp(t, 0, 255)         stored out - 128
//             Q(y, l, M, s) = ((y << l) * M + 2^(s - 1)) >> s: each operand is rounded on its own.
//
// The 64-bit products are built from 32 x 16-bit multiplies (mult = mh * 2^16 + ml, ml signed), the per-channel
// shift is a common shift `a` of the 8-channel block followed by two multiply-and-shift stages with per-lane
// powers of two (p1, p2) and rounding constants (r1, r2); c0 and the -128 of the int8 store sit in r2. The
// decomposition is exact (floor of a floor; see r18_c3_gen_data.py decode_q31, which also checks it in numpy).
//
// Caller contract:
//   aie::set_rounding(aie::rounding_mode::floor);          // every rounding constant is explicit here
//   aie::set_saturation(aie::saturation_mode::saturate);
// The AIE API (chess) or src/mlir/runtime/aie_api_x86emu.h (x86) is included first.
#ifndef AIEDNN_MICRO_REQUANT_Q31_H
#define AIEDNN_MICRO_REQUANT_Q31_H

#include <stdint.h>

// One 8-channel block (a P8 plane) as the host writes it: 144 bytes, little endian.
//   int32 r1[8], r2[8]; int16 ml[8], mh[8], p1[8], p2[8]; int32 a, B1, B2, spare
#define AIEDNN_Q31_REC 144

namespace aiednn {
namespace micro {

// The constants of one 8-channel block, expanded to the 32 lanes of a half tile (lane i = pixel i / 8, channel i % 8).
struct q31_regs {
    aie::vector<int16_t, 32> ml, mh, p1, p2;
    aie::vector<int32_t, 32> r1, r2;
    int a, B1, B2;
};

// The record must be 16-byte aligned (every generator places it so). The eight per-channel values of each constant
// are loaded as one small vector and repeated to the 32 lanes: the first form expanded them with scalar loops
// (~1.3 us per record on the core; a kernel that loads a record per plane and output row spent 71 us per image
// on it -- ResNet-18 stride-2 member 6, board, 2026-12-08).
#define AIEDNN_Q31_REP4(v) aie::concat(aie::concat(v, v), aie::concat(v, v))
__attribute__((always_inline)) inline q31_regs q31_load(const int8_t *rec) {
    const int32_t *w = (const int32_t *)rec;
    const int16_t *h = (const int16_t *)(rec + 64);
    const int32_t *s = (const int32_t *)(rec + 128);
    const aie::vector<int32_t, 8> r1 = aie::load_unaligned_v<8>(w, 4), r2 = aie::load_unaligned_v<8>(w + 8, 4);
    const aie::vector<int16_t, 8> ml = aie::load_unaligned_v<8>(h, 8), mh = aie::load_unaligned_v<8>(h + 8, 8);
    const aie::vector<int16_t, 8> p1 = aie::load_unaligned_v<8>(h + 16, 8), p2 = aie::load_unaligned_v<8>(h + 24, 8);
    q31_regs k;
    k.ml = AIEDNN_Q31_REP4(ml);
    k.mh = AIEDNN_Q31_REP4(mh);
    k.p1 = AIEDNN_Q31_REP4(p1);
    k.p2 = AIEDNN_Q31_REP4(p2);
    k.r1 = AIEDNN_Q31_REP4(r1);
    k.r2 = AIEDNN_Q31_REP4(r2);
    k.a = s[0];
    k.B1 = s[1];
    k.B2 = s[2];
    return k;
}

// 32 lanes of an int32 accumulator (bias included) -> int8 lanes holding clamp(requant + c0, 0, 255) - 128.
__attribute__((always_inline)) inline aie::vector<int8_t, 32> requant_q31_s8_32(const aie::accum<acc32, 32> &acc,
                                                                                 const q31_regs &k) {
    const aie::vector<int32_t, 32> x = acc.template to_vector<int32_t>(0);
    const aie::vector<int32_t, 32> t = aie::mul(x, k.ml).template to_vector<int32_t>(16);
    aie::accum<acc64, 32> p;
    p.from_vector(t, 0);
    p = aie::mac(p, x, k.mh);
    const aie::vector<int32_t, 32> q = p.template to_vector<int32_t>(k.a);
    aie::accum<acc64, 32> r;
    r.from_vector(k.r1, 0);
    r = aie::mac(r, q, k.p1);
    const aie::vector<int32_t, 32> q2 = r.template to_vector<int32_t>(k.B1);
    r.from_vector(k.r2, 0);
    r = aie::mac(r, q2, k.p2);
    return r.template to_vector<int8_t>(k.B2);
}

// The scalars of the fused residual add (one set per layer).
struct q31_add {
    int32_t szp, sl, sM, ss, rzr, rl, rM, rs;
};

// Exact Q(x, M, s) = (x * M + 2^(s - 1)) >> s for 32 int32 lanes, M split mh * 2^16 + ml; s >= 17.
__attribute__((always_inline)) inline aie::vector<int32_t, 32> q31_qmul(const aie::vector<int32_t, 32> &x, int32_t M,
                                                                        int s) {
    const int32_t ml = (int32_t)(int16_t)(uint16_t)((uint32_t)M & 0xFFFFu), mh = (M - ml) >> 16;
    const aie::vector<int32_t, 32> t =
        aie::mul(x, aie::broadcast<int16_t, 32>((int16_t)ml)).template to_vector<int32_t>(16);
    aie::accum<acc64, 32> p;
    p.from_vector(aie::add(t, aie::broadcast<int32_t, 32>((int32_t)1 << (s - 17))), 0);
    p = aie::mac(p, x, aie::broadcast<int16_t, 32>((int16_t)mh));
    return p.template to_vector<int32_t>(s - 16);
}

// ((y8 + 128 - zp) << l) as int32 lanes, y8 the stored int8 (value - 128).
__attribute__((always_inline)) inline aie::vector<int32_t, 32> q31_widen(const aie::vector<int8_t, 32> &y8, int zp,
                                                                         int l) {
    aie::accum<acc32, 32> w;
    w.from_vector(aie::broadcast<int32_t, 32>((int32_t)(128 - zp) << l), 0);
    w = aie::mac(w, y8, aie::broadcast<int16_t, 32>((int16_t)(1 << l)));
    return w.template to_vector<int32_t>(0);
}

// The fused residual add of 32 lanes: v8 = this conv's requantized output, res8 = the addend, both stored int8.
__attribute__((always_inline)) inline aie::vector<int8_t, 32> add_q31_s8_32(const aie::vector<int8_t, 32> &v8,
                                                                             const aie::vector<int8_t, 32> &res8,
                                                                             const q31_add &c) {
    const aie::vector<int32_t, 32> ts = q31_qmul(q31_widen(v8, c.szp, c.sl), c.sM, c.ss);
    const aie::vector<int32_t, 32> tr = q31_qmul(q31_widen(res8, c.rzr, c.rl), c.rM, c.rs);
    aie::accum<acc32, 32> t;
    t.from_vector(aie::sub(aie::add(ts, tr), aie::broadcast<int32_t, 32>(128)), 0);
    return t.template to_vector<int8_t>(0);
}

} // namespace micro
} // namespace aiednn

#endif // AIEDNN_MICRO_REQUANT_Q31_H
