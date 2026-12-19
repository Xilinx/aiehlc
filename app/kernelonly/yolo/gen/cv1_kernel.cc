/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Kernel of the YOLO engine layer 59 (model.13.m.0.cv1): 1x1 convolution 256 -> 128
 * channels on 40 x 40 pixels, two-stage requantize, SiLU table lookup, written as a
 * kernel-only kernel in the engine's P8 tensor layout. The arithmetic is the one
 * checked bit-exact in conv1core/NOTES.md (ye_conv1_rows), with the kernel's own
 * loads and stores.
 *
 * Tensors (int8, P8 layout = [plane][42 rows][48 px][8 ch], border = zero point):
 *   x  : [32 planes][42 * 384 B]  input planes; every core reads all of them
 *   w  : [16][WBLK B]             per output plane q: packed weights, B, M and the SiLU table
 *   zt : [16 * 21][384 B]         output rows 0 .. 20 of every plane  (layer_cv1_top)
 *   zb : [16 * 21][384 B]         output rows 21 .. 41 of every plane (layer_cv1_bot)
 *   core q = program_id(0) * 4 + program_id(1) computes plane q, 8 output channels.
 *
 * Why two launches. The DMA walks the input plane-major (plane outer, row inner), so a core
 * visits each plane's 42 rows once per launch, in the loop order cb (outer), row (inner).
 * The int32 accumulators of the rows a launch computes must stay in core memory for the
 * whole launch: 20 interior rows x 5 tiles x 64 lanes x 4 B = 25600 B, which is what the
 * core's 32 KB port region leaves room for (40 rows = 51200 B do not fit: "could not find
 * free space ... DMb"). Each launch therefore streams the whole input and keeps 20 rows.
 *
 * Per launch: accumulators start at the bias; for each plane cb and row R of the launch's
 * half, the row's five 8-pixel tiles take one mmul<8,8,8> each; then the rows are
 * requantized (stage 1 S1 = 7, stage 2 S - S1 = 15, saturating) and looked up in the
 * SiLU table, and stored as one row block each. Border rows and pixels hold the output
 * zero point (-115).
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
// AIEHLC_KERNEL_PROLOGUE_END

#define CV1_S 22
#define CV1_S1 7
#define CV1_CB 32        // input planes (256 channels / 8)
#define CV1_NR 42        // rows per plane, with the border
#define CV1_PX 384       // bytes per row (48 px x 8 ch)
#define CV1_NO 21        // output rows per launch (one half plane, border row included)
#define CV1_NA 20        // interior rows accumulated per launch
#define CV1_WBLK 2368    // bytes per core in w: wpack 2048, B 32, M 16, pad 32, SiLU table 256
#define CV1_ZP (-115)    // output zero point (border)
#define OPTS_X {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 2}
#define OPTS_W {.depth = 1, .stage = aie::stage::memtile_ring, .ring = 1}

// The two launches have the same body; they differ in the output rows (R0 = 0 or 21, first interior
// row A0 = 1 or 21) and in the output tensor.

