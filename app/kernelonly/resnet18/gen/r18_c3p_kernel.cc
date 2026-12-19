/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * r18_c3p: the PASS form of a ResNet-18 3x3 stride-1 conv part at 14 px / 7 px (family r18_c3x; stage S2R step R7).
 * Same member as the band form (the derived inst_c3_kernel.cc of r18_c3x_derive.py): same ports x / w / res / z, same
 * P8 images in place, same TVM (q31) requantize, fused add and valid-region mask, same macro names -- so the tests
 * (r18_c3x_test.cc, r18_c3x_test_m.cc) and the chain take it unchanged. What differs is the order of the work, and
 * with it the bytes the weight stream moves per image:
 *
 *   band form   for each output ROW: every plane's weight blocks.  The MemTile replays the column's weights once per
 *               output row of the core: NROW x OPC x NH blocks per image (294,912 B per mesh column at 7 px and at
 *               14 px). At ~7.8 B per cycle that stream alone is 37.8 k cycles of a part's 47-58 k (board 2026-12-08).
 *   pass form   for each input-channel block h (NH passes): ONE x block of CBS planes x (NROW + 2) padded rows, and for
 *               each output plane ONE weight block that serves ALL rows of the core; the partial sums of every
 *               (row, plane, tile) are kept between the passes. OPC x NH blocks per image: 1 / NROW of the bytes.
 *
 * The data movement is the one inst_c3q_kernel.cc uses for INST3_RPP (yolo layers 37 .. 40, 93, 116), with
 * RPP = NROW (one row group per core):
 *   x    [CB planes][XR padded rows][PITCH]: pass h loads {CBS, NROW + 2, PITCH} at {h CBS, NROW pn, 0}; a mesh row's
 *        cores share it (broadcast).
 *   w    [MESH][OPC NH blocks of BLKB], block (h, p) at {pm, (h OPC + p) BLKB}; held in the column's MemTile (.keep)
 *        and replayed once per image. A block is [tap][cbl][64] as in the band form (r18_c3_gen_data.py).
 *   res  the addend rides the x stream, so it comes in the core's NH rounds: segment h = INST3_RSEG = NROW PITCH / NH
 *        bytes per plane of the core's NROW interior rows (contiguous in the plane), gathered into arow.
 *   z    one block per core and image: [NROW rows][OPC planes][IPX]; the last pass requantizes straight into it, the
 *        add and the mask work there in place.
 * Geometry: W = 8 NT (the run geometry of r18_c3x_gen_data.py: 16 x 16 for 14 px, 8 x 8 for 7 px); a tile reads
 * px 8 t .. 8 t + 9 of a padded row as two aligned 64-byte loads inside the PITCH bytes of the row.
 * Every helper is a macro and every array a function-local static: net_member.py prefixes macros, not functions.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "inst_params.h" // inst_p[MESH][INST3_PSZ]: per column int32 bias[8 OPC], 16 OPC unused bytes, a q31 record per plane
#if defined(__chess__) || defined(AIE_API_X86EMU_H)
#include "requant_q31.h" // aiednn micro-kernel: exact TVM requantize and fused add (src/aiednn/micro)
#endif
// AIEHLC_KERNEL_PROLOGUE_END

#ifndef INST3_ADD
#define INST3_ADD 0
#endif
#ifndef RING_X
#define RING_X 2
#endif
#ifndef INST3_IPX
#define INST3_IPX (INST3_W * 8)
#endif
#ifndef INST3_IPX2
#define INST3_IPX2 ((INST3_W + 2) * 8)
#endif
#ifndef INST3_BASE
#define INST3_BASE (INST3_PITCH + 8)
#endif
#define INST3_NROW (INST3_NR / INST3_MESH)
#define INST3_OPC (INST3_CO / INST3_MESH)
#define INST3_NT (INST3_W / 8)
#define INST3_NH INST3_NQ
#define INST3_CBS (INST3_CB / INST3_NH)
#define INST3_BLKB (9 * INST3_CBS * 64)
#define INST3_WCOL (INST3_OPC * INST3_NH * INST3_BLKB) /* one round of the column's blocks per image */
#define INST3_Q31B (INST3_OPC * 144) /* AIEDNN_Q31_REC bytes per plane (the header is not visible to the host parse) */
#if INST3_Q31B > 256
#define INST3_PSZ ((INST3_OPC * 48 + INST3_Q31B + 63) / 64 * 64)
#else
#define INST3_PSZ ((INST3_OPC * 48 + 256 + 63) / 64 * 64)
#endif
#define INST3_MM aie::mmul<8, 8, 8, int8_t, int8_t>
/* the port shape of the weights: rows = mesh columns x INST3_WRF, cols = INST3_WCF bytes (literal defines: the port
   analysis reads these macros as text) */
