/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Kernel of YOLO engine layer 1 (model.1): 3x3 stride-2 convolution, pad 1, 64 -> 128 channels,
 * 320 x 320 -> 160 x 160, two-stage requantize (S = 23, S1 = 7), SiLU table, no fused add.
 * s3 form: no copy. One input block per output row of a segment holds the three padded input
 * rows that row needs, deinterleaved by the host (even px | odd px); the MACs read it in place.
 *
 * Mesh 4 x 4: pm = program_id(0) selects output planes 4 pm .. 4 pm + 3 (channels 32 pm ..
 * 32 pm + 31); pn = program_id(1) selects the output rows 40 pn + NO L .. + NO - 1 of launch L.
 * Each output row is NSEG segments of SW px (S3_SW = 32: 5 segments, 40: 4).
 *
 * Tensors (int8), natural layouts:
 *   x : [4 NSEG NO][XB] block (pn, q, y) at row (NSEG pn + q) NO + y: padded input rows 2 o + dy,
 *                      o = 40 pn + NO L + y, dy = 0..2; layout [dy 3][cb 8][px PXP][ch 8], px 0..EV-1 =
 *                      even padded columns 2 SW q + 2 e, px EV.. = odd padded columns 2 SW q + 2 e + 1.
 *   w : [8][9216]      row 2 pm + pr = output planes 4 pm + 2 pr, + 1, each [dy 3][cb 8][dx 3][k 8][n 8].
 *   z : [4][4 ZAREA]   block (pm, pn): row (NO q + y) = [plane p 4][px SW][ch 8] (ZROW B).
 *   B, M, SiLU table: s2w_params.h.
 * MAC structure (the engine's k3s2_tri_s / k3s2_pair_s): per plane pair, px blocks in pairs (and one
 * triple for SW = 40); K = 3 dy x 8 cb steps of three dx MACs, operands 64-byte aligned loads.
 * Core memory: the two weight blocks must sit next to each other (the plan's copy slots step from
 * the lowest buffer of a port), so x ping + 2 w buffers share the 32 KB area: SW = 32 does that.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "s2w_params.h" // s2w_B[128], s2w_M[128], s2w_lut[256]: layer constants
#ifndef S3_SW
#define S3_SW 32 /* output px per segment: 32 or 40 */
#endif
#ifndef S3_TRIM
#define S3_TRIM 0 /* 1 (SW = 32): even px 32 of every row / channel block in a tail, no 8-px pad per channel block */
#endif
/* even px per channel block row: SW + 8 (SW + 1 used), or SW with S3_TRIM (px SW in the block's tail). One
   arithmetic #define, no #if: the front end's shape parser reads the first #define of a name it meets */
#define S3_EV (S3_SW + 8 * (1 - S3_TRIM))
#define S3_CBSTR ((S3_EV + S3_SW) * 8) /* one channel block of a row: even + odd px x 8 ch */
#define S3_ODD (S3_EV * 8)           /* odd px at this byte of a channel block */
#define S3_TAIL (24 * S3_CBSTR)      /* S3_TRIM: [dy 3][cb 8][8 B] even px SW, then 64 B pad */
/* MAC helpers (prologue: visible to the trace and the core); the engine's k3s2_tri_s / k3s2_pair_s */
#if defined(__chess__) || defined(AIE_API_X86EMU_H) /* not in the host front end's parse */
#define S3_LD64(p) aie::load_v<64>(p)
typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM;

