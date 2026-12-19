/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// aiednn micro-kernel: epilogue policies of the int8 conv template kernels
// (src/aiednn/engine/conv2d/conv3x3_band_kernel.cc, conv3x3_pass_kernel.cc, conv1x1_kernel.cc).
//
// A conv kernel of the library is one text for every model; what differs between models is the arithmetic after
// the int32 accumulator: the requantize, the activation, the fused residual add and the layout of the parameter
// record those need. A policy is a struct of static always-inline functions over the LAYER RECORD LR (a struct
// with the layer's constants, generated per layer); the kernel calls it as `L::epilogue`:
//
//   psz(opc)                      bytes of one mesh column's parameter record (opc = output planes per column)
//   modes()                       the core's rounding / saturation mode for this arithmetic
//   column, column_load(c, pp, opc)   per-column state, loaded once per launch (pp = the column's record)
//   plane,  plane_load(pp, opc, p)    the requantize constants of plane p (8 channels) on 32 lanes
//   requant(acc, plane)           32 lanes of the int32 accumulator (bias included) -> 32 int8 lanes
//   plane64, plane64_load(pp, opc, p), requant64(acc, plane64)   the same on the 64 lanes of a whole tile (8 px x
//                                 8 channels): the 1x1 kernels (conv2d/conv1x1_kernel.cc) requantize a tile in one step
//   has_table, table(column)      the activation: a 256-entry byte table applied to the requantized row (yolo SiLU),
//                                 or none (a ReLU is part of the requantize clamp). The kernel applies it with
//                                 AIEDNN_EP_ACTIVATE below (a macro: aiehlc_lut8_apply needs its count as a
//                                 constant at the call)
//   addk, add_load(), add(v, a, k)    the fused residual add of 32 lanes: v = this conv's output, a = the addend
//
// Common to every policy (the kernel reads it itself, the pass kernels with ep_bias64): bytes 0 .. 32 opc - 1 of a
// column record are the int32 bias of the column's 8 opc channels. Lane i of a 32-lane vector is (pixel i / 8, channel i % 8).
//
// Policies:
//   ep_s8_lut<LR>      the yolo engine's arithmetic. LR: S, S1 (shifts), ACT (1: SiLU table), ADD_AV, ADD_AA, ADD_C,
//                      ADD_SH. Record: [bias int32 x 8 opc][M int16 x 8 opc][table int8 x 256].
//                        q = sat8(rsr(sat16(rsr(acc, S1)) * M, S - S1));  v = table[q];
//                        add: sat8(rsr(v ADD_AV + a ADD_AA + ADD_C, ADD_SH))
//   ep_s8_lutb<LR>     ep_s8_lut with the table's two arrays in two memory banks of the core (LR::lut_bank();
//                      the generators' knob LUTB of the 1x1 forms): same record, same bytes, a faster table pass
//   ep_q31<LR>         TVM / QNN arithmetic (src/aiednn/micro/requant_q31.h). LR: SZP, SL, SM, SS, RZR, RL, RM, RS
//                      (the add's scalars). Record: [bias int32 x 8 opc][16 opc unused][q31 record x opc].
//                        v = clamp(((acc * mult31[c] + round) >> (31 + shift[c])) + c0, 0, 255)   (the ReLU is the clamp)
//                        add: clamp(Q(v - SZP) + Q(a - RZR), 0, 255), each operand rounded on its own
//   ep_shift_relu<LR>  power-of-two scale. LR: SHIFT, RELU. Record: [bias int32 x 8 opc].
//                        v = sat8(rsr(acc, SHIFT)), max(v, 0) with RELU;  add: sat8(v + a), max(.., 0) with RELU
//
// A new model whose arithmetic is none of these adds a policy here; the kernel text does not change.
// The AIE API (chess) or src/mlir/runtime/aie_api_x86emu.h (x86) and aiehlc_lut8.h are included first.
#ifndef AIEDNN_MICRO_CONV_EPILOGUE_H
#define AIEDNN_MICRO_CONV_EPILOGUE_H

#include <stdint.h>

#include "requant.h"
#include "requant_q31.h"

#define AIEDNN_EP_INLINE __attribute__((always_inline)) static inline

