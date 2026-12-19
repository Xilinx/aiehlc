/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// aiednn micro-kernel: block-local steps of the int8 3x3 STRIDE-2 conv template kernels
// (src/aiednn/engine/conv2d/conv3x3_s2_kernel.cc, the pass form; conv3x3_s2_row_kernel.cc, the row form;
// conv3x3_s2_any_kernel.cc, the row form of any geometry, with the fused add). They work on
// rows already in core memory: no load_buffer, no DMA, no layer constant; sizes are arguments. The statements are
// those of the yolo engine family inst_s2q (src/aiednn/engine/family/inst_s2qp_kernel.cc, the pass form;
// inst_s2qx_kernel.cc, the XP row form) in their order, so that the compiler schedules the MAC pass of a template
// instance as it schedules the family's.
// The AIE API (chess) or src/mlir/runtime/aie_api_x86emu.h (x86) is included first.
//
// Stride 2 without a strided load: a padded input row (px 0 .. 2 W of 8 channels each) is split once into its even
// px (ev: px 2 i at entry i) and its odd px (od: px 2 i + 1 at entry i). Output tile t (px 8 t .. 8 t + 7) then
// reads whole 64-byte vectors: tap dx 0 = ev + 64 t, dx 1 = od + 64 t, dx 2 = ev + 64 t shifted down by one px.
#ifndef AIEDNN_MICRO_CONV3X3_S2_H
#define AIEDNN_MICRO_CONV3X3_S2_H

#include <stdint.h>

/* split KIN 64-byte vectors (8 px) of the padded row XROW: 4 even px to EV, 4 odd px to OD (32 bytes each) */
#define AIEDNN_S2_SPLIT(XROW, KIN, EV, OD)                                                                             \
    for (int k = 0; k < (KIN); k++) {                                                                                  \
        const aie::vector<int8_t, 64> v = aie::load_v<64>((XROW) + 64 * k);                                            \
        aie::store_v((EV) + 32 * k, aie::filter_even(v, 8));                                                           \
        aie::store_v((OD) + 32 * k, aie::filter_odd(v, 8));                                                            \
    }

/* the int32 bias of plane OB (8 channels at BV + 8 OB) on the 64 lanes of the tile accumulator S */
#define AIEDNN_S2_BIAS(S, BV, OB)                                                                                      \
    {                                                                                                                  \
        const aie::vector<int32_t, 8> b8 = aie::load_v<8>((BV) + 8 * (OB));                                            \
        const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8);                                                      \
        const aie::vector<int32_t, 32> b32 = aie::concat(b16, b16);                                                    \
        (S).from_vector(aie::concat(b32, b32), 0);                                                                     \
    }

