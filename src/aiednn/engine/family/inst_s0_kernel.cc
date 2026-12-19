/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * inst_s0: shape-parameterised copy of inst_s2_kernel.cc (3x3 stride-2 SiLU conv, pad 1, read and written IN PLACE on
 * the engine's P8 batch buffers). The geometry comes from inst_params.h (generated per layer by inst_s0_gen_data.py).
 * The derived defines below give the layer-1 values for layer-1 params:
 *   INST_CB   input channel blocks of 8 ch          ceil(CI / 8)       layer 1: 8     layer 0: 1 (CI 3 in one block)
 *   INST_OPX  output px per core per row            WO / 4             layer 1: 40    layer 0: 80
 *   INST_OPC  output planes per core                CO / 32            layer 1: 4     layer 0: 2
 *   INST_YB   output rows per store block (define)  4                  layer 1: 4     layer 0: 4 (variant B: 8)
 * Derived from these: window px IPX = 2 OPX + 1, tiles TX = OPX / 8, windows NW = (IPX - 1) / 8, odd segment ODD,
 * band segment SEG, a window block WINB = 8 IPX, weight plane WPL = 9 CB 64.
 *   x: engine buffer 1, one image = [CB planes][HI + 2 padded rows][WI + 8 px][8 ch] (zero-point border).
 *   z: engine buffer 2, one image = [CO / 8 planes][HO + 2 rows][WO + 8 px][8 ch] (zero-point border).
 * INST_S0_STAMP=n (probe, off by default: the preprocessed kernel is unchanged without it): cycle totals of invocation
 * n of every core, written over the core's first 32 output bytes in invocation n + 1 (GOLDEN fails by design; the test
 * prints them): TOT, GAP (since the previous invocation ended), XW (input waits), SPL (row split), ZW (output block
 * waits), MAC (MAC + requantize), LUT (table pass), CW (commit).
 * INST_S0_LUTB=2 (opt-in, the output is the same): the SiLU table's second array at DMb 0x7F400 (memory bank 3, the
 * free 1 KB under the klog area; never together with klog) and the first alone on the stack (bank 0). The lookup
 * reads both arrays in one cycle: in one bank it takes 0.71 cycle per byte, in two 0.52 (skill aielutbankconflict).
 * Core (pm, pn): output px OPX pm .. OPX pm + OPX - 1 of every output row, output planes OPC pn .. OPC pn + OPC - 1.
 * The core keeps a ring of 3 split padded rows (band[slot][cb], slot = row % INST_NSLOT). Each row is split from its window into
 * the band (even padded px at byte 0 of the segment, odd px at ODD), then the window is released. Output row y is MACed
 * from the band rows 2y, 2y+1, 2y+2 as dy = 0, 1, 2.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "inst_params.h" // INST_* geometry, inst_B[CO], inst_M[CO], inst_lut[256]: generated per layer

#ifndef INST_CB
#define INST_CB ((INST_CI + 7) / 8)
#endif
#ifndef INST_OPX
#define INST_OPX (INST_WO / 4)
#endif
#ifndef INST_OPC
#define INST_OPC (INST_CO / 32)
#endif
#ifndef INST_YB
#define INST_YB 4
#endif
#define INST_TX (INST_OPX / 8)                              /* 8-px output tiles per core row */
#define INST_IPX (2 * INST_OPX + 1)                         /* window px per padded row */
#define INST_NW ((INST_IPX - 1) / 8)                        /* 8-px windows before the tail px */
/* INST_S0_XW=1 (opt-in, the output is the same): the window block of a channel block is rounded up to 64 B and the x
   port is 64-B aligned, so every 64-B window (of both rows of a pair) is an ALIGNED load and the split needs no shift;
   one more window gives the tail even px. The wider block stays inside the padded row (checked by the kernel analysis). */
#ifndef INST_S0_XW
#define INST_S0_XW 0
#endif
#if INST_S0_XW
#define INST_WINB ((8 * INST_IPX + 63) & ~63)               /* window block bytes per channel block, a 64-B multiple */
#else
#define INST_WINB (8 * INST_IPX)                            /* window block bytes per channel block */
#endif
#define INST_S2_ODD ((((INST_IPX + 1) / 2) * 8 + 63) & ~63) /* odd px segment offset */
#define INST_S2_SEG (INST_S2_ODD + 8 * INST_OPX)            /* band segment per (row slot, cb), 64-B multiple */
#define INST_WPL (9 * INST_CB * 64)                         /* packed weight bytes per output plane */
#define INST_OPX8 (8 * INST_OPX)                            /* output row bytes per core */
#define INST_NOB (INST_CO / 8)                              /* output planes of the layer */
#define INST_SH2 (INST_S - INST_S1)                         /* requantize shift after the first (S1) */

