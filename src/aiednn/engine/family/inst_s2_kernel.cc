/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * inst_s2: instance form of the in-place 3x3 stride-2 kernel (s2ip_kernel.cc). This file is written for the layer-1
 * shape (model.1, 3x3 stride-2 conv, pad 1, 64 -> 128 ch, 320 x 320 -> 160 x 160,
 * requantize S = 23 / S1 = 7, SiLU table) read and written IN PLACE on the engine's P8 batch buffers.
 *   x: engine buffer 1, one image = [8 planes][322 padded rows][328 px][8 ch] (zero-point -127 border).
 *      Logical [322 rows x 8 planes][2624 B]: row R, plane cb, byte b at 2624 R + 844928 cb + b.
 *      One block = one padded row of all 8 planes, px 80 pm .. 80 pm + 80 (8 x 648 B). Rows are loaded in
 *      order, each once (the walk is (row, cb, px): 3 dims).
 *   z: engine buffer 2, one image = [16 planes][162][168][8] (zero-point -127 border).
 *      Logical row 640 pn + 4 y + c (c = 0..3) = plane 4 pn + c, output row y: layout 4:870912, 160:1344, 4:217728,
 *      1280:1 (interior px 1..160 x 8 ch at 1352). One store block per 4 rows: {16, 320} = (y, c) order.
 * Core (pm, pn): output px 40 pm .. 40 pm + 39 (every output row), output channel blocks 4 pn .. 4 pn + 3.
 * The core keeps a ring of 3 split padded rows (band[slot][cb], slot = row % 3). Each row is split from its window
 * into the band (even padded px 0..40 at byte 0 of the segment, odd px 0..39 at byte 384), then the window is
 * released. Output row y is MACed from the band rows 2y, 2y+1, 2y+2 as dy = 0, 1, 2.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "inst_params.h" // INST_* geometry, inst_B[CO], inst_M[CO], inst_lut[256]: generated per layer
#if !defined(INST_LAYER) || INST_CI != 64 || INST_CO != 128 || INST_HI != 320 || INST_WI != 320
#error "inst_s2_kernel.cc: only the layer-1 shape (64 -> 128, 320x320) is written so far"
#endif
#if defined(__chess__) || defined(AIE_API_X86EMU_H) /* not in the host front end's parse */
typedef aie::mmul<8, 8, 8, int8_t, int8_t> S4MM;
#define INST_S2_SEG 704 /* band segment per (row slot, cb): 64-B multiple; even px 0..40 at 0 (328 B), odd px 0..39 at 384 */
#define INST_S2_ODD 384
/* INST_S2_XW=1 (opt-in, the output is the same): the window block of a channel block is 704 B (88 px), not 648 (81 px),
   and the x port is 64-B aligned: every 64-B window of every channel block is an ALIGNED load (no shift), and the 11th
   window gives the tail even px. The split is two filters and two stores per window (the 648-B blocks are 8-B aligned
   only: an unaligned load, i.e. one more vector shift per window). px 640 pm .. 640 pm + 703 stays inside the row. */
#if defined(INST_S2_XW) && INST_S2_XW
#define INST_S2_CBW 704
#else
#define INST_S2_CBW 648
#endif

/* split one padded row (8 channel blocks of 648 B = 81 px x 8 ch) from the window into the band row dst (8 segments).
   Vector form (the core): per block, 10 windows of 64 B = 8 px each (the 648-B window blocks are 8-B aligned only, so
   their loads are unaligned with aligned_elems = 8); filter_even / filter_odd with chunk 8 pick the even / odd px of
   each window, 32 B = 4 px, stored ALIGNED into the band (segments 672 B, so every store is 32-B aligned; an
   unaligned store was ~32 cycles per window); the tail px 80 (even) is copied as 8 B. */
/* INST_S2_SPLA=1 (opt-in, the output is the same): the split with ALIGNED 64-B loads. A block starts q = 64-B floor of
   its address, ph bytes before its first px; window k is shuffle_down_fill(load(q + 64 k), load(q + 64 k + 64), ph), and
   each load serves two windows (one load, one shift per window instead of an unaligned load of two reads and a shift
   that the loop did not chain). The loads read up to 63 B before and after the block (never stored). */