// output rows 0 .. 20 (border row 0 and rows 1 .. 20 computed)
__global__ void layer_cv1_top(aie::port<input_window_int8 *, aie::shape<CV1_CB, CV1_NR * CV1_PX>> x,
                              aie::port<input_window_int8 *, aie::shape<16, CV1_WBLK>> w,
                              aie::port<output_window_int8 *, aie::shape<16 * CV1_NO, CV1_PX>> z) {
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> CV1_MM;
    const int q = aie::program_id(0) * 4 + aie::program_id(1);
    const int8_t *wp = aie::load_buffer(w, {q, 0}, {1, CV1_WBLK}, OPTS_W);
    const int32_t *Bv = (const int32_t *)(wp + 2048);
    const int16_t *Mv = (const int16_t *)(wp + 2080);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    aiehlc_lut8 L;
    aiehlc_lut8_set(L, wp + 2112);
    alignas(64) int32_t bpat[32];
    alignas(64) int16_t mpat[32];
    for (int i = 0; i < 32; i++) { /* lane i of a 32-lane half is (pixel i / 8, channel i % 8) */
        bpat[i] = Bv[i & 7];
        mpat[i] = Mv[i & 7];
    }
    const aie::vector<int16_t, 32> mv = aie::load_v<32>(mpat);
    const aie::vector<int32_t, 32> bv = aie::load_v<32>(bpat);
    const aie::vector<int8_t, 32> zp = aie::broadcast<int8_t, 32>(CV1_ZP);
    alignas(64) static int32_t acc[CV1_NA][5][64]; /* 25600 B: the launch's rows x 5 tiles x 64 lanes */
    alignas(64) int8_t scratch[384];                /* one row's p values (10 pieces used, 12 = n32 multiple of 4) */
    for (int l = 0; l < CV1_NA; l++)
        for (int t = 0; t < 5; t++) {
            aie::store_v(&acc[l][t][0], bv);
            aie::store_v(&acc[l][t][32], bv);
        }
    for (int cb = 0; cb < CV1_CB; cb++) {
        const aie::vector<int8_t, 64> b = aie::load_unaligned_v<64>(wp + cb * 64, 32);
        for (int R = 0; R < CV1_NR; R++) { /* every row of the plane: the stream starts at the origin */
            const int8_t *xr = aie::load_buffer(x, {cb, R * CV1_PX}, {1, CV1_PX}, OPTS_X);
            if (R >= 1 && R < 1 + CV1_NA) {
                const int a = R - 1;
                for (int t = 0; t < 5; t++) {
                    aie::accum<acc32, 32> h0, h1;
                    h0.from_vector(aie::load_v<32>(&acc[a][t][0]), 0);
                    h1.from_vector(aie::load_v<32>(&acc[a][t][32]), 0);
                    aie::accum<acc32, 64> a64;
                    a64.insert(0, h0);
                    a64.insert(1, h1);
                    CV1_MM m(a64);
                    m.mac(aie::load_unaligned_v<64>(xr + 8 + 64 * t, 8), b);
                    const aie::accum<acc32, 64> r = m.to_accum();
                    aie::store_v(&acc[a][t][0], r.extract<32>(0).to_vector<int32_t>(0));
                    aie::store_v(&acc[a][t][32], r.extract<32>(1).to_vector<int32_t>(0));
                }
            }
            aie::release(x);
        }
    }
    for (int l = 0; l < CV1_NO; l++) { /* output row 0 + l of plane q: one row block */
        const int R = 0 + l;
        int8_t *o = aie::store_buffer(z, {q * CV1_NO + l, 0}, {1, CV1_PX});
        for (int k = 0; k < CV1_PX / 32; k++)
            aie::store_v(o + 32 * k, zp);
        if (R >= 1 && R < 1 + CV1_NA) {
            const int a = R - 1;
            for (int t = 0; t < 5; t++)
                for (int hh = 0; hh < 2; hh++) {
                    aie::accum<acc32, 32> h;
                    h.from_vector(aie::load_v<32>(&acc[a][t][32 * hh]), 0);
                    const aie::vector<int16_t, 32> t1 = h.to_vector<int16_t>(CV1_S1);
                    const aie::accum<acc32, 32> pr = aie::mul(t1, mv);
                    aie::store_v(scratch + 64 * t + 32 * hh, pr.to_vector<int8_t>(CV1_S - CV1_S1));
                }
            aiehlc_lut8_apply(L, scratch, 12);
            for (int k = 0; k < 10; k++) /* pixels 0 .. 39 of the row sit at bytes 8 .. 327 */
                aie::store_unaligned_v(o + 8 + 32 * k, aie::load_v<32>(scratch + 32 * k), 8);
        }
        aie::commit(z);
    }
    aie::release(w);
}

