/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * p8w_s2: YOLO engine layer 43 (model.9.cv1, 1x1 conv 512 -> 256, 20 x 20 px, requant only) on the engine's P8 buffers,
 * in place, with each weight plane streamed ONCE per pass instead of once per row (p8w_s1_kernel.cc streams 40 blocks
 * per image; this kernel streams 24).
 * Core (pm, pn): output planes 8 pm .. 8 pm + 7, rows 5 pn .. 5 pn + 4. The core's rows are done in three passes of
 * 2, 2 and 1 rows (local rows {0,1}, {2,3}, {4}). In a pass the input rows of the band are held (one 6,144 B half-row
 * window each, 2 per row, all released at the end of the pass) while the 8 weight planes stream past, planes outer,
 * rows inner: each plane's 4 KB block is acquired once per pass and applied to every row of the band.
 *   x: engine buffer 33, one image = [64 planes][22 rows][24 px][8 ch], zero-point borders (-121).
 *      logical [20 rows][64 planes x 192 B] = interior rows 1..20, px 1..20 (+ px 21..23 read as the 4 px pad of the
 *      8-px mmul tile; their results are never stored). Element (R, cb, b) at 200 + 192 R + 4224 cb + b.
 *   z: engine buffer 34, one image = [128 planes][22][24][8], zero-point borders (-2). Planes 0..31 = this layer's
 *      output, planes 32..127 are concat partners (not touched). Element (R, q, b) at 200 + 192 R + 4224 q + b,
 *      b < 160 (px 1..20 x 8 ch).
 *   w: per column, 3 passes x 8 planes = 24 blocks of 4,096 B (block index pass * 8 + plane), kept in the MemTile.
 * The core's output is staged (5 rows x 8 planes x 160 B) and stored once per launch, as p8w_s1_kernel.cc.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "p8w_params.h" // p8w_b[256] int32, p8w_m[256] int16 (layer constants, static const)
// AIEHLC_KERNEL_PROLOGUE_END

/* element offset 200 = interior px 1 of row 1 of plane 0; x: 20 rows x 64 planes x 192 B; z: 20 rows x 32 planes x 160 B */
#if !defined(P8W_NO_XLAYOUT)
#pragma aie_layout(x, 200, 20:192, 64:4224, 192:1)
#endif
#if !defined(P8W_NO_ZLAYOUT)
#pragma aie_layout(z, 200, 20:192, 32:4224, 160:1)
#endif

#define P8W_HALF 6144 /* 32 planes x 192 B: one half of an input row */
#define P8W_WBLK 4096 /* packed weights of one output plane */
#define P8W_WN 24     /* weight blocks per column per image: 3 passes x 8 planes */
#ifndef WS_XDEPTH
#define WS_XDEPTH 4 /* a pass holds up to 4 half-row windows (2 rows) */
#endif
#ifndef WS_WDEPTH
#define WS_WDEPTH 3
#endif
#ifndef WS_WKEEP
#define WS_WKEEP 1
#endif
#ifndef WS_XRING
#define WS_XRING 2
#endif
#define OPTS_X {.depth = WS_XDEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = WS_XRING}
#if WS_WKEEP
#define OPTS_W {.depth = WS_WDEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true}
#else
#define OPTS_W {.depth = WS_WDEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 1}
#endif

