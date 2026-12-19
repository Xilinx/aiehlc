/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * p8c3: YOLO engine layer 117 (model.23.box.2.1, 3x3 stride 1, 64 -> 64 ch, 20 x 20 px, SiLU table, S = 22, S1 = 8)
 * on the engine's own P8 buffers, in place. The arithmetic and the weight packing are those of c3g_r_kernel.cc.
 *   x: engine buffer 90, one image = [8 planes][22 rows][24 px][8 ch], zero-point -121 borders.
 *      Logical [22 rows][8 planes x 176 B]: row R, plane cb, byte b (px 0..21 x 8 ch) at 192 R + 4224 cb + b.
 *      The halo is inside it: padded rows 0 and 21 and px 0 / 21 of each row are the zero point.
 *   z: engine buffer 91, one image = [8 planes][22][24][8], zero-point -122 borders. Planes 0..7 are this layer's
 *      output (no concat partners). Logical [20 rows][8 planes x 160 B] (interior px 1..20 x 8 ch): element
 *      (R, q 160 + b) at 200 + 192 R + 4224 q + b.
 * Core (pm, pn): output planes 2 pm, 2 pm + 1; output rows 5 pn .. 5 pn + 4. The core reads padded rows
 * 5 pn .. 5 pn + 6 (a band of 7 rows; neighbouring bands overlap by 2 rows) and stores ONE block per launch:
 * 5 rows x 2 planes x 160 B = 1,600 B, written in place.
 * In the band each padded row is 8 planes x 176 B (contiguous, as delivered); the mmul loads step a plane by
 * 176 B. Output px 0..19 read only px 0..21 of each plane; px 20..23 of the 8-px tiles read the next plane's
 * bytes and are never stored (their accumulator rows are independent).
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "c3_params.h" // c3_B[64], c3_M[64], c3_lut[256]: layer constants (as layer 117 of the c3g tests)
// AIEHLC_KERNEL_PROLOGUE_END

/* element offset 0 = row 0, plane 0, px 0; x: 22 rows x 8 planes x 176 B (the 192 B pitch: 176 B used) */
#pragma aie_layout(x, 0, 22:192, 8:4224, 176:1)
/* element offset 200 = interior px 1 of row 1 of plane 0; z: 20 rows x 8 planes x 160 B */
#pragma aie_layout(z, 200, 20:192, 8:4224, 160:1)

#define C3_S 22
#define C3_S1 8
#define C3_CB 8          /* input planes (channel blocks of 8) */
#define C3_CBS 176       /* bytes of one plane in a padded row: px 0..21 x 8 ch */
#define C3_ROWB 1408     /* one padded row: 8 planes x 176 B (one block) */
#define C3_WIN 1600      /* band row stride: 64-byte multiple, slack for the 8-px tile overhang reads */
#define C3_NBAND 7       /* padded rows per core: 5 pn .. 5 pn + 6 */
#define C3_NO 5          /* output rows per core */
#define C3_PLANE 4608    /* packed weights of one output plane: 9 taps x 8 blocks x 64 B */
#define C3_WBLK 2304     /* one weight block: half a plane (4 input channel blocks), 9 x 4 x 64 B */
#define C3_OPX 160       /* one output plane row: 20 px x 8 ch */
#define C3_ROWP 192      /* one plane row of the requantized accumulators: 24 px x 8 ch */
#ifndef RING_X
#define RING_X 1
#endif
#ifndef RING_W
#define RING_W 2
#endif
#ifndef P8C3_DY
#define P8C3_DY 3
#endif
#ifndef DEPTH_X
#define DEPTH_X 2
#endif
#if defined(W_BC)
#define OPTS_W {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = W_BC}
#elif defined(W_KEEP)
#define OPTS_W {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true}
#else
#define OPTS_W {.depth = 2, .stage = aie::stage::memtile_ring, .ring = RING_W}
#endif
#define OPTS_X {.depth = DEPTH_X, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X}