/* the activation of policy EPT over N32 x 32 requantized bytes at D (column state CK), in place. A policy with
   table_bank (ep_s8_lutb) keeps the table's two arrays in two memory banks of the core; both conditions are
   constants of the policy, so an instance holds one call (the other arm is not compiled) */
#if defined(__chess__)
#define AIEDNN_EP_ACTIVATE(EPT, CK, D, N32)                                                                            \
    if (EPT::has_table) {                                                                                              \
        if (EPT::table_bank)                                                                                           \
            aiehlc_lut8_apply_at(EPT::bank_ab(CK), EPT::bank_cd(), D, N32);                                            \
        else                                                                                                           \
            aiehlc_lut8_apply(EPT::table(CK), D, N32);                                                                 \
    }
#else
#define AIEDNN_EP_ACTIVATE(EPT, CK, D, N32)                                                                            \
    if (EPT::has_table)                                                                                                \
        aiehlc_lut8_apply(EPT::table(CK), D, N32);
#endif

namespace aiednn {
namespace micro {

/* the int32 bias of plane p of a column record (bytes 32 p .. of pp) on the 64 lanes of a tile accumulator: the
   plane's 8 biases eight times, built in registers (the pass-form kernels; a pattern array filled by a scalar
   loop costs ~100 cycles per plane and launch) */
AIEDNN_EP_INLINE aie::accum<acc32, 64> ep_bias64(const int8_t *pp, int p) {
    const aie::vector<int32_t, 8> b8 = aie::load_v<8>((const int32_t *)pp + 8 * p);
    const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8);
    aie::accum<acc32, 32> bh;
    bh.from_vector(aie::concat(b16, b16), 0);
    aie::accum<acc32, 64> b;
    b.insert(0, bh);
    b.insert(1, bh);
    return b;
}

/* the int32 bias of plane p of a column record on the 32 lanes of a tile half (the 1x1 kernels seed a 64-lane tile
   accumulator with it twice): the plane's 8 biases four times, in registers */
AIEDNN_EP_INLINE aie::vector<int32_t, 32> ep_bias32(const int8_t *pp, int p) {
    const aie::vector<int32_t, 8> b8 = aie::load_v<8>((const int32_t *)pp + 8 * p);
    const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8);
    return aie::concat(b16, b16);
}

/* base of the policies whose table (if any) is one aiehlc_lut8 in the column state: no table bank */
struct ep_one_table {
    static constexpr bool table_bank = false;
    template <class C> AIEDNN_EP_INLINE const int16_t *bank_ab(const C &) { return 0; }
    AIEDNN_EP_INLINE const int16_t *bank_cd() { return 0; }
};

