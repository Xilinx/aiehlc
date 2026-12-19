/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * YOLO engine layer 53 (model.10.m.0.attn.proj: 1x1 conv 256 -> 256 on 20 x 20 px, no activation, with a fused
 * residual add) on the engine's own P8 batch buffers, in place (#pragma aie_layout). The compute form of
 * add2_kernel.cc (same ports, same arithmetic, same dataflow: the addend RIDES the activation stream -- a per-core
 * {.stage} port next to a column-broadcast one, doc/design/dmaphop_dataflow_plan.md "Riders"), with
 *   - x loaded a whole row at a time (32 planes x 160 B): the K loop runs all 32 input planes, no partial sums;
 *   - the MAC loop + requantize + add in ONE noinline function per (group of 4 output planes, px tile)
 *     (skill macloopnoinline: inlined, the accumulators are copied through registers every K step).
 * Arithmetic (eng/kernel.cc:650-680 post_block):
 *   a = acc + B[o]   t1 = sat16(rsr(a, S1))   v = sat8(rsr(t1 M[o], S - S1))   out = sat8(rsr(v Av + addend Aa + C, SH))
 * Core (pm, pn): output planes 8 pm .. 8 pm + 7 (resident weights 2 x 8192 B), rows 5 pn .. 5 pn + 4. 20 px =
 * 2.5 tiles of 8 px at bytes 0, 64, 96 of a plane row; the third tile stores px 16-19 only.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "add_params.h" // add_B[256], add_M[256] (int32 / int16 per output channel), ADD_* constants
#define ADD_IPX 160 /* one plane row of the interior: 20 px x 8 ch */
#define ADD_CB 32   /* input and output plane count (8 channels each) */
#if defined(__chess__) || defined(AIE_API_X86EMU_H) /* not in the host front end's parse */
/* 4 output planes (weights wg: [plane j][input plane k][64]) x one px tile at byte `off` of a plane row: the K loop
   over the 32 input planes of the row xs, then requantize + add (addend ar, the 4 planes' rows) into orow. bp / mp:
   the 4 planes' bias / multiplier lane patterns [4][32]. last: the third tile (px 16..19 only, lanes 32..63). */
__attribute__((noinline)) static void add_grp(const int8_t *xs, const int8_t *wg, const int32_t *bp, const int16_t *mp,
                                              const int8_t *ar, int8_t *orow, int off, int last) {
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM;
    aie::accum<acc32, 64> s[4];
    for (int j = 0; j < 4; j++)
        chess_unroll_loop() {
            aie::accum<acc32, 32> hb;
            hb.from_vector(aie::load_v<32>(bp + 32 * j), 0);
            s[j].insert(0, hb);
            s[j].insert(1, hb);
        }
    MM m0(s[0]), m1(s[1]), m2(s[2]), m3(s[3]);
    const int8_t *xp = xs + off;
    for (int k = 0; k < ADD_CB; k++)
        chess_prepare_for_pipelining chess_loop_range(ADD_CB, ) {
            /* x: two aligned 32-byte loads (a plane row is 160 B: 32-byte, not 64-byte aligned) */
            const aie::vector<int8_t, 64> a =
                aie::concat(aie::load_v<32>(xp + k * ADD_IPX), aie::load_v<32>(xp + k * ADD_IPX + 32));
            m0.mac(a, aie::load_v<64>(wg + (0 * ADD_CB + k) * 64));
            m1.mac(a, aie::load_v<64>(wg + (1 * ADD_CB + k) * 64));
            m2.mac(a, aie::load_v<64>(wg + (2 * ADD_CB + k) * 64));
            m3.mac(a, aie::load_v<64>(wg + (3 * ADD_CB + k) * 64));
        }
    const aie::accum<acc32, 64> rr[4] = {m0.to_accum(), m1.to_accum(), m2.to_accum(), m3.to_accum()};
    const aie::vector<int16_t, 64> av = aie::broadcast<int16_t, 64>((int16_t)ADD_AV);
    const aie::vector<int16_t, 64> aa = aie::broadcast<int16_t, 64>((int16_t)ADD_AA);
    const aie::vector<int32_t, 64> cv = aie::broadcast<int32_t, 64>(ADD_C);
    for (int j = 0; j < 4; j++)
        chess_unroll_loop() {
            const aie::vector<int16_t, 32> mh = aie::load_v<32>(mp + 32 * j);
            const aie::vector<int16_t, 64> t1 = rr[j].to_vector<int16_t>(ADD_S1);
            const aie::accum<acc32, 64> pr = aie::mul(t1, aie::concat(mh, mh));
            const aie::vector<int8_t, 64> v8 = pr.to_vector<int8_t>(ADD_S - ADD_S1);
            const aie::vector<int8_t, 64> a8 =
                aie::concat(aie::load_v<32>(ar + j * ADD_IPX + off), aie::load_v<32>(ar + j * ADD_IPX + off + 32));
            aie::accum<acc32, 64> ra;
            ra.from_vector(cv, 0);
            ra = aie::mac(ra, v8, av);
            ra = aie::mac(ra, a8, aa);
            const aie::vector<int8_t, 64> y8 = ra.to_vector<int8_t>(ADD_SH);
            int8_t *o = orow + j * ADD_IPX;
            if (!last) { /* two 32-byte stores: the window is only 32-byte aligned */
                aie::store_v(o + off, y8.extract<32>(0));
                aie::store_v(o + off + 32, y8.extract<32>(1));
            } else
                aie::store_v(o + 128, y8.extract<32>(1));
        }
}
#endif
// AIEHLC_KERNEL_PROLOGUE_END

