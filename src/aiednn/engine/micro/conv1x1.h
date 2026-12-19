/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// aiednn micro-kernel: the tile steps of the int8 1x1 conv template kernels (src/aiednn/engine/conv2d/conv1x1_kernel.cc,
// conv1x1_wide_kernel.cc).
// Macros, not functions: they are the statements of the yolo engine family inst_cv in their order, so that the
// compiler schedules the tile loop of a template instance as it schedules the family's.
#ifndef AIEDNN_MICRO_CONV1X1_H
#define AIEDNN_MICRO_CONV1X1_H

/* seed the 64-lane tile accumulator S: the plane's bias BV (32 lanes, both halves) on the first channel part, else
   the partial sums stored at ACC */
#define AIEDNN_C1_SEED(S, BV, ACC, FIRST)                                                                              \
    if (FIRST) {                                                                                                       \
        aie::accum<acc32, 32> hb;                                                                                      \
        hb.from_vector(BV, 0);                                                                                         \
        S.insert(0, hb);                                                                                               \
        S.insert(1, hb);                                                                                               \
    } else                                                                                                             \
        S.from_vector(aie::load_v<64>(&(ACC)[0]), 0);

/* finish a tile: store the partial sums RR at ACC, or (LAST channel part) requantize with policy EPT / constants PK
   into DST. The output is stored in two 32-byte halves: a row tile may start on a 32-byte boundary only */
#define AIEDNN_C1_FIN(EPT, RR, ACC, PK, DST, LAST)                                                                     \
    if (!(LAST))                                                                                                       \
        aie::store_v(&(ACC)[0], RR.to_vector<int32_t>(0));                                                             \
    else {                                                                                                             \
        const aie::vector<int8_t, 64> q8 = EPT::requant64(RR, PK);                                                     \
        int8_t *dst = DST;                                                                                             \
        aie::store_v(dst, q8.extract<32>(0));                                                                          \
        aie::store_v(dst + 32, q8.extract<32>(1));                                                                     \
    }

// ---- the wide form (conv2d/conv1x1_wide_kernel.cc; the family inst_w): one output plane at a time, the tiles of a
// row in passes of three (then a remainder pass of one or two) that share the plane's weight operands.
//   XC   the row's input chunks (NXC pointers; chunk c holds XPN planes of PITCHB bytes)
//   WPL  the plane's weight block [cb][64]      BV   its bias on 64 lanes      MV   its requantize constants
//   DSTP the plane's row in the output block    TB   the first tile of the pass  IPXB  bytes of a plane row

/* requantize tile T's accumulator Q into the plane row; the row's last tile may hold 32 valid bytes only */
#define AIEDNN_C1W_STORE(EPT, Q, MV, DSTP, T, IPXB)                                                                    \
    {                                                                                                                  \
        const aie::vector<int8_t, 64> v = EPT::requant64(Q, MV);                                                       \
        int8_t *dst = (DSTP) + 64 * (T);                                                                               \
        if (64 * (T) + 64 <= (IPXB))                                                                                   \
            aie::store_unaligned_v(dst, v, 32);                                                                        \
        else                                                                                                           \
            aie::store_unaligned_v(dst, v.extract<32>(0), 32);                                                         \
    }

#define AIEDNN_C1W_PASS3(EPT, MMT, XC, NXC, XPN, PITCHB, WPL, BV, MV, DSTP, TB, IPXB)                                  \
    {                                                                                                                  \
        aie::accum<acc32, 64> s;                                                                                       \
        s.from_vector(BV, 0);                                                                                          \
        MMT m0(s), m1(s), m2(s);                                                                                       \
        for (int c = 0; c < (NXC); c++) {                                                                              \
            for (int cb = 0; cb < (XPN); cb++) chess_prepare_for_pipelining {                                          \
                const aie::vector<int8_t, 64> b = aie::load_v<64>((WPL) + (c * (XPN) + cb) * 64);                      \
                const int8_t *p = (XC)[c] + cb * (PITCHB) + 64 * (TB);                                                 \
                m0.mac(aie::load_v<64>(p), b);                                                                         \
                m1.mac(aie::load_v<64>(p + 64), b);                                                                    \
                m2.mac(aie::load_v<64>(p + 128), b);                                                                   \
            }                                                                                                          \
        }                                                                                                              \
        const aie::accum<acc32, 64> qs[3] = {m0.to_accum(), m1.to_accum(), m2.to_accum()};                             \
        for (int k = 0; k < 3; k++)                                                                                    \
            AIEDNN_C1W_STORE(EPT, qs[k], MV, DSTP, (TB) + k, IPXB)                                                     \
    }

#define AIEDNN_C1W_PASS2(EPT, MMT, XC, NXC, XPN, PITCHB, WPL, BV, MV, DSTP, TB, IPXB)                                  \
    {                                                                                                                  \
        aie::accum<acc32, 64> s;                                                                                       \
        s.from_vector(BV, 0);                                                                                          \
        MMT m0(s), m1(s);                                                                                              \
        for (int c = 0; c < (NXC); c++) {                                                                              \
            for (int cb = 0; cb < (XPN); cb++) chess_prepare_for_pipelining {                                          \
                const aie::vector<int8_t, 64> b = aie::load_v<64>((WPL) + (c * (XPN) + cb) * 64);                      \
                const int8_t *p = (XC)[c] + cb * (PITCHB) + 64 * (TB);                                                 \
                m0.mac(aie::load_v<64>(p), b);                                                                         \
                m1.mac(aie::load_v<64>(p + 64), b);                                                                    \
            }                                                                                                          \
        }                                                                                                              \
        const aie::accum<acc32, 64> qs[2] = {m0.to_accum(), m1.to_accum()};                                            \
        for (int k = 0; k < 2; k++)                                                                                    \
            AIEDNN_C1W_STORE(EPT, qs[k], MV, DSTP, (TB) + k, IPXB)                                                     \
    }

#define AIEDNN_C1W_PASS1(EPT, MMT, XC, NXC, XPN, PITCHB, WPL, BV, MV, DSTP, TB, IPXB)                                  \
    {                                                                                                                  \
        aie::accum<acc32, 64> s;                                                                                       \
        s.from_vector(BV, 0);                                                                                          \
        MMT m0(s);                                                                                                     \
        for (int c = 0; c < (NXC); c++) {                                                                              \
            for (int cb = 0; cb < (XPN); cb++) chess_prepare_for_pipelining {                                          \
                const aie::vector<int8_t, 64> b = aie::load_v<64>((WPL) + (c * (XPN) + cb) * 64);                      \
                m0.mac(aie::load_v<64>((XC)[c] + cb * (PITCHB) + 64 * (TB)), b);                                       \
            }                                                                                                          \
        }                                                                                                              \
        AIEDNN_C1W_STORE(EPT, m0.to_accum(), MV, DSTP, TB, IPXB)                                                       \
    }

#endif // AIEDNN_MICRO_CONV1X1_H