// ---- the row form (conv2d/conv3x3_s2_row_kernel.cc; the family inst_s2q, XP form): the MAC pass of ONE weight
// block WBP ([g][tap][64], NG input planes: the Q0-th .. of the plane's accumulator group) into the tile
// accumulators m0 .. that the kernel keeps in registers across the weight blocks of the plane (one tile group per
// row: five or three tiles). EVQ(q) / ODQ(q): the split rows of the group's q-th input plane ([3 rows][EVB]).
#define AIEDNN_S2R_MAC5(EVQ, ODQ, EVB, Q0, WBP, NG)                                                                    \
    for (int g = 0; g < (NG); g++) {                                                                                   \
        const int8_t *eg = EVQ((Q0) + g);                                                                              \
        const int8_t *og = ODQ((Q0) + g);                                                                              \
        for (int dy = 0; dy < 3; dy++) {                                                                               \
            const int8_t *e = eg + dy * (EVB);                                                                         \
            const int8_t *o = og + dy * (EVB);                                                                         \
            const int8_t *wd = (WBP) + g * 576 + (3 * dy) * 64;                                                        \
            const aie::vector<int8_t, 64> E0 = aie::load_v<64>(e + 0), E1 = aie::load_v<64>(e + 64), E2 = aie::load_v<64>(e + 128), E3 = aie::load_v<64>(e + 192), E4 = aie::load_v<64>(e + 256), E5 = aie::load_v<64>(e + 320); \
            const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wd);                                                    \
            m0.mac(E0, w0); m1.mac(E1, w0); m2.mac(E2, w0); m3.mac(E3, w0); m4.mac(E4, w0);                            \
            const aie::vector<int8_t, 64> w1 = aie::load_v<64>(wd + 64);                                               \
            m0.mac(aie::load_v<64>(o + 0), w1); m1.mac(aie::load_v<64>(o + 64), w1); m2.mac(aie::load_v<64>(o + 128), w1); m3.mac(aie::load_v<64>(o + 192), w1); m4.mac(aie::load_v<64>(o + 256), w1); \
            const aie::vector<int8_t, 64> w2 = aie::load_v<64>(wd + 128);                                              \
            m0.mac(aie::shuffle_down_fill(E0, E1, 8), w2); m1.mac(aie::shuffle_down_fill(E1, E2, 8), w2); m2.mac(aie::shuffle_down_fill(E2, E3, 8), w2); m3.mac(aie::shuffle_down_fill(E3, E4, 8), w2); m4.mac(aie::shuffle_down_fill(E4, E5, 8), w2); \
        }                                                                                                              \
    }

#define AIEDNN_S2R_MAC3(EVQ, ODQ, EVB, Q0, WBP, NG)                                                                    \
    for (int g = 0; g < (NG); g++) {                                                                                   \
        const int8_t *eg = EVQ((Q0) + g);                                                                              \
        const int8_t *og = ODQ((Q0) + g);                                                                              \
        for (int dy = 0; dy < 3; dy++) {                                                                               \
            const int8_t *e = eg + dy * (EVB);                                                                         \
            const int8_t *o = og + dy * (EVB);                                                                         \
            const int8_t *wd = (WBP) + g * 576 + (3 * dy) * 64;                                                        \
            const aie::vector<int8_t, 64> E0 = aie::load_v<64>(e + 0), E1 = aie::load_v<64>(e + 64), E2 = aie::load_v<64>(e + 128), E3 = aie::load_v<64>(e + 192); \
            const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wd);                                                    \
            m0.mac(E0, w0); m1.mac(E1, w0); m2.mac(E2, w0);                                                            \
            const aie::vector<int8_t, 64> w1 = aie::load_v<64>(wd + 64);                                               \
            m0.mac(aie::load_v<64>(o + 0), w1); m1.mac(aie::load_v<64>(o + 64), w1); m2.mac(aie::load_v<64>(o + 128), w1); \
            const aie::vector<int8_t, 64> w2 = aie::load_v<64>(wd + 128);                                              \
            m0.mac(aie::shuffle_down_fill(E0, E1, 8), w2); m1.mac(aie::shuffle_down_fill(E1, E2, 8), w2); m2.mac(aie::shuffle_down_fill(E2, E3, 8), w2); \
        }                                                                                                              \
    }

// ---- the any-geometry row form (conv2d/conv3x3_s2_any_kernel.cc): the MAC pass of one weight block over a GROUP of
// 1, 2, 4 (below), 3 or 5 (AIEDNN_S2R_MAC3 / MAC5 above) output tiles; a row of any tile count is a sequence of
// groups, the partial sums of a group kept in memory (AP: [tiles][64] int32) between the weight blocks.
// EVQ(q) / ODQ(q): the split rows of the block's q-th input plane at the group's first tile ([3 rows][EVB]).
#define AIEDNN_S2A_MAC1(EVQ, ODQ, EVB, Q0, WBP, NG)                                                                    \
    for (int g = 0; g < (NG); g++) {                                                                                   \
        const int8_t *eg = EVQ((Q0) + g);                                                                              \
        const int8_t *og = ODQ((Q0) + g);                                                                              \
        for (int dy = 0; dy < 3; dy++) {                                                                               \
            const int8_t *e = eg + dy * (EVB);                                                                         \
            const int8_t *o = og + dy * (EVB);                                                                         \
            const int8_t *wd = (WBP) + g * 576 + (3 * dy) * 64;                                                        \
            const aie::vector<int8_t, 64> E0 = aie::load_v<64>(e + 0), E1 = aie::load_v<64>(e + 64);                   \
            const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wd);                                                    \
            m0.mac(E0, w0);                                                                                            \
            const aie::vector<int8_t, 64> w1 = aie::load_v<64>(wd + 64);                                               \
            m0.mac(aie::load_v<64>(o + 0), w1);                                                                        \
            const aie::vector<int8_t, 64> w2 = aie::load_v<64>(wd + 128);                                              \
            m0.mac(aie::shuffle_down_fill(E0, E1, 8), w2);                                                             \
        }                                                                                                              \
    }

