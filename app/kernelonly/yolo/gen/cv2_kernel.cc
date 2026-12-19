/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Kernel of YOLO engine layer 59 (model.13.m.0.cv1), fast dataflow: 1x1 convolution
 * 256 -> 128 channels on 40 x 40 pixels, two-stage requantize, SiLU table lookup.
 * Same arithmetic as cv1_kernel.cc (conv1core/NOTES.md), new data movement.
 *
 * Mesh 4 x 4: pm = aie::program_id(0) selects the output channel group (output planes
 * 4 pm .. 4 pm + 3, 32 channels); pn = aie::program_id(1) selects the row band (interior
 * rows 1 + 10 pn .. 10 + 10 pn). The input row R is read by the four cores of a mesh
 * column (same pn), so it is broadcast along the column: the input is read once in total.
 *
 * Tensors (int8):
 *   x : [42 rows][32 planes * 384 B] input, row R = the 32 planes of image row R (row-major
 *                                 over (row, plane): the DMA may only stream the outer tensor
 *                                 dimension in the outer loop, so the planes are not outermost).
 *                                 Plane cb = input channels 8 cb .. 8 cb + 7
 *   w : [4 groups][8192 B]        per output group pm: packed weights (one core window)
 *   B, M, SiLU table: cv2_params.h (cv2_p[4][512], written by cv1_gen_data.py --cv2): kernel constants,
 *                                 not a port: a core takes at most two planned operands (x and w), and the
 *                                 8192 B weight window leaves no room for them.
 *   z : [16 planes][40 * 384 B]   the 40 interior rows of the P8 output (tensor row t = image row
 *                                 t + 1); the border rows are not part of this tensor. With
 *                                 #pragma output_tile_major the DDR order is tile-major: tile (pm, row)
 *                                 = 4 planes x 384 B at (pm * 40 + row) * 1536 (the host de-tiles).
 *
 * Per core: 11 input rows 10 pn .. 10 pn + 10, the first one only loaded (see the DMA note below).
 * Per row R one input block {32, 384} at {0, R * 384} (12,288 B = all
 * 256 channels of one row). For each of the 4 planes j and 5 pixel tiles t, one register
 * accumulator takes 32 mmul<8,8,8> steps (cb = 0 .. 31), then the two halves are requantized
 * (stage 1 S1 = 7, stage 2 S - S1 = 15, saturating), staged in lrow[j], looked up in the
 * SiLU table, and the row's 4 output planes are stored as one block {4, 384}.
 *
 * Packed weights (host, cv2_gen_data): wpack[j][cb][k][n] = W[(4 pm + j) 8 + n][cb 8 + k],
 * 64 B per (j, cb) = one 8 x 8 mmul B operand, 64-byte aligned.
 * Offsets in cv2_p group pm: 0 B (int32 x 32), 128 M (int16 x 32), 192 SiLU table (256 B).
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "cv2_params.h" // cv2_p[4][512]: B, M, SiLU table per output group (layer constants)
// AIEHLC_KERNEL_PROLOGUE_END

#define CV2_S 22
#define CV2_S1 7
#define CV2_CB 32
#define CV2_NR 42
#define CV2_PX 384
#define CV2_NROW 10
#define CV2_NLOAD 11
#define CV2_NO 40 /* output rows: the interior only (rows 1 .. 40 -> tensor rows 0 .. 39) */
#define CV2_HALF 16
#define CV2_WBLK 8192 /* packed weights of one output group */
#define CV2_PBLK 512  /* per group: B (128 B), M (64 B), SiLU table (256 B), pad (cv2_params.h) */
#define CV2_ZP (-115)
#define OPTS_X {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 1}
#define OPTS_W {.resident = true, .stage = aie::stage::memtile_ring, .ring = 1}

