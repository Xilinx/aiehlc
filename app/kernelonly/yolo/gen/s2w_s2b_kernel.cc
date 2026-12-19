/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Kernel of YOLO engine layer 1 (model.1): 3x3 stride-2 convolution, pad 1, 64 -> 128 channels,
 * 320 x 320 -> 160 x 160, two-stage requantize (S = 23, S1 = 7), SiLU table, no fused add.
 * Arithmetic: conv_s2_ref in s2_gen_data.py; the stride-2 operand builder is convs2_core.h.
 *
 * Mesh 4 x 4: pm = program_id(0) selects output planes 4 pm .. 4 pm + 3 (channels 32 pm ..
 * 32 pm + 31); pn = program_id(1) selects the output rows 40 pn + 5 L .. + 4 of launch L.
 * Core (pm, pn) reads padded input rows 80 pn + 10 L + k, k = 0..10, and writes 5 output rows.
 *
 * Per launch, per core: 4 quarters q (40 output px each), each quarter walks the 11 padded rows
 * of the core (44 input blocks of 5632 B in all, linear in the walk), and the output row y of the
 * quarter needs padded rows 2y, 2y+1, 2y+2 (3-slot ring, slot = row % 3). 20 output blocks of
 * 1280 B (quarter q, row y: 4 planes x 40 px x 8 ch). Weights: 4 blocks of 4608 B (planes),
 * copied once into a resident core buffer.
 *
 * Tensors (int8), natural layouts:
 *   x : [176][5632]  block (pn, q, k) at row 44 pn + 11 q + k: padded input rows 80 pn + 10 L + k,
 *                    columns 80 q .. 80 q + 87, layout [cb 8][px 88][ch 8] (zero-point border).
 *   w : [16][4608]   output plane ob, packed [tap][cb][k][n]; core (pm, *) loads planes 4 pm + p.
 *   z : [4][102400]  block (pm, pn): row pm, columns pn * 25600 ..; tile t = 4 pm + pn (one core),
 *                    row (5 q + y) = [plane p 4][px 40][ch 8].
 *   B, M, SiLU table: s2w_params.h.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "s2w_params.h" // s2w_B[128], s2w_M[128], s2w_lut[256]: layer constants
// AIEHLC_KERNEL_PROLOGUE_END

#ifndef S2W_PROBE
#define S2W_PROBE 0 /* 1: compute-off probe (FAILS golden by design) */
#endif
#define S2W_S 23
#define S2W_S1 7
#define S2W_CB 8         /* input channel blocks of 8 */
#define S2W_PX 88        /* padded px per channel block of a segment block (64-byte multiple) */
#define S2W_CBSTR 704    /* S2W_PX * 8: one channel block */
#define S2W_BLK 5632     /* one segment block: 8 channel blocks */
#define S2W_NSEG 4       /* output quarters of 40 px */
#ifndef S2B_NO
#define S2B_NO 5         /* output rows per core per launch (4 quarters x S2B_NO rows <= 16 output BD iterations) */
#endif
#define S2W_NK (2 * S2B_NO + 1) /* padded input rows per core per quarter per launch */
#define S2W_RB (S2W_NSEG * S2W_NK) /* block rows per core-row band: 4 quarters x NK */
#define S2W_NO S2B_NO   /* output rows per core per launch */
#define S2W_PLANE 4608   /* packed weights of one output plane: 9 taps x 8 blocks x 64 B */
#define S2W_OPX 320      /* one output plane row of a quarter: 40 px x 8 ch */
#define S2W_ZROW 1280    /* one output row of a quarter: 4 planes */
#define S2W_ZAREA (S2W_NSEG * S2W_NO * S2W_ZROW) /* one core's output area: 4 quarters x NO rows of 1280 B */
/* stream knobs (s2w_s1 variants): core depth of the input and weight ports, MemTile ring depth */
#ifndef S2W_CBN
#define S2W_CBN 8
#endif
#ifndef S2W_NOSC
#define S2W_NOSC 0 /* 1: requantize straight into the output block (no sc staging) */
#endif
#ifndef S2W_XDEPTH
#define S2W_XDEPTH 1
#endif
#ifndef S2W_WDEPTH
#define S2W_WDEPTH 1
#endif
#ifndef S2W_XRING
#define S2W_XRING 1
#endif
#ifndef S2W_WRING
#define S2W_WRING 1
#endif
#define OPTS_X {.depth = S2W_XDEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = S2W_XRING}
#ifndef S2W_WKEEP
#define S2W_WKEEP 0 /* 1: weights kept in the MemTile across launches (plan .keep) */
#endif
#if S2W_WKEEP
#define OPTS_W {.depth = S2W_WDEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true}
#else
#define OPTS_W {.depth = S2W_WDEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = S2W_WRING}
#endif