#if INST_CB < 1 || INST_CB > 8 || INST_OPX * 4 != INST_WO || INST_OPC < 2 || INST_OPC % 2 != 0 || INST_HO % INST_YB != 0 || INST_NOB != 4 * INST_OPC
#error "inst_s0_kernel.cc: geometry not covered: check INST_CB / INST_OPX / INST_OPC / INST_YB against inst_params.h"
#endif

#if defined(__chess__) || defined(AIE_API_X86EMU_H) /* not in the host front end's parse */
typedef aie::mmul<8, 8, 8, int8_t, int8_t> S4MM;

/* split one padded row (INST_CB channel blocks of INST_WINB bytes) from the window into the band row dst.
   Vector form (the core): per block, NW windows of 64 B = 8 px each (the window blocks are 8-B aligned only, so their
   loads are unaligned with aligned_elems = 8); filter_even / filter_odd with chunk 8 pick the even / odd px of each
   window, 32 B = 4 px, stored ALIGNED into the band; the tail px (IPX - 1, even) is copied as 8 B. */
/* INST_S0_SPLA=1 (opt-in, the output is the same): the split with ALIGNED 64-B loads. A block starts q = 64-B floor of
   its address, ph bytes before its first px; window k is shuffle_down_fill(load(q + 64 k), load(q + 64 k + 64), ph), and
   each load serves two windows. The loads read up to 63 B before and after the block (never stored). */
#if defined(__chess__) && INST_S0_XW
static void inst_s2_split_row(const int8_t *win, int8_t *dst) {
    for (int cb = 0; cb < INST_CB; cb++) {
        const int8_t *s = win + cb * INST_WINB;
        int8_t *d = dst + cb * INST_S2_SEG;
        for (int k = 0; k < INST_NW; k++) {
            const aie::vector<int8_t, 64> v = aie::load_v<64>(s + 64 * k);
            aie::store_v(d + 32 * k, aie::filter_even(v, 8));
            aie::store_v(d + INST_S2_ODD + 32 * k, aie::filter_odd(v, 8));
        }
        aie::store_v(d + 32 * INST_NW, aie::filter_even(aie::load_v<64>(s + 64 * INST_NW), 8)); /* the tail even px first */
    }
}
#elif defined(__chess__) && defined(INST_S0_SPLA) && INST_S0_SPLA
static void inst_s2_split_row(const int8_t *win, int8_t *dst) {
    for (int cb = 0; cb < INST_CB; cb++) {
        const int8_t *s = win + cb * INST_WINB;
        int8_t *d = dst + cb * INST_S2_SEG;
        const unsigned ph = (unsigned)(size_t)s & 63u;
        const int8_t *q = s - ph;
        aie::vector<int8_t, 64> va = aie::load_v<64>(q);
        for (int k = 0; k < INST_NW; k++) {
            const aie::vector<int8_t, 64> vb = aie::load_v<64>(q + 64 * (k + 1));
            const aie::vector<int8_t, 64> v = aie::shuffle_down_fill(va, vb, ph);
            aie::store_v(d + 32 * k, aie::filter_even(v, 8));
            aie::store_v(d + INST_S2_ODD + 32 * k, aie::filter_odd(v, 8));
            va = vb;
        }
        ((int32_t *)(d + 8 * INST_OPX))[0] = ((const int32_t *)(s + 16 * INST_OPX))[0];
        ((int32_t *)(d + 8 * INST_OPX))[1] = ((const int32_t *)(s + 16 * INST_OPX))[1];
    }
}
#elif defined(__chess__)
static void inst_s2_split_row(const int8_t *win, int8_t *dst) {
    for (int cb = 0; cb < INST_CB; cb++) {
        const int8_t *s = win + cb * INST_WINB;
        int8_t *d = dst + cb * INST_S2_SEG;
        for (int k = 0; k < INST_NW; k++) {
            const aie::vector<int8_t, 64> v = aie::load_unaligned_v<64>(s + 64 * k, 8);
            aie::store_v(d + 32 * k, aie::filter_even(v, 8));
            aie::store_v(d + INST_S2_ODD + 32 * k, aie::filter_odd(v, 8));
        }
        ((int32_t *)(d + 8 * INST_OPX))[0] = ((const int32_t *)(s + 16 * INST_OPX))[0];
        ((int32_t *)(d + 8 * INST_OPX))[1] = ((const int32_t *)(s + 16 * INST_OPX))[1];
    }
}
#else
static void inst_s2_split_row(const int8_t *win, int8_t *dst) {
    for (int cb = 0; cb < INST_CB; cb++) {
        const int8_t *s = win + cb * INST_WINB;
        int8_t *d = dst + cb * INST_S2_SEG;
        for (int px = 0; px < INST_IPX; px++)
            for (int ch = 0; ch < 8; ch++) {
                if (px & 1)
                    d[INST_S2_ODD + ((px - 1) / 2) * 8 + ch] = s[px * 8 + ch];
                else
                    d[(px / 2) * 8 + ch] = s[px * 8 + ch];
            }
    }
}
#endif

