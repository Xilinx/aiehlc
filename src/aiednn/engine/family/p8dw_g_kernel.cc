/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Depthwise 3 x 3 stride-1 convolution (SiLU table or none, optional fused residual add) in place on the engine's
 * P8 batch buffers, for ANY layer geometry: p8dw_u_kernel.cc with every size and every aie_layout stride taken from
 * the DWL_* literals that dw_layer_gen_data.py (DW_GEOM=1) writes into dwg_params.h from the layer file -- channel
 * blocks, rows, px per row (non-square maps), P8 row pitch. Arithmetic, knobs and ports are those of p8dw_u_kernel.cc.
 *
 * Mesh DWL_MR x 4 (the test partitions DWL_MR mesh rows): DWL_MR = 4, 2 or 1, the largest that divides CB / 4, so
 * 256 / 128 channels and up run on 16 cores, 64 channels on 8, 32 on 4. Core (pm, pn) takes the DWL_BPC =
 * CB / (4 DWL_MR) whole planes from block DWL_BPC (DWL_MR pn + pm) and all rows -- for DWL_MR 4 the p8dw_u split.
 * (Row segments of one plane per core, which would keep 16 cores busy on 64 channels, are not expressible: a
 * column's shim walk then needs 4 address dimensions.)
 * Limits (checked): a multiple of 4 channel blocks; rows of 8 px or a multiple of 4 px from 16 px on; DWG_RPS
 * divides DW_H; DW_ADD_RING divides DW_H; S1_TRI only for 20-px rows.
 *
 * In-place s1 variant of p8dw_kernel.cc (x = the input's P8 buffer, z = the output's),
 * same arithmetic as dwg_s1_kernel.cc (the layout is the P8 plane order of p8dw_kernel.cc). Knobs for probes:
 *   DWG_PROBE=1  compute off; S1_NOCOPY  no window copy; S1_RING3  one copy per row into a 3-slot ring with
 *   per-tap row pointers; S1_CW64  64-byte copy steps; S1_STAMP  klog cycle totals of core (0,0).
 * Opt-in (default 0, the kernel as before):
 *   S1_LUTB=1   the SiLU table's second array at DMb 0x7F400 (memory bank 3, the free 1 KB under the klog area; never
 *               together with klog / S1_STAMP) and the first alone on the stack (bank 0): the lookup reads both in one
 *               cycle, 0.71 cycle per byte in one bank, 0.52 in two (skill aielutbankconflict). Not with S1_LUTREG /
 *               S1_LUTAT. The output is the same.
 *   DW_NOACT=1  the layer has no activation: the SiLU table pass and its set-up are left out.
 *   DW_ADD=1    fused residual add in the same launch (layers 52 / 98): a third port a = the addend's P8 buffer (the
 *               geometry of z), read in place. One broadcast stream per mesh column (program_id(1)) carries the
 *               row of its 4 cores' planes through a MemTile ring; each core takes its DW1_BPC planes. After the
 *               row's requantize (and table): out = sat8(rsr(v Av + a Aa + C, SH)) with DW_AV / DW_AA / DW_AC /
 *               DW_ASH of dwg_params.h (dw_layer_gen_data.py with DW_ADD=1), the arithmetic of inst_add_kernel.cc.
 *               A per-core addend stream next to the per-core x is not routable (two per-core streams), and a
 *               rider needs a broadcast host: hence the broadcast.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "dwg_params.h" // dwg_wc (compact weights), dwg_B, dwg_M, dwg_lut (layer constants)

/* Layer geometry: the literals of dwg_params.h (dw_layer_gen_data.py with DW_GEOM=1). DW_CB / DW_H / DW_WPX are the
   generator's defines of the member (net_gen2.py); they are checked against the literals where they are given. */
