/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * cv7: YOLO engine layer 59 (model.13.m.0.cv1), 1x1 conv 256 -> 128 on 40 x 40 px, kernel-only, derived from
 * cv6_kernel.cc (same tensors, DMA and arithmetic; see <scratch>/g2/cv7/NOTES.md).
 * Output: interior only, 320 B per plane row (40 px x 8 ch), no zero-point border stores. The requantized
 * values are written straight into the output window (no staging row copy); the SiLU LUT is applied once per
 * output block (4 planes x CV6_RB rows, 200 pieces, contiguous in the window).
 * Probes (--define on aiehlc.sh, all off by default):
 *   CV5_PROBE=1  compute off: loads kept, MAC / requantize / LUT skipped (output garbage)
 *   CV7_NOSTO=1  output stores off: requantize result and LUT not written (the output DMA still runs)
 *   CV6_NOLUT=1  LUT skipped (output wrong)
 *   CV5_CYC=1    klog the cycles of core (0,0) per kernel invocation (LOAD, MAC, REQ, STO, TOT)
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
// The layer constants (B, M, SiLU table per group) travel in the resident weight block (CV7_WB), not in a table.
#if defined(CV5_CYC) && defined(__chess__)
__attribute__((noinline)) static unsigned cv5_tn() { return (unsigned)aie::tile::current().cycles(); }
#define CV5_T() cv5_tn()
#define CV5_ADD(v, t0) ((v) += cv5_tn() - (t0))
#else
#define CV5_T() 0u
#define CV5_ADD(v, t0) ((void)0)
#endif
// AIEHLC_KERNEL_PROLOGUE_END

#ifndef CV5_PROBE
#define CV5_PROBE 0
#endif
#ifndef CV6_RB
#define CV6_RB 5 /* output rows per output block (10 must be a multiple): 5 = one chunk of 20 launches */
#endif
#ifndef CV6_NOLUT
#define CV6_NOLUT 0 /* probe only: skip the LUT (output wrong) */
#endif
#ifndef CV7_XCAT
#define CV7_XCAT 1 /* 1 (default): the x block as two aligned 32-lane loads, joined */
#endif
#ifndef CV7_NOSTO
#define CV7_NOSTO 0 /* probe only: output stores off (requantize result and LUT not written) */
#endif
#ifndef CV7_OPX
#define CV7_OPX 320 /* output plane row: the 40 interior px x 8 ch */
#endif
#define CV4_NR 40   /* input rows: the 40 interior rows only (no halo: a 1x1 conv) */
#define CV4_IPX 320 /* input plane row: the 40 interior px x 8 ch */
#define CV4_NROW 10
#define CV2_NO 40 /* output rows: the interior only (rows 1 .. 40 -> tensor rows 0 .. 39) */
#define CV2_CB 32
#define CV2_HALF 16
#define CV2_S 22
#define CV2_S1 7
#define CV2_WBLK 8192 /* packed weights of one output group */
#define CV2_PBLK 512  /* per group: B (128 B), M (64 B), SiLU table (256 B), pad (cv2_params.h layout) */
#define CV7_WB (CV2_WBLK + CV2_PBLK) /* per group, one resident block: the 8192 B of weights, then the 512 B of constants */
#ifndef CV7_XDEPTH
#define CV7_XDEPTH 2
#endif
#ifndef CF_XRING
#define CF_XRING 1 /* rate study: the input's MemTile ring depth */
#endif
#define OPTS_X {.depth = CV7_XDEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = CF_XRING}
#define OPTS_W {.resident = true, .stage = aie::stage::memtile_ring, .ring = 1, .keep = true}

/* seed accumulator S of plane j, tile t: the bias (first channel half) or the stored partial sums */
#define CV5_SEED(S, j, T)                                                                                     \
    if (h == 0) {                                                                                            \
        aie::accum<acc32, 32> hb;                                                                            \
        hb.from_vector(bvj[j], 0);                                                                           \
        S.insert(0, hb);                                                                                     \
        S.insert(1, hb);                                                                                     \
    } else {                                                                                                 \
        S.from_vector(aie::load_v<64>(&acc[j][T][0]), 0);                                                    \
    }

