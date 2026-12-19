/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * cv5: YOLO engine layer 59 (model.13.m.0.cv1), 1x1 conv 256 -> 128 on 40 x 40 px, kernel-only,
 * derived from cv4_kernel.cc (same tensors, DMA, arithmetic, output layout; see
 * <scratch>/g2/cv5/NOTES.md for the measured changes).
 * Probes (--define on aiehlc.sh, all off by default):
 *   CV5_PROBE=1  compute off: loads and stores kept, MAC / requantize / LUT skipped (output garbage)
 *   CV5_PROBE=2  requantize + LUT off: MAC kept, int32 partial sums stored, no int8 output
 *   CV5_CYC=1    klog the cycles of core (0,0) per kernel invocation (LOAD, MAC, REQ, STO, TOT)
 * Variant 1: the four output planes of a pixel tile share one K loop (x block read once per K step,
 * four independent accumulator chains), instead of one chain per (plane, tile).
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "cv2_params.h" // cv2_p[4][512]: B, M, SiLU table per output group (layer constants)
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
#define CV6_RB 5 /* output rows per stored block (10 must be a multiple): 5 = one chunk of 20 launches */
#endif
#ifndef CV6_REQ64
#define CV6_REQ64 1 /* 1: requantize a whole 8 px x 8 ch tile in one 64-lane op */
#endif
#ifndef CV6_LUTBANK
#define CV6_LUTBANK 0 /* 1: the two LUT tables in different 16 KB banks (chess only) */
#endif
#ifndef CV6_NOLUT
#define CV6_NOLUT 0 /* probe only: skip the LUT (output wrong) */
#endif
#ifndef CV6_PST64
#define CV6_PST64 1 /* 1: partial sums of the first half stored / reloaded as one 64-lane vector */
#endif
#ifndef CV6_LUT40
#define CV6_LUT40 1 /* 1: one LUT call per row over the packed 4 x 320 B row (40 pieces) */
#endif
#if CV6_LUT40
#define CV6_LSTRIDE 320 /* the 40 px of a plane row, packed */
#else
#define CV6_LSTRIDE CV2_PX
#endif
#define CV2_S 22
#define CV2_S1 7
#define CV2_CB 32
#define CV4_NR 40      /* input rows: the 40 interior rows only (no halo: a 1x1 conv) */
#define CV4_IPX 320    /* input plane row: the 40 interior px x 8 ch */
#define CV2_PX 384
#define CV4_NROW 10
#define CV2_NO 40 /* output rows: the interior only (rows 1 .. 40 -> tensor rows 0 .. 39) */
#define CV2_HALF 16
#define CV2_WBLK 8192 /* packed weights of one output group */
#define CV2_PBLK 512  /* per group: B (128 B), M (64 B), SiLU table (256 B), pad (cv2_params.h) */
#define CV2_ZP (-115)
#define OPTS_X {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 1}
#define OPTS_W {.resident = true, .stage = aie::stage::memtile_ring, .ring = 1, .keep = true}

/* seed accumulator S of plane j, tile t: the bias (first channel half) or the stored partial sums */
#define CV5_SEED(S, j)                                                                                       \
    if (h == 0) {                                                                                            \
        aie::accum<acc32, 32> hb;                                                                            \
        hb.from_vector(bvj[j], 0);                                                                           \
        S.insert(0, hb);                                                                                     \
        S.insert(1, hb);                                                                                     \
    } else if (CV6_PST64) {                                                                                  \
        S.from_vector(aie::load_v<64>(&acc[j][t][0]), 0);                                                    \
    } else {                                                                                                 \
        aie::accum<acc32, 32> h0_, h1_;                                                                      \
        h0_.from_vector(aie::load_v<32>(&acc[j][t][0]), 0);                                                  \
        h1_.from_vector(aie::load_v<32>(&acc[j][t][32]), 0);                                                 \
        S.insert(0, h0_);                                                                                    \
        S.insert(1, h1_);                                                                                    \
    }

/* finish plane j, tile t: store the partial sums (h = 0) or requantize into lrow[j] (h = 1) */
#define CV5_FIN(RR, j)                                                                                       \
    if (h == 0) {                                                                                            \
        if (CV6_PST64)                                                                                       \
            aie::store_v(&acc[j][t][0], RR.to_vector<int32_t>(0));                                           \
        else {                                                                                               \
            aie::store_v(&acc[j][t][0], RR.extract<32>(0).to_vector<int32_t>(0));                            \
            aie::store_v(&acc[j][t][32], RR.extract<32>(1).to_vector<int32_t>(0));                           \
        }                                                                                                    \
    } else if (CV5_PROBE == 0 && CV6_REQ64) {                                                                \
        const aie::vector<int16_t, 64> t1 = RR.to_vector<int16_t>(CV2_S1);                                   \
        const aie::accum<acc32, 64> pr = aie::mul(t1, mvj64[j]);                                             \
        aie::store_v(lrow[rb][j] + 64 * t, pr.to_vector<int8_t>(CV2_S - CV2_S1));                            \
    } else if (CV5_PROBE == 0) {                                                                             \
        for (int hh = 0; hh < 2; hh++) {                                                                     \
            const aie::vector<int16_t, 32> t1 = RR.extract<32>(hh).to_vector<int16_t>(CV2_S1);               \
            const aie::accum<acc32, 32> pr = aie::mul(t1, mvj[j]);                                           \
            aie::store_v(lrow[rb][j] + 64 * t + 32 * hh, pr.to_vector<int8_t>(CV2_S - CV2_S1));                  \
        }                                                                                                    \
    } else if (CV5_PROBE == 2) {                                                                             \
        for (int hh = 0; hh < 2; hh++)                                                                       \
            aie::store_v(&acc[j][t][32 * hh], RR.extract<32>(hh).to_vector<int32_t>(0));                     \
    }