#ifndef DWL_MR
#error "p8dw_g_kernel.cc needs the geometry literals of dw_layer_gen_data.py with DW_GEOM=1 (DWL_* in dwg_params.h)"
#endif
#ifndef DW_CB
#define DW_CB DWL_CB /* channel blocks of 8 channels */
#endif
#ifndef DW_H
#define DW_H DWL_H /* interior rows */
#endif
#ifndef DW_WPX
#define DW_WPX DWL_WPX /* P8 pixels per padded row */
#endif
#define DW_W DWL_W /* interior pixels per row */
#if DW_CB != DWL_CB || DW_H != DWL_H || DW_WPX != DWL_WPX
#error "p8dw_g_kernel.cc: DW_CB / DW_H / DW_WPX differ from the geometry literals of dwg_params.h"
#endif
#if DW_W % 4 != 0 || (DW_W < 16 && DW_W != 8)
#error "p8dw_g_kernel.cc: rows of 8 px or of a multiple of 4 px from 16 px on"
#endif
#define DW1_CORES 4       /* mesh columns: q = pm * DW1_CORES + pn */
#define DW1_BPC DWL_BPC   /* channel blocks per core: cb0 = DW1_BPC * (DWL_MR pn + pm) */
#define DW1_NR DWL_HP     /* padded input rows per core */
#define DW1_NO DWL_H      /* output rows per core */
#define DW1_ROW DWL_ROW   /* one padded P8 row of one block: DW_WPX px x 8 ch */
#define DW1_NPX 40        /* output pixels per chunk */
#define DW1_OBLK DWL_OBLK /* one output block row: DW_W px x 8 ch */
#ifndef S1_IN_DEPTH
#define S1_IN_DEPTH 2 /* core depth of the input window (probe knob) */
#endif
#ifndef S1_IN_RING
#define S1_IN_RING 1 /* MemTile ring depth of the input (probe knob) */
#endif
#define DW1_OPTS_X {.depth = S1_IN_DEPTH, .stage = aie::stage::memtile_ring, .ring = S1_IN_RING}
#ifndef DW_NOACT
#define DW_NOACT 0
#endif
#ifndef DW_ADD
#define DW_ADD 0
#endif
#if DW_ADD
#ifndef DW_ADD_RING
#define DW_ADD_RING 4 /* MemTile ring of the addend stream: divides the DW_H row chunks of a column */
#endif
#define DW1_ABLK (DWL_A_NP * DW1_OBLK) /* one addend row of a mesh column: its DWL_MR cores' planes */
#if DW_H % DW_ADD_RING != 0
#error "DW_ADD: DW_ADD_RING must divide DW_H"
#endif
#define DW1_OPTS_A {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = DW_ADD_RING}
#endif

/* The 9 taps of one dy row for chains 2 tp (ac) and 2 tp + 1 (bc). Plain: unaligned loads per tap.
   S1_SHUF: three aligned loads of the row and shuffle_down_fill for dx = 1, 2 (the engine dw_pair form). */
#ifdef S1_SHUF
#define S1_DY(W, ac, bc, pd, dy, tp)                                                                                   \
    {                                                                                                                  \
        const aie::vector<int8_t, 64> A0 = aie::load_v<64>((pd) + (2 * (tp)) * 64);                                    \
        const aie::vector<int8_t, 64> B0 = aie::load_v<64>((pd) + (2 * (tp) + 1) * 64);                                \
        const aie::vector<int8_t, 64> C0 = aie::load_v<64>((pd) + (2 * (tp) + 2) * 64);                                \
        for (int dx = 0; dx < 3; dx++) {                                                                               \
            const aie::vector<int8_t, 64> wt = aie::load_v<64>((W) + ((dy) * 3 + dx) * 64);                            \
            aie::vector<int8_t, 64> a0 = A0;                                                                           \
            aie::vector<int8_t, 64> a1 = B0;                                                                           \
            if (dx > 0) {                                                                                              \
                a0 = aie::shuffle_down_fill(A0, B0, 8 * dx);                                                           \
                a1 = aie::shuffle_down_fill(B0, C0, 8 * dx);                                                           \
            }                                                                                                          \
            ac = aie::mac(ac, a0, wt);                                                                                 \
            bc = aie::mac(bc, a1, wt);                                                                                 \
        }                                                                                                              \
    }
#else
#define S1_DY(W, ac, bc, pd, dy, tp)                                                                                   \
    {                                                                                                                  \
        for (int dx = 0; dx < 3; dx++) {                                                                               \
            const aie::vector<int8_t, 64> wt = aie::load_v<64>((W) + ((dy) * 3 + dx) * 64);                            \
            const aie::vector<int8_t, 64> a0 = aie::load_unaligned_v<64>((pd) + (2 * (tp)) * 64 + dx * 8, 8);          \
            const aie::vector<int8_t, 64> a1 = aie::load_unaligned_v<64>((pd) + (2 * (tp) + 1) * 64 + dx * 8, 8);      \
            ac = aie::mac(ac, a0, wt);                                                                                 \
            bc = aie::mac(bc, a1, wt);                                                                                 \
        }                                                                                                              \
    }
