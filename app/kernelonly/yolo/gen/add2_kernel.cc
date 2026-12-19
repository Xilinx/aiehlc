/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * YOLO engine layer 53 (model.10.m.0.attn.proj: 1x1 conv 256 -> 256 on 20 x 20 px, no activation, with a fused
 * residual add) on the engine's own P8 batch buffers, in place (#pragma aie_layout). Three core inputs on two S2MM
 * channels: res ({.stage}, per core) RIDES x (column broadcast) -- doc/design/dmaphop_dataflow_plan.md "Riders";
 * w is a kept row-broadcast plan stream. add3_kernel.cc is the faster compute form. Derived from
 * p8_cv_r_kernel.cc (the in-place 1x1 conv, same DMA roles and requantize); the add is the last step of the
 * engine's post_block (eng/kernel.cc:650-680):
 *   a   = acc + B[o]                     t1 = sat16(rsr(a, S1))            v = sat8(rsr(t1 M[o], S - S1))
 *   out = sat8(rsr(v Av + addend Aa + C, SH))        rsr(t, s) = (t + 2^(s-1)) >> s
 * with S = 22, S1 = 7, SH = 15, Av = 26650, Aa = 20432, C = 1798499 (add_params.h, from layer053.npz).
 * P8 buffer of one image: [plane][22 rows][24 px][8 ch], zero-point borders, plane 4224 B, row 192 B.
 *   x   : buffer 40, logical [20 rows][32 planes x 160 B] (interior: 20 px x 8 ch per plane row)
 *   res : buffer 37 (the addend), same logical shape, read per core: planes 8 pm .. 8 pm + 7, rows 5 pn .. +4
 *   z   : buffer 41, same logical shape; planes 8 pm .. 8 pm + 7, rows 5 pn .. +4 (one block per core and image)
 * Core (pm, pn): output planes 8 pm .. 8 pm + 7 (two groups of four, resident weights 2 x 8192 B), rows
 * 5 pn .. 5 pn + 4. x is broadcast along the mesh column (every pm reads the same rows), as in p8_cv_r_kernel.cc.
 * 20 px = 2.5 tiles of 8 px: the tiles start at bytes 0, 64, 96 of a plane row (px 0-7, 8-15, 12-19); the third
 * tile stores only bytes 128..159 (px 16-19), so nothing outside the interior is written, and its input load
 * ends exactly at the window's end.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "add_params.h" // add_B[256], add_M[256] (int32 / int16 per output channel), ADD_* constants
// AIEHLC_KERNEL_PROLOGUE_END

// element address = 200 (row 1, px 1) + row * 192 + plane * 4224 + byte
#if !defined(ADD_NO_XLAYOUT)
#pragma aie_layout(x, 200, 20:192, 32:4224, 160:1)
#endif
#if !defined(ADD_NO_RLAYOUT)
#pragma aie_layout(res, 200, 20:192, 32:4224, 160:1)
#endif
#if !defined(ADD_NO_ZLAYOUT)
#pragma aie_layout(z, 200, 20:192, 32:4224, 160:1)
#endif

#define ADD_IPX 160   /* one plane row of the interior: 20 px x 8 ch */
#define ADD_NR 20     /* rows of the layer */
#define ADD_CB 32     /* input and output plane count (8 channels each) */
#define ADD_NROW 5    /* rows per core */
#define ADD_PPC 8     /* output planes per core */
#define ADD_ORB (ADD_PPC * ADD_IPX) /* one output row of a core: 8 planes x 160 B */
#define ADD_HALF 16
#define ADD_WBLK 8192 /* packed weights of one group of four output planes */
#define ADD_OPTS_X {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X}
#define ADD_OPTS_R {.depth = 2, .stage = aie::stage::memtile_ring}
#define ADD_OPTS_W {.depth = 1, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true}

#ifndef RING_X
#define RING_X 2 /* a column's stream is 5 rows x 2 halves = 10 chunks: the ring divides it */
#endif
#ifndef RING_W
#define RING_W 1
#endif

#define ADD_OFF(t) ((t) == 0 ? 0 : (t) == 1 ? 64 : 96) /* byte offsets of the three px tiles in a plane row */