#if S3_SW == 40
/* px blocks t0 .. t0 + 2 of two planes (w0, w0 + 4608); seg = block + t0 * 64 */
static inline void s3_tri(const int8_t *seg, const int8_t *wk, MM &cA0, MM &cA1, MM &cB0, MM &cB1, MM &cC0,
                          MM &cC1) {
    for (int i = 0; i < 24; i++)
        chess_prepare_for_pipelining chess_loop_range(24, ) {
            const aie::vector<int8_t, 64> e0 = S3_LD64(seg), e1 = S3_LD64(seg + 64), e2 = S3_LD64(seg + 128),
                                          e3 = S3_LD64(seg + 192), o0 = S3_LD64(seg + S3_ODD),
                                          o1 = S3_LD64(seg + S3_ODD + 64), o2 = S3_LD64(seg + S3_ODD + 128);
            const aie::vector<int8_t, 64> aA[3] = {e0, o0, aie::shuffle_down_fill(e0, e1, 8)};
            const aie::vector<int8_t, 64> aB[3] = {e1, o1, aie::shuffle_down_fill(e1, e2, 8)};
            const aie::vector<int8_t, 64> aC[3] = {e2, o2, aie::shuffle_down_fill(e2, e3, 8)};
            for (int kw = 0; kw < 3; kw++)
                chess_unroll_loop() {
                    const aie::vector<int8_t, 64> b0 = S3_LD64(wk + kw * 64), b1 = S3_LD64(wk + 4608 + kw * 64);
                    cA0.mac(aA[kw], b0);
                    cA1.mac(aA[kw], b1);
                    cB0.mac(aB[kw], b0);
                    cB1.mac(aB[kw], b1);
                    cC0.mac(aC[kw], b0);
                    cC1.mac(aC[kw], b1);
                }
            seg += S3_CBSTR;
            wk += 192;
        }
}

#endif

static inline void s3_pair(const int8_t *seg, const int8_t *wk, MM &cA0, MM &cA1, MM &cB0, MM &cB1) {
    for (int i = 0; i < 24; i++)
        chess_prepare_for_pipelining chess_loop_range(24, ) {
            const aie::vector<int8_t, 64> e0 = S3_LD64(seg), e1 = S3_LD64(seg + 64), e2 = S3_LD64(seg + 128),
                                          o0 = S3_LD64(seg + S3_ODD), o1 = S3_LD64(seg + S3_ODD + 64);
            const aie::vector<int8_t, 64> aA[3] = {e0, o0, aie::shuffle_down_fill(e0, e1, 8)};
            const aie::vector<int8_t, 64> aB[3] = {e1, o1, aie::shuffle_down_fill(e1, e2, 8)};
            for (int kw = 0; kw < 3; kw++)
                chess_unroll_loop() {
                    const aie::vector<int8_t, 64> b0 = S3_LD64(wk + kw * 64), b1 = S3_LD64(wk + 4608 + kw * 64);
                    cA0.mac(aA[kw], b0);
                    cA1.mac(aA[kw], b1);
                    cB0.mac(aB[kw], b0);
                    cB1.mac(aB[kw], b1);
                }
            seg += S3_CBSTR;
            wk += 192;
        }
}


#if S3_TRIM
/* s3_pair for the last two px blocks: the even px after them comes from the tail (8 B per row / channel
   block, 8-byte aligned: an unaligned load) */
static inline void s3_pair_t(const int8_t *seg, const int8_t *tl, const int8_t *wk, MM &cA0, MM &cA1, MM &cB0,
                             MM &cB1) {
    for (int i = 0; i < 24; i++)
        chess_prepare_for_pipelining chess_loop_range(24, ) {
            const aie::vector<int8_t, 64> e0 = S3_LD64(seg), e1 = S3_LD64(seg + 64),
                                          e2 = aie::load_unaligned_v<64>(tl, 8), o0 = S3_LD64(seg + S3_ODD),
                                          o1 = S3_LD64(seg + S3_ODD + 64);
            const aie::vector<int8_t, 64> aA[3] = {e0, o0, aie::shuffle_down_fill(e0, e1, 8)};
            const aie::vector<int8_t, 64> aB[3] = {e1, o1, aie::shuffle_down_fill(e1, e2, 8)};
            for (int kw = 0; kw < 3; kw++)
                chess_unroll_loop() {
                    const aie::vector<int8_t, 64> b0 = S3_LD64(wk + kw * 64), b1 = S3_LD64(wk + 4608 + kw * 64);
                    cA0.mac(aA[kw], b0);
                    cA1.mac(aA[kw], b1);
                    cB0.mac(aB[kw], b0);
                    cB1.mac(aB[kw], b1);
                }
            seg += S3_CBSTR;
            tl += 8;
            wk += 192;
        }
}
#endif

