/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// aiednn micro-kernel: block-local steps of the 3x3 stride-1 PASS conv template kernels
// (src/aiednn/engine/conv2d/conv3x3_pass_kernel.cc). They work on blocks already in core memory: no load_buffer, no DMA,
// no layer constant; sizes are arguments. Macros, so the kernel text is the statement sequence itself.
// The AIE API (chess) or src/mlir/runtime/aie_api_x86emu.h (x86), conv_epilogue.h and conv3x3_band.h
// (AIEDNN_C3_REQ) are included first.
//
// Names the tile macros share (all arguments):
//   EPT    the epilogue policy            MMT    the mmul type (aie::mmul<8, 8, 8, int8_t, int8_t>)
//   XB     the pass's x block from the first padded row of THIS output row on: plane cbl, padded row dy, at
//          XB + cbl * XPL + dy * PITCH  (XPL = bytes of one plane of the block = (RPP + 2) PITCH)
//   WS     the plane's weight block of the pass: [tap][cbl][64]      CBS  input planes of the pass
//   H / LASTH   the pass index and "this is the last pass" (h == NQ - 1)
//   BI     the bias accumulator of the plane (64 lanes)
//   QA     the partial sums of this (row, plane): int32 [tiles][64]
//   PK     the plane's requantize constants (EPT::plane)
//   SC     the plane row in the output block (the tiles are requantized straight into it)
#ifndef AIEDNN_MICRO_CONV3X3_PASS_H
#define AIEDNN_MICRO_CONV3X3_PASS_H

/* the partial sum Q (int32 [64]) of a tile into its accumulator A (passes after the first) */
#define AIEDNN_C3P_QINIT(A, Q)                                                                                         \
    {                                                                                                                  \
        aie::accum<acc32, 32> s0, s1;                                                                                  \
        s0.from_vector(aie::load_v<32>(Q), 0);                                                                         \
        s1.from_vector(aie::load_v<32>((Q) + 32), 0);                                                                  \
        A.insert(0, s0);                                                                                               \
        A.insert(1, s1);                                                                                               \
    }

/* the accumulator RR of a tile after a pass: kept as the partial sum Q, or (last pass) requantized into DST */
#define AIEDNN_C3P_QOUT(EPT, RR, LASTH, Q, PK, DST)                                                                    \
    if (!(LASTH)) {                                                                                                    \
        aie::store_v(Q, RR.extract<32>(0).to_vector<int32_t>(0));                                                      \
        aie::store_v((Q) + 32, RR.extract<32>(1).to_vector<int32_t>(0));                                               \
    } else {                                                                                                           \
        AIEDNN_C3_REQ(EPT, RR, PK, DST)                                                                                \
    }

/* TG 1: one 8-px tile T of a row of whole tiles. Per (dy, cbl) the 10 px of the padded row are two aligned 64-byte
   loads; tap dx is those bytes shifted down by 8 dx. Where the pitch ends with the row's px, the last tile's
   second load repeats the first (its lanes feed masked px only: the kernel checks that). */
#define AIEDNN_C3P_TILE1(EPT, MMT, XB, XPL, PITCH, WS, CBS, H, LASTH, BI, QA, PK, SC, T)                               \
    {                                                                                                                  \
        aie::accum<acc32, 64> ai = BI;                                                                                 \
        if ((H) > 0)                                                                                                   \
            AIEDNN_C3P_QINIT(ai, (QA)[T])                                                                              \
        MMT m(ai);                                                                                                     \
        const int v1o = (T) * 64 + 128 <= (PITCH) ? 64 : 0;                                                            \
        for (int dy = 0; dy < 3; dy++) {                                                                               \
            const int8_t *xr = (XB) + dy * (PITCH) + (T) * 64;                                                         \
            const int8_t *wr = (WS) + dy * 3 * (CBS) * 64;                                                             \
            for (int cbl = 0; cbl < (CBS); cbl++)                                                                      \
                chess_prepare_for_pipelining {                                                                         \
                    const aie::vector<int8_t, 64> v0 = aie::load_v<64>(xr + cbl * (XPL));                              \
                    const aie::vector<int8_t, 64> v1 = aie::load_v<64>(xr + cbl * (XPL) + v1o);                        \
                    m.mac(v0, aie::load_v<64>(wr + cbl * 64));                                                         \
                    m.mac(aie::shuffle_down_fill(v0, v1, 8), aie::load_v<64>(wr + ((CBS) + cbl) * 64));                \
                    m.mac(aie::shuffle_down_fill(v0, v1, 16), aie::load_v<64>(wr + (2 * (CBS) + cbl) * 64));           \
                }                                                                                                      \
        }                                                                                                              \
        const aie::accum<acc32, 64> rr = m.to_accum();                                                                 \
        AIEDNN_C3P_QOUT(EPT, rr, LASTH, (QA)[T], PK, (SC) + (T) * 64)                                                  \
    }