/* s3-shaped MAC: two output tiles (t0, t0 + 1) x two planes (wk, wk + WPL) = four mmul accumulators. Each channel
   block (dy, cb) loads its 3 even blocks, 2 odd blocks and 6 weights, and every operand feeds 2 MACs. seg = the three
   rows' band segments at tile t0 (64 t0 included); the odd block of tile t is at seg + INST_S2_ODD + 64 (t - t0). */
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
        for (int cb = 0; cb < INST_CB; cb++)
            chess_prepare_for_pipelining chess_loop_range(1, ) {
                const aie::vector<int8_t, 64> e0 = aie::load_v<64>(seg), e1 = aie::load_v<64>(seg + 64),
                                              e2 = aie::load_v<64>(seg + 128), o0v = aie::load_v<64>(seg + INST_S2_ODD),
                                              o1v = aie::load_v<64>(seg + INST_S2_ODD + 64);
                const aie::vector<int8_t, 64> aA[3] = {e0, o0v, aie::shuffle_down_fill(e0, e1, 8)};
                const aie::vector<int8_t, 64> aB[3] = {e1, o1v, aie::shuffle_down_fill(e1, e2, 8)};
                for (int kw = 0; kw < 3; kw++)
                    chess_unroll_loop() {
                        const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wk + kw * 64),
                                                      w1 = aie::load_v<64>(wk + INST_WPL + kw * 64);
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
            const aie::vector<int16_t, 32> t1 = r[k].extract<32>(h).to_vector<int16_t>(INST_S1);
            const aie::accum<acc32, 32> pv = aie::mul(t1, (k & 1) ? m1 : m0);
            aie::store_v(((k & 1) ? o1 : o0) + (k >> 1) * 64 + h * 32, pv.to_vector<int8_t>(INST_SH2));
        }
}

/* the last output tile (t = TX - 1) of two planes: two accumulators (used when TX is odd) */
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
        for (int cb = 0; cb < INST_CB; cb++)
            chess_prepare_for_pipelining chess_loop_range(1, ) {
                const aie::vector<int8_t, 64> e0 = aie::load_v<64>(seg), e1 = aie::load_v<64>(seg + 64),
                                              o0v = aie::load_v<64>(seg + INST_S2_ODD);
                const aie::vector<int8_t, 64> aA[3] = {e0, o0v, aie::shuffle_down_fill(e0, e1, 8)};
                for (int kw = 0; kw < 3; kw++)
                    chess_unroll_loop() {
                        const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wk + kw * 64),
                                                      w1 = aie::load_v<64>(wk + INST_WPL + kw * 64);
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
        const aie::vector<int16_t, 32> t0v = r0a.extract<32>(h).to_vector<int16_t>(INST_S1);
        aie::store_v(o0 + h * 32, aie::mul(t0v, m0).to_vector<int8_t>(INST_SH2));
        const aie::vector<int16_t, 32> t1v = r1a.extract<32>(h).to_vector<int16_t>(INST_S1);
        aie::store_v(o1 + h * 32, aie::mul(t1v, m1).to_vector<int8_t>(INST_SH2));
    }
}
#if defined(__chess__) && defined(INST_S0_LUTB)
#if INST_S0_LUTB
static int16_t chess_storage(DMb : 0x7F400) inst_s0_lutcd[512];
#endif
#endif
#if defined(__chess__) && defined(INST_S0_STAMP) /* a timer read in its own call is not moved across a lock acquire (skill aiecoretimerlock) */
__attribute__((noinline)) static unsigned inst_s0_cyc() { return (unsigned)aie::tile::current().cycles(); }
#endif
#endif
// AIEHLC_KERNEL_PROLOGUE_END