__global__ void layer_p8w2(aie::port<input_window_int8 *, aie::shape<20, 64 * 192>> x,
                           aie::port<input_window_int8 *, aie::shape<4, P8W_WN * P8W_WBLK>> w,
                           aie::port<output_window_int8 *, aie::shape<20, 32 * 160>> z) {
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> P8W_MM;
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    alignas(64) static int32_t bpat[8][64];
    alignas(64) static int16_t mpat[8][64];
    for (int j = 0; j < 8; j++)
        for (int i = 0; i < 64; i++) {
            bpat[j][i] = p8w_b[64 * pm + 8 * j + (i & 7)];
            mpat[j][i] = p8w_m[64 * pm + 8 * j + (i & 7)];
        }
#ifdef WS_NOX
    alignas(64) static int8_t xdum[6400];
#endif
#ifdef WS_NOW
    alignas(64) static int8_t wdum[4096];
#endif
    alignas(64) static int8_t lrow[5][8][160]; /* the core's output: 5 rows x 8 planes x 160 B */
#ifdef WS_NOX
    { const int8_t *x0 = aie::load_buffer(x, {0, 0}, {1, P8W_HALF}, OPTS_X); (void)x0; aie::release(x); }
#endif
#ifdef WS_NOW
    { const int8_t *w0 = aie::load_buffer(w, {pm, 0}, {1, 4096}, OPTS_W); (void)w0; aie::release(w); }
#endif
    /* passes: first local row and row count. 2 + 2 + 1 = 5 rows of the core */
    for (int ps = 0; ps < 3; ps++) {
        const int r0 = ps == 0 ? 0 : (ps == 1 ? 2 : 4);
        const int nb = ps == 2 ? 1 : 2;
        const int8_t *xa[2], *xb[2];
#ifndef WS_NOX
        for (int rr = 0; rr < nb; rr++) {
            const int R = 5 * pn + r0 + rr;
            xa[rr] = aie::load_buffer(x, {R, 0}, {1, P8W_HALF}, OPTS_X);
            xb[rr] = aie::load_buffer(x, {R, P8W_HALF}, {1, P8W_HALF}, OPTS_X);
        }
#else
        for (int rr = 0; rr < nb; rr++) xa[rr] = xb[rr] = xdum;
#endif
        for (int jj = 0; jj < 8; jj++) {
#ifdef WS_NOW /* probe: one weight block per launch only (input-only floor) */
            const int8_t *wk = wdum;
#else
            const int8_t *wk = aie::load_buffer(w, {pm, (ps * 8 + jj) * P8W_WBLK}, {1, P8W_WBLK}, OPTS_W);
#endif
            const aie::vector<int32_t, 64> bv = aie::load_v<64>(bpat[jj]);
            const aie::vector<int16_t, 64> mv = aie::load_v<64>(mpat[jj]);
            for (int rr = 0; rr < nb; rr++) {
                aie::accum<acc32, 64> s;
                s.from_vector(bv, 0);
                P8W_MM m0(s), m1(s), m2(s);
#ifndef WS_NOMAC
#pragma chess_prepare_for_pipelining
                for (int cb = 0; cb < 32; cb++) {
                    const aie::vector<int8_t, 64> b = aie::load_unaligned_v<64>(wk + cb * 64, 32);
                    const int8_t *p = xa[rr] + cb * 192;
                    m0.mac(aie::load_unaligned_v<64>(p, 32), b);
                    m1.mac(aie::load_unaligned_v<64>(p + 64, 32), b);
                    m2.mac(aie::load_unaligned_v<64>(p + 128, 32), b);
                }
#pragma chess_prepare_for_pipelining
                for (int cb = 32; cb < 64; cb++) {
                    const aie::vector<int8_t, 64> b = aie::load_unaligned_v<64>(wk + cb * 64, 32);
                    const int8_t *p = xb[rr] + (cb - 32) * 192;
                    m0.mac(aie::load_unaligned_v<64>(p, 32), b);
                    m1.mac(aie::load_unaligned_v<64>(p + 64, 32), b);
                    m2.mac(aie::load_unaligned_v<64>(p + 128, 32), b);
                }
#endif
                const aie::accum<acc32, 64> qs[3] = {m0.to_accum(), m1.to_accum(), m2.to_accum()};
                for (int t = 0; t < 3; t++) {
                    const aie::vector<int16_t, 64> t1 = qs[t].to_vector<int16_t>(7);
                    const aie::accum<acc32, 64> pr = aie::mul(t1, mv);
                    const aie::vector<int8_t, 64> v = pr.to_vector<int8_t>(22 - 7);
                    int8_t *dst = lrow[r0 + rr][jj] + 64 * t;
                    if (t < 2)
                        aie::store_unaligned_v(dst, v, 32);
                    else
                        aie::store_unaligned_v(dst, v.extract<32>(0), 32);
                }
            }
#ifndef WS_NOW
            aie::release(w);
#endif
        }
#ifndef WS_NOX
        for (int rr = 0; rr < nb; rr++) {
            aie::release(x);
            aie::release(x);
        }
#endif
    }
    /* the core's whole output: one block, 5 rows x (8 planes x 160 B), written in place */
    int8_t *o = aie::store_buffer(z, {5 * pn, 8 * pm * 160}, {5, 8 * 160}, {.depth = 2, .align = 64});
    for (int r = 0; r < 5; r++)
        for (int j = 0; j < 8; j++)
            for (int k = 0; k < 5; k++)
                aie::store_unaligned_v(o + r * 1280 + j * 160 + 32 * k,
                                       aie::load_unaligned_v<32>(lrow[r][j] + 32 * k, 32), 32);
    aie::commit(z);
}