#define INST3_WROWS (INST3_MESH * INST3_WRF)
#define INST3_WCOLS INST3_WCF

#if INST3_W != 8 * INST3_NT || INST3_NT * 64 > INST3_PITCH || INST3_PITCH % 64 != 0
#error "r18_c3p: a row must be whole 8-px tiles inside the row pitch"
#endif
/* The last tile's padded px 8 NT, 8 NT + 1 feed the output px 8 NT - 2, 8 NT - 1 only. Where the pitch ends with the
   run's px (14 px: 16 px of pitch for 18 padded px) those two output px are border cells (masked), so the tile's
   second load repeats its first instead of reading past the row (INST3_TILE: v1o). */
#if INST3_NT * 64 + 64 > INST3_PITCH && INST3_VW > 8 * INST3_NT - 2
#error "r18_c3p: the last tile reads past the row pitch and its last two px are tensor cells"
#endif
#if INST3_WCF != INST3_WCOL || INST3_WRF != 1 || INST3_XR != INST3_NR + 2 || INST3_CB % INST3_NH != 0
#error "r18_c3p: the weight port is one round of OPC x NH blocks per mesh column (r18_c3x_gen_data.py, pass form)"
#endif
#if INST3_ROWB != INST3_NROW
#error "r18_c3p stores ONE block of the core's NROW rows per image (INST3_ROWB = NROW)"
#endif
#if INST3_OPC != 1 && INST3_OPC != 2 && INST3_OPC != 4
#error "r18_c3p takes 1, 2 or 4 output planes per mesh column"
#endif

#pragma aie_layout(x, 0, INST3_CB:INST3_PLANE, INST3_XR:INST3_PITCH, INST3_PITCH:1)
#pragma aie_layout(z, INST3_BASE, INST3_NR:INST3_PITCH, INST3_CO:INST3_PLANE, INST3_IPX:1)
#if INST3_ADD
/* the addend's interior rows of a core (NROW x PITCH bytes from the interior origin of its first row, per plane) in
   NH segments of INST3_RSEG bytes: the port is [MESH NH segments][CO planes x RSEG], round h of core (pm, pn) reads
   segment NH pn + h of its planes. INST3_RRS = MESH NH and INST3_RSEG are literal defines (one token per stride). */
#pragma aie_layout(res, INST3_BASE, INST3_RRS:INST3_RSEG, INST3_CO:INST3_PLANE, INST3_RSEG:1)
#define INST3_OPTS_R {.depth = 2, .stage = aie::stage::memtile_ring}
#if INST3_RSEG % 16 != 0 || INST3_RSEG * INST3_NH != INST3_PITCH * INST3_NROW || INST3_RRS != INST3_MESH * INST3_NH
#error "r18_c3p: INST3_RSEG must be NROW * PITCH / NH and a multiple of 16, INST3_RRS must be MESH * NH"
#endif
/* the fused add of IPX bytes: SC := clamp(Q(SC) + Q(AR)) in 32-lane steps (requant_q31.h) */
#define INST3_ADDROW(SC, AR)                                                                                    \
    for (int i = 0; i < INST3_IPX; i += 32)                                                                     \
        aie::store_v((SC) + i, aiednn::micro::add_q31_s8_32(aie::load_v<32>((SC) + i), aie::load_v<32>((AR) + i), add_c));
#endif

#define INST3_OPTS_XB {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X, .align = 64}
#define INST3_OPTS_WS {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64}