#define AIEDNN_S2A_MAC2(EVQ, ODQ, EVB, Q0, WBP, NG)                                                                    \
    for (int g = 0; g < (NG); g++) {                                                                                   \
        const int8_t *eg = EVQ((Q0) + g);                                                                              \
        const int8_t *og = ODQ((Q0) + g);                                                                              \
        for (int dy = 0; dy < 3; dy++) {                                                                               \
            const int8_t *e = eg + dy * (EVB);                                                                         \
            const int8_t *o = og + dy * (EVB);                                                                         \
            const int8_t *wd = (WBP) + g * 576 + (3 * dy) * 64;                                                        \
            const aie::vector<int8_t, 64> E0 = aie::load_v<64>(e + 0), E1 = aie::load_v<64>(e + 64),                   \
                                          E2 = aie::load_v<64>(e + 128);                                               \
            const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wd);                                                    \
            m0.mac(E0, w0);                                                                                            \
            m1.mac(E1, w0);                                                                                            \
            const aie::vector<int8_t, 64> w1 = aie::load_v<64>(wd + 64);                                               \
            m0.mac(aie::load_v<64>(o + 0), w1);                                                                        \
            m1.mac(aie::load_v<64>(o + 64), w1);                                                                       \
            const aie::vector<int8_t, 64> w2 = aie::load_v<64>(wd + 128);                                              \
            m0.mac(aie::shuffle_down_fill(E0, E1, 8), w2);                                                             \
            m1.mac(aie::shuffle_down_fill(E1, E2, 8), w2);                                                             \
        }                                                                                                              \
    }

#define AIEDNN_S2A_MAC4(EVQ, ODQ, EVB, Q0, WBP, NG)                                                                    \
    for (int g = 0; g < (NG); g++) {                                                                                   \
        const int8_t *eg = EVQ((Q0) + g);                                                                              \
        const int8_t *og = ODQ((Q0) + g);                                                                              \
        for (int dy = 0; dy < 3; dy++) {                                                                               \
            const int8_t *e = eg + dy * (EVB);                                                                         \
            const int8_t *o = og + dy * (EVB);                                                                         \
            const int8_t *wd = (WBP) + g * 576 + (3 * dy) * 64;                                                        \
            const aie::vector<int8_t, 64> E0 = aie::load_v<64>(e + 0), E1 = aie::load_v<64>(e + 64),                   \
                                          E2 = aie::load_v<64>(e + 128), E3 = aie::load_v<64>(e + 192),                \
                                          E4 = aie::load_v<64>(e + 256);                                               \
            const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wd);                                                    \
            m0.mac(E0, w0);                                                                                            \
            m1.mac(E1, w0);                                                                                            \
            m2.mac(E2, w0);                                                                                            \
            m3.mac(E3, w0);                                                                                            \
            const aie::vector<int8_t, 64> w1 = aie::load_v<64>(wd + 64);                                               \
            m0.mac(aie::load_v<64>(o + 0), w1);                                                                        \
            m1.mac(aie::load_v<64>(o + 64), w1);                                                                       \
            m2.mac(aie::load_v<64>(o + 128), w1);                                                                      \
            m3.mac(aie::load_v<64>(o + 192), w1);                                                                      \
            const aie::vector<int8_t, 64> w2 = aie::load_v<64>(wd + 128);                                              \
            m0.mac(aie::shuffle_down_fill(E0, E1, 8), w2);                                                             \
            m1.mac(aie::shuffle_down_fill(E1, E2, 8), w2);                                                             \
            m2.mac(aie::shuffle_down_fill(E2, E3, 8), w2);                                                             \
            m3.mac(aie::shuffle_down_fill(E3, E4, 8), w2);                                                             \
        }                                                                                                              \
    }