/* TG 3: the three tile MACs of one tap (dy, cbl) at dx; E0 .. E2 are the operands of tiles 0 .. 2 */
#define AIEDNN_C3P_SHMAC3(WS, CBS, DYV, CBL, DX, E0, E1, E2)                                                           \
    {                                                                                                                  \
        const aie::vector<int8_t, 64> wv = aie::load_v<64>((WS) + (((DYV) * 3 + (DX)) * (CBS) + (CBL)) * 64);          \
        m0.mac(E0, wv);                                                                                                \
        m1.mac(E1, wv);                                                                                                \
        m2.mac(E2, wv);                                                                                                \
    }

/* TG 3 frame: accumulators, the MAC loops BODY (which names ap = the (dy, cbl) row and A0 ..), the three stores
   at byte offsets O1 / O2 of tiles 1 / 2 in the plane row */
#define AIEDNN_C3P_GROUP3_HEAD(MMT, H, BI, QA)                                                                         \
    aie::accum<acc32, 64> a0 = BI, a1 = BI, a2 = BI;                                                                   \
    if ((H) > 0) {                                                                                                     \
        AIEDNN_C3P_QINIT(a0, (QA)[0])                                                                                  \
        AIEDNN_C3P_QINIT(a1, (QA)[1])                                                                                  \
        AIEDNN_C3P_QINIT(a2, (QA)[2])                                                                                  \
    }                                                                                                                  \
    MMT m0(a0), m1(a1), m2(a2);
#define AIEDNN_C3P_GROUP3_TAIL(EPT, LASTH, QA, PK, SC, O1, O2)                                                         \
    const aie::accum<acc32, 64> r0 = m0.to_accum(), r1 = m1.to_accum(), r2 = m2.to_accum();                            \
    AIEDNN_C3P_QOUT(EPT, r0, LASTH, (QA)[0], PK, (SC))                                                                 \
    AIEDNN_C3P_QOUT(EPT, r1, LASTH, (QA)[1], PK, (SC) + (O1))                                                          \
    AIEDNN_C3P_QOUT(EPT, r2, LASTH, (QA)[2], PK, (SC) + (O2))

/* TG 3, W 20: tile starts px 0, 8, 12 (the last tile is shifted 4 px so its reads stay in the row; its first four
   px recompute tile 1's last four with the same values). Slots A0 A1 A2; tile 2 reads (A1, A2) at 32 + 8 dx */
#define AIEDNN_C3P_GROUP3_W20(EPT, MMT, XB, XPL, PITCH, WS, CBS, H, LASTH, BI, QA, PK, SC)                             \
    {                                                                                                                  \
        AIEDNN_C3P_GROUP3_HEAD(MMT, H, BI, QA)                                                                         \
        for (int dy = 0; dy < 3; dy++)                                                                                 \
            for (int cbl = 0; cbl < (CBS); cbl++) {                                                                    \
                const int8_t *ap = (XB) + cbl * (XPL) + dy * (PITCH);                                                  \
                const aie::vector<int8_t, 64> A0 = aie::load_v<64>(ap), A1 = aie::load_v<64>(ap + 64),                 \
                                              A2 = aie::load_v<64>(ap + 128);                                          \
                AIEDNN_C3P_SHMAC3(WS, CBS, dy, cbl, 0, A0, A1, aie::shuffle_down_fill(A1, A2, 32))                     \
                AIEDNN_C3P_SHMAC3(WS, CBS, dy, cbl, 1, aie::shuffle_down_fill(A0, A1, 8),                              \
                                  aie::shuffle_down_fill(A1, A2, 8), aie::shuffle_down_fill(A1, A2, 40))               \
                AIEDNN_C3P_SHMAC3(WS, CBS, dy, cbl, 2, aie::shuffle_down_fill(A0, A1, 16),                             \
                                  aie::shuffle_down_fill(A1, A2, 16), aie::shuffle_down_fill(A1, A2, 48))              \
            }                                                                                                          \
        AIEDNN_C3P_GROUP3_TAIL(EPT, LASTH, QA, PK, SC, 64, 96)                                                         \
    }

