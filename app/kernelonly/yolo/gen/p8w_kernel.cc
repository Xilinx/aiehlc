/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * p8w: YOLO engine layer 43 (model.9.cv1, 1x1 conv 512 -> 256, 20 x 20 px, requant only) on the engine's own P8
 * buffers, in place: the dataflow of wf_kernel.cc (input row as two 6,144 B halves, weights one 4,096 B block per
 * (row, output plane) kept in the MemTile) with both tensors declared with their memory layout (#pragma aie_layout).
 *   x: engine buffer 33, one image = [64 planes][22 rows][24 px][8 ch], zero-point borders (-121).
 *      logical [20 rows][64 planes x 192 B] = interior rows 1..20, px 1..20 (+ px 21..23 read as the 4 px pad of the
 *      8-px mmul tile; their results are never stored). Element (R, cb, b) at 200 + 192 R + 4224 cb + b.
 *   z: engine buffer 34, one image = [128 planes][22][24][8], zero-point borders (-2). Planes 0..31 = this layer's
 *      output, planes 32..127 are concat partners (not touched). Element (R, q, b) at 200 + 192 R + 4224 q + b,
 *      b < 160 (px 1..20 x 8 ch).
 * Core (pm, pn): output planes 8 pm .. 8 pm + 7, rows 5 pn .. 5 pn + 4 -- ONE store block per core per launch
 * (6,400 B: 5 rows x 8 planes x 160 B, a 3-dim walk {4,40} {4224,8} {192,5} in place).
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

#define P8W_S 22
#define P8W_S1 7
#define P8W_ROWS 5
#define P8W_HALF 6144 /* 32 planes x 192 B: one half of an input row */
#define P8W_WBLK 4096 /* packed weights of one output plane */
#define P8W_WN 40     /* weight blocks per group: 5 rows x 8 planes */
#ifndef WS_XDEPTH
#define WS_XDEPTH 3
#endif
#ifndef WS_WDEPTH
#define WS_WDEPTH 3
#endif
#ifndef WS_WKEEP
#define WS_WKEEP 1
#endif
#define OPTS_X {.depth = WS_XDEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 1}
#if WS_WKEEP
#define OPTS_W {.depth = WS_WDEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true}
#else
#define OPTS_W {.depth = WS_WDEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 1}
#endif

__global__ void layer_p8w(aie::port<input_window_int8 *, aie::shape<20, 64 * 192>> x,
                          aie::port<input_window_int8 *, aie::shape<4, P8W_WN * P8W_WBLK>> w,
                          aie::port<output_window_int8 *, aie::shape<20, 32 * 160>> z) {
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> P8W_MM;
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    alignas(64) int32_t bpat[8][64];
    alignas(64) int16_t mpat[8][64];
    for (int j = 0; j < 8; j++)
        for (int i = 0; i < 64; i++) {
            bpat[j][i] = p8w_b[64 * pm + 8 * j + (i & 7)];
            mpat[j][i] = p8w_m[64 * pm + 8 * j + (i & 7)];
        }
    const aie::vector<int16_t, 64> mvj[8] = {aie::load_v<64>(mpat[0]), aie::load_v<64>(mpat[1]),
                                            aie::load_v<64>(mpat[2]), aie::load_v<64>(mpat[3]),
                                            aie::load_v<64>(mpat[4]), aie::load_v<64>(mpat[5]),
                                            aie::load_v<64>(mpat[6]), aie::load_v<64>(mpat[7])};
    alignas(64) int8_t lrow[P8W_ROWS][8][160]; /* the core's output: 5 rows x 8 planes x 160 B */
    for (int r = 0; r < P8W_ROWS; r++) {
        const int R = P8W_ROWS * pn + r;
        const int8_t *xa = aie::load_buffer(x, {R, 0}, {1, P8W_HALF}, OPTS_X);
        const int8_t *xb = aie::load_buffer(x, {R, P8W_HALF}, {1, P8W_HALF}, OPTS_X);
        for (int j = 0; j < 8; j++) {
            const int8_t *wp = aie::load_buffer(w, {pm, (r * 8 + j) * P8W_WBLK}, {1, P8W_WBLK}, OPTS_W);
            const aie::vector<int32_t, 64> bv = aie::load_v<64>(bpat[j]);
            aie::accum<acc32, 64> s;
            s.from_vector(bv, 0);
            P8W_MM m0(s), m1(s), m2(s);
#pragma chess_prepare_for_pipelining
            for (int cb = 0; cb < 32; cb++) {
                const aie::vector<int8_t, 64> b = aie::load_unaligned_v<64>(wp + cb * 64, 32);
                const int8_t *p = xa + cb * 192;
                m0.mac(aie::load_unaligned_v<64>(p, 32), b);
                m1.mac(aie::load_unaligned_v<64>(p + 64, 32), b);
                m2.mac(aie::load_unaligned_v<64>(p + 128, 32), b);
            }
#pragma chess_prepare_for_pipelining
            for (int cb = 32; cb < 64; cb++) {
                const aie::vector<int8_t, 64> b = aie::load_unaligned_v<64>(wp + cb * 64, 32);
                const int8_t *p = xb + (cb - 32) * 192;
                m0.mac(aie::load_unaligned_v<64>(p, 32), b);
                m1.mac(aie::load_unaligned_v<64>(p + 64, 32), b);
                m2.mac(aie::load_unaligned_v<64>(p + 128, 32), b);
            }
            const aie::accum<acc32, 64> qs[3] = {m0.to_accum(), m1.to_accum(), m2.to_accum()};
            for (int t = 0; t < 3; t++) {
                const aie::vector<int16_t, 64> t1 = qs[t].to_vector<int16_t>(P8W_S1);
                const aie::accum<acc32, 64> pr = aie::mul(t1, aie::load_v<64>(mpat[j]));
                const aie::vector<int8_t, 64> v = pr.to_vector<int8_t>(P8W_S - P8W_S1);
                int8_t *dst = lrow[r][j] + 64 * t;
                if (t < 2)
                    aie::store_unaligned_v(dst, v, 32);
                else
                    aie::store_unaligned_v(dst, v.extract<32>(0), 32);
            }
            aie::release(w);
        }
        aie::release(x);
        aie::release(x);
    }
    /* the core's whole output: one block, 5 rows x (8 planes x 160 B), written in place */
    int8_t *o = aie::store_buffer(z, {P8W_ROWS * pn, 8 * pm * 160}, {P8W_ROWS, 8 * 160}, {.depth = 2, .align = 64});
    for (int r = 0; r < P8W_ROWS; r++)
        for (int j = 0; j < 8; j++)
            for (int k = 0; k < 5; k++)
                aie::store_unaligned_v(o + r * 1280 + j * 160 + 32 * k,
                                       aie::load_unaligned_v<32>(lrow[r][j] + 32 * k, 32), 32);
    aie::commit(z);
}