__global__ void layer_add(aie::port<input_window_int8 *, aie::shape<ADD_NR, ADD_CB * ADD_IPX>> x,
                          aie::port<input_window_int8 *, aie::shape<4, 2 * ADD_WBLK>> w,
                          aie::port<input_window_int8 *, aie::shape<ADD_NR, ADD_CB * ADD_IPX>> res,
                          aie::port<output_window_int8 *, aie::shape<ADD_NR, ADD_CB * ADD_IPX>> z) {
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> ADD_MM;
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    const int8_t *wp = aie::load_buffer(w, {pm, 0}, {1, 2 * ADD_WBLK}, ADD_OPTS_W);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    /* per output plane of this core (local j = 0..7, global plane 8 pm + j): bias and multiplier per lane */
    alignas(64) int32_t bpat[ADD_PPC][32];
    alignas(64) int16_t mpat[ADD_PPC][32];
    for (int j = 0; j < ADD_PPC; j++)
        for (int i = 0; i < 32; i++) { /* lane i of a 32-lane half is (pixel i / 8, channel i % 8) */
            bpat[j][i] = add_B[64 * pm + 8 * j + (i & 7)];
            mpat[j][i] = add_M[64 * pm + 8 * j + (i & 7)];
        }
    aie::vector<int32_t, 32> bvj[ADD_PPC];
    aie::vector<int16_t, 64> mvj64[ADD_PPC];
    for (int j = 0; j < ADD_PPC; j++) {
        bvj[j] = aie::load_v<32>(bpat[j]);
        mvj64[j] = aie::concat(aie::load_v<32>(mpat[j]), aie::load_v<32>(mpat[j]));
    }
    const aie::vector<int16_t, 64> av64 = aie::broadcast<int16_t, 64>((int16_t)ADD_AV);
    const aie::vector<int16_t, 64> aa64 = aie::broadcast<int16_t, 64>((int16_t)ADD_AA);
    const aie::vector<int32_t, 64> cv64 = aie::broadcast<int32_t, 64>(ADD_C);
    alignas(64) int32_t acc[ADD_PPC][3][64]; /* partial sums of the first channel half, per plane and tile */
    /* the core's whole output of this image: rows 5 pn .. 5 pn + 4 of planes 8 pm .. 8 pm + 7 */
    int8_t *o = aie::store_buffer(z, {ADD_NROW * pn, ADD_PPC * pm * ADD_IPX}, {ADD_NROW, ADD_ORB},
                                  {.depth = 2, .align = 64});
    for (int r = 0; r < ADD_NROW; r++) {
        const int R = ADD_NROW * pn + r;
        const int8_t *ar = aie::load_buffer(res, {R, ADD_PPC * pm * ADD_IPX}, {1, ADD_ORB}, ADD_OPTS_R);
        int8_t *orow = o + r * ADD_ORB;
        for (int h = 0; h < 2; h++) { /* channel half: planes 16 h .. 16 h + 15 */
            const int8_t *xr = aie::load_buffer(x, {R, ADD_HALF * h * ADD_IPX}, {1, ADD_HALF * ADD_IPX}, ADD_OPTS_X);
#ifndef ADD_NOCOMP /* probe: -DADD_NOCOMP=1 skips the compute (the streams alone; output wrong) */
#define ADD_NOCOMP 0
#endif
            for (int g = 0; g < (ADD_NOCOMP ? 0 : 2); g++) { /* output groups of four planes: local planes 4 g .. 4 g + 3 */
                const int8_t *wg = wp + g * ADD_WBLK;
                for (int t = 0; t < 3; t++) { /* px tiles at bytes 0, 64, 96 of the plane row */
                    aie::accum<acc32, 64> s[4];
                    for (int j = 0; j < 4; j++) {
                        const int lp = 4 * g + j;
                        if (h == 0) {
                            aie::accum<acc32, 32> hb;
                            hb.from_vector(bvj[lp], 0);
                            s[j].insert(0, hb);
                            s[j].insert(1, hb);
                        } else
                            s[j].from_vector(aie::load_v<64>(&acc[lp][t][0]), 0);
                    }
                    ADD_MM m0(s[0]), m1(s[1]), m2(s[2]), m3(s[3]);
#pragma chess_prepare_for_pipelining
                    for (int cb = 0; cb < ADD_HALF; cb++) {
                        const aie::vector<int8_t, 64> a =
                            aie::load_unaligned_v<64>(xr + cb * ADD_IPX + ADD_OFF(t), 32);
                        m0.mac(a, aie::load_unaligned_v<64>(wg + (0 * ADD_CB + ADD_HALF * h + cb) * 64, 32));
                        m1.mac(a, aie::load_unaligned_v<64>(wg + (1 * ADD_CB + ADD_HALF * h + cb) * 64, 32));
                        m2.mac(a, aie::load_unaligned_v<64>(wg + (2 * ADD_CB + ADD_HALF * h + cb) * 64, 32));
                        m3.mac(a, aie::load_unaligned_v<64>(wg + (3 * ADD_CB + ADD_HALF * h + cb) * 64, 32));
                    }
                    const aie::accum<acc32, 64> rr[4] = {m0.to_accum(), m1.to_accum(), m2.to_accum(), m3.to_accum()};
                    for (int j = 0; j < 4; j++) {
                        const int lp = 4 * g + j;
                        if (h == 0) {
                            aie::store_v(&acc[lp][t][0], rr[j].to_vector<int32_t>(0));
                            continue;
                        }
                        /* requantize (no activation: v = sat8(...)), then the fused add, then saturate */
                        const aie::vector<int16_t, 64> t1 = rr[j].to_vector<int16_t>(ADD_S1);
                        const aie::accum<acc32, 64> pr = aie::mul(t1, mvj64[lp]);
                        const aie::vector<int8_t, 64> v8 = pr.to_vector<int8_t>(ADD_S - ADD_S1);
                        const aie::vector<int8_t, 64> a8 =
                            aie::load_unaligned_v<64>(ar + lp * ADD_IPX + ADD_OFF(t), 32);
                        aie::accum<acc32, 64> ra;
                        ra.from_vector(cv64, 0);
                        ra = aie::mac(ra, v8, av64);
                        ra = aie::mac(ra, a8, aa64);
                        const aie::vector<int8_t, 64> y8 = ra.to_vector<int8_t>(ADD_SH);
                        if (t < 2)
                            { /* two 32-byte stores: the window is only 32-byte aligned */
                                aie::store_v(orow + lp * ADD_IPX + ADD_OFF(t), y8.extract<32>(0));
                                aie::store_v(orow + lp * ADD_IPX + ADD_OFF(t) + 32, y8.extract<32>(1));
                            }
                        else /* px 16..19 only: lanes 32..63 of the tile */
                            aie::store_v(orow + lp * ADD_IPX + 128, y8.extract<32>(1));
                    }
                }
            }
            aie::release(x);
        }
        aie::release(res);
    }
    aie::commit(z);
    aie::release(w);
}