/* TG 3, W 24: tile starts px 0, 8, 16; slots A0 .. A3 */
#define AIEDNN_C3P_GROUP3_W24(EPT, MMT, XB, XPL, PITCH, WS, CBS, H, LASTH, BI, QA, PK, SC)                             \
    {                                                                                                                  \
        AIEDNN_C3P_GROUP3_HEAD(MMT, H, BI, QA)                                                                         \
        for (int dy = 0; dy < 3; dy++)                                                                                 \
            for (int cbl = 0; cbl < (CBS); cbl++) {                                                                    \
                const int8_t *ap = (XB) + cbl * (XPL) + dy * (PITCH);                                                  \
                const aie::vector<int8_t, 64> A0 = aie::load_v<64>(ap), A1 = aie::load_v<64>(ap + 64),                 \
                                              A2 = aie::load_v<64>(ap + 128), A3 = aie::load_v<64>(ap + 192);          \
                AIEDNN_C3P_SHMAC3(WS, CBS, dy, cbl, 0, A0, A1, A2)                                                     \
                AIEDNN_C3P_SHMAC3(WS, CBS, dy, cbl, 1, aie::shuffle_down_fill(A0, A1, 8),                              \
                                  aie::shuffle_down_fill(A1, A2, 8), aie::shuffle_down_fill(A2, A3, 8))                \
                AIEDNN_C3P_SHMAC3(WS, CBS, dy, cbl, 2, aie::shuffle_down_fill(A0, A1, 16),                             \
                                  aie::shuffle_down_fill(A1, A2, 16), aie::shuffle_down_fill(A2, A3, 16))              \
            }                                                                                                          \
        AIEDNN_C3P_GROUP3_TAIL(EPT, LASTH, QA, PK, SC, 64, 128)                                                        \
    }

/* TG 5: the five tile MACs of one tap column (dy, cbl) at dx, from the aligned slots A0 .. A5 (tile k at byte
   64 k of the row, dx 8 bytes per px); SH is one of the three shifts below */
#define AIEDNN_C3P_SH0(X, Y) X
#define AIEDNN_C3P_SH8(X, Y) aie::shuffle_down_fill(X, Y, 8)
#define AIEDNN_C3P_SH16(X, Y) aie::shuffle_down_fill(X, Y, 16)
#define AIEDNN_C3P_SHMAC5(WS, CBS, DYV, CBL, DX, SH)                                                                   \
    {                                                                                                                  \
        const aie::vector<int8_t, 64> wv = aie::load_v<64>((WS) + (((DYV) * 3 + (DX)) * (CBS) + (CBL)) * 64);          \
        m0.mac(SH(A0, A1), wv);                                                                                        \
        m1.mac(SH(A1, A2), wv);                                                                                        \
        m2.mac(SH(A2, A3), wv);                                                                                        \
        m3.mac(SH(A3, A4), wv);                                                                                        \
        m4.mac(SH(A4, A5), wv);                                                                                        \
    }

/* TG 5: the five tiles TG0 .. TG0 + 4 of a row of whole tiles: five accumulators live, one weight load feeds
   five MACs per tap */
#define AIEDNN_C3P_GROUP5(EPT, MMT, XB, XPL, PITCH, WS, CBS, H, LASTH, BI, QA, PK, SC, TG0)                            \
    {                                                                                                                  \
        aie::accum<acc32, 64> a0 = BI, a1 = BI, a2 = BI, a3 = BI, a4 = BI;                                             \
        if ((H) > 0) {                                                                                                 \
            AIEDNN_C3P_QINIT(a0, (QA)[(TG0) + 0])                                                                      \
            AIEDNN_C3P_QINIT(a1, (QA)[(TG0) + 1])                                                                      \
            AIEDNN_C3P_QINIT(a2, (QA)[(TG0) + 2])                                                                      \
            AIEDNN_C3P_QINIT(a3, (QA)[(TG0) + 3])                                                                      \
            AIEDNN_C3P_QINIT(a4, (QA)[(TG0) + 4])                                                                      \
        }                                                                                                              \
        MMT m0(a0), m1(a1), m2(a2), m3(a3), m4(a4);                                                                    \
        for (int dy = 0; dy < 3; dy++)                                                                                 \
            for (int cbl = 0; cbl < (CBS); cbl++) {                                                                    \
                const int8_t *ap = (XB) + cbl * (XPL) + dy * (PITCH) + (TG0) * 64;                                     \
                const aie::vector<int8_t, 64> A0 = aie::load_v<64>(ap), A1 = aie::load_v<64>(ap + 64),                 \
                                              A2 = aie::load_v<64>(ap + 128), A3 = aie::load_v<64>(ap + 192),          \
                                              A4 = aie::load_v<64>(ap + 256), A5 = aie::load_v<64>(ap + 320);          \
                AIEDNN_C3P_SHMAC5(WS, CBS, dy, cbl, 0, AIEDNN_C3P_SH0)                                                 \
                AIEDNN_C3P_SHMAC5(WS, CBS, dy, cbl, 1, AIEDNN_C3P_SH8)                                                 \
                AIEDNN_C3P_SHMAC5(WS, CBS, dy, cbl, 2, AIEDNN_C3P_SH16)                                                \
            }                                                                                                          \
        const aie::accum<acc32, 64> r0 = m0.to_accum(), r1 = m1.to_accum(), r2 = m2.to_accum(),                        \
                                    r3 = m3.to_accum(), r4 = m4.to_accum();                                            \
        AIEDNN_C3P_QOUT(EPT, r0, LASTH, (QA)[(TG0) + 0], PK, (SC) + ((TG0) + 0) * 64)                                  \
        AIEDNN_C3P_QOUT(EPT, r1, LASTH, (QA)[(TG0) + 1], PK, (SC) + ((TG0) + 1) * 64)                                  \
        AIEDNN_C3P_QOUT(EPT, r2, LASTH, (QA)[(TG0) + 2], PK, (SC) + ((TG0) + 2) * 64)                                  \
        AIEDNN_C3P_QOUT(EPT, r3, LASTH, (QA)[(TG0) + 3], PK, (SC) + ((TG0) + 3) * 64)                                  \
        AIEDNN_C3P_QOUT(EPT, r4, LASTH, (QA)[(TG0) + 4], PK, (SC) + ((TG0) + 4) * 64)                                  \
    }