/* element offset 0 = padded row 0, plane 0, px 0 of the image. x: (HI + 2) padded rows x CB planes x (WI + 8) px.
   Layer 1 (CB 8, 322 rows, 328 px): [322:2624, 8:844928, 2624:1]. Layer 0 (CB 1, 642 rows, 648 px): [642:5184, 5184:1]. */
/* INST_S0_XSPLIT=2 (layer 0, one plane): the 642 rows as 2 blocks of 321 rows (block stride 321 x 5184 = 1664064,
   the same memory). A 3-dim input BD is what the image group iterates (aie_runtime.c __Runtime_dma_bd_config_multidim:
   num_dims 3 or 4); a 2-dim one gets no image iteration and every image reads image 0. */
#if INST_S0_XSPLIT == 2
#pragma aie_layout(x, 0, 2:1664064, 321:5184, 5184:1)
#else
#pragma aie_layout(x, 0, 322:2624, 8:844928, 2624:1)
#endif
/* element offset (1 row + 1 px) of plane 0; z: logical row OPC HO pn + OPC y + c = plane OPC pn + c, row y.
   Layer 1: [4:870912, 160:1344, 4:217728, 1280:1]; layer 0: [4:1689856, 320:2624, 2:844928, 2560:1]. */
#if INST_OPC == 4
#pragma aie_layout(z, 1352, 4:870912, 160:1344, 4:217728, 1280:1)
#else
#pragma aie_layout(z, 2632, 4:1689856, 320:2624, 2:844928, 2560:1)
#endif

#ifndef INST_NSLOT /* band ring slots: 3 (one row per load); 4 with row pairs (pair y+1 lands while output y still reads row 2y) */
#define INST_NSLOT 3
#endif
#ifndef INST_S0_XSPLIT
#define INST_S0_XSPLIT 1
#endif
#ifndef INST_S0_PAIR /* 1: one row per load (layer 1 form); 2: rows 2y+1, 2y+2 per load (layer 0) */
#define INST_S0_PAIR 1
#endif
#ifndef INST_S2_DEPTH
#define INST_S2_DEPTH 2
#endif
#ifndef INST_S0_RING /* input MemTile ring depth: pass --define INST_S0_RING=n to override (layer 0: see NOTES) */
#define INST_S0_RING 3
#endif
/* stamp probe: S0_MARK(t) reads the timer into t, S0_ADD(v, t) adds the cycles since t to v; both empty when off
   (they carry their own semicolon so that the text without the probe is the text before it) */
#ifdef INST_S0_STAMP
#ifdef __chess__
#define S0_NOW() inst_s0_cyc()
#else
#define S0_NOW() ((unsigned)aie::tile::current().cycles())
#endif
#define S0_MARK(t) const unsigned t = S0_NOW();
#define S0_ADD(v, t) (v) += S0_NOW() - (t);
#else
#define S0_MARK(t)
#define S0_ADD(v, t)
#endif
#if INST_S0_XW
#define OPTS_X {.depth = INST_S2_DEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = INST_S0_RING, .align = 64}
#else
#define OPTS_X {.depth = INST_S2_DEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = INST_S0_RING}
#endif
#define OPTS_W {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 1, .align = 64}
#define OPTS_Z {.depth = 2, .align = 64}

/* one __global__ header for every shape (the body guard of the front end wraps the first brace it sees, so the
   header must not sit in an #if). Port shapes: x (HI+2)*CB rows of (WI+8)*8 B; w NOB/2 rows of 2 WPL B;
   z NOB*HO rows of WO*8 B. */