#endif
/* Row tail. The pair loop covers 128 B = 16 px per step, so a row of DW1_OBLK bytes that is not a multiple of 128
   (40 px: 320 B = 2 pairs + 64 B; 20 px: 160 B = 1 pair + 32 B) leaves its last bytes uncomputed. The tail is one
   64-B chunk (8 px) ending at the row's end, the single-chunk form of the pair arithmetic (taps read at +dx*8 of
   the chunk's own input bytes). For 20 px it overlaps the last pair's second half: the same values are stored twice,
   and the SiLU pass runs after both. Compiled out (an empty statement) when the row is a whole number of pairs. */
#if DW1_OBLK % 128 != 0
#define DW1_T0 (DW1_OBLK - 64)
#define DW1_TAIL(W, BINIT, MV, P0, P1, P2, DSTP)                                                                       \
    do {                                                                                                               \
        aie::accum<acc32, 64> tc = BINIT;                                                                              \
        for (int dy = 0; dy < 3; dy++) {                                                                               \
            const int8_t *pd = dy == 0 ? (P0) : (dy == 1 ? (P1) : (P2));                                               \
            for (int dx = 0; dx < 3; dx++) {                                                                           \
                const aie::vector<int8_t, 64> wt = aie::load_v<64>((W) + ((dy) * 3 + dx) * 64);                        \
                const aie::vector<int8_t, 64> a0 = aie::load_unaligned_v<64>((pd) + DW1_T0 + dx * 8, 8);               \
                tc = aie::mac(tc, a0, wt);                                                                             \
            }                                                                                                          \
        }                                                                                                              \
        for (int h = 0; h < 2; h++) {                                                                                  \
            const aie::vector<int16_t, 32> ta = tc.extract<32>(h).to_vector<int16_t>(DW1_S1);                          \
            S1_STORE_REQ((DSTP) + DW1_T0 + h * 32, (aie::mul(ta, MV)).to_vector<int8_t>(DW1_S - DW1_S1));              \
        }                                                                                                              \
    } while (0)
#else
#define DW1_TAIL(W, BINIT, MV, P0, P1, P2, DSTP) ((void)0)
#endif
/* One output row of one channel block: taps dy read rows P0, P1, P2 (pointer to pixel c0 of each row).
   Phase stamps (S1_STAMP) go to c_mac / c_req / c_lut / c_out of the kernel body. S1_LUTOUT: the requantized
   bytes go straight to the output window and the SiLU table is applied in place there (no scratch copy). */
#define DW1_ROW_COMPUTE(W, BINIT, MV, P0, P1, P2, OUTP)                                                                \
    do {                                                                                                               \
        alignas(64) int8_t scratch[DW1_OBLK];                                                                          \
        int8_t *dst = S1_DST(scratch, OUTP);                                                                           \
        unsigned tp0 = S1_T();                                                                                         \
        for (int tp = 0; tp < DW1_OBLK / 128; tp++) {                                                                  \
            aie::accum<acc32, 64> ac = BINIT;                                                                          \
            aie::accum<acc32, 64> bc = BINIT;                                                                          \
            for (int dy = 0; dy < 3; dy++) {                                                                           \
                const int8_t *pd = dy == 0 ? (P0) : (dy == 1 ? (P1) : (P2));                                           \
                S1_DY(W, ac, bc, pd, dy, tp);                                                                          \
            }                                                                                                          \
            S1_ADD(c_mac, tp0);                                                                                        \
            tp0 = S1_T();                                                                                              \
            for (int h = 0; h < 2; h++) {                                                                              \
                const aie::vector<int16_t, 32> ta = ac.extract<32>(h).to_vector<int16_t>(DW1_S1);                      \
                const aie::vector<int16_t, 32> tb = bc.extract<32>(h).to_vector<int16_t>(DW1_S1);                      \
                S1_STORE_REQ(dst + (2 * tp) * 64 + h * 32, (aie::mul(ta, MV)).to_vector<int8_t>(DW1_S - DW1_S1));      \
                S1_STORE_REQ(dst + (2 * tp + 1) * 64 + h * 32, (aie::mul(tb, MV)).to_vector<int8_t>(DW1_S - DW1_S1));  \
            }                                                                                                          \
            S1_ADD(c_req, tp0);                                                                                        \
            tp0 = S1_T();                                                                                              \
        }                                                                                                              \
        DW1_TAIL(W, BINIT, MV, P0, P1, P2, dst);                                                                       \
        unsigned tl = S1_T();                                                                                          \
        S1_LUT(dwg_L, dst, DW1_OBLK / 32); /* pieces of 32 B: one call per block row */                                \
        S1_ADD(c_lut, tl);                                                                                             \
        tl = S1_T();                                                                                                   \
        S1_COPYOUT(dst, OUTP, tl);                                                                                     \
    } while (0)