#ifndef S3_GRP
#define S3_GRP 1 /* 1: one noinline call per pair group (MAC loop + requant in a clean register file) */
#endif
/* One pair group of two planes, px blocks t, t + 1 (seg = block + 64 t): the bias patterns start the
   accumulators, requantized (S1 = 7, S = 23) into o0 / o1 (the two planes' rows at px block t). noinline: inlined
   into the row loop the accumulators were copied through x registers every K step (22 bundles per 12 VMAC);
   alone the K loop is 12 bundles per 12 VMAC. */
#define S3_COMMA ,
#define S3_GRP_FN(NAME, TLARG, PAIRCALL) \
__attribute__((noinline)) static void NAME(const int8_t *seg, TLARG const int8_t *wk, const int32_t *bp0, \
                                             const int32_t *bp1, const int16_t *mp0, const int16_t *mp1, int8_t *o0, \
                                             int8_t *o1) { \
    aie::accum<acc32, 64> b0, b1; \
    { \
        aie::accum<acc32, 32> h; \
        h.from_vector(aie::load_v<32>(bp0), 0); \
        b0.insert(0, h); \
        b0.insert(1, h); \
        h.from_vector(aie::load_v<32>(bp1), 0); \
        b1.insert(0, h); \
        b1.insert(1, h); \
    } \
    MM cA0(b0), cA1(b1), cB0(b0), cB1(b1); \
    PAIRCALL; \
    const aie::vector<int16_t, 32> m0 = aie::load_v<32>(mp0), m1 = aie::load_v<32>(mp1); \
    const aie::accum<acc32, 64> r[4] = {cA0.to_accum(), cA1.to_accum(), cB0.to_accum(), cB1.to_accum()}; \
    for (int k = 0; k < 4; k++) \
        chess_unroll_loop() for (int h = 0; h < 2; h++) chess_unroll_loop() { \
            const aie::vector<int16_t, 32> t1 = r[k].extract<32>(h).to_vector<int16_t>(7); \
            const aie::accum<acc32, 32> pv = aie::mul(t1, (k & 1) ? m1 : m0); \
            aie::store_v(((k & 1) ? o1 : o0) + (k >> 1) * 64 + h * 32, pv.to_vector<int8_t>(23 - 7)); \
        } \
}
S3_GRP_FN(s3_grp, , s3_pair(seg, wk, cA0, cA1, cB0, cB1))
#if S3_TRIM
S3_GRP_FN(s3_grp_t, const int8_t *tl S3_COMMA, s3_pair_t(seg, tl, wk, cA0, cA1, cB0, cB1))
#endif
#endif
// AIEHLC_KERNEL_PROLOGUE_END