#define INST_XR (INST_CB * (INST_HI + 2))
#define INST_XB ((INST_WI + 8) * 8)
#define INST_WR (INST_NOB / 2)
#define INST_WB (2 * INST_WPL)
#define INST_ZR (INST_NOB * INST_HO)
#define INST_ZB (INST_WO * 8)
__global__ void inst_s2_layer(aie::port<input_window_int8 *, aie::shape<INST_XR, INST_XB>> x,
                              aie::port<input_window_int8 *, aie::shape<INST_WR, INST_WB>> w,
                              aie::port<output_window_int8 *, aie::shape<INST_ZR, INST_ZB>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
#ifdef INST_S0_STAMP
    static int st_inv = 0;
    static unsigned st_keep[8], st_out;
    unsigned st_xw = 0, st_spl = 0, st_zw = 0, st_mac = 0, st_lut = 0, st_cw = 0;
    const unsigned st_in = S0_NOW();
    const unsigned st_gap = st_in - st_out;
#endif
    /* the core's output planes: OPC / 2 weight rows of two planes (WPL B each), held for the whole launch */
    const int8_t *wpr[INST_OPC / 2];
    for (int j = 0; j < INST_OPC / 2; j++)
        wpr[j] = aie::load_buffer(w, {(INST_OPC / 2) * pn + j, 0}, {1, 2 * INST_WPL}, OPTS_W);
#if defined(INST_S0_LUTB) && defined(__chess__) && INST_S0_LUTB
    alignas(64) int16_t inst_s0_lutab[512];
    aiehlc_lut8_set_at(inst_s0_lutab, inst_s0_lutcd, inst_lut);
#define INST_S0_LUT_APPLY(d, n) aiehlc_lut8_apply_at(inst_s0_lutab, inst_s0_lutcd, d, n)
#else
    aiehlc_lut8 L;
    aiehlc_lut8_set(L, inst_lut);
#define INST_S0_LUT_APPLY(d, n) aiehlc_lut8_apply(L, d, n)
#endif
    alignas(64) static int32_t bpat[INST_OPC][32];
    alignas(64) static int16_t mpat[INST_OPC][32];
    for (int p = 0; p < INST_OPC; p++)
        for (int i = 0; i < 32; i++) { /* lane i of a 32-lane half is (pixel i / 8, channel i % 8) */
            bpat[p][i] = inst_B[(INST_OPC * pn + p) * 8 + (i & 7)];
            mpat[p][i] = inst_M[(INST_OPC * pn + p) * 8 + (i & 7)];
        }
    alignas(64) static int8_t band[INST_NSLOT * INST_CB * INST_S2_SEG]; /* ring of 3 split padded rows: [slot][cb][SEG] */
    const int BR = INST_CB * INST_S2_SEG;                      /* band bytes per row slot */
    /* padded row 0 (slot 0) */
#if INST_S0_PAIR == 2 /* pair 0 = padded rows 0, 1 */
    {
        S0_MARK(st_a)
        const int8_t *win = aie::load_buffer(x, {0, 16 * INST_OPX * pm}, {2 * INST_CB, INST_WINB}, OPTS_X);
        S0_ADD(st_xw, st_a)
        inst_s2_split_row(win, band);
        inst_s2_split_row(win + INST_CB * INST_WINB, band + BR);
        aie::release(x);
    }
#else
    {
        const int8_t *win = aie::load_buffer(x, {0, 16 * INST_OPX * pm}, {INST_CB, INST_WINB}, OPTS_X);
        inst_s2_split_row(win, band);
        aie::release(x);
    }
#endif
    int8_t *o = nullptr;
    for (int y = 0; y < INST_HO; y++) { /* output row y: padded rows 2y, 2y+1, 2y+2 */
        const int yl = y % INST_YB;
        S0_MARK(st_z0)
        if (yl == 0)
            o = aie::store_buffer(z, {INST_OPC * INST_HO * pn + INST_OPC * y, INST_OPX8 * pm},
                                  {INST_YB * INST_OPC, INST_OPX8}, OPTS_Z);
        S0_ADD(st_zw, st_z0)
        /* rows 2y+1 and 2y+2 arrive (each once); row 2y is already in the band */
#if INST_S0_PAIR == 2 /* rows 2y+1, 2y+2 in ONE block: the chunk stream has 1 + HO chunks (ring 3 divides it) */
        /* pair y + 1 = padded rows 2y+2, 2y+3 (row 2y+1 came with the previous pair) */
        S0_MARK(st_x0)
        const int8_t *w12 = aie::load_buffer(x, {INST_CB * (2 * y + 2), 16 * INST_OPX * pm}, {2 * INST_CB, INST_WINB}, OPTS_X);
        S0_MARK(st_x1)
        inst_s2_split_row(w12, band + ((2 * y + 2) % INST_NSLOT) * BR);
        inst_s2_split_row(w12 + INST_CB * INST_WINB, band + ((2 * y + 3) % INST_NSLOT) * BR);
        aie::release(x);
        S0_MARK(st_m0)
#ifdef INST_S0_STAMP
        st_xw += st_x1 - st_x0, st_spl += st_m0 - st_x1;
#endif
#else
        const int8_t *w1 = aie::load_buffer(x, {INST_CB * (2 * y + 1), 16 * INST_OPX * pm}, {INST_CB, INST_WINB}, OPTS_X);
        inst_s2_split_row(w1, band + ((2 * y + 1) % INST_NSLOT) * BR);
        aie::release(x);
        const int8_t *w2 = aie::load_buffer(x, {INST_CB * (2 * y + 2), 16 * INST_OPX * pm}, {INST_CB, INST_WINB}, OPTS_X);
        inst_s2_split_row(w2, band + ((2 * y + 2) % INST_NSLOT) * BR);
        aie::release(x);
#endif
        {
            const int8_t *R0 = band + ((2 * y) % INST_NSLOT) * BR, *R1 = band + ((2 * y + 1) % INST_NSLOT) * BR,
                         *R2 = band + ((2 * y + 2) % INST_NSLOT) * BR;
            for (int j = 0; j < INST_OPC / 2; j++) { /* plane pair j: planes 2j, 2j + 1 */
                for (int t0 = 0; t0 + 1 < INST_TX; t0 += 2) /* tile pairs (0, 1), (2, 3), ... */
                    s4_grp2(R0 + 64 * t0, R1 + 64 * t0, R2 + 64 * t0, wpr[j], bpat[2 * j], bpat[2 * j + 1], mpat[2 * j],
                            mpat[2 * j + 1], o + (yl * INST_OPC + 2 * j) * INST_OPX8 + 64 * t0,
                            o + (yl * INST_OPC + 2 * j + 1) * INST_OPX8 + 64 * t0);
                if (INST_TX % 2 == 1) /* the last tile on its own */
                    s4_grp1(R0 + 64 * (INST_TX - 1), R1 + 64 * (INST_TX - 1), R2 + 64 * (INST_TX - 1), wpr[j],
                            bpat[2 * j], bpat[2 * j + 1], mpat[2 * j], mpat[2 * j + 1],
                            o + (yl * INST_OPC + 2 * j) * INST_OPX8 + 64 * (INST_TX - 1),
                            o + (yl * INST_OPC + 2 * j + 1) * INST_OPX8 + 64 * (INST_TX - 1));
            }
        }
#if defined(INST_S0_STAMP) && INST_S0_PAIR == 2
        st_mac += S0_NOW() - st_m0;
#endif
        if (yl == INST_YB - 1) {
            S0_MARK(st_l0)
            INST_S0_LUT_APPLY(o, INST_YB * INST_OPC * INST_OPX8 / 32); /* SiLU table in place */
            S0_MARK(st_c0)
#ifdef INST_S0_STAMP
            st_lut += st_c0 - st_l0;
            if (st_inv == INST_S0_STAMP + 1 && y == INST_YB - 1)
                for (int i = 0; i < 32; i++)
                    o[i] = ((const int8_t *)st_keep)[i];
#endif
            aie::commit(z);
            S0_ADD(st_cw, st_c0)
        }
    }
    for (int j = 0; j < INST_OPC / 2; j++) /* one release per weight row loaded above */
        aie::release(w);
#ifdef INST_S0_STAMP
    if (st_inv++ == INST_S0_STAMP) {
        st_keep[0] = S0_NOW() - st_in, st_keep[1] = st_gap, st_keep[2] = st_xw, st_keep[3] = st_spl;
        st_keep[4] = st_zw, st_keep[5] = st_mac, st_keep[6] = st_lut, st_keep[7] = st_cw;
    }
    st_out = S0_NOW();
#endif
}