/* S1_TRI (20-px rows only): the row is three independent chains -- ac (px 0-7), bc (px 8-15), cc (px 12-19, the tail
   chunk at byte DW1_T0) -- so the 27 VMAC of a row interleave instead of one serial chain per tail. The overlap
   bytes 96..127 are computed twice with identical values. One row = one call, no pair loop. */
#ifdef S1_TRI
#if DW1_OBLK != 160
#error "S1_TRI: the three-chain row form is for 20-px rows (DW_W 20)"
#endif
#define S1_DY3(W, ac, bc, cc, pd, dy)                                                                                  \
    {                                                                                                                  \
        const aie::vector<int8_t, 64> A0 = aie::load_v<64>((pd));                                                      \
        const aie::vector<int8_t, 64> B0 = aie::load_v<64>((pd) + 64);                                                 \
        const aie::vector<int8_t, 64> C0 = aie::load_v<64>((pd) + 128);                                                \
        for (int dx = 0; dx < 3; dx++) {                                                                               \
            const aie::vector<int8_t, 64> wt = aie::load_v<64>((W) + ((dy) * 3 + dx) * 64);                            \
            aie::vector<int8_t, 64> a0 = A0;                                                                           \
            aie::vector<int8_t, 64> a1 = B0;                                                                           \
            if (dx > 0) {                                                                                              \
                a0 = aie::shuffle_down_fill(A0, B0, 8 * dx);                                                           \
                a1 = aie::shuffle_down_fill(B0, C0, 8 * dx);                                                           \
            }                                                                                                          \
            const aie::vector<int8_t, 64> a2 = aie::load_unaligned_v<64>((pd) + DW1_T0 + dx * 8, 8);                   \
            ac = aie::mac(ac, a0, wt);                                                                                 \
            bc = aie::mac(bc, a1, wt);                                                                                 \
            cc = aie::mac(cc, a2, wt);                                                                                 \
        }                                                                                                              \
    }
#define DW1_ROW_COMPUTE_T(W, BINIT, MV, P0, P1, P2, OUTP)                                                              \
    do {                                                                                                               \
        alignas(64) int8_t scratch[DW1_OBLK];                                                                          \
        int8_t *dst = S1_DST(scratch, OUTP);                                                                           \
        unsigned tp0 = S1_T();                                                                                         \
        aie::accum<acc32, 64> ac = BINIT;                                                                              \
        aie::accum<acc32, 64> bc = BINIT;                                                                              \
        aie::accum<acc32, 64> cc = BINIT;                                                                              \
        for (int dy = 0; dy < 3; dy++) {                                                                               \
            const int8_t *pd = dy == 0 ? (P0) : (dy == 1 ? (P1) : (P2));                                               \
            S1_DY3(W, ac, bc, cc, pd, dy);                                                                             \
        }                                                                                                              \
        S1_ADD(c_mac, tp0);                                                                                            \
        tp0 = S1_T();                                                                                                  \
        for (int h = 0; h < 2; h++) {                                                                                  \
            const aie::vector<int16_t, 32> ta = ac.extract<32>(h).to_vector<int16_t>(DW1_S1);                          \
            const aie::vector<int16_t, 32> tb = bc.extract<32>(h).to_vector<int16_t>(DW1_S1);                          \
            const aie::vector<int16_t, 32> tc = cc.extract<32>(h).to_vector<int16_t>(DW1_S1);                          \
            S1_STORE_REQ(dst + h * 32, (aie::mul(ta, MV)).to_vector<int8_t>(DW1_S - DW1_S1));                          \
            S1_STORE_REQ(dst + 64 + h * 32, (aie::mul(tb, MV)).to_vector<int8_t>(DW1_S - DW1_S1));                     \
            S1_STORE_REQ(dst + DW1_T0 + h * 32, (aie::mul(tc, MV)).to_vector<int8_t>(DW1_S - DW1_S1));                 \
        }                                                                                                              \
        S1_ADD(c_req, tp0);                                                                                            \
        unsigned tl = S1_T();                                                                                          \
        S1_LUT(dwg_L, dst, DW1_OBLK / 32);                                                                             \
        S1_ADD(c_lut, tl);                                                                                             \
        tl = S1_T();                                                                                                   \
        S1_COPYOUT(dst, OUTP, tl);                                                                                     \
    } while (0)