#if defined(__chess__) && defined(INST_S2_XW) && INST_S2_XW
static void inst_s2_split_row(const int8_t *win, int8_t *dst) {
    for (int cb = 0; cb < 8; cb++) {
        const int8_t *s = win + cb * INST_S2_CBW;
        int8_t *d = dst + cb * INST_S2_SEG;
        for (int k = 0; k < 10; k++) {
            const aie::vector<int8_t, 64> v = aie::load_v<64>(s + 64 * k);
            aie::store_v(d + 32 * k, aie::filter_even(v, 8));
            aie::store_v(d + INST_S2_ODD + 32 * k, aie::filter_odd(v, 8));
        }
        aie::store_v(d + 320, aie::filter_even(aie::load_v<64>(s + 640), 8)); /* even px 80 .. 86: px 80 is the tail */
    }
}
#elif defined(__chess__) && defined(INST_S2_SPLA) && INST_S2_SPLA
static void inst_s2_split_row(const int8_t *win, int8_t *dst) {
    for (int cb = 0; cb < 8; cb++) {
        const int8_t *s = win + cb * INST_S2_CBW;
        int8_t *d = dst + cb * INST_S2_SEG;
        const unsigned ph = (unsigned)(size_t)s & 63u;
        const int8_t *q = s - ph;
        aie::vector<int8_t, 64> va = aie::load_v<64>(q);
        for (int k = 0; k < 10; k++) {
            const aie::vector<int8_t, 64> vb = aie::load_v<64>(q + 64 * (k + 1));
            const aie::vector<int8_t, 64> v = aie::shuffle_down_fill(va, vb, ph);
            aie::store_v(d + 32 * k, aie::filter_even(v, 8));
            aie::store_v(d + INST_S2_ODD + 32 * k, aie::filter_odd(v, 8));
            va = vb;
        }
        ((int32_t *)(d + 320))[0] = ((const int32_t *)(s + 640))[0];
        ((int32_t *)(d + 320))[1] = ((const int32_t *)(s + 640))[1];
    }
}
#elif defined(__chess__)
static void inst_s2_split_row(const int8_t *win, int8_t *dst) {
    for (int cb = 0; cb < 8; cb++) {
        const int8_t *s = win + cb * INST_S2_CBW;
        int8_t *d = dst + cb * INST_S2_SEG;
        for (int k = 0; k < 10; k++) {
            const aie::vector<int8_t, 64> v = aie::load_unaligned_v<64>(s + 64 * k, 8);
            aie::store_v(d + 32 * k, aie::filter_even(v, 8));
            aie::store_v(d + INST_S2_ODD + 32 * k, aie::filter_odd(v, 8));
        }
        /* tail px 80 (8 B, 8-B aligned in both): two 32-bit copies instead of eight byte copies */
        ((int32_t *)(d + 320))[0] = ((const int32_t *)(s + 640))[0];
        ((int32_t *)(d + 320))[1] = ((const int32_t *)(s + 640))[1];
    }
}
#else
static void inst_s2_split_row(const int8_t *win, int8_t *dst) {
    for (int cb = 0; cb < 8; cb++) {
        const int8_t *s = win + cb * INST_S2_CBW;
        int8_t *d = dst + cb * INST_S2_SEG;
        for (int px = 0; px < 81; px++)
            for (int ch = 0; ch < 8; ch++) {
                if (px & 1)
                    d[INST_S2_ODD + ((px - 1) / 2) * 8 + ch] = s[px * 8 + ch];
                else
                    d[(px / 2) * 8 + ch] = s[px * 8 + ch];
            }
    }
}
#endif

__attribute__((noinline)) static unsigned long long inst_s2_cyc() { return aie::tile::current().cycles(); }

/* s3-shaped MAC (as s2w_s3's s3_pair): two output tiles (t0, t0 + 1) x two planes (wk, wk + 4608) = four mmul
   accumulators created inside this noinline function. Each channel block (dy, cb) loads its 3 even blocks
   (t0, t0 + 1, t0 + 2), 2 odd blocks and 6 weights, and every operand feeds 2 MACs. seg = the three rows' band
   segments at tile t0 (64 t0 included); the odd block of tile t is at seg + INST_S2_ODD + 64 (t - t0). */