/* one tile group of plane OB under weight block WBP (NG input planes): the accumulators start from the plane's bias
   (FIRST) or from the partial sums AP, take the block's MAC pass and go back to AP */
#define AIEDNN_S2A_GROUP1(EVQ, ODQ, EVB, WBP, NG, FIRST, BV, OB, AP)                                                   \
    {                                                                                                                  \
        aie::accum<acc32, 64> s0;                                                                                      \
        if (FIRST) {                                                                                                   \
            AIEDNN_S2_BIAS(s0, BV, OB)                                                                                 \
        } else {                                                                                                       \
            s0.from_vector(aie::load_v<64>((AP) + 0), 0);                                                              \
        }                                                                                                              \
        aiednn::micro::s2_mm m0(s0);                                                                                   \
        AIEDNN_S2A_MAC1(EVQ, ODQ, EVB, 0, WBP, NG)                                                                     \
        aie::store_v((AP) + 0, m0.to_accum().to_vector<int32_t>(0));                                                   \
    }

#define AIEDNN_S2A_GROUP2(EVQ, ODQ, EVB, WBP, NG, FIRST, BV, OB, AP)                                                   \
    {                                                                                                                  \
        aie::accum<acc32, 64> s0, s1;                                                                                  \
        if (FIRST) {                                                                                                   \
            AIEDNN_S2_BIAS(s0, BV, OB) AIEDNN_S2_BIAS(s1, BV, OB)                                                      \
        } else {                                                                                                       \
            s0.from_vector(aie::load_v<64>((AP) + 0), 0);                                                              \
            s1.from_vector(aie::load_v<64>((AP) + 64), 0);                                                             \
        }                                                                                                              \
        aiednn::micro::s2_mm m0(s0), m1(s1);                                                                           \
        AIEDNN_S2A_MAC2(EVQ, ODQ, EVB, 0, WBP, NG)                                                                     \
        aie::store_v((AP) + 0, m0.to_accum().to_vector<int32_t>(0));                                                   \
        aie::store_v((AP) + 64, m1.to_accum().to_vector<int32_t>(0));                                                  \
    }

#define AIEDNN_S2A_GROUP3(EVQ, ODQ, EVB, WBP, NG, FIRST, BV, OB, AP)                                                   \
    {                                                                                                                  \
        aie::accum<acc32, 64> s0, s1, s2;                                                                              \
        if (FIRST) {                                                                                                   \
            AIEDNN_S2_BIAS(s0, BV, OB) AIEDNN_S2_BIAS(s1, BV, OB) AIEDNN_S2_BIAS(s2, BV, OB)                           \
        } else {                                                                                                       \
            s0.from_vector(aie::load_v<64>((AP) + 0), 0);                                                              \
            s1.from_vector(aie::load_v<64>((AP) + 64), 0);                                                             \
            s2.from_vector(aie::load_v<64>((AP) + 128), 0);                                                            \
        }                                                                                                              \
        aiednn::micro::s2_mm m0(s0), m1(s1), m2(s2);                                                                   \
        AIEDNN_S2R_MAC3(EVQ, ODQ, EVB, 0, WBP, NG)                                                                     \
        aie::store_v((AP) + 0, m0.to_accum().to_vector<int32_t>(0));                                                   \
        aie::store_v((AP) + 64, m1.to_accum().to_vector<int32_t>(0));                                                  \
        aie::store_v((AP) + 128, m2.to_accum().to_vector<int32_t>(0));                                                 \
    }