#define DW1_ROW_COMPUTE_SEL DW1_ROW_COMPUTE_T
#else
#define DW1_ROW_COMPUTE_SEL DW1_ROW_COMPUTE
#endif
// x: element (q * (H + 2) + R, i * DWL_ROW + b) of core q = 4 pm + pn -> plane DWL_BPC (DWL_MR pn + pm) + i, padded
// row R, byte b; z likewise from the interior origin DWL_ZBASE. The pragma takes single-token literals (the DWL_*
// macros of dwg_params.h) and a factor of count 1 costs the shim walk an address dimension, so a mesh of one row or
// one plane per core has its own form (the pragma handler sees the active branch only).
#if DWL_MR > 1 && DWL_BPC > 1
// clang-format off
#pragma aie_layout(x, 0, DWL_MR:DWL_LA, 4:DWL_LB, DWL_HP:DWL_ROW, DWL_BPC:DWL_PL, DWL_ROW:1)
#pragma aie_layout(z, DWL_ZBASE, DWL_MR:DWL_LA, 4:DWL_LB, DWL_H:DWL_ROW, DWL_BPC:DWL_PL, DWL_OBLK:1)
// clang-format on
#elif DWL_MR > 1
// clang-format off
#pragma aie_layout(x, 0, DWL_MR:DWL_LA, 4:DWL_LB, DWL_HP:DWL_ROW, DWL_ROW:1)
#pragma aie_layout(z, DWL_ZBASE, DWL_MR:DWL_LA, 4:DWL_LB, DWL_H:DWL_ROW, DWL_OBLK:1)
// clang-format on
#elif DWL_BPC > 1
// clang-format off
#pragma aie_layout(x, 0, 4:DWL_LB, DWL_HP:DWL_ROW, DWL_BPC:DWL_PL, DWL_ROW:1)
#pragma aie_layout(z, DWL_ZBASE, 4:DWL_LB, DWL_H:DWL_ROW, DWL_BPC:DWL_PL, DWL_OBLK:1)
// clang-format on
#else
// clang-format off
#pragma aie_layout(x, 0, 4:DWL_LB, DWL_HP:DWL_ROW, DWL_ROW:1)
#pragma aie_layout(z, DWL_ZBASE, 4:DWL_LB, DWL_H:DWL_ROW, DWL_OBLK:1)
// clang-format on
#endif
#if DW_ADD
// a: element (pn * H + r, p * DWL_OBLK + b) -> plane DWL_A_NP pn + p, interior row r, byte b (the geometry of z)
#if DWL_A_NP > 1
// clang-format off
#pragma aie_layout(a, DWL_ZBASE, 4:DWL_LB, DWL_H:DWL_ROW, DWL_A_NP:DWL_PL, DWL_OBLK:1)
// clang-format on
#else
// clang-format off
#pragma aie_layout(a, DWL_ZBASE, 4:DWL_LB, DWL_H:DWL_ROW, DWL_OBLK:1)
// clang-format on
#endif
#endif
#if defined(__chess__) && defined(S1_LUTB)
#if defined(S1_LUTREG) || defined(S1_LUTAT) || defined(S1_STAMP)
#error "p8dw_g_kernel.cc: S1_LUTB is not combined with S1_LUTREG / S1_LUTAT / S1_STAMP"
#endif
static int16_t chess_storage(DMb : 0x7F400) s1_lutcd[512];
#endif
// AIEHLC_KERNEL_PROLOGUE_END
#ifndef DWG_RPS
#define DWG_RPS 1 /* output rows per store block: a divisor of DW_H */
#endif
#if DW_H % DWG_RPS != 0
#error "p8dw_g_kernel.cc: DWG_RPS must divide the output rows (DW_H)"
#endif
#ifndef DWG_PROBE
#define DWG_PROBE 0 /* 1 = compute off (timing probe; the golden check fails by design) */
#endif
#if defined(S1_STAMP) && defined(__chess__)
#define S1_T() ((unsigned)aie::tile::current().cycles())
#define S1_ADD(v, t0) ((v) += S1_T() - (t0))
#else
#define S1_T() 0u
#define S1_ADD(v, t0) ((void)(v), (void)(t0))
#endif
#if defined(S1_LUTREG) && defined(__chess__) /* requantize -> SiLU in registers, one store (no LUT pass) */
#define S1_STORE_REQ(P, V) aie::store_v((P), s1_lk.fetch(V))
#else
#define S1_STORE_REQ(P, V) aie::store_v((P), (V))
#endif
#ifdef S1_LUTOUT
#define S1_DST(scratch, OUTP) (OUTP)
#else
#define S1_DST(scratch, OUTP) (scratch)
#endif
/* The table pass of N 32-byte pieces at D. aiehlc_lut8_apply works in steps of FOUR pieces (128 B): a count that is
   not a multiple of 4 makes it look up, in place, up to 96 B past the pieces. Layer 120 (256 ch, 20 px, S1_LUTJOIN:
   2 blocks x 160 B = 10 pieces) ran 64 B over every row; past the last row of the store block that is the memory
   behind the output buffer -- with S1_HOIST the static weight pattern, when the link puts it there: images 2..
   wrong from the second (pong) buffer on. So the whole steps run in place and the last 1-3 pieces through a 128-B
   scratch. Compiled out for a count that is a multiple of 4 (every other depthwise layer). */