__attribute__((noinline)) static void s4_grp2(const int8_t *r0, const int8_t *r1, const int8_t *r2, const int8_t *wk,
                                              const int32_t *bp0, const int32_t *bp1, const int16_t *mp0,
                                              const int16_t *mp1, int8_t *o0, int8_t *o1) {
    aie::accum<acc32, 64> b0, b1;
    {
        aie::accum<acc32, 32> h;
        h.from_vector(aie::load_v<32>(bp0), 0);
        b0.insert(0, h);
        b0.insert(1, h);
        h.from_vector(aie::load_v<32>(bp1), 0);
        b1.insert(0, h);
        b1.insert(1, h);
    }
    S4MM cA0(b0), cA1(b1), cB0(b0), cB1(b1);
    const int8_t *rows[3] = {r0, r1, r2};
    for (int dy = 0; dy < 3; dy++) {
        const int8_t *seg = rows[dy];
        for (int cb = 0; cb < 8; cb++)
            chess_prepare_for_pipelining chess_loop_range(8, ) {
                const aie::vector<int8_t, 64> e0 = aie::load_v<64>(seg), e1 = aie::load_v<64>(seg + 64),
                                              e2 = aie::load_v<64>(seg + 128), o0v = aie::load_v<64>(seg + INST_S2_ODD),
                                              o1v = aie::load_v<64>(seg + INST_S2_ODD + 64);
                const aie::vector<int8_t, 64> aA[3] = {e0, o0v, aie::shuffle_down_fill(e0, e1, 8)};
                const aie::vector<int8_t, 64> aB[3] = {e1, o1v, aie::shuffle_down_fill(e1, e2, 8)};
                for (int kw = 0; kw < 3; kw++)
                    chess_unroll_loop() {
                        const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wk + kw * 64),
                                                      w1 = aie::load_v<64>(wk + 4608 + kw * 64);
                        cA0.mac(aA[kw], w0);
                        cA1.mac(aA[kw], w1);
                        cB0.mac(aB[kw], w0);
                        cB1.mac(aB[kw], w1);
                    }
                seg += INST_S2_SEG;
                wk += 192;
            }
    }
    const aie::vector<int16_t, 32> m0 = aie::load_v<32>(mp0), m1 = aie::load_v<32>(mp1);
    const aie::accum<acc32, 64> r[4] = {cA0.to_accum(), cA1.to_accum(), cB0.to_accum(), cB1.to_accum()};
    for (int k = 0; k < 4; k++)
        chess_unroll_loop() for (int h = 0; h < 2; h++) chess_unroll_loop() {
            const aie::vector<int16_t, 32> t1 = r[k].extract<32>(h).to_vector<int16_t>(7);
            const aie::accum<acc32, 32> pv = aie::mul(t1, (k & 1) ? m1 : m0);
            aie::store_v(((k & 1) ? o1 : o0) + (k >> 1) * 64 + h * 32, pv.to_vector<int8_t>(16));
        }
}

/* the last output tile (t = 4) of two planes: two accumulators */
__attribute__((noinline)) static void s4_grp1(const int8_t *r0, const int8_t *r1, const int8_t *r2, const int8_t *wk,
                                              const int32_t *bp0, const int32_t *bp1, const int16_t *mp0,
                                              const int16_t *mp1, int8_t *o0, int8_t *o1) {
    aie::accum<acc32, 64> b0, b1;
    {
        aie::accum<acc32, 32> h;
        h.from_vector(aie::load_v<32>(bp0), 0);
        b0.insert(0, h);
        b0.insert(1, h);
        h.from_vector(aie::load_v<32>(bp1), 0);
        b1.insert(0, h);
        b1.insert(1, h);
    }
    S4MM cA0(b0), cA1(b1);
    const int8_t *rows[3] = {r0, r1, r2};
    for (int dy = 0; dy < 3; dy++) {
        const int8_t *seg = rows[dy];
        for (int cb = 0; cb < 8; cb++)
            chess_prepare_for_pipelining chess_loop_range(8, ) {
                const aie::vector<int8_t, 64> e0 = aie::load_v<64>(seg), e1 = aie::load_v<64>(seg + 64),
                                              o0v = aie::load_v<64>(seg + INST_S2_ODD);
                const aie::vector<int8_t, 64> aA[3] = {e0, o0v, aie::shuffle_down_fill(e0, e1, 8)};
                for (int kw = 0; kw < 3; kw++)
                    chess_unroll_loop() {
                        const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wk + kw * 64),
                                                      w1 = aie::load_v<64>(wk + 4608 + kw * 64);
                        cA0.mac(aA[kw], w0);
                        cA1.mac(aA[kw], w1);
                    }
                seg += INST_S2_SEG;
                wk += 192;
            }
    }
    const aie::vector<int16_t, 32> m0 = aie::load_v<32>(mp0), m1 = aie::load_v<32>(mp1);
    const aie::accum<acc32, 64> r0a = cA0.to_accum(), r1a = cA1.to_accum();
    for (int h = 0; h < 2; h++) {
        const aie::vector<int16_t, 32> t0v = r0a.extract<32>(h).to_vector<int16_t>(7);
        aie::store_v(o0 + h * 32, aie::mul(t0v, m0).to_vector<int8_t>(16));
        const aie::vector<int16_t, 32> t1v = r1a.extract<32>(h).to_vector<int16_t>(7);
        aie::store_v(o1 + h * 32, aie::mul(t1v, m1).to_vector<int8_t>(16));
    }
}
#endif
/* INST_S2_LUTB=2 (opt-in, the output is the same): the SiLU table's second array at DMb 0x7F400 (memory bank 3, the free
 * 1 KB under the klog area; never together with klog) and the first alone on the stack. The lookup reads both arrays
 * in one cycle: 0.52 cycle per byte in two 16 KB banks, 0.71 in one (aiehlc_lut8 L on the stack; skill
 * aielutbankconflict). The stack need falls by 1 KB. A link whose buffers or statics hold 0x7F400 fails loudly. */