#define S2W_S 23
#define S2W_S1 7
#define S3_ROWB (8 * S3_CBSTR) /* one padded row: 8 channel blocks */
#define S3_XB (3 * S3_ROWB + 256 * S3_TRIM) /* one input block: 3 rows (+ S3_TRIM: tail 192 B + pad) */
#define S3_NSEG (160 / S3_SW)
#define S3_PLANE 4608 /* one output plane's weights: 3 dy x 8 cb x 3 dx x 64 B */
#define S3_WB (4 * S3_PLANE)
#define S3_OPX (S3_SW * 8) /* one output plane row of a segment: SW px x 8 ch */
#define S3_ZROW (4 * S3_OPX) /* one output row of a segment: 4 planes */
#ifndef S2B_NO
#define S2B_NO 10     /* output rows per core per launch */
#endif
#define S3_NO S2B_NO
#define S3_ZAREA (S3_NSEG * S3_NO * S3_ZROW)
#ifndef S3_LUTSPLIT
#define S3_LUTSPLIT 0 /* 1: SiLU table halves in two data-memory banks */
#endif
#ifndef S3_XDEPTH
#define S3_XDEPTH 2
#endif
#ifndef S3_XRING
#define S3_XRING 2
#endif
#ifndef S3_STAMP
#define S3_STAMP 0 /* 1: klog cycles per launch: WAIT (input), MAC (+ requant), LUT (+ commit), OUTS, TOT, PRE, GAP, POST */
#endif
#define OPTS_X {.depth = S3_XDEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = S3_XRING, .align = 64}
#define OPTS_W {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 1, .align = 64}
#if S3_STAMP
#define S3_T(v) unsigned v = (unsigned)aie::tile::current().cycles()
#define S3_ADD(acc, a, b) (acc) += (b) - (a)
#else
#define S3_T(v) do {} while (0)
#define S3_ADD(acc, a, b) do {} while (0)
#endif
/* requantize one 8 px x 8 ch accumulator of plane p, px block t, into the output row o */
#define S3_RQ(acc, p, t)                                                                                               \
    do {                                                                                                               \
        const aie::accum<acc32, 64> r_ = (acc).to_accum();                                                             \
        for (int h_ = 0; h_ < 2; h_++) {                                                                               \
            const aie::vector<int16_t, 32> t1_ = r_.extract<32>(h_).to_vector<int16_t>(S2W_S1);                        \
            const aie::accum<acc32, 32> pv_ = aie::mul(t1_, mv[(p)]);                                                  \
            aie::store_v(o + (p) * S3_OPX + (t) * 64 + h_ * 32, pv_.to_vector<int8_t>(S2W_S - S2W_S1));                \
        }                                                                                                              \
    } while (0)

__global__ void layer_s3(aie::port<input_window_int8 *, aie::shape<4 * S3_NSEG * S3_NO, S3_XB>> x,
                         aie::port<input_window_int8 *, aie::shape<8, 2 * S3_PLANE>> w,
                         aie::port<output_window_int8 *, aie::shape<4, 4 * S3_ZAREA>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
#if S3_STAMP
    unsigned g_wt = 0, g_mac = 0, g_rq = 0, g_ou = 0, g_tot = 0;
    static unsigned s_end = 0; /* the previous launch's exit (GAP: exit -> entry, PRE: entry -> row loop) */
    S3_T(g_in);
#endif
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);

    /* the core's four planes: two blocks of two planes (a plane pair each), both held for the whole launch
       (two buffers of 9216 B: one 18432 B buffer does not fit next to the input ping / pong) */
    const int8_t *wpr[2];
    wpr[0] = aie::load_buffer(w, {2 * pm, 0}, {1, 2 * S3_PLANE}, OPTS_W);
    wpr[1] = aie::load_buffer(w, {2 * pm + 1, 0}, {1, 2 * S3_PLANE}, OPTS_W);

#if S3_LUTSPLIT && defined(__chess__)
    /* the SiLU table's two halves in different 16 KB banks (skill aielutbankconflict): ab static (the statics
       sit at the top of data memory, bank 3), cd on the stack (bank 0, 0x70000..) */
    alignas(64) static int16_t s3_lab[512];
    alignas(64) int16_t s3_lcd[512];
    aiehlc_lut8_set_at(s3_lab, s3_lcd, s2w_lut);
#else
    aiehlc_lut8 L;
    aiehlc_lut8_set(L, s2w_lut);
#endif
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

#if S3_STAMP
    S3_T(g_lp);