#define DW1_LUT_PIECES(APPLY, D, N)                                                                                    \
    do {                                                                                                               \
        if ((N) / 4 > 0)                                                                                               \
            APPLY((D), (N) & ~3);                                                                                      \
        if ((N) % 4 != 0) {                                                                                            \
            alignas(64) int8_t lut_tail[128];                                                                          \
            int8_t *lut_d = (D) + ((N) & ~3) * 32;                                                                     \
            for (int lut_k = 0; lut_k < ((N) % 4) * 32; lut_k += 32)                                                   \
                aie::store_v(lut_tail + lut_k, aie::load_v<32>(lut_d + lut_k));                                        \
            for (int lut_k = ((N) % 4) * 32; lut_k < 128; lut_k += 32)                                                 \
                aie::store_v(lut_tail + lut_k, aie::zeros<int8_t, 32>());                                              \
            APPLY(lut_tail, 4);                                                                                        \
            for (int lut_k = 0; lut_k < ((N) % 4) * 32; lut_k += 32)                                                   \
                aie::store_v(lut_d + lut_k, aie::load_v<32>(lut_tail + lut_k));                                        \
        }                                                                                                              \
    } while (0)
#if defined(S1_LUTB) && defined(__chess__)
#define DW1_LUT_STD(d, n) aiehlc_lut8_apply_at(s1_lutab, s1_lutcd, d, n)
#else
#define DW1_LUT_STD(d, n) aiehlc_lut8_apply(dwg_L, d, n)
#endif
#define DW1_LUT_AT(d, n) aiehlc_lut8_apply_at(s1_lab, s1_lcd, d, n)
#if defined(S1_NOLUT) || defined(S1_LUTJOIN) || defined(S1_LUTREG) || DW_NOACT
#define S1_LUT(L, d, n) ((void)0) /* S1_LUTJOIN: the SiLU runs once per row for both blocks (body) */
#elif defined(S1_LUTAT) &&                                                                                             \
    defined(__chess__) /* ab / cd as two arrays (aiehlc_lut8_apply_at): a placement test for the bank rule */
#define S1_LUT(L, d, n) DW1_LUT_PIECES(DW1_LUT_AT, d, n)
#else
#define S1_LUT(L, d, n) DW1_LUT_PIECES(DW1_LUT_STD, d, n)
#endif
#ifdef S1_LUTOUT /* the requantized bytes are already in the output window */
#define S1_COPYOUT(dst, OUTP, tl) S1_ADD(c_out, tl)
#else
#define S1_COPYOUT(dst, OUTP, tl)                                                                                      \
    do {                                                                                                               \
        for (int i = 0; i < DW1_OBLK; i += 32)                                                                         \
            aie::store_unaligned_v((OUTP) + i, aie::load_v<32>((dst) + i), 8);                                         \
        S1_ADD(c_out, tl);                                                                                             \
    } while (0)
#endif