// output rows 21 .. 41 (rows 21 .. 40 computed, row 41 border)
__global__ void layer_cv1_bot(aie::port<input_window_int8 *, aie::shape<CV1_CB, CV1_NR * CV1_PX>> x,
                              aie::port<input_window_int8 *, aie::shape<16, CV1_WBLK>> w,
                              aie::port<output_window_int8 *, aie::shape<16 * CV1_NO, CV1_PX>> z) {
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> CV1_MM;
    const int q = aie::program_id(0) * 4 + aie::program_id(1);
    const int8_t *wp = aie::load_buffer(w, {q, 0}, {1, CV1_WBLK}, OPTS_W);
    const int32_t *Bv = (const int32_t *)(wp + 2048);
    const int16_t *Mv = (const int16_t *)(wp + 2080);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    aiehlc_lut8 L;
    aiehlc_lut8_set(L, wp + 2112);
    alignas(64) int32_t bpat[32];
    alignas(64) int16_t mpat[32];
    for (int i = 0; i < 32; i++) { /* lane i of a 32-lane half is (pixel i / 8, channel i % 8) */
        bpat[i] = Bv[i & 7];
        mpat[i] = Mv[i & 7];
    }
    const aie::vector<int16_t, 32> mv = aie::load_v<32>(mpat);
    const aie::vector<int32_t, 32> bv = aie::load_v<32>(bpat);
    const aie::vector<int8_t, 32> zp = aie::broadcast<int8_t, 32>(CV1_ZP);
    alignas(64) static int32_t acc[CV1_NA][5][64]; /* 25600 B: the launch's rows x 5 tiles x 64 lanes */
    alignas(64) int8_t scratch[384];                /* one row's p values (10 pieces used, 12 = n32 multiple of 4) */
    for (int l = 0; l < CV1_NA; l++)
        for (int t = 0; t < 5; t++) {
            aie::store_v(&acc[l][t][0], bv);
            aie::store_v(&acc[l][t][32], bv);
        }
    for (int cb = 0; cb < CV1_CB; cb++) {
        const aie::vector<int8_t, 64> b = aie::load_unaligned_v<64>(wp + cb * 64, 32);
        for (int R = 0; R < CV1_NR; R++) { /* every row of the plane: the stream starts at the origin */
            const int8_t *xr = aie::load_buffer(x, {cb, R * CV1_PX}, {1, CV1_PX}, OPTS_X);
            if (R >= 21 && R < 21 + CV1_NA) {
                const int a = R - 21;
                for (int t = 0; t < 5; t++) {
                    aie::accum<acc32, 32> h0, h1;
                    h0.from_vector(aie::load_v<32>(&acc[a][t][0]), 0);
                    h1.from_vector(aie::load_v<32>(&acc[a][t][32]), 0);
                    aie::accum<acc32, 64> a64;
                    a64.insert(0, h0);
                    a64.insert(1, h1);
                    CV1_MM m(a64);
                    m.mac(aie::load_unaligned_v<64>(xr + 8 + 64 * t, 8), b);
                    const aie::accum<acc32, 64> r = m.to_accum();
                    aie::store_v(&acc[a][t][0], r.extract<32>(0).to_vector<int32_t>(0));
                    aie::store_v(&acc[a][t][32], r.extract<32>(1).to_vector<int32_t>(0));
                }
            }
            aie::release(x);
        }
    }
    for (int l = 0; l < CV1_NO; l++) { /* output row 21 + l of plane q: one row block */
        const int R = 21 + l;
        int8_t *o = aie::store_buffer(z, {q * CV1_NO + l, 0}, {1, CV1_PX});
        for (int k = 0; k < CV1_PX / 32; k++)
            aie::store_v(o + 32 * k, zp);
        if (R >= 21 && R < 21 + CV1_NA) {
            const int a = R - 21;
            for (int t = 0; t < 5; t++)
                for (int hh = 0; hh < 2; hh++) {
                    aie::accum<acc32, 32> h;
                    h.from_vector(aie::load_v<32>(&acc[a][t][32 * hh]), 0);
                    const aie::vector<int16_t, 32> t1 = h.to_vector<int16_t>(CV1_S1);
                    const aie::accum<acc32, 32> pr = aie::mul(t1, mv);
                    aie::store_v(scratch + 64 * t + 32 * hh, pr.to_vector<int8_t>(CV1_S - CV1_S1));
                }
            aiehlc_lut8_apply(L, scratch, 12);
            for (int k = 0; k < 10; k++) /* pixels 0 .. 39 of the row sit at bytes 8 .. 327 */
                aie::store_unaligned_v(o + 8 + 32 * k, aie::load_v<32>(scratch + 32 * k), 8);
        }
        aie::commit(z);
    }
    aie::release(w);
}