/* One tile (8 px of output row R, plane P) of pass H: the 9 taps x CBS input planes of the pass on top of the partial
   sum (the bias in pass 0). Per (dy, cbl) the 10 px of the padded row are two aligned 64-byte loads; tap dx is those
   bytes shifted down by 8 dx. XG = the pass's x block, WS = the plane's weight block [tap][cbl][64]. */
#define INST3_TILE(R, P, T, H, XG, WS, ACC)                                                                     \
    {                                                                                                           \
        aie::accum<acc32, 64> ai = binit[P];                                                                    \
        if ((H) > 0) {                                                                                          \
            aie::accum<acc32, 32> s0, s1;                                                                       \
            s0.from_vector(aie::load_v<32>(sacc[R][P][T]), 0);                                                  \
            s1.from_vector(aie::load_v<32>(sacc[R][P][T] + 32), 0);                                             \
            ai.insert(0, s0);                                                                                   \
            ai.insert(1, s1);                                                                                   \
        }                                                                                                       \
        INST3_MM m(ai);                                                                                         \
        const int v1o = (T) * 64 + 128 <= INST3_PITCH ? 64 : 0;                                                 \
        for (int dy = 0; dy < 3; dy++) {                                                                        \
            const int8_t *xr = (XG) + ((R) + dy) * INST3_PITCH + (T) * 64;                                      \
            const int8_t *wr = (WS) + dy * 3 * INST3_CBS * 64;                                                  \
            for (int cbl = 0; cbl < INST3_CBS; cbl++)                                                           \
                chess_prepare_for_pipelining {                                                                  \
                    const aie::vector<int8_t, 64> v0 = aie::load_v<64>(xr + cbl * (INST3_NROW + 2) * INST3_PITCH);        \
                    const aie::vector<int8_t, 64> v1 = aie::load_v<64>(xr + cbl * (INST3_NROW + 2) * INST3_PITCH + v1o);  \
                    m.mac(v0, aie::load_v<64>(wr + cbl * 64));                                                  \
                    m.mac(aie::shuffle_down_fill(v0, v1, 8), aie::load_v<64>(wr + (INST3_CBS + cbl) * 64));     \
                    m.mac(aie::shuffle_down_fill(v0, v1, 16), aie::load_v<64>(wr + (2 * INST3_CBS + cbl) * 64)); \
                }                                                                                               \
        }                                                                                                       \
        ACC = m.to_accum();                                                                                     \
    }

__global__ void layer_inst3(aie::port<input_window_int8 *, aie::shape<INST3_CB, INST3_XR, INST3_PITCH>> x,
                            aie::port<input_window_int8 *, aie::shape<INST3_WROWS, INST3_WCOLS>> w,
#if INST3_ADD
                            aie::port<input_window_int8 *, aie::shape<INST3_RRS, INST3_CO * INST3_RSEG>> res,
#endif
                            aie::port<output_window_int8 *, aie::shape<INST3_NR, INST3_CO * INST3_IPX>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    const int8_t *pp = (const int8_t *)inst_p + pm * INST3_PSZ;
    aie::set_rounding(aie::rounding_mode::floor); /* requant_q31.h: every rounding constant is explicit */
    aie::set_saturation(aie::saturation_mode::saturate);
    aiednn::micro::q31_regs qk[INST3_OPC]; /* the exact requantize constants of the core's planes */
    aie::accum<acc32, 64> binit[INST3_OPC]; /* the bias starts each plane's accumulator */
    for (int p = 0; p < INST3_OPC; p++) {
        qk[p] = aiednn::micro::q31_load(pp + INST3_OPC * 48 + p * AIEDNN_Q31_REC);
        /* lane i of a 32-lane half is (pixel i / 8, channel i % 8): the plane's 8 biases four times */
        const aie::vector<int32_t, 8> b8 = aie::load_v<8>((const int32_t *)pp + 8 * p);
        const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8);
        aie::accum<acc32, 32> bh;
        bh.from_vector(aie::concat(b16, b16), 0);
        binit[p].insert(0, bh);
        binit[p].insert(1, bh);
    }
    /* the partial sums of every (row, plane, tile) between the passes */
    alignas(64) static int32_t sacc[INST3_NROW][INST3_OPC][INST3_NT][64];