__global__ void
layer_p8dw(aie::port<input_window_int8 *, aie::shape<DWL_MR * DW1_CORES * DW1_NR, DW1_BPC * DW1_ROW>> x,
#if DW_ADD
           aie::port<input_window_int8 *, aie::shape<DW1_CORES * DWL_H, DW1_ABLK>> a,
#endif
           aie::port<output_window_int8 *, aie::shape<DWL_MR * DW1_CORES * DW1_NO, DW1_BPC * DW1_OBLK>> z) {
    alignas(64) int8_t win[DW1_BPC][6][DW1_ROW];
#ifdef S1_HOIST /* weight pattern built once per launch group: the persistent body re-runs per image */
    alignas(64) static int8_t wl_s[DW1_BPC][9 * 64];
    static int s1_wl_ready = 0;
    int8_t(*wl)[9 * 64] = wl_s;
#else
    alignas(64) int8_t wl[DW1_BPC][9 * 64];
#endif
    int8_t *o = nullptr;
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    const int q0 = aie::program_id(0) * DW1_CORES + aie::program_id(1);
    /* the core's first physical channel block */
    const int cb0 = DW1_BPC * (DWL_MR * aie::program_id(1) + aie::program_id(0));
    aie::accum<acc32, 64> binit[DW1_BPC];
    aie::vector<int16_t, 32> mvv[DW1_BPC];
#ifdef S1_HOIST
    if (!s1_wl_ready) {
        for (int bi = 0; bi < DW1_BPC; bi++)
            for (int t = 0; t < 9; t++)
                for (int px = 0; px < 8; px++)
                    for (int ch = 0; ch < 8; ch++)
                        wl[bi][t * 64 + px * 8 + ch] = dwg_wc[((cb0 + bi) * 9 + t) * 8 + ch];
        s1_wl_ready = 1;
    }
#endif
    for (int bi = 0; bi < DW1_BPC; bi++) {
#ifndef S1_HOIST
        for (int t = 0; t < 9; t++)
            for (int px = 0; px < 8; px++)
                for (int ch = 0; ch < 8; ch++)
                    wl[bi][t * 64 + px * 8 + ch] = dwg_wc[((cb0 + bi) * 9 + t) * 8 + ch];
#endif
        alignas(64) int32_t bpat[32];
        alignas(64) int16_t mpat[32];
        for (int i = 0; i < 32; i++) {
            bpat[i] = dwg_B[(cb0 + bi) * 8 + (i & 7)];
            mpat[i] = dwg_M[(cb0 + bi) * 8 + (i & 7)];
        }
        aie::accum<acc32, 32> bh;
        bh.from_vector(aie::load_v<32>(bpat), 0);
        binit[bi].insert(0, bh);
        binit[bi].insert(1, bh);
        mvv[bi] = aie::load_v<32>(mpat);
    }
#if !DW_NOACT
#if defined(S1_LUTB) && defined(__chess__)
    alignas(64) int16_t s1_lutab[512];
    aiehlc_lut8_set_at(s1_lutab, s1_lutcd, dwg_lut);
#else
    aiehlc_lut8 dwg_L;
    aiehlc_lut8_set(dwg_L, dwg_lut);
#endif
#endif
#if DW_ADD /* the add constants of the layer */
    const aie::vector<int16_t, 32> add_av = aie::broadcast<int16_t, 32>((int16_t)DW_AV);
    const aie::vector<int16_t, 32> add_aa = aie::broadcast<int16_t, 32>((int16_t)DW_AA);
    const aie::vector<int32_t, 32> add_cv = aie::broadcast<int32_t, 32>((int32_t)DW_AC);
#endif
#if defined(S1_LUTREG) && defined(__chess__)
    typedef aie::lut<4, int8_t, int8_t> S1Lut;
    typedef aie::parallel_lookup<int8_t, S1Lut, aie::lut_oor_policy::truncate> S1Lookup;
    const S1Lut s1_lut(256, (const int8_t *)dwg_L.ab, (const int8_t *)dwg_L.cd);
    S1Lookup s1_lk(s1_lut, 0, 128);
#endif
#if defined(S1_LUTAT) && defined(__chess__)
    alignas(64) int16_t s1_lab[512];
    alignas(64) int16_t s1_lcd[512];
    aiehlc_lut8_set_at(s1_lab, s1_lcd, dwg_lut);
#endif
    unsigned c_wait = 0, c_copy = 0, c_comp = 0, c_sto = 0, c_mac = 0, c_req = 0, c_lut = 0, c_out = 0;
    const unsigned t_all = S1_T();
    for (int R = 0; R < DW1_NR; R++) {
        unsigned tw = S1_T();
        const int8_t *xr = aie::load_buffer(x, {(aie::program_id(0) * DW1_CORES + aie::program_id(1)) * DW1_NR + R, 0},
                                            {1, DW1_BPC * DW1_ROW}, DW1_OPTS_X);
        S1_ADD(c_wait, tw);
        unsigned tc = S1_T();
#ifndef S1_NOCOPY
        for (int i = 0; i < DW1_BPC; i++) {
#ifdef S1_RING3
            int8_t *s0 = &win[i][R % 3][0];
            int8_t *s1 = s0;
            (void)s1;
#else
            int8_t *s0 = &win[i][R % 3][0];
            int8_t *s1 = &win[i][R % 3 + 3][0];
#endif
#ifdef S1_CW64
            for (int k = 0; k < DW1_ROW; k += 64) {
                const aie::vector<int8_t, 64> v = aie::load_unaligned_v<64>(xr + i * DW1_ROW + k, 32);
                aie::store_v(s0 + k, v);
#ifndef S1_RING3
                aie::store_v(s1 + k, v);
#endif
            }
#else
            for (int k = 0; k < DW1_ROW; k += 32) {
                const aie::vector<int8_t, 32> v = aie::load_v<32>(xr + i * DW1_ROW + k);
                aie::store_v(s0 + k, v);
#ifndef S1_RING3
                aie::store_v(s1 + k, v);
#endif
            }
#endif
        }
#endif
        aie::release(x);
        S1_ADD(c_copy, tc);
        if (R >= 2) {
            const int r = R - 2;
            const int s = r % 3;
            const int rb = r % DWG_RPS;
            unsigned tsto = S1_T();
            if (rb == 0)
                o = aie::store_buffer(z, {q0 * DW1_NO + r, 0}, {DWG_RPS, DW1_BPC * DW1_OBLK});
            S1_ADD(c_sto, tsto);
#if DW_ADD /* the addend row of output row r: the mesh column's planes, this core's at program_id(0) * DW1_BPC */
            const int8_t *ar = aie::load_buffer(a, {aie::program_id(1) * DWL_H + r, 0}, {1, DW1_ABLK}, DW1_OPTS_A);
#endif
            for (int bi = 0; bi < DW1_BPC; bi++) {
                const int8_t *w = wl[bi];
#ifdef S1_RING3
                const int8_t *p0 = &win[bi][r % 3][0];
                const int8_t *p1 = &win[bi][(r + 1) % 3][0];
                const int8_t *p2 = &win[bi][(r + 2) % 3][0];
#else
                const int8_t *p0 = &win[bi][s][0];
                const int8_t *p1 = &win[bi][s + 1][0];
                const int8_t *p2 = &win[bi][s + 2][0];
#endif
                int8_t *ob = o + rb * DW1_BPC * DW1_OBLK + bi * DW1_OBLK;
                unsigned tcp = S1_T();
#if DWG_PROBE != 1
                DW1_ROW_COMPUTE_SEL(w, binit[bi], mvv[bi], p0, p1, p2, ob);
#endif
                S1_ADD(c_comp, tcp);
            }
#if defined(S1_LUTJOIN) && !defined(S1_LUTREG) && DWG_PROBE != 1 &&                                                    \
    !DW_NOACT /* both blocks of the row are contiguous: one 40-piece lookup */
            {
                unsigned tlj = S1_T();
                DW1_LUT_PIECES(DW1_LUT_STD, o + rb * DW1_BPC * DW1_OBLK, DW1_BPC * DW1_OBLK / 32);
                S1_ADD(c_lut, tlj);
            }
#endif
#if DW_ADD /* engine order: after the table: the row := sat8(rsr(row Av + addend Aa + C, SH)), both blocks at once */
            {
#if DWG_PROBE != 1
                int8_t *orow = o + rb * DW1_BPC * DW1_OBLK;
                const int8_t *ap = ar + aie::program_id(0) * DW1_BPC * DW1_OBLK;
                for (int k = 0; k < DW1_BPC * DW1_OBLK; k += 32) {
                    aie::accum<acc32, 32> ra;
                    ra.from_vector(add_cv, 0);
                    ra = aie::mac(ra, aie::load_v<32>(orow + k), add_av);
                    ra = aie::mac(ra, aie::load_unaligned_v<32>(ap + k), add_aa);
                    aie::store_v(orow + k, ra.to_vector<int8_t>(DW_ASH));
                }
#endif
                aie::release(a);
            }
#endif
            if (rb == DWG_RPS - 1) {
                unsigned tcm = S1_T();
                aie::commit(z);
                S1_ADD(c_sto, tcm);
            }
        }
    }
#if defined(S1_STAMP) && defined(__chess__)
    if (q0 == 0) {
        klog("WAIT", (int32_t)c_wait);
        klog("COPY", (int32_t)c_copy);
        klog("COMP", (int32_t)c_comp);
        klog("STO ", (int32_t)c_sto);
        klog("MAC ", (int32_t)c_mac);
        klog("REQ ", (int32_t)c_req);
        klog("LUT ", (int32_t)c_lut);
        klog("OUT ", (int32_t)c_out);
        klog("TOT ", (int32_t)(S1_T() - t_all));
    }
#endif
}
