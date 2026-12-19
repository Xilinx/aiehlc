/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * r18_s2: the 3x3 stride-2 conv (pad 1) of an int8 ResNet-18 quantized by TVM, on P8 buffers, in place (stage S2R,
 * step R2). A small family of its own, written from the plain form of inst_s2q_kernel.cc (same dataflow: x split
 * over the mesh rows and broadcast along them, the column's weights held in its MemTile, even / odd pixel split,
 * 4 planes x 2 tiles of accumulators per MAC step). What differs from inst_s2q:
 *   planes       R2S_OPC output planes (8 channels each) per mesh column, a multiple of 4 (4 / 8 / 16 for 128 / 256 /
 *                512 output channels); the weights of a channel block arrive as OPC / 4 blocks of 2304 B.
 *   rows         R2S_HO real output rows, R2S_HP = HO rounded up to a multiple of 4 rows are walked (HP / 4 per
 *                core, the same DMA walk on every core). A row >= HO is a MASKED row: its input and weight blocks
 *                are taken and released without any arithmetic and its output block is the zero point (-128), which
 *                is what the P8 buffer holds there (the border below the image).
 *   width        the output block of a row holds exactly the R2S_WO real px of each plane (8 WO bytes); a last tile
 *                of fewer than 8 px is computed whole and only its real px are kept.
 *   epilogue     TVM's requantize, exact: requant_q31.h (31-bit multiplier, shift per channel, one rounding, + c0,
 *                clamp 0..255 = the ReLU). No activation table, floor rounding (the constants are explicit).
 * The 1x1 stride-2 downsample runs through this kernel with its weights on the centre tap (r18_s2_gen_data.py),
 * or FUSED into the 3x3 member of the same block (R2S_DS 1, step R6; the hand-written engine's "10th tap"): its
 * input px (2i, 2j) is padded px (2i + 1, 2j + 1), the centre tap's A tile, so the member computes both convs
 * from the same loads. The fused member writes OPC more planes per column (its own bias and requantize record
 * per plane) into a second tensor that follows the first in the same buffer: planes ZPL .. 2 ZPL - 1.
 *
 * Geometry macros (r18_s2_params.h, generated per layer; the build passes the same values as --define):
 *   R2S_CB input planes        R2S_OPC output planes per column     R2S_HO / R2S_WO real output rows / px
 *   R2S_HP rows walked         R2S_XR logical input rows = 2 HP + 1 R2S_RPI / R2S_RPO input / output row bytes
 *   R2S_PLI / R2S_PLO plane strides   R2S_XBASE / R2S_ZBASE first input byte / first interior output byte
 *   R2S_ZPL output planes = 4 OPC, R2S_OWB = 8 WO (literals of their own: the aie_layout pragma takes single tokens)
 *   x: [XR rows][CB planes x RPI]. Block of output row y = padded rows 2y .. 2y + 2 of one channel block.
 *      Layout contract: an input plane holds XR rows (PLI >= XR x RPI). For HP > HO that is more than the H + 2
 *      rows of the image (33 of 30 for 28 px, 17 of 16 for 14 px): the rows below the image are read by masked
 *      rows only (any content). The kernel analysis leaves no other form: a loop walks one tensor dim, every
 *      core walks the same blocks, and a layout is one-to-one (net_r18_s2.py).
 *   w: [4 columns][CB][OPC / 4][R2S_WQ B] = four planes x 9 taps x 64 B, then (R2S_DS) four downsample planes
 *      x 64 B; z: [HP rows][4 columns][1 + DS tensors][OPC planes x 8 WO bytes].
 *   R2S_NPB > 0: the column's parameter record (bias + requantize records, R2S_PSZ B) is not a table in the core
 *      (four columns x 32 planes x 176 B do not fit beside the accumulators of a fused 512-channel layer) but
 *      the first NPB blocks of the column's weights: each row copies them into the core before its channel
 *      blocks. r18_s2_p is then a one-line stand-in the kernel never reads.
 *   R2S_DS 1: the generator replaces the z layout pragma by the five-dim form (net_r18_s2.fused_kernel): a
 *      column's block is its OPC conv planes, then its OPC downsample planes R2S_ZTS bytes further.
 * Core (pm, pn): output rows HP / 4 x pn + r, output planes OPC pm .. OPC pm + OPC - 1.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "r18_s2_params.h" // R2S_* geometry, R2S_PSZ, r18_s2_p[4][R2S_PSZ]
#if defined(__chess__) || defined(AIE_API_X86EMU_H)
#include "requant_q31.h" // aiednn micro-kernel: exact TVM requantize (src/aiednn/micro); aie:: is only visible here
typedef aie::mmul<8, 8, 8, int8_t, int8_t> R2SMM;
#define R2S_BIAS(s, ob) { const aie::vector<int32_t, 8> b8 = aie::load_v<8>(Bv + 8 * (ob)); const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8); const aie::vector<int32_t, 32> b32 = aie::concat(b16, b16); (s).from_vector(aie::concat(b32, b32), 0); }
#define R2S_ACC_LD(s, ob, t) (s).from_vector(aie::load_v<64>(accs + ((ob) * nt + (t)) * 64), 0)
#define R2S_ACC_ST(m, ob, t) aie::store_v(accs + ((ob) * nt + (t)) * 64, (m).to_accum().to_vector<int32_t>(0))
#define R2S_MAC4(a, off) m0.mac(a, aie::load_v<64>(wd + (off))); m1.mac(a, aie::load_v<64>(wd + 576 + (off))); m2.mac(a, aie::load_v<64>(wd + 1152 + (off))); m3.mac(a, aie::load_v<64>(wd + 1728 + (off)));
#define R2S_MAC8(a, b, off) m0.mac(a, aie::load_v<64>(wd + (off))); n0.mac(b, aie::load_v<64>(wd + (off))); m1.mac(a, aie::load_v<64>(wd + 576 + (off))); n1.mac(b, aie::load_v<64>(wd + 576 + (off))); m2.mac(a, aie::load_v<64>(wd + 1152 + (off))); n2.mac(b, aie::load_v<64>(wd + 1152 + (off))); m3.mac(a, aie::load_v<64>(wd + 1728 + (off))); n3.mac(b, aie::load_v<64>(wd + 1728 + (off)));
/* Tile t of output px 8t .. 8t + 7, tap dx: dx 0 -> ev[8t + i], 1 -> od[8t + i], 2 -> ev[8t + i + 1].
   One pixel tile, the four output planes ob0 .. ob0 + 3 of one channel block (four accumulator chains). */
__attribute__((always_inline)) static void r2s_grp4(const int8_t *ev, const int8_t *od, int evb, const int8_t *wb, const int32_t *Bv, int32_t *accs, int ob0, int nt, int bias, int t) {
    aie::accum<acc32, 64> s0, s1, s2, s3;
    if (bias) {
        R2S_BIAS(s0, ob0 + 0); R2S_BIAS(s1, ob0 + 1); R2S_BIAS(s2, ob0 + 2); R2S_BIAS(s3, ob0 + 3);
    } else {
        R2S_ACC_LD(s0, ob0 + 0, t); R2S_ACC_LD(s1, ob0 + 1, t); R2S_ACC_LD(s2, ob0 + 2, t); R2S_ACC_LD(s3, ob0 + 3, t);
    }
    R2SMM m0(s0), m1(s1), m2(s2), m3(s3);
    for (int dy = 0; dy < 3; dy++) {
        const aie::vector<int8_t, 64> a0 = aie::load_v<64>(ev + dy * evb + 64 * t);
        const aie::vector<int8_t, 64> a1 = aie::load_v<64>(od + dy * evb + 64 * t);
        const aie::vector<int8_t, 64> a2 = aie::shuffle_down_fill(a0, aie::load_v<64>(ev + dy * evb + 64 * (t + 1)), 8);
        const int8_t *wd = wb + (3 * dy) * 64;
        R2S_MAC4(a0, 0);
        R2S_MAC4(a1, 64);
        R2S_MAC4(a2, 128);
    }
    R2S_ACC_ST(m0, ob0 + 0, t); R2S_ACC_ST(m1, ob0 + 1, t); R2S_ACC_ST(m2, ob0 + 2, t); R2S_ACC_ST(m3, ob0 + 3, t);
}
/* Two pixel tiles per step: eight accumulators (4 planes x 2 tiles), so consecutive VMACs never share one, and each
   weight vector feeds the two tiles' VMACs. An odd tile count ends with one tile (r2s_grp4). */
__attribute__((always_inline)) static void r2s_grp8(const int8_t *ev, const int8_t *od, int evb, const int8_t *wb, const int32_t *Bv, int32_t *accs, int ob0, int nt, int bias) {
    int t = 0;
    for (; t + 1 < nt; t += 2) {
        aie::accum<acc32, 64> s0, s1, s2, s3, u0, u1, u2, u3;
        if (bias) {
            R2S_BIAS(s0, ob0 + 0); R2S_BIAS(s1, ob0 + 1); R2S_BIAS(s2, ob0 + 2); R2S_BIAS(s3, ob0 + 3);
            R2S_BIAS(u0, ob0 + 0); R2S_BIAS(u1, ob0 + 1); R2S_BIAS(u2, ob0 + 2); R2S_BIAS(u3, ob0 + 3);
        } else {
            R2S_ACC_LD(s0, ob0 + 0, t); R2S_ACC_LD(s1, ob0 + 1, t); R2S_ACC_LD(s2, ob0 + 2, t); R2S_ACC_LD(s3, ob0 + 3, t);
            R2S_ACC_LD(u0, ob0 + 0, t + 1); R2S_ACC_LD(u1, ob0 + 1, t + 1); R2S_ACC_LD(u2, ob0 + 2, t + 1); R2S_ACC_LD(u3, ob0 + 3, t + 1);
        }
        R2SMM m0(s0), m1(s1), m2(s2), m3(s3), n0(u0), n1(u1), n2(u2), n3(u3);
        for (int dy = 0; dy < 3; dy++) {
            const aie::vector<int8_t, 64> a0 = aie::load_v<64>(ev + dy * evb + 64 * t);
            const aie::vector<int8_t, 64> a1 = aie::load_v<64>(od + dy * evb + 64 * t);
            const aie::vector<int8_t, 64> b0 = aie::load_v<64>(ev + dy * evb + 64 * (t + 1));
            const aie::vector<int8_t, 64> b1 = aie::load_v<64>(od + dy * evb + 64 * (t + 1));
            const aie::vector<int8_t, 64> a2 = aie::shuffle_down_fill(a0, b0, 8);
            const aie::vector<int8_t, 64> b2 = aie::shuffle_down_fill(b0, aie::load_v<64>(ev + dy * evb + 64 * (t + 2)), 8);
            const int8_t *wd = wb + (3 * dy) * 64;
            R2S_MAC8(a0, b0, 0);
            R2S_MAC8(a1, b1, 64);
            R2S_MAC8(a2, b2, 128);
        }
        R2S_ACC_ST(m0, ob0 + 0, t); R2S_ACC_ST(m1, ob0 + 1, t); R2S_ACC_ST(m2, ob0 + 2, t); R2S_ACC_ST(m3, ob0 + 3, t);
        R2S_ACC_ST(n0, ob0 + 0, t + 1); R2S_ACC_ST(n1, ob0 + 1, t + 1); R2S_ACC_ST(n2, ob0 + 2, t + 1); R2S_ACC_ST(n3, ob0 + 3, t + 1);
    }
    if (t < nt)
        r2s_grp4(ev, od, evb, wb, Bv, accs, ob0, nt, bias, t);
}
/* The fused 1x1 stride-2 downsample (R2S_DS): tile t reads the odd px of input row 1 (the centre tap's tile); four
   planes x two tiles of accumulators, one VMAC each per channel block. wd: the block's four planes x 64 B. */
__attribute__((always_inline)) static void r2s_ds8(const int8_t *od1, const int8_t *wd, const int32_t *Bv, int32_t *accs, int ob0, int nt, int bias) {
    int t = 0;
    for (; t + 1 < nt; t += 2) {
        aie::accum<acc32, 64> s0, s1, s2, s3, u0, u1, u2, u3;
        if (bias) {
            R2S_BIAS(s0, ob0 + 0); R2S_BIAS(s1, ob0 + 1); R2S_BIAS(s2, ob0 + 2); R2S_BIAS(s3, ob0 + 3);
            R2S_BIAS(u0, ob0 + 0); R2S_BIAS(u1, ob0 + 1); R2S_BIAS(u2, ob0 + 2); R2S_BIAS(u3, ob0 + 3);
        } else {
            R2S_ACC_LD(s0, ob0 + 0, t); R2S_ACC_LD(s1, ob0 + 1, t); R2S_ACC_LD(s2, ob0 + 2, t); R2S_ACC_LD(s3, ob0 + 3, t);
            R2S_ACC_LD(u0, ob0 + 0, t + 1); R2S_ACC_LD(u1, ob0 + 1, t + 1); R2S_ACC_LD(u2, ob0 + 2, t + 1); R2S_ACC_LD(u3, ob0 + 3, t + 1);
        }
        R2SMM m0(s0), m1(s1), m2(s2), m3(s3), n0(u0), n1(u1), n2(u2), n3(u3);
        const aie::vector<int8_t, 64> a = aie::load_v<64>(od1 + 64 * t);
        const aie::vector<int8_t, 64> b = aie::load_v<64>(od1 + 64 * (t + 1));
        m0.mac(a, aie::load_v<64>(wd)); n0.mac(b, aie::load_v<64>(wd));
        m1.mac(a, aie::load_v<64>(wd + 64)); n1.mac(b, aie::load_v<64>(wd + 64));
        m2.mac(a, aie::load_v<64>(wd + 128)); n2.mac(b, aie::load_v<64>(wd + 128));
        m3.mac(a, aie::load_v<64>(wd + 192)); n3.mac(b, aie::load_v<64>(wd + 192));
        R2S_ACC_ST(m0, ob0 + 0, t); R2S_ACC_ST(m1, ob0 + 1, t); R2S_ACC_ST(m2, ob0 + 2, t); R2S_ACC_ST(m3, ob0 + 3, t);
        R2S_ACC_ST(n0, ob0 + 0, t + 1); R2S_ACC_ST(n1, ob0 + 1, t + 1); R2S_ACC_ST(n2, ob0 + 2, t + 1); R2S_ACC_ST(n3, ob0 + 3, t + 1);
    }
    if (t < nt) {
        aie::accum<acc32, 64> s0, s1, s2, s3;
        if (bias) {
            R2S_BIAS(s0, ob0 + 0); R2S_BIAS(s1, ob0 + 1); R2S_BIAS(s2, ob0 + 2); R2S_BIAS(s3, ob0 + 3);
        } else {
            R2S_ACC_LD(s0, ob0 + 0, t); R2S_ACC_LD(s1, ob0 + 1, t); R2S_ACC_LD(s2, ob0 + 2, t); R2S_ACC_LD(s3, ob0 + 3, t);
        }
        R2SMM m0(s0), m1(s1), m2(s2), m3(s3);
        const aie::vector<int8_t, 64> a = aie::load_v<64>(od1 + 64 * t);
        m0.mac(a, aie::load_v<64>(wd)); m1.mac(a, aie::load_v<64>(wd + 64));
        m2.mac(a, aie::load_v<64>(wd + 128)); m3.mac(a, aie::load_v<64>(wd + 192));
        R2S_ACC_ST(m0, ob0 + 0, t); R2S_ACC_ST(m1, ob0 + 1, t); R2S_ACC_ST(m2, ob0 + 2, t); R2S_ACC_ST(m3, ob0 + 3, t);
    }
}
#endif
// AIEHLC_KERNEL_PROLOGUE_END

/* defaults = ResNet-18 layer 6 (layer2.0.conv1: 64 -> 128 channels, 56 px -> 28 px), used when the params header
   of the build has no geometry */
#ifndef R2S_CB
#define R2S_CB 8
#endif
#ifndef R2S_OPC
#define R2S_OPC 4
#endif
#ifndef R2S_HO
#define R2S_HO 28
#endif
#ifndef R2S_WO
#define R2S_WO 28
#endif
#ifndef R2S_HP
#define R2S_HP 28
#endif
#ifndef R2S_XR
#define R2S_XR 57
#endif
#ifndef R2S_PLI
#define R2S_PLI 29696
#endif
#ifndef R2S_RPI
#define R2S_RPI 512
#endif
#ifndef R2S_RPO
#define R2S_RPO 256
#endif
#ifndef R2S_PLO
#define R2S_PLO 7680
#endif
#ifndef R2S_XBASE
#define R2S_XBASE 0
#endif
#ifndef R2S_ZBASE
#define R2S_ZBASE 264
#endif
#ifndef R2S_OWB
#define R2S_OWB 224
#endif
#ifndef R2S_ZPL
#define R2S_ZPL 16
#endif
#ifndef R2S_DS
#define R2S_DS 0
#endif
#ifndef R2S_ZCS
#define R2S_ZCS 30720
#endif
#ifndef R2S_ZTS
#define R2S_ZTS 122880
#endif
#ifndef R2S_NPB
#define R2S_NPB 0
#endif
#ifndef R2S_WRF
#define R2S_WRF 0
#endif
#define R2S_OPT (R2S_OPC * (1 + R2S_DS)) /* planes a column stores: its conv planes, then its downsample planes */
#define R2S_WQ (2304 + 256 * R2S_DS)     /* weight bytes of one channel block x four planes */
#define R2S_RPC (R2S_HP / 4)
#define R2S_NT ((R2S_WO + 7) / 8)
#define R2S_LASTL (R2S_OWB - 64 * (R2S_NT - 1))
#define R2S_KIN (R2S_RPI / 64)
#define R2S_EVB ((32 * R2S_KIN > 64 * (R2S_NT + 1)) ? 32 * R2S_KIN : 64 * (R2S_NT + 1))
#define R2S_NQ (R2S_OPC / 4)
#define R2S_WCOL ((R2S_NPB + R2S_CB * R2S_NQ) * R2S_WQ)
/* R2S_WRF > 0: the column's weights are RESIDENT -- loaded once per launch as WRF blocks of CB / WRF channel blocks
   (all held in the port's depth-2 window), instead of a channel block's weights per output row (R2S_WRF 0: the
   streamed form moved RPC x the column's weights per image) */
#if R2S_WRF
#define R2S_WROWS (4 * R2S_WRF)
#define R2S_WCOLS (R2S_WCOL / R2S_WRF)
#define R2S_CBH (R2S_CB / R2S_WRF)
#if R2S_NPB != 0 || R2S_CB % R2S_WRF != 0 || R2S_WRF > 2
#error "r18_s2: resident weights need NPB 0, CB a multiple of WRF and WRF <= 2 (the window is ping-pong)"
#endif
#if R2S_NT > 4
#error "r18_s2: the resident form takes at most 4 px tiles per row"
#endif
#define R2S_EOB (R2S_RPI / 2) /* bytes of the E (or O) half of a padded row of one channel block */
#ifndef R2S_XRING
#define R2S_XRING 3
#endif
#else
#define R2S_WROWS 4
#define R2S_WCOLS R2S_WCOL
#endif
#define R2S_PARB (R2S_NPB > 0 ? R2S_NPB * R2S_WQ : 64) /* the core's copy of a streamed parameter record */
#define R2S_ZBLK (R2S_OPT * R2S_OWB)
/* alignment (bytes) of a plane's tile inside the output block: the block is 64-byte aligned, planes are OWB apart */
#if (R2S_OWB % 64) == 0
#define R2S_ZAL 64
#elif (R2S_OWB % 32) == 0
#define R2S_ZAL 32
#elif (R2S_OWB % 16) == 0
#define R2S_ZAL 16
#else
#define R2S_ZAL 8
#endif
#if R2S_OPC % 4 != 0 || R2S_HP % 4 != 0 || R2S_HP < R2S_HO || R2S_XR != 2 * R2S_HP + 1 || R2S_OWB != 8 * R2S_WO || R2S_ZPL != 4 * R2S_OPC || R2S_RPI % 64 != 0 || R2S_PLI < R2S_XR * R2S_RPI
#error "r18_s2: OPC and HP are multiples of 4, HP >= HO, XR = 2 HP + 1, OWB = 8 WO, ZPL = 4 OPC, RPI whole 64-B vectors, an input plane holds XR rows"
#endif
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#if R2S_WRF && defined(__chess__)
/* RESIDENT form (R2S_WRF): the column's weights held for the launch, x streamed one padded row (every channel block)
   at a time: each row is split once into its even / odd px (E / O: R2S_EOB bytes each per channel block) in a ring of
   3 rows on the core and released; output row y then reads rows 2y, 2y + 1, 2y + 2 like a stride-1 conv: tap dx 0 =
   E[8t + i], dx 1 = O[8t + i], dx 2 = E[8t + i + 1]. A group = PT px tiles x 2 output planes, the accumulators in
   registers over all channel blocks. */
#define R2SW_MAC2(T, A)                                                                                                \
    if constexpr (PT > T) {                                                                                            \
        (c##T##0).mac(A, b0);                                                                                          \
        (c##T##1).mac(A, b1);                                                                                          \
    }
#define R2SW_LD(T, P) r2sw_ld<(PT >= T)>((P) + 64 * (T))
// clang-format off
template <bool L>
__attribute__((always_inline)) static inline aie::vector<int8_t, 64> r2sw_ld(const int8_t *__restrict p) {
    // clang-format on
    if constexpr (L)
        return aie::load_v<64>(p);
    else
        return aie::zeros<int8_t, 64>();
}
#define R2SW_DY(RP, DY)                                                                                                \
    {                                                                                                                  \
        const int8_t *__restrict ep = (RP), *__restrict op = (RP) + R2S_EOB;                                           \
        const aie::vector<int8_t, 64> e0 = aie::load_v<64>(ep), e1 = R2SW_LD(1, ep), e2 = R2SW_LD(2, ep);              \
        const aie::vector<int8_t, 64> e3 = R2SW_LD(3, ep), e4 = R2SW_LD(4, ep);                                        \
        const int8_t *__restrict wd = wk + 192 * (DY);                                                                 \
        {                                                                                                              \
            const aie::vector<int8_t, 64> b0 = aie::load_v<64>(wd), b1 = aie::load_v<64>(wd + 576);                    \
            R2SW_MAC2(0, e0) R2SW_MAC2(1, e1) R2SW_MAC2(2, e2) R2SW_MAC2(3, e3)                                        \
        }                                                                                                              \
        {                                                                                                              \
            const aie::vector<int8_t, 64> b0 = aie::load_v<64>(wd + 64), b1 = aie::load_v<64>(wd + 640);               \
            R2SW_MAC2(0, aie::load_v<64>(op))                                                                          \
            R2SW_MAC2(1, R2SW_LD(1, op)) R2SW_MAC2(2, R2SW_LD(2, op)) R2SW_MAC2(3, R2SW_LD(3, op))                     \
        }                                                                                                              \
        {                                                                                                              \
            const aie::vector<int8_t, 64> b0 = aie::load_v<64>(wd + 128), b1 = aie::load_v<64>(wd + 704);              \
            R2SW_MAC2(0, aie::shuffle_down_fill(e0, e1, 8))                                                            \
            R2SW_MAC2(1, aie::shuffle_down_fill(e1, e2, 8)) R2SW_MAC2(2, aie::shuffle_down_fill(e2, e3, 8))            \
                R2SW_MAC2(3, aie::shuffle_down_fill(e3, e4, 8))                                                        \
        }                                                                                                              \
    }
/* requantize accumulator S (px tile TT, stored plane OB) into the output block o */
#define R2SW_ST(S, OB, TT, qk)                                                                                         \
    if constexpr (PT > TT) {                                                                                           \
        const aie::accum<acc32, 64> a = (S).to_accum();                                                                \
        const aie::vector<int8_t, 32> h0 = aiednn::micro::requant_q31_s8_32(a.extract<32>(0), qk);                     \
        const aie::vector<int8_t, 32> h1 = aiednn::micro::requant_q31_s8_32(a.extract<32>(1), qk);                     \
        int8_t *dst = o + R2S_OWB * (OB) + 64 * (TT);                                                                  \
        if constexpr (R2S_LASTL == 64 || (TT) < R2S_NT - 1) {                                                          \
            aie::store_unaligned_v(dst, aie::concat(h0, h1), R2S_ZAL);                                                 \
        } else {                                                                                                       \
            alignas(64) int8_t tl[64];                                                                                 \
            aie::store_v(tl, aie::concat(h0, h1));                                                                     \
            int i0 = 0;                                                                                                \
            if constexpr (R2S_LASTL >= 32) {                                                                           \
                aie::store_unaligned_v(dst, h0, R2S_ZAL < 32 ? R2S_ZAL : 32);                                          \
                i0 = 32;                                                                                               \
            }                                                                                                          \
            for (int i = i0; i < R2S_LASTL; i++)                                                                       \
                dst[i] = tl[i];                                                                                        \
        }                                                                                                              \
    }
#define R2SW_BIAS(S, OB)                                                                                               \
    {                                                                                                                  \
        const aie::vector<int32_t, 8> b8 = aie::load_v<8>(Bv + 8 * (OB));                                              \
        const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8);                                                      \
        const aie::vector<int32_t, 32> b32 = aie::concat(b16, b16);                                                    \
        (S).from_vector(aie::concat(b32, b32), 0);                                                                     \
    }
#define R2SW_ACCS                                                                                                      \
    aie::accum<acc32, 64> s0, s1;                                                                                      \
    R2SW_BIAS(s0, ob0)                                                                                                 \
    R2SW_BIAS(s1, ob0 + 1)                                                                                             \
    R2SMM c00(s0), c01(s1), c10(s0), c11(s1), c20(s0), c21(s1), c30(s0), c31(s1);
/* plane by plane: one requantize record load per plane (not per accumulator) */
#define R2SW_STORE                                                                                                     \
    {                                                                                                                  \
        const aiednn::micro::q31_regs q0 = aiednn::micro::q31_load(Qv + ob0 * AIEDNN_Q31_REC);                         \
        R2SW_ST(c00, ob0, 0, q0)                                                                                       \
        R2SW_ST(c10, ob0, 1, q0)                                                                                       \
        R2SW_ST(c20, ob0, 2, q0)                                                                                       \
        R2SW_ST(c30, ob0, 3, q0)                                                                                       \
    }                                                                                                                  \
    {                                                                                                                  \
        const aiednn::micro::q31_regs q1 = aiednn::micro::q31_load(Qv + (ob0 + 1) * AIEDNN_Q31_REC);                   \
        R2SW_ST(c01, ob0 + 1, 0, q1)                                                                                   \
        R2SW_ST(c11, ob0 + 1, 1, q1)                                                                                   \
        R2SW_ST(c21, ob0 + 1, 2, q1)                                                                                   \
        R2SW_ST(c31, ob0 + 1, 3, q1)                                                                                   \
    }
/* conv planes 4 q + j0, 4 q + j0 + 1 of output row y: r0 / r1 / r2 = the E / O rows of padded rows 2y, 2y + 1,
   2y + 2 ([CB][E, O][EOB]) */
// clang-format off
template <int PT>
__attribute__((noinline)) static void r2sw_conv(const int8_t *__restrict r0, const int8_t *__restrict r1,
                                                const int8_t *__restrict r2, const int8_t *const *wq, int q, int j0,
                                                const int8_t *__restrict pp, int8_t *__restrict o) {
    // clang-format on
    const int32_t *Bv = (const int32_t *)pp;
    const int8_t *Qv = pp + R2S_OPT * 32;
    const int ob0 = 4 * q + j0;
    R2SW_ACCS
    for (int h = 0; h < R2S_WRF; h++) {
        const int8_t *__restrict wk = wq[h] + q * R2S_WQ + 576 * j0;
        for (int cb = 0; cb < R2S_CBH; cb++)
            chess_prepare_for_pipelining chess_loop_range(R2S_CBH, R2S_CBH) {
                R2SW_DY(r0, 0)
                R2SW_DY(r1, 1)
                R2SW_DY(r2, 2)
                r0 += 2 * R2S_EOB;
                r1 += 2 * R2S_EOB;
                r2 += 2 * R2S_EOB;
                wk += R2S_NQ * R2S_WQ;
            }
    }
    R2SW_STORE
}
#if R2S_DS
/* the fused 1x1 stride-2 downsample, planes OPC + 4 q + j0, + 1: the odd px of padded row 2y + 1 (r1) */
// clang-format off
template <int PT>
__attribute__((noinline)) static void r2sw_ds(const int8_t *__restrict r1, const int8_t *const *wq, int q, int j0,
                                              const int8_t *__restrict pp, int8_t *__restrict o) {
    // clang-format on
    const int32_t *Bv = (const int32_t *)pp;
    const int8_t *Qv = pp + R2S_OPT * 32;
    const int ob0 = R2S_OPC + 4 * q + j0;
    R2SW_ACCS
    const int8_t *__restrict op = r1 + R2S_EOB;
    for (int h = 0; h < R2S_WRF; h++) {
        const int8_t *__restrict wk = wq[h] + q * R2S_WQ + 2304 + 64 * j0;
        for (int cb = 0; cb < R2S_CBH; cb++)
            chess_prepare_for_pipelining chess_loop_range(R2S_CBH, R2S_CBH) {
                const aie::vector<int8_t, 64> b0 = aie::load_v<64>(wk), b1 = aie::load_v<64>(wk + 64);
                R2SW_MAC2(0, aie::load_v<64>(op))
                R2SW_MAC2(1, R2SW_LD(1, op)) R2SW_MAC2(2, R2SW_LD(2, op)) R2SW_MAC2(3, R2SW_LD(3, op)) op +=
                    2 * R2S_EOB;
                wk += R2S_NQ * R2S_WQ;
            }
    }
    R2SW_STORE
}
#endif
/* padded row xr (every channel block, RPI bytes each) -> its E / O rows in slot d ([CB][E, O][EOB]) */
__attribute__((noinline)) static void r2sw_split(const int8_t *__restrict xr, int8_t *__restrict d) {
    for (int cb = 0; cb < R2S_CB; cb++)
        chess_prepare_for_pipelining chess_loop_range(R2S_CB, R2S_CB) {
            for (int k = 0; k < R2S_RPI / 128; k++) {
                const aie::vector<int8_t, 64> v0 = aie::load_v<64>(xr + 128 * k),
                                              v1 = aie::load_v<64>(xr + 128 * k + 64);
                aie::store_v(d + 64 * k, aie::filter_even(aie::concat(v0, v1), 8));
                aie::store_v(d + R2S_EOB + 64 * k, aie::filter_odd(aie::concat(v0, v1), 8));
            }
            xr += R2S_RPI;
            d += 2 * R2S_EOB;
        }
}
#endif
// AIEHLC_KERNEL_PROLOGUE_END
#define R2S_OPTS_W {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64}
#define R2S_OPTS_X {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 2, .align = 64}
#define R2S_OPTS_Z {.depth = 2, .align = 64}
/* RESIDENT form: x one padded row x every channel block per block (split into the E / O ring and released) */
#define R2S_OPTS_XW                                                                                                    \
    {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = R2S_XRING, .align = 64}

#pragma aie_layout(x, R2S_XBASE, R2S_XR:R2S_RPI, R2S_CB:R2S_PLI, R2S_RPI:1)
#pragma aie_layout(z, R2S_ZBASE, R2S_HP:R2S_RPO, R2S_ZPL:R2S_PLO, R2S_OWB:1)

#if R2S_WRF /* the weight window holds the plan's blocks (the column's weights, CB / WRF channel blocks each) */
#pragma halo_input_window
#endif
/* (R2S_WRF: net_r18_s2.wfirst_kernel swaps the x and w lines -- weights first: the core-memory allocator places
   the ports in order; x first left one 10 KB weight block below the buffer area, eating the core stack) */
__global__ void r18_s2_layer(aie::port<input_window_int8 *, aie::shape<R2S_XR, R2S_CB * R2S_RPI>> x,
                             aie::port<input_window_int8 *, aie::shape<R2S_WROWS, R2S_WCOLS>> w,
                             aie::port<output_window_int8 *, aie::shape<R2S_HP, 4 * R2S_ZBLK>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    aie::set_rounding(aie::rounding_mode::floor); /* requant_q31.h: every rounding constant is explicit */
    aie::set_saturation(aie::saturation_mode::saturate);
#if R2S_WRF
    const int8_t *pp = (const int8_t *)r18_s2_p + pm * R2S_PSZ;
    alignas(64) static int8_t eo[3][R2S_CB * 2 * R2S_EOB]; /* E / O rows of padded rows 2y, 2y + 1, 2y + 2 (ring) */
    const int8_t *wq[R2S_WRF];                             /* the column's weight blocks, held for the launch */
    for (int h = 0; h < R2S_WRF; h++)
        wq[h] = aie::load_buffer(w, {R2S_WRF * pm + h, 0}, {1, R2S_WCOLS}, R2S_OPTS_W);
    const int x0 = 2 * R2S_RPC * pn; /* the core's first padded row */
    {
        const int8_t *xr = aie::load_buffer(x, {x0, 0}, {1, R2S_CB * R2S_RPI}, R2S_OPTS_XW);
#if defined(__chess__)
        r2sw_split(xr, eo[0]);
#endif
        aie::release(x);
    }
    for (int r = 0; r < R2S_RPC; r++) {
        const int y = R2S_RPC * pn + r; /* output row; y >= HO: a masked row */
        for (int k = 1; k <= 2; k++) {
            const int8_t *xr = aie::load_buffer(x, {x0 + 2 * r + k, 0}, {1, R2S_CB * R2S_RPI}, R2S_OPTS_XW);
#if defined(__chess__)
            r2sw_split(xr, eo[(2 * r + k) % 3]);
#endif
            aie::release(x);
        }
        int8_t *o = aie::store_buffer(z, {y, R2S_ZBLK * pm}, {1, R2S_ZBLK}, R2S_OPTS_Z);
        if (y < R2S_HO) {
#if defined(__chess__) && !defined(R2SW_PROBE_NOCOMP)
            const int8_t *e0 = eo[(2 * r) % 3], *e1 = eo[(2 * r + 1) % 3], *e2 = eo[(2 * r + 2) % 3];
            for (int q = 0; q < R2S_NQ; q++)
                for (int j0 = 0; j0 < 4; j0 += 2) {
                    r2sw_conv<R2S_NT>(e0, e1, e2, wq, q, j0, pp, o);
#if R2S_DS
                    r2sw_ds<R2S_NT>(e1, wq, q, j0, pp, o);
#endif
                }
#endif
        } else {
            const aie::vector<int8_t, 32> zp = aie::broadcast<int8_t, 32>(-128);
            for (int i = 0; i < R2S_ZBLK; i += 32)
                aie::store_v(o + i, zp);
        }
        aie::commit(z);
    }
    for (int h = 0; h < R2S_WRF; h++)
        aie::release(w);
#else
    alignas(64) static int8_t par[R2S_PARB];              /* R2S_NPB > 0: the column's record, copied per row */
    const int8_t *pp = R2S_NPB > 0 ? par : (const int8_t *)r18_s2_p + pm * R2S_PSZ;
    const int32_t *Bv = (const int32_t *)pp;               /* bias of the column's 8 OPT output channels */
    const int8_t *Qv = pp + R2S_OPT * 32;                  /* one requant_q31.h record per plane */
    alignas(64) static int32_t accs[R2S_OPT][R2S_NT][64]; /* partial sums: OPT planes x NT px tiles of the row */
    alignas(64) static int8_t ev[3][R2S_EVB];             /* input row dy: even px 2i at entry i */
    alignas(64) static int8_t od[3][R2S_EVB];             /* input row dy: odd px 2i + 1 at entry i */
    for (int r = 0; r < R2S_RPC; r++) {
        const int y = R2S_RPC * pn + r; /* output row; y >= HO: a masked row */
        int8_t *o = aie::store_buffer(z, {y, R2S_ZBLK * pm}, {1, R2S_ZBLK}, R2S_OPTS_Z);
        for (int k = 0; k < R2S_NPB; k++) { /* the parameter record, as the column's first weight blocks */
            const int8_t *wb = aie::load_buffer(w, {pm, k * R2S_WQ}, {1, R2S_WQ}, R2S_OPTS_W);
            if (y < R2S_HO)
                for (int i = 0; i < R2S_WQ; i += 64)
                    aie::store_v(par + k * R2S_WQ + i, aie::load_v<64>(wb + i));
            aie::release(w);
        }
        for (int cb = 0; cb < R2S_CB; cb++) {
            const int8_t *xb = aie::load_buffer(x, {2 * y, cb * R2S_RPI}, {3, R2S_RPI}, R2S_OPTS_X);
            if (y < R2S_HO)
                for (int dy = 0; dy < 3; dy++)
                    for (int k = 0; k < R2S_KIN; k++) { /* 64 B = 8 px: 4 even px to ev, 4 odd px to od */
                        const aie::vector<int8_t, 64> v = aie::load_v<64>(xb + dy * R2S_RPI + 64 * k);
                        aie::store_v(ev[dy] + 32 * k, aie::filter_even(v, 8));
                        aie::store_v(od[dy] + 32 * k, aie::filter_odd(v, 8));
                    }
            aie::release(x);
            for (int q = 0; q < R2S_NQ; q++) { /* the weights of cb, four planes (R2S_WQ B) per block */
                const int8_t *wb = aie::load_buffer(w, {pm, (R2S_NPB + cb * R2S_NQ + q) * R2S_WQ}, {1, R2S_WQ}, R2S_OPTS_W);
                if (y < R2S_HO) {
                    r2s_grp8(&ev[0][0], &od[0][0], R2S_EVB, wb, Bv, &accs[0][0][0], 4 * q, R2S_NT, cb == 0);
                    if (R2S_DS)
                        r2s_ds8(&od[1][0], wb + 2304, Bv, &accs[0][0][0], R2S_OPC + 4 * q, R2S_NT, cb == 0);
                }
                aie::release(w);
            }
        }
        if (y < R2S_HO) {
            /* requantize the row into its block, planes in ascending order: a last tile of fewer than 8 px is stored
               whole and its tail is overwritten by the next plane's first tile; the block's very last tile keeps
               only its real px */
            for (int ob = 0; ob < R2S_OPT; ob++) {
                const aiednn::micro::q31_regs qk = aiednn::micro::q31_load(Qv + ob * AIEDNN_Q31_REC);
                for (int t = 0; t < R2S_NT; t++) {
                    aie::accum<acc32, 64> s;
                    s.from_vector(aie::load_v<64>(accs[ob][t]), 0);
                    const aie::vector<int8_t, 64> v = aie::concat(aiednn::micro::requant_q31_s8_32(s.extract<32>(0), qk),
                                                                  aiednn::micro::requant_q31_s8_32(s.extract<32>(1), qk));
                    int8_t *dst = o + R2S_OWB * ob + 64 * t;
                    if (R2S_LASTL == 64 || t < R2S_NT - 1 || ob < R2S_OPT - 1) {
                        aie::store_unaligned_v(dst, v, R2S_ZAL);
                    } else {
                        alignas(64) int8_t tail[64];
                        aie::store_v(tail, v);
                        for (int i = 0; i < R2S_LASTL; i++)
                            dst[i] = tail[i];
                    }
                }
            }
        } else {
            const aie::vector<int8_t, 32> zp = aie::broadcast<int8_t, 32>(-128);
            for (int i = 0; i < R2S_ZBLK; i += 32)
                aie::store_v(o + i, zp);
        }
        aie::commit(z);
    }
#endif
}