#if defined(__chess__) && defined(INST_S2_LUTB)
#if INST_S2_LUTB
static int16_t chess_storage(DMb : 0x7F400) inst_s2_lutcd[512];
#endif
#endif
// AIEHLC_KERNEL_PROLOGUE_END

/* element offset 0 = padded row 0, plane 0, px 0 of the image; x: 322 rows x 8 planes x 2624 B */
#pragma aie_layout(x, 0, 322:2624, 8:844928, 2624:1)
/* element offset 1352 = interior row 1, px 1 of plane 0; z: logical row 640 pn + 4 y + c = plane 4 pn + c, row y */
#pragma aie_layout(z, 1352, 4:870912, 160:1344, 4:217728, 1280:1)

#ifndef INST_S2_DEPTH
#define INST_S2_DEPTH 2
#endif
#ifndef INST_S2_XW
#define INST_S2_XW 0
#endif
#if INST_S2_XW
#define INST_S2_XWB 704
#define OPTS_X {.depth = INST_S2_DEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 3, .align = 64}
#else
#define INST_S2_XWB 648
#define OPTS_X {.depth = INST_S2_DEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 3}
#endif
#define OPTS_W {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 1, .align = 64}
#define OPTS_Z {.depth = 2, .align = 64}

#if defined(INST_S2_P1) || defined(INST_S2_P3)
#define INST_S2_SKIP_SPLIT 1
#endif
#if defined(INST_S2_P1) || defined(INST_S2_P2)
#define INST_S2_SKIP_MAC 1
#endif