#define AIEDNN_S2A_GROUP4(EVQ, ODQ, EVB, WBP, NG, FIRST, BV, OB, AP)                                                   \
    {                                                                                                                  \
        aie::accum<acc32, 64> s0, s1, s2, s3;                                                                          \
        if (FIRST) {                                                                                                   \
            AIEDNN_S2_BIAS(s0, BV, OB)                                                                                 \
            AIEDNN_S2_BIAS(s1, BV, OB) AIEDNN_S2_BIAS(s2, BV, OB) AIEDNN_S2_BIAS(s3, BV, OB)                           \
        } else {                                                                                                       \
            s0.from_vector(aie::load_v<64>((AP) + 0), 0);                                                              \
            s1.from_vector(aie::load_v<64>((AP) + 64), 0);                                                             \
            s2.from_vector(aie::load_v<64>((AP) + 128), 0);                                                            \
            s3.from_vector(aie::load_v<64>((AP) + 192), 0);                                                            \
        }                                                                                                              \
        aiednn::micro::s2_mm m0(s0), m1(s1), m2(s2), m3(s3);                                                           \
        AIEDNN_S2A_MAC4(EVQ, ODQ, EVB, 0, WBP, NG)                                                                     \
        aie::store_v((AP) + 0, m0.to_accum().to_vector<int32_t>(0));                                                   \
        aie::store_v((AP) + 64, m1.to_accum().to_vector<int32_t>(0));                                                  \
        aie::store_v((AP) + 128, m2.to_accum().to_vector<int32_t>(0));                                                 \
        aie::store_v((AP) + 192, m3.to_accum().to_vector<int32_t>(0));                                                 \
    }

#define AIEDNN_S2A_GROUP5(EVQ, ODQ, EVB, WBP, NG, FIRST, BV, OB, AP)                                                   \
    {                                                                                                                  \
        aie::accum<acc32, 64> s0, s1, s2, s3, s4;                                                                      \
        if (FIRST) {                                                                                                   \
            AIEDNN_S2_BIAS(s0, BV, OB)                                                                                 \
            AIEDNN_S2_BIAS(s1, BV, OB)                                                                                 \
            AIEDNN_S2_BIAS(s2, BV, OB) AIEDNN_S2_BIAS(s3, BV, OB) AIEDNN_S2_BIAS(s4, BV, OB)                           \
        } else {                                                                                                       \
            s0.from_vector(aie::load_v<64>((AP) + 0), 0);                                                              \
            s1.from_vector(aie::load_v<64>((AP) + 64), 0);                                                             \
            s2.from_vector(aie::load_v<64>((AP) + 128), 0);                                                            \
            s3.from_vector(aie::load_v<64>((AP) + 192), 0);                                                            \
            s4.from_vector(aie::load_v<64>((AP) + 256), 0);                                                            \
        }                                                                                                              \
        aiednn::micro::s2_mm m0(s0), m1(s1), m2(s2), m3(s3), m4(s4);                                                   \
        AIEDNN_S2R_MAC5(EVQ, ODQ, EVB, 0, WBP, NG)                                                                     \
        aie::store_v((AP) + 0, m0.to_accum().to_vector<int32_t>(0));                                                   \
        aie::store_v((AP) + 64, m1.to_accum().to_vector<int32_t>(0));                                                  \
        aie::store_v((AP) + 128, m2.to_accum().to_vector<int32_t>(0));                                                 \
        aie::store_v((AP) + 192, m3.to_accum().to_vector<int32_t>(0));                                                 \
        aie::store_v((AP) + 256, m4.to_accum().to_vector<int32_t>(0));                                                 \
    }

/* the fused add of N bytes (a multiple of 32) of a requantized, activated plane row SC with the addend AR, in place */
#define AIEDNN_S2A_ADDROW(EPT, SC, AR, N, AK)                                                                          \
    for (int i = 0; i < (N); i += 32)                                                                                  \
        aie::store_v((SC) + i, EPT::add(aie::load_v<32>((SC) + i), aie::load_v<32>((AR) + i), AK));