__global__ void layer_p8c3(aie::port<input_window_int8 *, aie::shape<22, C3_ROWB>> x,
                           aie::port<input_window_int8 *, aie::shape<16, C3_WBLK>> w,
                           aie::port<output_window_int8 *, aie::shape<20, 8 * C3_OPX>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    /* the core's two planes, each as two half blocks of 2304 B, copied into wl[p] at the [tap][cb][k][n] position */
    alignas(64) int8_t wl[2][C3_PLANE];
    for (int p = 0; p < 2; p++)
        for (int h = 0; h < 2; h++) {
            const int8_t *ws = aie::load_buffer(w, {4 * pm + 2 * p + h, 0}, {1, C3_WBLK}, OPTS_W);
            for (int tap = 0; tap < 9; tap++)
                for (int cbl = 0; cbl < 4; cbl++)
                    for (int hh = 0; hh < 64; hh += 32)
                        aie::store_v(wl[p] + (tap * C3_CB + 4 * h + cbl) * 64 + hh,
                                     aie::load_v<32>(ws + (tap * 4 + cbl) * 64 + hh));
            aie::release(w);
        }
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    aiehlc_lut8 L;
    aiehlc_lut8_set(L, c3_lut);
    alignas(64) int32_t bpat[2][32];
    alignas(64) int16_t mpat[2][32];
    for (int p = 0; p < 2; p++)
        for (int i = 0; i < 32; i++) { /* lane i of a 32-lane half is (pixel i / 8, channel i % 8) */
            bpat[p][i] = c3_B[(2 * pm + p) * 8 + (i & 7)];
            mpat[p][i] = c3_M[(2 * pm + p) * 8 + (i & 7)];
        }
    /* the band: 7 padded rows, each one block copied whole; the slack after 1408 B is zeroed once */
    alignas(64) int8_t band[C3_NBAND][C3_WIN];
#ifndef P8C3_PIPE
    const int nload = C3_NBAND;
    for (int r = 0; r < nload; r++) {
#ifdef P8C3_HALVES /* variant: the row as two half blocks of 704 B (the c3g_r split) */
        for (int hf = 0; hf < 2; hf++) {
            const int8_t *xr = aie::load_buffer(x, {5 * pn + r, C3_ROWB / 2 * hf}, {1, C3_ROWB / 2}, OPTS_X);
            for (int k = 0; k < C3_ROWB / 2; k += 32)
                aie::store_v(band[r] + C3_ROWB / 2 * hf + k, aie::load_v<32>(xr + k));
            aie::release(x);
        }
#else
        const int8_t *xr = aie::load_buffer(x, {5 * pn + r, 0}, {1, C3_ROWB}, OPTS_X);
        for (int k = 0; k < C3_ROWB; k += 32)
            aie::store_v(band[r] + k, aie::load_v<32>(xr + k));
        aie::release(x);
#endif
        for (int k = C3_ROWB; k < C3_WIN; k += 32)
            aie::store_v(band[r] + k, aie::zeros<int8_t, 32>());
    }
#endif
    alignas(64) int8_t pb[2][C3_OPX * C3_NO]; /* the core's output: 2 planes x 5 rows x 160 B */
    alignas(64) int8_t sc[2][C3_ROWP];        /* one plane row each: 24 px x 8 ch (192 B), the planes back to back */
    aie::accum<acc32, 64> binit[2];           /* the bias starts each plane's accumulator */
    aie::vector<int16_t, 32> mv[2];
    for (int p = 0; p < 2; p++) {
        const aie::vector<int32_t, 32> bv = aie::load_v<32>(bpat[p]);
        mv[p] = aie::load_v<32>(mpat[p]);
        aie::accum<acc32, 32> bh;
        bh.from_vector(bv, 0);
        binit[p].insert(0, bh);
        binit[p].insert(1, bh);
    }
    /* both planes share the input window of each tap: one load, two independent accumulator chains */
    for (int y = 0; y < C3_NO; y++) { /* output row 5 pn + y; padded rows y, y + 1, y + 2 */
#ifdef P8C3_PIPE /* row pipelining: rows y .. y + 2 must be in band (rows 0..2 before y = 0, then one per step) */
        for (int r = (y == 0 ? 0 : y + 2); r <= y + 2; r++) {
            const int8_t *xr = aie::load_buffer(x, {5 * pn + r, 0}, {1, C3_ROWB}, OPTS_X);
            for (int k = 0; k < C3_ROWB; k += 32)
                aie::store_v(band[r] + k, aie::load_v<32>(xr + k));
            aie::release(x);
            for (int k = C3_ROWB; k < C3_WIN; k += 32)
                aie::store_v(band[r] + k, aie::zeros<int8_t, 32>());
        }
#endif
        const int8_t *rp[3] = {band[y], band[y + 1], band[y + 2]};
        for (int t = 0; t < 3; t++) { /* pixels 8 t .. 8 t + 7 */
            aie::mmul<8, 8, 8, int8_t, int8_t> m0(binit[0]);
            aie::mmul<8, 8, 8, int8_t, int8_t> m1(binit[1]);
            for (int dy = 0; dy < P8C3_DY; dy++) /* P8C3_DY 0 = compute-off probe (diagnostic only) */
                for (int dx = 0; dx < 3; dx++)
                    for (int cb = 0; cb < C3_CB; cb++) {
                        const aie::vector<int8_t, 64> a = aie::load_unaligned_v<64>(
                            rp[dy] + cb * C3_CBS + t * 64 + dx * 8, 8);
                        const int off = ((dy * 3 + dx) * C3_CB + cb) * 64;
                        m0.mac(a, aie::load_v<64>(wl[0] + off));
                        m1.mac(a, aie::load_v<64>(wl[1] + off));
                    }
            const aie::accum<acc32, 64> rr[2] = {m0.to_accum(), m1.to_accum()};
            for (int p = 0; p < 2; p++)
                for (int h = 0; h < 2; h++) { /* pixels 8 t + 4 h .. 8 t + 4 h + 3 */
                    const aie::vector<int16_t, 32> t1 = rr[p].extract<32>(h).to_vector<int16_t>(C3_S1);
                    const aie::accum<acc32, 32> pr = aie::mul(t1, mv[p]);
                    aie::store_v(sc[p] + t * 64 + h * 32, pr.to_vector<int8_t>(C3_S - C3_S1));
                }
        }
        aiehlc_lut8_apply(L, &sc[0][0], 2 * C3_ROWP / 32); /* both planes' rows in one call: 12 x 32 B */
#ifdef P8C3_ROWSTORE /* one output block per core per image row: 2 planes x 160 B, stored as the row is ready */
        int8_t *ro = aie::store_buffer(z, {C3_NO * pn + y, 2 * C3_OPX * pm}, {1, 2 * C3_OPX}, {.depth = 2, .align = 64});
        for (int p = 0; p < 2; p++)
            for (int i = 0; i < C3_OPX; i += 32)
                aie::store_unaligned_v(ro + p * C3_OPX + i, aie::load_unaligned_v<32>(sc[p] + i, 32), 32);
        aie::commit(z);
#else
        for (int p = 0; p < 2; p++)
            for (int i = 0; i < C3_OPX; i += 32) /* pixels 0 .. 19 of the plane row; px 20 .. 23 are dropped */
                aie::store_v(pb[p] + y * C3_OPX + i, aie::load_v<32>(sc[p] + i));
#endif
    }
    /* the core's whole output: one block, 5 rows x (2 planes x 160 B), written in place */
#ifndef P8C3_ROWSTORE
    int8_t *o = aie::store_buffer(z, {C3_NO * pn, 2 * C3_OPX * pm}, {C3_NO, 2 * C3_OPX}, {.depth = 2, .align = 64});
    for (int r = 0; r < C3_NO; r++)
        for (int p = 0; p < 2; p++)
            for (int k = 0; k < C3_OPX; k += 32)
                aie::store_unaligned_v(o + r * 2 * C3_OPX + p * C3_OPX + k,
                                       aie::load_unaligned_v<32>(pb[p] + r * C3_OPX + k, 32), 32);
    aie::commit(z);
#endif
}