/* finish plane j, tile t: store the partial sums (h = 0) or requantize into the output window (h = 1) */
#define CV5_FIN(RR, j, T)                                                                                     \
    if (h == 0) {                                                                                            \
        aie::store_v(&acc[j][T][0], RR.to_vector<int32_t>(0));                                               \
    } else if (CV5_PROBE == 0) {                                                                             \
        const aie::vector<int16_t, 64> t1 = RR.to_vector<int16_t>(CV2_S1);                                   \
        const aie::accum<acc32, 64> pr = aie::mul(t1, mvj64[j]);                                             \
        if (!CV7_NOSTO) {                                                                                    \
            const aie::vector<int8_t, 64> q8 = pr.to_vector<int8_t>(CV2_S - CV2_S1);                         \
            aie::store_v(lo[j] + 64 * (T), q8.extract<32>(0)); /* the window is 32-byte aligned only */          \
            aie::store_v(lo[j] + 64 * (T) + 32, q8.extract<32>(1));                                            \
        }                                                                                                    \
    }

__global__ void layer_cv4(aie::port<input_window_int8 *, aie::shape<CV4_NR, CV2_CB * CV4_IPX>> x,
                          aie::port<input_window_int8 *, aie::shape<4, CV7_WB>> w,
                          aie::port<output_window_int8 *, aie::shape<16, CV2_NO * CV7_OPX>> z) {
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> CV2_MM;
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    unsigned c_load = 0, c_mac = 0, c_req = 0, c_sto = 0;
    const unsigned t_all = CV5_T();
    const int8_t *wp = aie::load_buffer(w, {pm, 0}, {1, CV7_WB}, OPTS_W);
    const int8_t *pp = wp + CV2_WBLK;
    const int32_t *Bv = (const int32_t *)(pp);
    const int16_t *Mv = (const int16_t *)(pp + 128);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    aiehlc_lut8 L;
    aiehlc_lut8_set(L, pp + 192);
    alignas(64) int32_t bpat[4][32];
    alignas(64) int16_t mpat[4][32];
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 32; i++) { /* lane i of a 32-lane half is (pixel i / 8, channel i % 8) */
            bpat[j][i] = Bv[8 * j + (i & 7)];
            mpat[j][i] = Mv[8 * j + (i & 7)];
        }
    const aie::vector<int32_t, 32> bvj[4] = {aie::load_v<32>(bpat[0]), aie::load_v<32>(bpat[1]),
                                            aie::load_v<32>(bpat[2]), aie::load_v<32>(bpat[3])};
    const aie::vector<int16_t, 32> mvj[4] = {aie::load_v<32>(mpat[0]), aie::load_v<32>(mpat[1]),
                                            aie::load_v<32>(mpat[2]), aie::load_v<32>(mpat[3])};
    const aie::vector<int16_t, 64> mvj64[4] = {aie::concat(mvj[0], mvj[0]), aie::concat(mvj[1], mvj[1]),
                                              aie::concat(mvj[2], mvj[2]), aie::concat(mvj[3], mvj[3])};
    alignas(64) int32_t acc[4][5][64]; /* partial sums of the first channel half, per plane and tile */
    int8_t *o = nullptr;               /* the output window of the current block: 4 planes x CV6_RB rows */
    int8_t *lo[4];                     /* per plane: the output row of the current row (320 B) */
    for (int r = 0; r < CV4_NROW; r++) {
        /* input rows 10 pn .. 10 pn + 9 = output rows 10 pn .. 10 pn + 9 (the origin of core column 0 is row 0) */
        const int R = CV4_NROW * pn + r;
        const int rb = r % CV6_RB;
        if (rb == 0) { /* the block of rows R .. R + CV6_RB - 1 (planes 4 pm .. 4 pm + 3) */
            const unsigned ts = CV5_T();
            o = aie::store_buffer(z, {4 * pm, R * CV7_OPX}, {4, CV6_RB * CV7_OPX});
            CV5_ADD(c_sto, ts);
        }
        for (int j = 0; j < 4; j++)
            lo[j] = o + j * CV6_RB * CV7_OPX + rb * CV7_OPX;
        for (int h = 0; h < 2; h++) { /* channel half: planes 16 h .. 16 h + 15 */
            const unsigned tl = CV5_T();
            const int8_t *xr = aie::load_buffer(x, {R, CV2_HALF * h * CV4_IPX}, {1, CV2_HALF * CV4_IPX}, OPTS_X);
            CV5_ADD(c_load, tl);
            /* 5 tiles of 8 px: two pairs (tiles 0,1 and 2,3) share one K loop each (the weights of a K step
               are loaded once for two tiles: 8 accumulators), then tile 4 alone */
            for (int tp = 0; tp < 2; tp++) {
                const int TA = 2 * tp, TB = 2 * tp + 1;
                aie::accum<acc32, 64> a0, a1, a2, a3, b0, b1, b2, b3;
                CV5_SEED(a0, 0, TA)
                CV5_SEED(a1, 1, TA)
                CV5_SEED(a2, 2, TA)
                CV5_SEED(a3, 3, TA)
                CV5_SEED(b0, 0, TB)
                CV5_SEED(b1, 1, TB)
                CV5_SEED(b2, 2, TB)
                CV5_SEED(b3, 3, TB)
                CV2_MM ma0(a0), ma1(a1), ma2(a2), ma3(a3), mb0(b0), mb1(b1), mb2(b2), mb3(b3);
                const unsigned tm = CV5_T();
                if (CV5_PROBE != 1) {
#pragma chess_prepare_for_pipelining
                    for (int cb = 0; cb < CV2_HALF; cb++) {
#if CV7_XCAT
                        const aie::vector<int8_t, 64> xa = aie::concat(aie::load_v<32>(xr + cb * CV4_IPX + 64 * TA), aie::load_v<32>(xr + cb * CV4_IPX + 64 * TA + 32));
                        const aie::vector<int8_t, 64> xb = aie::concat(aie::load_v<32>(xr + cb * CV4_IPX + 64 * TB), aie::load_v<32>(xr + cb * CV4_IPX + 64 * TB + 32));
#else
                        const aie::vector<int8_t, 64> xa = aie::load_unaligned_v<64>(xr + cb * CV4_IPX + 64 * TA, 32);
                        const aie::vector<int8_t, 64> xb = aie::load_unaligned_v<64>(xr + cb * CV4_IPX + 64 * TB, 32);
#endif
                        const aie::vector<int8_t, 64> w0 = aie::load_unaligned_v<64>(wp + (0 * CV2_CB + CV2_HALF * h + cb) * 64, 32);
                        const aie::vector<int8_t, 64> w1 = aie::load_unaligned_v<64>(wp + (1 * CV2_CB + CV2_HALF * h + cb) * 64, 32);
                        const aie::vector<int8_t, 64> w2 = aie::load_unaligned_v<64>(wp + (2 * CV2_CB + CV2_HALF * h + cb) * 64, 32);
                        const aie::vector<int8_t, 64> w3 = aie::load_unaligned_v<64>(wp + (3 * CV2_CB + CV2_HALF * h + cb) * 64, 32);
                        ma0.mac(xa, w0);
                        ma1.mac(xa, w1);
                        ma2.mac(xa, w2);
                        ma3.mac(xa, w3);
                        mb0.mac(xb, w0);
                        mb1.mac(xb, w1);
                        mb2.mac(xb, w2);
                        mb3.mac(xb, w3);
                    }
                }
                const aie::accum<acc32, 64> ra0 = ma0.to_accum(), ra1 = ma1.to_accum(), ra2 = ma2.to_accum(),
                                           ra3 = ma3.to_accum(), rb0 = mb0.to_accum(), rb1 = mb1.to_accum(),
                                           rb2 = mb2.to_accum(), rb3 = mb3.to_accum();
                CV5_ADD(c_mac, tm);
                const unsigned tq = CV5_T();
                CV5_FIN(ra0, 0, TA)
                CV5_FIN(ra1, 1, TA)
                CV5_FIN(ra2, 2, TA)
                CV5_FIN(ra3, 3, TA)
                CV5_FIN(rb0, 0, TB)
                CV5_FIN(rb1, 1, TB)
                CV5_FIN(rb2, 2, TB)
                CV5_FIN(rb3, 3, TB)
                CV5_ADD(c_req, tq);
            }
            for (int t = 4; t < 5; t++) { /* the last tile alone */
                aie::accum<acc32, 64> s0, s1, s2, s3;
                CV5_SEED(s0, 0, t)
                CV5_SEED(s1, 1, t)
                CV5_SEED(s2, 2, t)
                CV5_SEED(s3, 3, t)
                CV2_MM m0(s0), m1(s1), m2(s2), m3(s3);
                const unsigned tm = CV5_T();
                if (CV5_PROBE != 1) {
#pragma chess_prepare_for_pipelining
                    for (int cb = 0; cb < CV2_HALF; cb++) {
                        const aie::vector<int8_t, 64> a = aie::load_unaligned_v<64>(xr + cb * CV4_IPX + 64 * t, 32);
                        m0.mac(a, aie::load_unaligned_v<64>(wp + (0 * CV2_CB + CV2_HALF * h + cb) * 64, 32));
                        m1.mac(a, aie::load_unaligned_v<64>(wp + (1 * CV2_CB + CV2_HALF * h + cb) * 64, 32));
                        m2.mac(a, aie::load_unaligned_v<64>(wp + (2 * CV2_CB + CV2_HALF * h + cb) * 64, 32));
                        m3.mac(a, aie::load_unaligned_v<64>(wp + (3 * CV2_CB + CV2_HALF * h + cb) * 64, 32));
                    }
                }
                const aie::accum<acc32, 64> r0 = m0.to_accum(), r1 = m1.to_accum(), r2 = m2.to_accum(),
                                           r3 = m3.to_accum();
                CV5_ADD(c_mac, tm);
                const unsigned tq = CV5_T();
                CV5_FIN(r0, 0, t)
                CV5_FIN(r1, 1, t)
                CV5_FIN(r2, 2, t)
                CV5_FIN(r3, 3, t)
                CV5_ADD(c_req, tq);
            }
            aie::release(x);
        }
        if (rb == CV6_RB - 1) { /* the block is complete: SiLU over its 4 x CV6_RB x 320 B, then commit */
            const unsigned tz = CV5_T();
#if !CV6_NOLUT && !CV7_NOSTO
            if (CV5_PROBE == 0)
                aiehlc_lut8_apply(L, o, 4 * CV6_RB * 10); /* 4 planes x 5 rows x 320 B = 200 pieces */
#endif
            CV5_ADD(c_req, tz);
            const unsigned ts = CV5_T();
            aie::commit(z);
            CV5_ADD(c_sto, ts);
        }
    }
    aie::release(w);
#if defined(CV5_CYC) && defined(__chess__)
    if (pm == 0 && pn == 0) { /* cycles of core (0,0) for this invocation (10 rows) */
        klog("LOAD", (int32_t)c_load);
        klog("MAC ", (int32_t)c_mac);
        klog("REQ ", (int32_t)c_req);
        klog("STO ", (int32_t)c_sto);
        klog("TOT ", (int32_t)(CV5_T() - t_all));
    }
#endif
}