template <class LR> struct ep_s8_lut : ep_one_table {
    static constexpr int psz(int opc) { return (opc * 48 + 256 + 63) / 64 * 64; }
    AIEDNN_EP_INLINE void modes() {
        aie::set_rounding(aie::rounding_mode::positive_inf);
        aie::set_saturation(aie::saturation_mode::saturate);
    }
    struct column {
        aiehlc_lut8 lut;
    };
    AIEDNN_EP_INLINE void column_load(column &c, const int8_t *pp, int opc) { aiehlc_lut8_set(c.lut, pp + opc * 48); }
    typedef aie::vector<int16_t, 32> plane;
    AIEDNN_EP_INLINE plane plane_load(const int8_t *pp, int opc, int p) {
        /* the 8 multipliers of the plane repeated to the 32 lanes, in registers. Not through a local array filled by
           a scalar loop: with one here (measured, chess 2026.1, yolo layers 15 / 16) the conv kernel's row store
           loop was scheduled as one load -> store chain, 8 cycles per 32 bytes instead of 1 (+5.4 us per image) */
        const aie::vector<int16_t, 8> m8 = aie::load_unaligned_v<8>((const int16_t *)(pp + opc * 32) + 8 * p, 8);
        return aie::concat(aie::concat(m8, m8), aie::concat(m8, m8));
    }
    AIEDNN_EP_INLINE aie::vector<int8_t, 32> requant(const aie::accum<acc32, 32> &acc, const plane &k) {
        return requant_s8_32<LR::S, LR::S1>(acc, k);
    }
    /* the 64-lane entries (a whole 8 px x 8 channel tile in one step; the 1x1 kernels) */
    typedef aie::vector<int16_t, 64> plane64;
    AIEDNN_EP_INLINE plane64 plane64_load(const int8_t *pp, int opc, int p) {
        const aie::vector<int16_t, 8> m8 = aie::load_v<8>((const int16_t *)(pp + opc * 32) + 8 * p);
        const aie::vector<int16_t, 16> m16 = aie::concat(m8, m8);
        const aie::vector<int16_t, 32> m32 = aie::concat(m16, m16);
        return aie::concat(m32, m32);
    }
    AIEDNN_EP_INLINE aie::vector<int8_t, 64> requant64(const aie::accum<acc32, 64> &acc, const plane64 &k) {
        return requant_s8_64<LR::S, LR::S1>(acc, k);
    }
    static constexpr bool has_table = LR::ACT != 0;
    AIEDNN_EP_INLINE const aiehlc_lut8 &table(const column &c) { return c.lut; }
    struct addk {
        aie::vector<int16_t, 32> av, aa;
        aie::vector<int32_t, 32> cv;
    };
    AIEDNN_EP_INLINE addk add_load() {
        addk k;
        k.av = aie::broadcast<int16_t, 32>((int16_t)LR::ADD_AV);
        k.aa = aie::broadcast<int16_t, 32>((int16_t)LR::ADD_AA);
        k.cv = aie::broadcast<int32_t, 32>(LR::ADD_C);
        return k;
    }
    AIEDNN_EP_INLINE aie::vector<int8_t, 32> add(const aie::vector<int8_t, 32> &v, const aie::vector<int8_t, 32> &a,
                                                  const addk &k) {
        aie::accum<acc32, 32> ra;
        ra.from_vector(k.cv, 0);
        ra = aie::mac(ra, v, k.av);
        ra = aie::mac(ra, a, k.aa);
        return ra.template to_vector<int8_t>(LR::ADD_SH);
    }
};

/* ep_s8_lut with the SiLU table in two memory banks (the table-bank form; the output is the same). The lookup reads
   the table's two arrays in one cycle: 0.52 cycle per byte when they sit in two 16 KB banks of the core's data
   memory, 0.71 in one (skill aielutbankconflict). The first array is in the column state (the stack), the second
   is LR::lut_bank(): 512 int16 the layer record places at a fixed address of another bank (the generator writes
   the array beside the record; a link whose buffers or statics hold that address fails loudly). The stack need
   falls by 1 KB. On x86 it is ep_s8_lut. */
template <class LR> struct ep_s8_lutb : ep_s8_lut<LR> {
#if defined(__chess__)
    struct column {
        alignas(64) int16_t ab[512];
    };
    AIEDNN_EP_INLINE void column_load(column &c, const int8_t *pp, int opc) {
        aiehlc_lut8_set_at(c.ab, LR::lut_bank(), pp + opc * 48);
    }
    static constexpr bool table_bank = true;
    AIEDNN_EP_INLINE const int16_t *bank_ab(const column &c) { return c.ab; }
    AIEDNN_EP_INLINE const int16_t *bank_cd() { return LR::lut_bank(); }
    AIEDNN_EP_INLINE const aiehlc_lut8 &table(const column &c) { return *(const aiehlc_lut8 *)(const void *)&c; }
#endif
};