#ifndef S2W_HALF
#define S2W_HALF 0 /* 1: input blocks of half a padded row (4 channel blocks, 2816 B), two per row */
#endif
#if S2W_HALF
#define S2W_HB 2816
#define S2W_XROWS (32 * S2W_NK)
#define S2W_XW 2816
#else
#define S2W_HB 5632
#define S2W_XROWS (16 * S2W_NK)
#define S2W_XW 5632
#endif
#ifndef S2B_CW
#define S2B_CW 32 /* width in bytes of one copy step of the input row ring (32 or 64) */
#endif
#if S2B_CW == 64
#define S2B_TRIP 44 /* S2W_HB / S2B_CW with S2W_HALF */
#else
#define S2B_TRIP 88
#endif
#ifndef S2B_STAMP
#define S2B_STAMP 0 /* 1: klog cycle totals per launch: WAIT (load_buffer), COPY, COMP, OUTS, TOT */
#endif
#if S2B_STAMP
#define S2B_T(v) unsigned v = (unsigned)aie::tile::current().cycles()
#define S2B_ADD(acc, a, b) (acc) += (b) - (a)
#else
#define S2B_T(v) do {} while (0)
#define S2B_ADD(acc, a, b) do {} while (0)
#endif
#define S2W_LOADROW_HALF(R, D) do { for (int h_ = 0; h_ < 2; h_++) { S2B_T(w0_); const int8_t *xr_ = aie::load_buffer(x, {2 * (R) + h_, 0}, {1, S2W_HB}, OPTS_X); S2B_T(w1_); for (int i_ = 0; i_ < S2W_HB; i_ += S2B_CW) aie::store_v((D) + h_ * S2W_HB + i_, aie::load_unaligned_v<S2B_CW>(xr_ + i_)); aie::release(x); S2B_T(w2_); S2B_ADD(g_wt, w0_, w1_); S2B_ADD(g_cp, w1_, w2_); } } while (0)
#define S2W_LOADROW_FULL(R, D) do { const int8_t *xr_ = aie::load_buffer(x, {(R), 0}, {1, S2W_BLK}, OPTS_X); for (int i_ = 0; i_ < S2W_BLK; i_ += 32) aie::store_v((D) + i_, aie::load_v<32>(xr_ + i_)); aie::release(x); } while (0)
#if S2W_HALF
#define S2W_LOADROW(R, D) S2W_LOADROW_HALF(R, D)
#else
#define S2W_LOADROW(R, D) S2W_LOADROW_FULL(R, D)
#endif
__global__ void layer_s2w(aie::port<input_window_int8 *, aie::shape<S2W_XROWS, S2W_XW>> x,
                          aie::port<input_window_int8 *, aie::shape<16, S2W_PLANE>> w,
                          aie::port<output_window_int8 *, aie::shape<4, 4 * S2W_ZAREA>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
#if S2B_STAMP
    unsigned g_wt = 0, g_cp = 0, g_cm = 0, g_ou = 0, g_tot = 0;
#endif
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);

    /* the core's four planes, each one 4608 B block copied into a resident aligned buffer */
    alignas(64) static int8_t wl[4][S2W_PLANE];
    for (int p = 0; p < 4; p++) {
        const int8_t *ws = aie::load_buffer(w, {4 * pm + p, 0}, {1, S2W_PLANE}, OPTS_W);
        for (int i = 0; i < S2W_PLANE; i += 32)
            aie::store_v(wl[p] + i, aie::load_v<32>(ws + i));
        aie::release(w);
    }

    aiehlc_lut8 L;
    aiehlc_lut8_set(L, s2w_lut);
    alignas(64) static int32_t bpat[4][32];
    alignas(64) static int16_t mpat[4][32];
    for (int p = 0; p < 4; p++)
        for (int i = 0; i < 32; i++) { /* lane i of a 32-lane half is (pixel i / 8, channel i % 8) */
            bpat[p][i] = s2w_B[(4 * pm + p) * 8 + (i & 7)];
            mpat[p][i] = s2w_M[(4 * pm + p) * 8 + (i & 7)];
        }
    aie::vector<int16_t, 32> mv[4];
    aie::accum<acc32, 64> binit[4]; /* the bias starts each plane's accumulator */
    for (int p = 0; p < 4; p++) {
        const aie::vector<int32_t, 32> bv = aie::load_v<32>(bpat[p]);
        mv[p] = aie::load_v<32>(mpat[p]);
        aie::accum<acc32, 32> bh;
        bh.from_vector(bv, 0);
        binit[p].insert(0, bh);
        binit[p].insert(1, bh);
    }

    alignas(64) static int8_t ring[3][S2W_BLK];    /* sliding window of padded rows: slot = row % 3 */
#if !S2W_NOSC
    alignas(64) static int8_t sc[4][S2W_OPX];      /* one output row, all planes, requantized then LUT'd */
