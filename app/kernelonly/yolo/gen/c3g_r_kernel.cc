#ifndef RING_X
#define RING_X 1
#endif
#ifndef RING_W
#define RING_W 2
#endif
/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Kernel of YOLO engine layer 117 (model.23.box.2.1): 3x3 stride-1 convolution, 64 -> 64
 * channels on 20 x 20 pixels, two-stage requantize (S = 22, S1 = 8), SiLU table lookup, no
 * fused add. The arithmetic is the one of conv3core (NOTES in <scratch>/g2/c3/NOTES.md).
 *
 * Mesh 4 x 4: pm = aie::program_id(0) selects the output plane pair (planes 2 pm, 2 pm + 1 =
 * channels 16 pm .. 16 pm + 15); pn = aie::program_id(1) selects the row band (output rows
 * 5 pn .. 5 pn + 4). Core (pm, pn) reads padded input rows 5 pn .. 5 pn + 6 (the 3x3 halo is
 * inside the padded tensor: padded row R = image row R - 1), so the input rows are shared by
 * the cores of one band and broadcast along the mesh column.
 *
 * Tensors (int8):
 *   x : [22][1536]   padded P8 input, row R = [8 channel blocks][24 px][8 ch] (zero-point border,
 *                    interior px w at column w + 1). Row-major over (row, block): the DMA may only
 *                    stream the outer tensor dimension in the outer loop.
 *   w : [8][4608]    output plane ob, packed [tap][cb][k][n] (one 4608 B core window per plane;
 *                    a planned window is capped at 8192 B). Core (pm, *) loads planes 2 pm, 2 pm + 1.
 *   B, M, SiLU table: c3_params.h (c3_B[64], c3_M[64], c3_lut[256]), kernel constants.
 *   z : [8][3200]    output planes, plane-major: plane q = [row][20 px][8 ch] (160 B per row). The
 *                    outer dimension is the plane (program_id 0 and the plane pair), as in cv2.
 *                    Core (pm, pn) stores block {1, 160} at {2 pm + p, 160 (5 pn + y)} per plane p and
 *                    row y. #pragma output_tile_major: the DDR order is tile-major, the test de-tiles.
 *
 * Per core: the 7 padded rows are copied into a 3-row ring win[] (row stride 1600 B: 64-byte
 * aligned, and 64 B of slack for the px 20..23 overhang reads). Output row y (0..4) uses ring
 * rows y, y + 1, y + 2. Per plane, per 8-pixel tile (3 tiles = 24 px, px 20..23 are not stored),
 * one mmul<8,8,8> accumulator takes 9 x 8 = 72 steps with the bias as the start value.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "c3_params.h" // c3_B[64], c3_M[64], c3_lut[256]: layer constants
// AIEHLC_KERNEL_PROLOGUE_END

#define C3_S 22
#define C3_S1 8
#define C3_CB 8          /* input channel blocks of 8 */
#define C3_PITCH 24      /* padded px per row of one block */
#define C3_NR 22         /* padded rows of the tensor */
#define C3_ROWB 1536     /* one padded row: 8 blocks x 24 px x 8 ch */
#define C3_WIN 1600      /* ring row stride: 64-byte multiple, slack for the overhang reads */
#define C3_NBAND 7       /* padded rows per core: 5 pn .. 5 pn + 6 */
#define C3_NO 5          /* output rows per core */
#define C3_PLANE 4608    /* packed weights of one output plane: 9 taps x 8 blocks x 64 B */
#define C3_WBLK 2304     /* one weight block: one half of a plane (4 input channel blocks), 9 x 4 x 64 B */
#define C3_OPX 160       /* one output plane row: 20 px x 8 ch */
#ifndef C3G_PROBE
#define C3G_PROBE 0 /* 1: compute-off probe (FAILS golden by design) */
#endif
#define C3_ROWP 192      /* one plane row of the requantized accumulators: 24 px x 8 ch */
#define OPTS_X {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X}
#define OPTS_W {.depth = 2, .stage = aie::stage::memtile_ring, .ring = RING_W}

