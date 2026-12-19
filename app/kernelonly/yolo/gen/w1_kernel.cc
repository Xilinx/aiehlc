/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * w1: YOLO engine layer 43 (model.9.cv1), 1x1 conv 512 -> 256 channels on 20 x 20 px, kernel-only.
 * The "wide" pattern: a core's weights (8 output planes x 4096 B) do not fit one window, so the weights
 * are a second streamed operand, one block (one output plane) per (row, plane); the input row (all 64
 * input planes) is held in core memory for the row's compute, and the accumulators stay in registers.
 * Layer 43 has no activation (npz act = ''): the epilogue is the two-stage requantize alone.
 * Mesh 4 x 4: pm = output group (64 channels = 8 planes), pn = band of 5 output rows.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "w1_params.h" // w1_b[256] int32, w1_m[256] int16 (layer constants, static const)
// AIEHLC_KERNEL_PROLOGUE_END

#define W1_S 22
#define W1_S1 7
#define W1_ROWS 5        /* output rows per core (20 / 4 mesh rows) */
#define W1_PX 24         /* px per plane row in the staged input (20 interior + 4 zero pad) */
#define W1_HALF 6144     /* one channel half of an input row: 32 planes x 24 px x 8 ch */
#define W1_WBLK 4096     /* packed weights of one output plane: 64 cb x 8 k x 8 n */
#ifndef W1_PROBE
#define W1_PROBE 0 /* 1: compute off (MAC skipped; loads, requantize and stores kept; output wrong) */
#endif
#define OPTS_X {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 1}
#ifndef W1_WKEEP
#define W1_WKEEP 0 /* 0: 40 weight blocks per launch from DDR (replicated); 1: 8 blocks held in the MemTile */
#endif
#if W1_WKEEP
#define W1_WN 8
#define W1_WIDX(r, j) ((j) * W1_WBLK)
#define OPTS_W {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 1}
#else
#define W1_WN 40
#define W1_WIDX(r, j) (((r) * 8 + (j)) * W1_WBLK)
#define OPTS_W {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 1}
#endif

__global__ void layer_w1(aie::port<input_window_int8 *, aie::shape<20, 64 * W1_PX * 8>> x,
                         aie::port<input_window_int8 *, aie::shape<4, W1_WN * W1_WBLK>> w,
                         aie::port<output_window_int8 *, aie::shape<32, 4 * 5 * 160>> z) {
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> W1_MM;
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    /* lane i of a 64-lane tile is (pixel i / 8, channel i % 8): per plane j the bias and multiplier of
       channel 8 (8 pm + j) + i % 8 of the group */
    alignas(64) int32_t bpat[8][64];
    alignas(64) int16_t mpat[8][64];
    for (int j = 0; j < 8; j++)
        for (int i = 0; i < 64; i++) {
            bpat[j][i] = w1_b[64 * pm + 8 * j + (i & 7)];
            mpat[j][i] = w1_m[64 * pm + 8 * j + (i & 7)];
        }
    const aie::vector<int16_t, 64> mvj[8] = {aie::load_v<64>(mpat[0]), aie::load_v<64>(mpat[1]),
                                            aie::load_v<64>(mpat[2]), aie::load_v<64>(mpat[3]),
                                            aie::load_v<64>(mpat[4]), aie::load_v<64>(mpat[5]),
                                            aie::load_v<64>(mpat[6]), aie::load_v<64>(mpat[7])};
    /* output of this band: lrow[r][j] = plane 8 pm + j, row 5 pn + r, 20 px x 8 ch = 160 B */
    alignas(64) int8_t lrow[W1_ROWS][8][160];
    for (int r = 0; r < W1_ROWS; r++) {
        const int R = W1_ROWS * pn + r; /* input row of the band (core column 0 starts at row 0) */
        const int8_t *xa = aie::load_buffer(x, {R, 0}, {1, W1_HALF}, OPTS_X);
        const int8_t *xb = aie::load_buffer(x, {R, W1_HALF}, {1, W1_HALF}, OPTS_X);
        for (int j = 0; j < 8; j++) {
            const int8_t *wp = aie::load_buffer(w, {pm, W1_WIDX(r, j)}, {1, W1_WBLK}, OPTS_W);
            const aie::vector<int32_t, 64> bv = aie::load_v<64>(bpat[j]);
            aie::accum<acc32, 64> s;
            s.from_vector(bv, 0);
            W1_MM m0(s), m1(s), m2(s); /* the three 8-px tiles of the row: one chain each */
#pragma chess_prepare_for_pipelining
            for (int cb = 0; cb < 32; cb++) {
                const aie::vector<int8_t, 64> b = aie::load_unaligned_v<64>(wp + cb * 64, 32);
                const int8_t *p = xa + cb * W1_PX * 8;
                if (W1_PROBE == 0) {
                    m0.mac(aie::load_unaligned_v<64>(p, 32), b);
                    m1.mac(aie::load_unaligned_v<64>(p + 64, 32), b);
                    m2.mac(aie::load_unaligned_v<64>(p + 128, 32), b);
                } else {
                    (void)p;
                }
            }
#pragma chess_prepare_for_pipelining
            for (int cb = 32; cb < 64; cb++) {
                const aie::vector<int8_t, 64> b = aie::load_unaligned_v<64>(wp + cb * 64, 32);
                const int8_t *p = xb + (cb - 32) * W1_PX * 8;
                if (W1_PROBE == 0) {
                    m0.mac(aie::load_unaligned_v<64>(p, 32), b);
                    m1.mac(aie::load_unaligned_v<64>(p + 64, 32), b);
                    m2.mac(aie::load_unaligned_v<64>(p + 128, 32), b);
                } else {
                    (void)p;
                }
            }
            const aie::accum<acc32, 64> qs[3] = {m0.to_accum(), m1.to_accum(), m2.to_accum()};
            for (int t = 0; t < 3; t++) {
                const aie::vector<int16_t, 64> t1 = qs[t].to_vector<int16_t>(W1_S1);
                const aie::accum<acc32, 64> pr = aie::mul(t1, mvj[j]);
                const aie::vector<int8_t, 64> v = pr.to_vector<int8_t>(W1_S - W1_S1);
                int8_t *dst = lrow[r][j] + 64 * t;
                if (t < 2)
                    aie::store_unaligned_v(dst, v, 32); /* plane rows are 160 B: 32 B aligned only */
                else
                    aie::store_unaligned_v(dst, v.extract<32>(0), 32); /* px 16 .. 19 only: px 20 .. 23 are not output */
            }
            aie::release(w);
        }
        aie::release(x); /* one release per held block: both halves */
        aie::release(x);
    }
    /* tile (pm, pn) = 16 blocks of 3200 B: two halves of 4 planes each (a block's BD wrap is at most 1023 words),
       block 2 (4 pm + pn) + half, so the tile is contiguous in DDR (6400 B) */
    for (int half = 0; half < 2; half++) {
        int8_t *o = aie::store_buffer(z, {2 * (4 * pm + pn) + half, 0}, {1, 4 * 5 * 160});
        for (int jj = 0; jj < 4; jj++)
            for (int r = 0; r < W1_ROWS; r++)
                for (int k = 0; k < 5; k++)
                    aie::store_unaligned_v(o + jj * 800 + r * 160 + 32 * k,
                                           aie::load_unaligned_v<32>(lrow[r][4 * half + jj] + 32 * k, 32), 32);
        aie::commit(z);
    }
}