__global__ void layer_cv4(aie::port<input_window_int8 *, aie::shape<CV4_NR, CV2_CB * CV4_IPX>> x,
                          aie::port<input_window_int8 *, aie::shape<4, CV2_WBLK>> w,
                          aie::port<output_window_int8 *, aie::shape<16, CV2_NO * CV2_PX>> z) {
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> CV2_MM;
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    unsigned c_load = 0, c_mac = 0, c_req = 0, c_sto = 0;
    const unsigned t_all = CV5_T();
    const int8_t *wp = aie::load_buffer(w, {pm, 0}, {1, CV2_WBLK}, OPTS_W);
    const int8_t *pp = cv2_p + pm * CV2_PBLK;
    const int32_t *Bv = (const int32_t *)(pp);
    const int16_t *Mv = (const int16_t *)(pp + 128);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
#if CV6_LUTBANK && defined(__chess__)
    alignas(64) static int16_t cv6_ab[512] chess_storage(DM_bankB);
    alignas(64) static int16_t cv6_cd[512] chess_storage(DM_bankA); /* the other 16 KB bank than ab */
    aiehlc_lut8_set_at(cv6_ab, cv6_cd, pp + 192);
#define CV6_LUT_APPLY(d, n) aiehlc_lut8_apply_at(cv6_ab, cv6_cd, d, n)
#else
    aiehlc_lut8 L;
    aiehlc_lut8_set(L, pp + 192);
#define CV6_LUT_APPLY(d, n) aiehlc_lut8_apply(L, d, n)
#endif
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
#if CV6_REQ64
    const aie::vector<int16_t, 64> mvj64[4] = {aie::concat(mvj[0], mvj[0]), aie::concat(mvj[1], mvj[1]),
                                              aie::concat(mvj[2], mvj[2]), aie::concat(mvj[3], mvj[3])};
#endif
    const aie::vector<int8_t, 32> zp = aie::broadcast<int8_t, 32>(CV2_ZP);
    alignas(64) int32_t acc[4][5][64]; /* partial sums of the first channel half, per plane and tile */
    alignas(64) int8_t lrow[CV6_RB][4][CV6_LSTRIDE]; /* per row and plane: the p values, pixels 1 .. 40 at bytes 0 .. 319 */
    for (int r = 0; r < CV4_NROW; r++) {
        /* input rows 10 pn .. 10 pn + 9 = output rows 10 pn .. 10 pn + 9 (the origin of core column 0 is row 0) */
        const int R = CV4_NROW * pn + r;
        const int rb = r % CV6_RB;
        for (int h = 0; h < 2; h++) { /* channel half: planes 16 h .. 16 h + 15 */
            const unsigned tl = CV5_T();
            const int8_t *xr = aie::load_buffer(x, {R, CV2_HALF * h * CV4_IPX}, {1, CV2_HALF * CV4_IPX}, OPTS_X);
            CV5_ADD(c_load, tl);
            for (int t = 0; t < 5; t++) { /* pixels 8 t + 1 .. 8 t + 8 of the row */
                aie::accum<acc32, 64> s0, s1, s2, s3;
                CV5_SEED(s0, 0)
                CV5_SEED(s1, 1)
                CV5_SEED(s2, 2)
                CV5_SEED(s3, 3)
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
                CV5_FIN(r0, 0)
                CV5_FIN(r1, 1)
                CV5_FIN(r2, 2)
                CV5_FIN(r3, 3)
                CV5_ADD(c_req, tq);
            }
            if (h == 1 && CV5_PROBE == 0) {
                const unsigned tz = CV5_T();
#if CV6_NOLUT
                (void)0;
#elif CV6_LUT40
                CV6_LUT_APPLY(&lrow[rb][0][0], 40); /* 4 planes x 320 B = 40 pieces, packed (n32 multiple of 4) */
#else
                for (int j = 0; j < 4; j++)
                    CV6_LUT_APPLY(lrow[rb][j], 12); /* 384 B = 12 pieces of 32 (n32 multiple of 4) */
#endif
                CV5_ADD(c_req, tz);
            }
            aie::release(x);
        }
        if (rb == CV6_RB - 1) { /* the block of rows R - CV6_RB + 1 .. R */
            const unsigned ts = CV5_T();
            const int R0 = CV4_NROW * pn + r - CV6_RB + 1;
            int8_t *o = aie::store_buffer(z, {4 * pm, R0 * CV2_PX}, {4, CV6_RB * CV2_PX}); /* planes 4 pm .. 4 pm + 3 */
            for (int j = 0; j < 4; j++)
                for (int rr = 0; rr < CV6_RB; rr++) {
                    int8_t *op = o + j * CV6_RB * CV2_PX + rr * CV2_PX;
                    for (int k = 0; k < CV2_PX / 32; k++)
                        aie::store_v(op + 32 * k, zp); /* border px 0 and 41 .. 47 hold the zero point */
                    for (int k = 0; k < 10; k++) /* pixels 1 .. 40 sit at bytes 8 .. 327 */
                        aie::store_unaligned_v(op + 8 + 32 * k, aie::load_v<32>(lrow[rr][j] + 32 * k), 8);
                }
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