__global__ void layer_c3(aie::port<input_window_int8 *, aie::shape<C3_NR, C3_ROWB>> x,
                         aie::port<input_window_int8 *, aie::shape<16, C3_WBLK>> w,
                         aie::port<output_window_int8 *, aie::shape<8, 3200>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    /* the core's two planes, each as two half blocks of 2304 B (a planned port holds 8192 B in all, so
       four 4608 B blocks do not fit): every block is copied into the plane's local aligned buffer
       wl[p] at the full [tap][cb][k][n] position, then released */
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
    /* all 7 padded rows of the band (the output blocks are visited plane-major, so the rows stay) */
    alignas(64) int8_t band[C3_NBAND][C3_WIN];
    for (int r = 0; r < C3_NBAND; r++)
        for (int hf = 0; hf < 2; hf++) { /* the row as two half blocks of 4 channel blocks (as cv2) */
            const int8_t *xr = aie::load_buffer(x, {5 * pn + r, C3_ROWB / 2 * hf}, {1, C3_ROWB / 2}, OPTS_X);
            for (int k = 0; k < C3_ROWB / 2; k += 32) /* 32-byte pieces (DMA windows are 32-byte aligned) */
                aie::store_v(band[r] + C3_ROWB / 2 * hf + k, aie::load_v<32>(xr + k));
            aie::release(x);
        }
    alignas(64) int8_t pb[2][C3_OPX * 5]; /* one plane's 5 output rows: one block per plane */
    alignas(64) int8_t sc[2][C3_ROWP];    /* one plane row each: 24 px x 8 ch (192 B), the planes back to back */
    aie::accum<acc32, 64> binit[2];       /* the bias starts each plane's accumulator */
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
        const int8_t *rp[3] = {band[y], band[y + 1], band[y + 2]};
        for (int t = 0; t < 3; t++) { /* pixels 8 t .. 8 t + 7 */
#if C3G_PROBE == 0
            aie::mmul<8, 8, 8, int8_t, int8_t> m0(binit[0]);
            aie::mmul<8, 8, 8, int8_t, int8_t> m1(binit[1]);
            for (int dy = 0; dy < 3; dy++)
                for (int dx = 0; dx < 3; dx++)
                    for (int cb = 0; cb < C3_CB; cb++) {
                        const aie::vector<int8_t, 64> a = aie::load_unaligned_v<64>(
                            rp[dy] + cb * C3_PITCH * 8 + t * 64 + dx * 8, 8);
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
#else /* compute-off probe: the tile's loads and row stores stay, the MAC and requantize do not */
            for (int h = 0; h < 2; h++) { /* same stores as the real path, from the weight window */
                aie::store_v(sc[0] + t * 64 + h * 32, aie::load_v<32>(wl[0] + (t * 64 + h * 32)));
                aie::store_v(sc[1] + t * 64 + h * 32, aie::load_v<32>(wl[1] + (t * 64 + h * 32)));
            }
#endif
        }
        aiehlc_lut8_apply(L, &sc[0][0], 2 * C3_ROWP / 32); /* both planes' rows in one call: 12 x 32 B */
        for (int p = 0; p < 2; p++) {
            /* pixels 0 .. 19 of the plane row; px 20 .. 23 are dropped */
            for (int i = 0; i < C3_OPX; i += 32)
                aie::store_v(pb[p] + y * C3_OPX + i, aie::load_v<32>(sc[p] + i));
        }
    }
    for (int p = 0; p < 2; p++) {
        /* plane 2 pm + p of this core: its 5 rows, one block of 800 B at {2 pm + p, 800 pn} */
        int8_t *o = aie::store_buffer(z, {2 * pm + p, C3_OPX * 5 * pn}, {1, C3_OPX * 5});
        for (int i = 0; i < C3_OPX * 5; i += 32)
            aie::store_v(o + i, aie::load_v<32>(pb[p] + i));
        aie::commit(z);
    }
}