// element address = 200 (row 1, px 1) + row * 192 + plane * 4224 + byte
#pragma aie_layout(x, 200, 20:192, 32:4224, 160:1)
#pragma aie_layout(res, 200, 20:192, 32:4224, 160:1)
#pragma aie_layout(z, 200, 20:192, 32:4224, 160:1)

#define ADD_NR 20   /* rows of the layer */
#define ADD_NROW 5  /* rows per core */
#define ADD_PPC 8   /* output planes per core */
#define ADD_ORB (ADD_PPC * ADD_IPX) /* one output row of a core: 8 planes x 160 B */
#define ADD_ROW (ADD_CB * ADD_IPX)  /* one input row: 32 planes x 160 B */
#define ADD_WBLK 8192 /* packed weights of one group of four output planes */
#define ADD_OPTS_X {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring}
#define ADD_OPTS_R {.depth = 2, .stage = aie::stage::memtile_ring}
#define ADD_OPTS_W {.depth = 1, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64}
#ifndef ADD_NOCOMP /* probe: -DADD_NOCOMP=1 skips the compute (the streams alone; output wrong) */
#define ADD_NOCOMP 0
#endif

__global__ void layer_add(aie::port<input_window_int8 *, aie::shape<ADD_NR, ADD_CB * ADD_IPX>> x,
                          aie::port<input_window_int8 *, aie::shape<4, 2 * ADD_WBLK>> w,
                          aie::port<input_window_int8 *, aie::shape<ADD_NR, ADD_CB * ADD_IPX>> res,
                          aie::port<output_window_int8 *, aie::shape<ADD_NR, ADD_CB * ADD_IPX>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    const int8_t *wp = aie::load_buffer(w, {pm, 0}, {1, 2 * ADD_WBLK}, ADD_OPTS_W);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    /* per output plane of this core (local j = 0..7, global plane 8 pm + j): bias and multiplier per lane */
    alignas(64) int32_t bpat[ADD_PPC][32];
    alignas(64) int16_t mpat[ADD_PPC][32];
    /* lane i of a 32-lane half is (pixel i / 8, channel i % 8): the plane's 8 values 4 times (vector concat, not a
       scalar fill: skill alignedwindowload) */
    for (int j = 0; j < ADD_PPC; j++) {
        const aie::vector<int32_t, 8> b8 = aie::load_unaligned_v<8>(add_B + 64 * pm + 8 * j);
        const aie::vector<int16_t, 8> m8 = aie::load_unaligned_v<8>(add_M + 64 * pm + 8 * j);
        aie::store_v(&bpat[j][0], aie::concat(b8, b8, b8, b8));
        aie::store_v(&mpat[j][0], aie::concat(m8, m8, m8, m8));
    }
    /* the core's whole output of this image: rows 5 pn .. 5 pn + 4 of planes 8 pm .. 8 pm + 7 */
    int8_t *o = aie::store_buffer(z, {ADD_NROW * pn, ADD_PPC * pm * ADD_IPX}, {ADD_NROW, ADD_ORB},
                                  {.depth = 2, .align = 64});
    for (int r = 0; r < ADD_NROW; r++) {
        const int R = ADD_NROW * pn + r;
        const int8_t *ar = aie::load_buffer(res, {R, ADD_PPC * pm * ADD_IPX}, {1, ADD_ORB}, ADD_OPTS_R);
        const int8_t *xr = aie::load_buffer(x, {R, 0}, {1, ADD_ROW}, ADD_OPTS_X);
        int8_t *orow = o + r * ADD_ORB;
        for (int g = 0; g < (ADD_NOCOMP ? 0 : 2); g++) /* output groups of four planes: local planes 4 g .. 4 g + 3 */
            for (int t = 0; t < 3; t++) /* px tiles at bytes 0, 64, 96 of the plane row */
                add_grp(xr, wp + g * ADD_WBLK, &bpat[4 * g][0], &mpat[4 * g][0], ar + 4 * g * ADD_IPX,
                        orow + 4 * g * ADD_IPX, t == 0 ? 0 : t == 1 ? 64 : 96, t == 2);
        aie::release(x);
        aie::release(res);
    }
    aie::commit(z);
    aie::release(w);
}