template <class LR> struct ep_q31 : ep_one_table {
    static constexpr int psz(int opc) {
        return (opc * 48 + (opc * AIEDNN_Q31_REC > 256 ? opc * AIEDNN_Q31_REC : 256) + 63) / 64 * 64;
    }
    AIEDNN_EP_INLINE void modes() {
        aie::set_rounding(aie::rounding_mode::floor); /* requant_q31.h: every rounding constant is explicit */
        aie::set_saturation(aie::saturation_mode::saturate);
    }
    struct column {};
    AIEDNN_EP_INLINE void column_load(column &, const int8_t *, int) {}
    typedef q31_regs plane;
    AIEDNN_EP_INLINE plane plane_load(const int8_t *pp, int opc, int p) {
        return q31_load(pp + opc * 48 + p * AIEDNN_Q31_REC);
    }
    AIEDNN_EP_INLINE aie::vector<int8_t, 32> requant(const aie::accum<acc32, 32> &acc, const plane &k) {
        return requant_q31_s8_32(acc, k);
    }
    /* the 64-lane entries: the two 32-lane halves of a tile, one after the other */
    typedef q31_regs plane64;
    AIEDNN_EP_INLINE plane64 plane64_load(const int8_t *pp, int opc, int p) { return plane_load(pp, opc, p); }
    AIEDNN_EP_INLINE aie::vector<int8_t, 64> requant64(const aie::accum<acc32, 64> &acc, const plane64 &k) {
        return aie::concat(requant_q31_s8_32(acc.template extract<32>(0), k),
                           requant_q31_s8_32(acc.template extract<32>(1), k));
    }
    static constexpr bool has_table = false; /* table() is never called */
    AIEDNN_EP_INLINE const aiehlc_lut8 &table(const column &c) { return *(const aiehlc_lut8 *)(const void *)&c; }
    struct addk {};
    AIEDNN_EP_INLINE addk add_load() { return addk(); }
    AIEDNN_EP_INLINE aie::vector<int8_t, 32> add(const aie::vector<int8_t, 32> &v, const aie::vector<int8_t, 32> &a,
                                                  const addk &) {
        /* the layer's scalars are constants at the call (the multiplier split and the shifts fold) */
        const q31_add c = {LR::SZP, LR::SL, LR::SM, LR::SS, LR::RZR, LR::RL, LR::RM, LR::RS};
        return add_q31_s8_32(v, a, c);
    }
};

template <class LR> struct ep_shift_relu : ep_one_table {
    static constexpr int psz(int opc) { return (opc * 32 + 63) / 64 * 64; }
    AIEDNN_EP_INLINE void modes() {
        aie::set_rounding(aie::rounding_mode::positive_inf);
        aie::set_saturation(aie::saturation_mode::saturate);
    }
    struct column {};
    AIEDNN_EP_INLINE void column_load(column &, const int8_t *, int) {}
    struct plane {};
    AIEDNN_EP_INLINE plane plane_load(const int8_t *, int, int) { return plane(); }
    AIEDNN_EP_INLINE aie::vector<int8_t, 32> relu(const aie::vector<int8_t, 32> &v) {
        // if/else, not ?: -- chess rejects a ?: between aie::max's resource-tagged vector and a plain one
        if constexpr (LR::RELU) {
            const aie::vector<int8_t, 32> r = aie::max(v, aie::zeros<int8_t, 32>());
            return r;
        } else {
            return v;
        }
    }
    AIEDNN_EP_INLINE aie::vector<int8_t, 32> requant(const aie::accum<acc32, 32> &acc, const plane &) {
        return relu(acc.template to_vector<int8_t>(LR::SHIFT));
    }
    typedef plane plane64;
    AIEDNN_EP_INLINE plane64 plane64_load(const int8_t *, int, int) { return plane64(); }
    AIEDNN_EP_INLINE aie::vector<int8_t, 64> requant64(const aie::accum<acc32, 64> &acc, const plane64 &k) {
        return aie::concat(requant(acc.template extract<32>(0), k), requant(acc.template extract<32>(1), k));
    }
    static constexpr bool has_table = false; /* table() is never called */
    AIEDNN_EP_INLINE const aiehlc_lut8 &table(const column &c) { return *(const aiehlc_lut8 *)(const void *)&c; }
    struct addk {};
    AIEDNN_EP_INLINE addk add_load() { return addk(); }
    AIEDNN_EP_INLINE aie::vector<int8_t, 32> add(const aie::vector<int8_t, 32> &v, const aie::vector<int8_t, 32> &a,
                                                  const addk &) {
        aie::accum<acc32, 32> ra;
        ra.from_vector(aie::zeros<int32_t, 32>(), 0);
        ra = aie::mac(ra, v, aie::broadcast<int16_t, 32>((int16_t)1));
        ra = aie::mac(ra, a, aie::broadcast<int16_t, 32>((int16_t)1));
        return relu(ra.template to_vector<int8_t>(0));
    }
};

} // namespace micro
} // namespace aiednn

#endif // AIEDNN_MICRO_CONV_EPILOGUE_H