#endif

    for (int q = 0; q < S2W_NSEG; q++) {
        /* row 0 of the quarter */
        S2W_LOADROW(S2W_RB * pn + S2W_NK * q + 0, ring[0]);
        for (int y = 0; y < S2W_NO; y++) {
            S2B_T(r0_);
            /* rows 2y+1 and 2y+2 arrive; row 2y+1 takes the slot of row 2y-2 (done) */
            S2W_LOADROW(S2W_RB * pn + S2W_NK * q + 2 * y + 1, ring[(2 * y + 1) % 3]);
            S2W_LOADROW(S2W_RB * pn + S2W_NK * q + 2 * y + 2, ring[(2 * y + 2) % 3]);
            S2B_T(c0_);
#if S2W_NOSC
            S2B_T(s0_);
            int8_t *o = aie::store_buffer(z, {pm, pn * S2W_ZAREA + (S2W_NO * q + y) * S2W_ZROW}, {1, S2W_ZROW});
            S2B_T(s1_);
            S2B_ADD(g_ou, s0_, s1_);
            int8_t *sc = o; /* plane p of the row at o + p * 320 */
#endif
            const int8_t *rp[3] = {ring[(2 * y) % 3], ring[(2 * y + 1) % 3], ring[(2 * y + 2) % 3]};
            for (int pr = 0; pr < 2; pr++) { /* plane pairs: planes 2 pr, 2 pr + 1 share the window loads */
                for (int t = 0; t < 5; t++) { /* output px 8 t .. 8 t + 7 of the quarter */
#if S2W_PROBE == 0
                    aie::mmul<8, 8, 8, int8_t, int8_t> m0(binit[2 * pr]);
                    aie::mmul<8, 8, 8, int8_t, int8_t> m1(binit[2 * pr + 1]);
                    for (int dy = 0; dy < 3; dy++)
                        for (int cb = 0; cb < S2W_CBN; cb++) { /* S2W_CBN < 8: timing probe only (wrong output) */
                            /* 16 input px x 8 channels of block cb, row dy, from px 16 t */
                            const int8_t *p = rp[dy] + cb * S2W_CBSTR + t * 128;
                            const aie::vector<int8_t, 64> e = aie::load_unaligned_v<64>(p, 8);
                            const aie::vector<int8_t, 64> o = aie::load_unaligned_v<64>(p + 64, 8);
                            const aie::vector<int8_t, 64> qv = aie::load_unaligned_v<64>(p + 128, 8);
                            const aie::vector<int8_t, 128> eo = aie::concat(e, o);
                            const aie::vector<int8_t, 64> a[3] = {
                                aie::filter_even(eo, 8),
                                aie::filter_odd(eo, 8),
                                aie::shuffle_down_fill(aie::filter_even(eo, 8), qv, 8),
                            };
                            for (int dx = 0; dx < 3; dx++) {
                                const int off = ((dy * 3 + dx) * S2W_CB + cb) * 64;
                                m0.mac(a[dx], aie::load_v<64>(wl[2 * pr] + off));
                                m1.mac(a[dx], aie::load_v<64>(wl[2 * pr + 1] + off));
                            }
                        }
                    const aie::accum<acc32, 64> rr[2] = {m0.to_accum(), m1.to_accum()};
                    for (int pl = 0; pl < 2; pl++)
                        for (int h = 0; h < 2; h++) { /* px 8 t + 4 h .. + 3 */
                            const aie::vector<int16_t, 32> t1 = rr[pl].extract<32>(h).to_vector<int16_t>(S2W_S1);
                            const aie::accum<acc32, 32> pv = aie::mul(t1, mv[2 * pr + pl]);
#if S2W_NOSC
                            aie::store_v(sc + (2 * pr + pl) * S2W_OPX + t * 64 + h * 32, pv.to_vector<int8_t>(S2W_S - S2W_S1));
#else
                            aie::store_v(sc[2 * pr + pl] + t * 64 + h * 32, pv.to_vector<int8_t>(S2W_S - S2W_S1));
#endif
                        }
#else /* compute-off probe (FAILS golden by design) */
                    for (int pl = 0; pl < 2; pl++)
                        for (int h = 0; h < 2; h++)
                            aie::store_v(sc[2 * pr + pl] + t * 64 + h * 32,
                                         aie::load_v<32>(wl[2 * pr + pl] + t * 64 + h * 32));
#endif
                }
            }
            S2B_T(c1_);
            S2B_ADD(g_cm, c0_, c1_);
#if S2W_NOSC
            aiehlc_lut8_apply(L, sc, 40); /* in place in the output block */
#else
            aiehlc_lut8_apply(L, &sc[0][0], 40); /* 4 planes x 320 B: 40 pieces of 32 B */
            int8_t *o = aie::store_buffer(z, {pm, pn * S2W_ZAREA + (S2W_NO * q + y) * S2W_ZROW}, {1, S2W_ZROW});
            for (int i = 0; i < S2W_ZROW; i += 32)
                aie::store_v(o + i, aie::load_v<32>(&sc[0][0] + i));
#endif
            aie::commit(z);
            S2B_T(r1_);
            S2B_ADD(g_tot, r0_, r1_);
        }
    }
#if S2B_STAMP
    klog("WAIT", (int)g_wt);
    klog("COPY", (int)g_cp);
    klog("COMP", (int)g_cm);
    klog("OUTS", (int)g_ou);
    klog("TOT ", (int)g_tot);
#endif
}