/* N bytes (a multiple of 16) of an addend segment from its window SRC to the gathered rows DST */
#define AIEDNN_C3P_SEGCOPY(DST, SRC, N)                                                                                \
    {                                                                                                                  \
        const int8_t *__restrict gs = (SRC);                                                                           \
        int8_t *__restrict gd = (DST);                                                                                 \
        for (int k = 0; k < (N); k += 16)                                                                              \
            chess_prepare_for_pipelining aie::store_v(gd + k, aie::load_v<16>(gs + k));                                \
    }

/* the fused add of one plane row SC (N bytes, a multiple of 128) with the addend row AR, in place, as four
   independent chains per 128-byte step: every load before any store, so the chains overlap whatever the compiler
   assumes about the two pointers */
#define AIEDNN_C3P_ADDROW4(EPT, SC, AR, N, AK)                                                                         \
    {                                                                                                                  \
        int8_t *__restrict ad_ = (SC);                                                                                 \
        const int8_t *__restrict aa_ = (AR);                                                                           \
        for (int i = 0; i < (N); i += 128)                                                                             \
            chess_prepare_for_pipelining chess_loop_range(2, ) {                                                       \
                const aie::vector<int8_t, 32> av0 = aie::load_v<32>(ad_ + i), av1 = aie::load_v<32>(ad_ + i + 32),     \
                                              av2 = aie::load_v<32>(ad_ + i + 64), av3 = aie::load_v<32>(ad_ + i + 96); \
                const aie::vector<int8_t, 32> ar0 = aie::load_v<32>(aa_ + i), ar1 = aie::load_v<32>(aa_ + i + 32),     \
                                              ar2 = aie::load_v<32>(aa_ + i + 64), ar3 = aie::load_v<32>(aa_ + i + 96); \
                const aie::vector<int8_t, 32> s0 = EPT::add(av0, ar0, AK), s1 = EPT::add(av1, ar1, AK),                \
                                              s2 = EPT::add(av2, ar2, AK), s3 = EPT::add(av3, ar3, AK);                \
                aie::store_v(ad_ + i, s0);                                                                             \
                aie::store_v(ad_ + i + 32, s1);                                                                        \
                aie::store_v(ad_ + i + 64, s2);                                                                        \
                aie::store_v(ad_ + i + 96, s3);                                                                        \
            }                                                                                                          \
    }

/* valid region of one output row (OPC planes of IPX bytes at ROW): a row past the tensor's rows (BELOW) is all
   border cells, else the px from VW on are; they get the border value ZP */
#define AIEDNN_C3P_MASKROW(ROW, OPC, IPX, VW, BELOW, ZP)                                                               \
    if (BELOW) {                                                                                                       \
        for (int p = 0; p < (OPC); p++)                                                                                \
            for (int i = 0; i < (IPX); i += 32)                                                                        \
                aie::store_v((ROW) + p * (IPX) + i, aie::broadcast<int8_t, 32>((int8_t)(ZP)));                         \
    } else {                                                                                                           \
        for (int p = 0; p < (OPC); p++)                                                                                \
            for (int i = 8 * (VW); i < (IPX); i++)                                                                     \
                (ROW)[p * (IPX) + i] = (int8_t)(ZP);                                                                   \
    }

#endif // AIEDNN_MICRO_CONV3X3_PASS_H