__global__ void layer_cv2(aie::port<input_window_int8 *, aie::shape<CV2_NR, CV2_CB * CV2_PX>> x,
                          aie::port<input_window_int8 *, aie::shape<4, CV2_WBLK>> w,
                          aie::port<output_window_int8 *, aie::shape<16, CV2_NO * CV2_PX>> z) {
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> CV2_MM;
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    const int8_t *wp = aie::load_buffer(w, {pm, 0}, {1, CV2_WBLK}, OPTS_W);
    const int8_t *pp = cv2_p + pm * CV2_PBLK;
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
    const aie::vector<int8_t, 32> zp = aie::broadcast<int8_t, 32>(CV2_ZP);
    alignas(64) int32_t acc[4][5][64]; /* partial sums of the first channel half, per plane and tile */
    alignas(64) int8_t lrow[4][CV2_PX]; /* per plane: the row's p values, pixels 1 .. 40 at bytes 0 .. 319 */
    for (int r = 0; r < CV2_NLOAD; r++) {
        /* input rows 10 pn .. 10 pn + 10 (the DMA must start at the origin: core column 0 starts at row 0).
           Row 10 pn is loaded and not used (r = 0); the core computes output rows 10 pn + 1 .. 10 pn + 10. */
        const int R = CV2_NROW * pn + r;
        for (int h = 0; h < 2; h++) { /* channel half: planes 16 h .. 16 h + 15 */
            const int8_t *xr = aie::load_buffer(x, {R, CV2_HALF * h * CV2_PX}, {1, CV2_HALF * CV2_PX}, OPTS_X);
            if (r >= 1)
                for (int j = 0; j < 4; j++) {
                    const aie::vector<int32_t, 32> bv = aie::load_v<32>(bpat[j]);
                    const aie::vector<int16_t, 32> mv = aie::load_v<32>(mpat[j]);
                    for (int t = 0; t < 5; t++) { /* pixels 8 t + 1 .. 8 t + 8 of the row */
                        aie::accum<acc32, 64> a64;
                        if (h == 0) {
                            aie::accum<acc32, 32> hb;
                            hb.from_vector(bv, 0);
                            a64.insert(0, hb);
                            a64.insert(1, hb);
                        } else {
                            aie::accum<acc32, 32> h0, h1;
                            h0.from_vector(aie::load_v<32>(&acc[j][t][0]), 0);
                            h1.from_vector(aie::load_v<32>(&acc[j][t][32]), 0);
                            a64.insert(0, h0);
                            a64.insert(1, h1);
                        }
                        CV2_MM m(a64);
                        for (int cb = 0; cb < CV2_HALF; cb++)
                            m.mac(aie::load_unaligned_v<64>(xr + cb * CV2_PX + 8 + 64 * t, 8),
                                  aie::load_unaligned_v<64>(wp + (j * CV2_CB + CV2_HALF * h + cb) * 64, 32));
                        const aie::accum<acc32, 64> rr = m.to_accum();
                        if (h == 0) {
                            aie::store_v(&acc[j][t][0], rr.extract<32>(0).to_vector<int32_t>(0));
                            aie::store_v(&acc[j][t][32], rr.extract<32>(1).to_vector<int32_t>(0));
                        } else
                            for (int hh = 0; hh < 2; hh++) {
                                const aie::vector<int16_t, 32> t1 = rr.extract<32>(hh).to_vector<int16_t>(CV2_S1);
                                const aie::accum<acc32, 32> pr = aie::mul(t1, mv);
                                aie::store_v(lrow[j] + 64 * t + 32 * hh, pr.to_vector<int8_t>(CV2_S - CV2_S1));
                            }
                    }
                    if (h == 1)
                        aiehlc_lut8_apply(L, lrow[j], 12); /* 384 B = 12 pieces of 32 (n32 multiple of 4) */
                }
            aie::release(x);
        }
        if (r >= 1) {
            int8_t *o = aie::store_buffer(z, {4 * pm, (R - 1) * CV2_PX}, {4, CV2_PX}); /* planes 4 pm .. 4 pm + 3 */
            for (int j = 0; j < 4; j++) {
                int8_t *op = o + j * CV2_PX;
                for (int k = 0; k < CV2_PX / 32; k++)
                    aie::store_v(op + 32 * k, zp); /* border px 0 and 41 .. 47 hold the zero point */
                for (int k = 0; k < 10; k++) /* pixels 1 .. 40 sit at bytes 8 .. 327 */
                    aie::store_unaligned_v(op + 8 + 32 * k, aie::load_v<32>(lrow[j] + 32 * k), 8);
            }
            aie::commit(z);
        }
    }
    aie::release(w);
}