#if INST3_ADD
    const aiednn::micro::q31_add add_c = {INST_CMB_SZP, INST_CMB_SL, INST_CMB_SM, INST_CMB_SS,
                                          INST_CMB_RZR, INST_CMB_RL, INST_CMB_RM, INST_CMB_RS};
    alignas(64) static int8_t arow[INST3_OPC][INST3_NROW * INST3_PITCH]; /* the addend bytes of the core's rows, per plane */
#endif
    int8_t *o = aie::store_buffer(z, {INST3_NROW * pn, INST3_OPC * pm * INST3_IPX},
                                  {INST3_NROW, INST3_OPC * INST3_IPX}, {.depth = 2, .align = 64});
    for (int h = 0; h < INST3_NH; h++) {
#if INST3_ADD /* the addend segment of this round (the rider's chunk comes before its host's): copied, released */
        {
            const int8_t *ag = aie::load_buffer(res, {INST3_NH * pn + h, INST3_OPC * pm * INST3_RSEG},
                                                {1, INST3_OPC * INST3_RSEG}, INST3_OPTS_R);
            for (int p = 0; p < INST3_OPC; p++)
                for (int k = 0; k < INST3_RSEG; k += 16)
                    aie::store_v(arow[p] + h * INST3_RSEG + k, aie::load_v<16>(ag + p * INST3_RSEG + k));
            aie::release(res);
        }
#endif
        /* CBS planes x (NROW + 2) padded rows: the rows of every output row of the core */
        const int8_t *xg = aie::load_buffer(x, {h * INST3_CBS, INST3_NROW * pn, 0},
                                            {INST3_CBS, INST3_NROW + 2, INST3_PITCH}, INST3_OPTS_XB);
        for (int p = 0; p < INST3_OPC; p++) {
            /* block (h, p) of the column: it serves every row of the core */
            const int8_t *ws = aie::load_buffer(w, {pm, (h * INST3_OPC + p) * INST3_BLKB}, {1, INST3_BLKB}, INST3_OPTS_WS);
            for (int r = 0; r < INST3_NROW; r++)
                for (int t = 0; t < INST3_NT; t++) {
                    aie::accum<acc32, 64> rr;
                    INST3_TILE(r, p, t, h, xg, ws, rr)
                    if (h < INST3_NH - 1) {
                        aie::store_v(sacc[r][p][t], rr.extract<32>(0).to_vector<int32_t>(0));
                        aie::store_v(sacc[r][p][t] + 32, rr.extract<32>(1).to_vector<int32_t>(0));
                    } else { /* the last pass: requantized into the output block */
                        int8_t *sc = o + (r * INST3_OPC + p) * INST3_IPX + t * 64;
                        for (int hh = 0; hh < 2; hh++)
                            aie::store_v(sc + hh * 32, aiednn::micro::requant_q31_s8_32(rr.extract<32>(hh), qk[p]));
                    }
                }
            aie::release(w);
        }
        aie::release(x);
    }
    for (int r = 0; r < INST3_NROW; r++) {
#if INST3_ADD
        for (int p = 0; p < INST3_OPC; p++)
            INST3_ADDROW(o + (r * INST3_OPC + p) * INST3_IPX, arow[p] + r * INST3_PITCH)
#endif
        /* valid region: rows >= VR and px >= VW are border cells of the image and get the border value */
        if (INST3_NROW * pn + r >= INST3_VR) {
            for (int p = 0; p < INST3_OPC; p++)
                for (int i = 0; i < INST3_IPX; i += 32)
                    aie::store_v(o + (r * INST3_OPC + p) * INST3_IPX + i, aie::broadcast<int8_t, 32>((int8_t)INST_ZP_OUT));
        } else {
            for (int p = 0; p < INST3_OPC; p++)
                for (int i = 8 * INST3_VW; i < INST3_IPX; i++)
                    o[(r * INST3_OPC + p) * INST3_IPX + i] = (int8_t)INST_ZP_OUT;
        }
    }
    aie::commit(z);
}