/* N bytes (a multiple of 32) from SRC to DST, both 32-byte aligned (the addend block of a row) */
#define AIEDNN_S2A_COPY(DST, SRC, N)                                                                                   \
    for (int k = 0; k < (N); k += 32)                                                                                  \
        aie::store_v((DST) + k, aie::load_v<32>((SRC) + k));

namespace aiednn {
namespace micro {

typedef aie::mmul<8, 8, 8, int8_t, int8_t> s2_mm;

/* Output rows r0, r0 + 1 of plane ob, three tiles each, over ng (1 or 2) channel blocks: six accumulator chains,
   one weight vector read per tap. e0 / o0 (e1 / o1): the split rows of channel block 0 (1) at input row 2 r0 (row
   pitch evb / odb); row r0 + 1 starts two input rows further. wb: the plane's weight block [g][tap][64].
   aA / aB: the rows' partial sums ([3 tiles][64]); bias != 0 starts from the plane's bias instead. */
__attribute__((always_inline)) static inline void s2_pair3(const int8_t *e0, const int8_t *e1, const int8_t *o0,
                                                           const int8_t *o1, int evb, int odb, const int8_t *wb,
                                                           const int32_t *Bv, int32_t *aA, int32_t *aB, int ob, int bias,
                                                           int ng) {
    aie::accum<acc32, 64> s0, s1, s2, s3, s4, s5;
    if (bias) {
        AIEDNN_S2_BIAS(s0, Bv, ob); AIEDNN_S2_BIAS(s1, Bv, ob); AIEDNN_S2_BIAS(s2, Bv, ob);
        AIEDNN_S2_BIAS(s3, Bv, ob); AIEDNN_S2_BIAS(s4, Bv, ob); AIEDNN_S2_BIAS(s5, Bv, ob);
    } else {
        s0.from_vector(aie::load_v<64>(aA), 0); s1.from_vector(aie::load_v<64>(aA + 64), 0); s2.from_vector(aie::load_v<64>(aA + 128), 0);
        s3.from_vector(aie::load_v<64>(aB), 0); s4.from_vector(aie::load_v<64>(aB + 64), 0); s5.from_vector(aie::load_v<64>(aB + 128), 0);
    }
    s2_mm m0(s0), m1(s1), m2(s2), m3(s3), m4(s4), m5(s5);
    for (int g = 0; g < ng; g++) {
        const int8_t *eg = g ? e1 : e0;
        const int8_t *og = g ? o1 : o0;
        for (int dy = 0; dy < 3; dy++) {
            const int8_t *ea = eg + dy * evb, *eb = eg + (dy + 2) * evb;
            const int8_t *oa = og + dy * odb, *ob2 = og + (dy + 2) * odb;
            const int8_t *wd = wb + g * 576 + (3 * dy) * 64;
            const aie::vector<int8_t, 64> A0 = aie::load_v<64>(ea), A1 = aie::load_v<64>(ea + 64), A2 = aie::load_v<64>(ea + 128), A3 = aie::load_v<64>(ea + 192);
            const aie::vector<int8_t, 64> B0 = aie::load_v<64>(eb), B1 = aie::load_v<64>(eb + 64), B2 = aie::load_v<64>(eb + 128), B3 = aie::load_v<64>(eb + 192);
            const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wd);
            m0.mac(A0, w0); m1.mac(A1, w0); m2.mac(A2, w0); m3.mac(B0, w0); m4.mac(B1, w0); m5.mac(B2, w0);
            const aie::vector<int8_t, 64> w1 = aie::load_v<64>(wd + 64);
            m0.mac(aie::load_v<64>(oa), w1); m1.mac(aie::load_v<64>(oa + 64), w1); m2.mac(aie::load_v<64>(oa + 128), w1);
            m3.mac(aie::load_v<64>(ob2), w1); m4.mac(aie::load_v<64>(ob2 + 64), w1); m5.mac(aie::load_v<64>(ob2 + 128), w1);
            const aie::vector<int8_t, 64> w2 = aie::load_v<64>(wd + 128);
            m0.mac(aie::shuffle_down_fill(A0, A1, 8), w2); m1.mac(aie::shuffle_down_fill(A1, A2, 8), w2); m2.mac(aie::shuffle_down_fill(A2, A3, 8), w2);
            m3.mac(aie::shuffle_down_fill(B0, B1, 8), w2); m4.mac(aie::shuffle_down_fill(B1, B2, 8), w2); m5.mac(aie::shuffle_down_fill(B2, B3, 8), w2);
        }
    }
    aie::store_v(aA, m0.to_accum().to_vector<int32_t>(0)); aie::store_v(aA + 64, m1.to_accum().to_vector<int32_t>(0)); aie::store_v(aA + 128, m2.to_accum().to_vector<int32_t>(0));
    aie::store_v(aB, m3.to_accum().to_vector<int32_t>(0)); aie::store_v(aB + 64, m4.to_accum().to_vector<int32_t>(0)); aie::store_v(aB + 128, m5.to_accum().to_vector<int32_t>(0));
}

/* one output row (the odd last row of a core), three accumulator chains; arguments as s2_pair3 */
__attribute__((always_inline)) static inline void s2_one3(const int8_t *e0, const int8_t *e1, const int8_t *o0,
                                                          const int8_t *o1, int evb, int odb, const int8_t *wb,
                                                          const int32_t *Bv, int32_t *aA, int ob, int bias, int ng) {
    aie::accum<acc32, 64> s0, s1, s2;
    if (bias) {
        AIEDNN_S2_BIAS(s0, Bv, ob); AIEDNN_S2_BIAS(s1, Bv, ob); AIEDNN_S2_BIAS(s2, Bv, ob);
    } else {
        s0.from_vector(aie::load_v<64>(aA), 0); s1.from_vector(aie::load_v<64>(aA + 64), 0); s2.from_vector(aie::load_v<64>(aA + 128), 0);
    }
    s2_mm m0(s0), m1(s1), m2(s2);
    for (int g = 0; g < ng; g++) {
        const int8_t *eg = g ? e1 : e0;
        const int8_t *og = g ? o1 : o0;
        for (int dy = 0; dy < 3; dy++) {
            const int8_t *ea = eg + dy * evb;
            const int8_t *oa = og + dy * odb;
            const int8_t *wd = wb + g * 576 + (3 * dy) * 64;
            const aie::vector<int8_t, 64> A0 = aie::load_v<64>(ea), A1 = aie::load_v<64>(ea + 64), A2 = aie::load_v<64>(ea + 128), A3 = aie::load_v<64>(ea + 192);
            const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wd);
            m0.mac(A0, w0); m1.mac(A1, w0); m2.mac(A2, w0);
            const aie::vector<int8_t, 64> w1 = aie::load_v<64>(wd + 64);
            m0.mac(aie::load_v<64>(oa), w1); m1.mac(aie::load_v<64>(oa + 64), w1); m2.mac(aie::load_v<64>(oa + 128), w1);
            const aie::vector<int8_t, 64> w2 = aie::load_v<64>(wd + 128);
            m0.mac(aie::shuffle_down_fill(A0, A1, 8), w2); m1.mac(aie::shuffle_down_fill(A1, A2, 8), w2); m2.mac(aie::shuffle_down_fill(A2, A3, 8), w2);
        }
    }
    aie::store_v(aA, m0.to_accum().to_vector<int32_t>(0)); aie::store_v(aA + 64, m1.to_accum().to_vector<int32_t>(0)); aie::store_v(aA + 128, m2.to_accum().to_vector<int32_t>(0));
}

} // namespace micro
} // namespace aiednn

#endif // AIEDNN_MICRO_CONV3X3_S2_H