__global__ void inst_s2_layer(aie::port<input_window_int8 *, aie::shape<2576, 2624>> x,
                           aie::port<input_window_int8 *, aie::shape<8, 9216>> w,
                           aie::port<output_window_int8 *, aie::shape<2560, 1280>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    /* the core's four output planes: two weight rows of two planes (9216 B each), held for the whole launch */
    const int8_t *wpr[2];
    wpr[0] = aie::load_buffer(w, {2 * pn, 0}, {1, 9216}, OPTS_W);
    wpr[1] = aie::load_buffer(w, {2 * pn + 1, 0}, {1, 9216}, OPTS_W);
#if defined(INST_S2_LUTB) && defined(__chess__) && INST_S2_LUTB
    alignas(64) int16_t inst_s2_lutab[512];
    aiehlc_lut8_set_at(inst_s2_lutab, inst_s2_lutcd, inst_lut);
#define INST_S2_LUT_APPLY(d, n) aiehlc_lut8_apply_at(inst_s2_lutab, inst_s2_lutcd, d, n)
#else
    aiehlc_lut8 L;
    aiehlc_lut8_set(L, inst_lut);
#define INST_S2_LUT_APPLY(d, n) aiehlc_lut8_apply(L, d, n)
#endif
    alignas(64) static int32_t bpat[4][32];
    alignas(64) static int16_t mpat[4][32];
    for (int p = 0; p < 4; p++)
        for (int i = 0; i < 32; i++) { /* lane i of a 32-lane half is (pixel i / 8, channel i % 8) */
            bpat[p][i] = inst_B[(4 * pn + p) * 8 + (i & 7)];
            mpat[p][i] = inst_M[(4 * pn + p) * 8 + (i & 7)];
        }
    alignas(64) static int8_t band[3 * 8 * INST_S2_SEG]; /* ring of 3 split padded rows: [slot][cb][704 B] */
    /* padded row 0 (slot 0) */
    {
        const int8_t *win = aie::load_buffer(x, {0, 640 * pm}, {8, INST_S2_XWB}, OPTS_X);
#ifndef INST_S2_SKIP_SPLIT
        inst_s2_split_row(win, band);
#endif
        aie::release(x);
    }
    int8_t *o = nullptr;
#ifdef INST_S2_SINK
    aie::vector<int8_t, 64> sk = aie::zeros<int8_t, 64>();
#endif
    for (int y = 0; y < 160; y++) { /* output row y: padded rows 2y, 2y+1, 2y+2 */
        const int yl = y & 3;
        if (yl == 0)
            o = aie::store_buffer(z, {640 * pn + 4 * y, 320 * pm}, {16, 320}, OPTS_Z);
        /* rows 2y+1 and 2y+2 arrive (each once); row 2y is already in the band */
#ifdef INST_S2_KLOG
        const unsigned long long k0 = inst_s2_cyc();
#endif
        const int8_t *w1 = aie::load_buffer(x, {8 * (2 * y + 1), 640 * pm}, {8, INST_S2_XWB}, OPTS_X);
#ifdef INST_S2_KLOG
        const unsigned long long k1 = inst_s2_cyc();
#endif
#ifndef INST_S2_SKIP_SPLIT
        inst_s2_split_row(w1, band + ((2 * y + 1) % 3) * 8 * INST_S2_SEG);
#endif
        aie::release(x);
#ifdef INST_S2_KLOG
        const unsigned long long k2 = inst_s2_cyc();
#endif
        const int8_t *w2 = aie::load_buffer(x, {8 * (2 * y + 2), 640 * pm}, {8, INST_S2_XWB}, OPTS_X);
#ifdef INST_S2_KLOG
        const unsigned long long k3 = inst_s2_cyc();
#endif
#ifndef INST_S2_SKIP_SPLIT
        inst_s2_split_row(w2, band + ((2 * y + 2) % 3) * 8 * INST_S2_SEG);
#endif
#ifdef INST_S2_KLOG
        const unsigned long long k4 = inst_s2_cyc();
#endif
        aie::release(x);
#ifdef INST_S2_SINK
        for (int i = 0; i < 3 * 8 * INST_S2_SEG; i += 64)
            sk = aie::add(sk, aie::load_unaligned_v<64>(band + i));
#endif
#ifdef INST_S2_KLOG
        const unsigned long long k5 = inst_s2_cyc();
#endif
#ifndef INST_S2_SKIP_MAC
        {
            const int8_t *R0 = band + ((2 * y) % 3) * 8 * INST_S2_SEG, *R1 = band + ((2 * y + 1) % 3) * 8 * INST_S2_SEG,
                         *R2 = band + ((2 * y + 2) % 3) * 8 * INST_S2_SEG;
            for (int j = 0; j < 2; j++) { /* plane pair j: planes 2j, 2j + 1 (weights wpr[j] and wpr[j] + 4608) */
                for (int t0 = 0; t0 < 4; t0 += 2) /* tile pairs (0, 1), (2, 3) */
                    s4_grp2(R0 + 64 * t0, R1 + 64 * t0, R2 + 64 * t0, wpr[j], bpat[2 * j], bpat[2 * j + 1], mpat[2 * j],
                            mpat[2 * j + 1], o + (yl * 4 + 2 * j) * 320 + 64 * t0,
                            o + (yl * 4 + 2 * j + 1) * 320 + 64 * t0);
                s4_grp1(R0 + 256, R1 + 256, R2 + 256, wpr[j], bpat[2 * j], bpat[2 * j + 1], mpat[2 * j],
                        mpat[2 * j + 1], o + (yl * 4 + 2 * j) * 320 + 256, o + (yl * 4 + 2 * j + 1) * 320 + 256);
            }
        }
#endif
#ifdef INST_S2_KLOG
        const unsigned long long k6 = inst_s2_cyc();
        if (y == 79) {
            klog("L1W ", (int32_t)(k1 - k0));
            klog("S1  ", (int32_t)(k2 - k1));
            klog("L2W ", (int32_t)(k3 - k2));
            klog("S2  ", (int32_t)(k4 - k3));
            klog("MAC ", (int32_t)(k6 - k5));
        }
#endif
        if (yl == 3) {
#ifdef INST_S2_KLOG
            const unsigned long long k7 = inst_s2_cyc();
#endif
#ifdef INST_S2_SINK
            aie::store_v(o, sk.extract<32>(0));
            aie::store_v(o + 32, sk.extract<32>(1));
#endif
#ifndef INST_S2_SKIP_MAC
            INST_S2_LUT_APPLY(o, 160); /* SiLU table in place: 5120 B */
#endif
#ifdef INST_S2_KLOG
            if (y == 79)
                klog("LUT ", (int32_t)(inst_s2_cyc() - k7));
#endif
            aie::commit(z);
        }
    }
    aie::release(w);
    aie::release(w);
}