#endif
    for (int q = 0; q < S3_NSEG; q++)
        for (int y = 0; y < S3_NO; y++) {
            S3_T(r0_);
            const int8_t *xb = aie::load_buffer(x, {(S3_NSEG * pn + q) * S3_NO + y, 0}, {1, S3_XB}, OPTS_X);
            S3_T(r1_);
            int8_t *o = aie::store_buffer(z, {pm, pn * S3_ZAREA + (S3_NO * q + y) * S3_ZROW}, {1, S3_ZROW});
            S3_T(r2_);
            S3_ADD(g_wt, r0_, r1_);
            S3_ADD(g_ou, r1_, r2_);
            for (int pr = 0; pr < 2; pr++) {
                const int8_t *wk = wpr[pr];
                const int p0 = 2 * pr, p1 = 2 * pr + 1;
#if S3_SW == 40
                {
                    MM cA0(binit[p0]), cA1(binit[p1]), cB0(binit[p0]), cB1(binit[p1]), cC0(binit[p0]),
                        cC1(binit[p1]);
                    s3_tri(xb, wk, cA0, cA1, cB0, cB1, cC0, cC1);
                    S3_RQ(cA0, p0, 0);
                    S3_RQ(cA1, p1, 0);
                    S3_RQ(cB0, p0, 1);
                    S3_RQ(cB1, p1, 1);
                    S3_RQ(cC0, p0, 2);
                    S3_RQ(cC1, p1, 2);
                }
                {
                    MM cA0(binit[p0]), cA1(binit[p1]), cB0(binit[p0]), cB1(binit[p1]);
                    s3_pair(xb + 3 * 64, wk, cA0, cA1, cB0, cB1);
                    S3_RQ(cA0, p0, 3);
                    S3_RQ(cA1, p1, 3);
                    S3_RQ(cB0, p0, 4);
                    S3_RQ(cB1, p1, 4);
                }
#elif S3_GRP
#if S3_TRIM
                s3_grp(xb, wk, bpat[p0], bpat[p1], mpat[p0], mpat[p1], o + p0 * S3_OPX, o + p1 * S3_OPX);
                s3_grp_t(xb + 128, xb + S3_TAIL, wk, bpat[p0], bpat[p1], mpat[p0], mpat[p1], o + p0 * S3_OPX + 128,
                         o + p1 * S3_OPX + 128);
#else
                for (int tp = 0; tp < S3_SW / 16; tp++)
                    s3_grp(xb + tp * 128, wk, bpat[p0], bpat[p1], mpat[p0], mpat[p1], o + p0 * S3_OPX + tp * 128,
                           o + p1 * S3_OPX + tp * 128);
#endif
#else
                for (int tp = 0; tp < S3_SW / 16; tp++) {
                    MM cA0(binit[p0]), cA1(binit[p1]), cB0(binit[p0]), cB1(binit[p1]);
                    s3_pair(xb + tp * 128, wk, cA0, cA1, cB0, cB1);
                    S3_RQ(cA0, p0, 2 * tp);
                    S3_RQ(cA1, p1, 2 * tp);
                    S3_RQ(cB0, p0, 2 * tp + 1);
                    S3_RQ(cB1, p1, 2 * tp + 1);
                }
#endif
            }
            aie::release(x);
            S3_T(r3_);
            S3_ADD(g_mac, r2_, r3_);
#if S3_LUTSPLIT && defined(__chess__)
            aiehlc_lut8_apply_at(s3_lab, s3_lcd, o, S3_ZROW / 32); /* in place in the output block */
#else
            aiehlc_lut8_apply(L, o, S3_ZROW / 32); /* in place in the output block */
#endif
            aie::commit(z);
            S3_T(r4_);
            S3_ADD(g_rq, r3_, r4_);
            S3_ADD(g_tot, r0_, r4_);
        }
    aie::release(w);
    aie::release(w);
#if S3_STAMP
    klog("WAIT", (int)g_wt);
    klog("MAC ", (int)g_mac);
    klog("LUT ", (int)g_rq);
    klog("OUTS", (int)g_ou);
    klog("TOT ", (int)g_tot);
    klog("PRE ", (int)(g_lp - g_in));
    klog("GAP ", (int)(g_in - s_end));
    S3_T(g_out);
    klog("POST", (int)(g_out - g_lp - g_tot));
    s_end = g_out;
#endif
}
