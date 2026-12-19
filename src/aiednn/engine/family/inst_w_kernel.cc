/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Instance-generic WIDE 1x1 conv of a YOLO engine layer (Cin above 256, stride 1, no fused add; SiLU or none), on
 * the engine's own P8 buffers, in place. The wide sibling of inst_cv_kernel.cc: the dataflow of p8w_s5_kernel.cc
 * (layer 43), generalised. Every geometry number is a --define of the build (see inst_w defs.py):
 *   INSTW_CB     input planes (Cin / 8)            INSTW_CO    output planes (Cout / 8)
 *   INSTW_NR     interior rows (H)                 INSTW_W     interior px per row (W)
 *   INSTW_ACT    1 = SiLU table, 0 = none          INSTW_MESH  mesh rows = columns (4)
 *   INSTW_IPX, INSTW_PITCH, INSTW_PLANE, INSTW_BASE   buffer positions (the aie_layout pragma needs literals;
 *                the kernel checks them against its own arithmetic in the test)
 *   knobs: INSTW_XD / INSTW_WD (port depths), INSTW_RING_X / INSTW_RING_W (MemTile rings), INSTW_ROWB (rows per
 *   output block), INSTW_WKEEP (weights held in the MemTile for the group; default: when the column's whole weight
 *   stream fits 160 KB), INSTW_XCAP (bytes per input block, 6144)
 * Everything else is derived with #define arithmetic: rows and planes per core, the input chunks of a row (XP planes
 * each, NX chunks held together), the 8-px tiles (NT, three accumulators per pass, TG passes), the weight block of
 * one (row, output plane) = CB * 64 bytes.
 *
 * Input. x: one interior row R = the logical [CB planes][PITCH bytes]; a row is acquired as NX chunks of XP planes
 *   (XP * PITCH <= XCAP bytes each), all held while the row's output planes are computed. The P8 byte of logical
 *   (R, cb, b) is BASE + PITCH R + PLANE cb + b; b < PITCH, px 0..W+1 of the 8 px multiples (pad px read, not stored).
 * Weights. w: per column the block (r, j) = the packed weights of output plane OPC pm + j (CB * 64 bytes), for every
 *   row r of the band: ROWS * OPC blocks per column. Streamed: each block is acquired once per row.
 *   INSTW_WONCE 1: the column's OPC blocks once in the stream, held in the MemTile (.keep) and replayed for every row
 *   (what the hand-written engine does); 0: ROWS copies in the stream (held when they fit 491520 B).
 * Output. z: the core's ROWS rows x OPC planes x (8 W bytes), in ROWB-row store blocks; the last 8-px tile of a row
 *   stores its W % 8 px (32 B for W = 20).
 * INSTW_STAMP=n (probe; GOLDEN fails by design in one image): the cycle totals of invocation n of every core (TOT, GAP =
 *   the go-lock idle since the previous invocation ended, XW / WW = waits for an x / w block, MAC, LUT, ZW = wait for an
 *   output block, CM = commit), written as 8 words over the first 32 output bytes of the core in invocation n + 1; the
 *   test prints them.
 * INSTW_LUTB=2 (opt-in, the output is the same): the SiLU table's second array at DMb 0x7F400 (memory bank 3, the free
 *   1 KB under the klog area; never together with klog) and the first alone on the stack (bank 0). The lookup reads
 *   both in one cycle: 0.71 cycle per byte in one bank, 0.52 in two (skill aielutbankconflict; as inst_wv_kernel.cc).
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "inst_w_params.h" // INSTW_S, INSTW_S1, inst_p[MESH][INSTW_PSZ]: per column B, M, SiLU table (layer constants)
#if defined(__chess__) || defined(AIE_API_X86EMU_H)
#include "requant.h"  // aiednn micro-kernel: exact requantize (src/aiednn/micro); aie:: is only visible here
#endif
#if defined(__chess__) && defined(INSTW_STAMP) /* a timer read in its own call is not moved across a lock acquire (skill aiecoretimerlock) */
__attribute__((noinline)) static unsigned instw_cyc() { return (unsigned)aie::tile::current().cycles(); }
#endif
#if defined(__chess__) && defined(INSTW_LUTB)
#if INSTW_LUTB
static int16_t chess_storage(DMb : 0x7F400) instw_lutcd[512];
#endif
#endif
// AIEHLC_KERNEL_PROLOGUE_END

#ifndef INSTW_XD
#define INSTW_XD 3
#endif
#ifndef INSTW_WD
#define INSTW_WD 4
#endif
#ifndef INSTW_RING_X
#define INSTW_RING_X 1
#endif
#ifndef INSTW_RING_W
#define INSTW_RING_W 1
#endif
#ifndef INSTW_ROWB
#define INSTW_ROWB 5
#endif
#ifndef INSTW_XCAP
#define INSTW_XCAP 6144
#endif
#ifndef INSTW_NOCOMP
#define INSTW_NOCOMP 0
#endif
#define INSTW_ROWS (INSTW_NR / INSTW_MESH)
#define INSTW_OPC (INSTW_CO / INSTW_MESH)
#define INSTW_NT ((INSTW_W + 7) / 8)
#define INSTW_TG ((INSTW_NT + 2) / 3)
#define INSTW_TGF (INSTW_NT / 3)
#define INSTW_TREM (INSTW_NT % 3)
#define INSTW_XP (INSTW_XCAP / INSTW_PITCH)
#define INSTW_NX (INSTW_CB / INSTW_XP)
#define INSTW_XCH (INSTW_XP * INSTW_PITCH)
#define INSTW_WBLK (INSTW_CB * 64)
#ifndef INSTW_WONCE /* 1 = the column's weight blocks ONCE in the stream, held in the MemTile and replayed for every row */
#define INSTW_WONCE 0
#endif
#if INSTW_WONCE
#define INSTW_WSHAPE INSTW_OPC * INSTW_WBLK
#define INSTW_WTOT (INSTW_OPC * INSTW_WBLK)
#define INSTW_WR(r) 0 /* the round of row r in the column's stream: one round, replayed */
#else
#define INSTW_WSHAPE INSTW_ROWS * INSTW_OPC * INSTW_WBLK
#define INSTW_WTOT (INSTW_ROWS * INSTW_OPC * INSTW_WBLK)
#define INSTW_WR(r) r
#endif
#ifndef INSTW_WKEEP
#define INSTW_WKEEP (INSTW_WTOT <= 491520)
#endif
#define INSTW_PSZ ((INSTW_OPC * 48 + 256 + 63) / 64 * 64)
#define INSTW_NROWB (INSTW_ROWS / INSTW_ROWB)
#ifndef INSTW_QFORM
#define INSTW_QFORM 0
#endif
#define INSTW_WQB (INSTW_XP * 64) /* Q form: the weight block of one (input chunk, output plane): XP blocks of 64 B */
#if INSTW_QFORM && INSTW_NOCOMP
#error "inst_w: INSTW_QFORM and INSTW_NOCOMP do not combine"
#endif

#if INSTW_CO % INSTW_MESH != 0 || INSTW_NR % INSTW_MESH != 0
#error "inst_w: Cout and the rows must split evenly over the mesh"
#endif
#if INSTW_CB % INSTW_XP != 0
#error "inst_w: Cin / 8 must be a multiple of the input chunk planes (XCAP / PITCH)"
#endif
#if INSTW_ROWS % INSTW_ROWB != 0
#error "inst_w: INSTW_ROWB must divide the rows per core"
#endif
#if 64 * INSTW_NT > INSTW_PITCH
#error "inst_w: the 8-px tiles of a row read past the plane"
#endif

#define INSTW_OPTS_X {.depth = INSTW_XD, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = INSTW_RING_X, .align = 64}
#if INSTW_WONCE && !INSTW_WKEEP
#error "inst_w: INSTW_WONCE holds the column's blocks in the MemTile (at most 491520 B)"
#endif
#if INSTW_WKEEP
#define INSTW_OPTS_W {.depth = INSTW_WD, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64}
#else
#define INSTW_OPTS_W {.depth = INSTW_WD, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = INSTW_RING_W, .align = 64}
#endif

/* the buffer positions are defines of the build (the aie_layout pragma takes literals only) */
#if !defined(INSTW_NO_XLAYOUT)
#pragma aie_layout(x, INSTW_BASE, INSTW_NR:INSTW_PITCH, INSTW_CB:INSTW_PLANE, INSTW_PITCH:1)
#endif
#if !defined(INSTW_NO_ZLAYOUT)
#pragma aie_layout(z, INSTW_BASE, INSTW_NR:INSTW_PITCH, INSTW_CO:INSTW_PLANE, INSTW_IPX:1)
#endif

/* the aligned loads need every x / w slot of every core 64 B aligned (load_v drops the low address bits) */
#define INSTW_SLOT_AL(o, pm) ((AIEHLC_PLAN_VIEW(o, pm) + AIEHLC_PLAN_OP_SLOT_LO(o, pm)) % 64 == 0 && AIEHLC_PLAN_OP_SLOT_STRIDE(o, pm) % 64 == 0)


__global__ void layer_instw(aie::port<input_window_int8 *, aie::shape<INSTW_NR, INSTW_CB * INSTW_PITCH>> x,
                            aie::port<input_window_int8 *, aie::shape<INSTW_MESH, INSTW_WSHAPE>> w,
                            aie::port<output_window_int8 *, aie::shape<INSTW_NR, INSTW_CO * INSTW_IPX>> z) {
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> INSTW_MM;
    const int pm = aie::program_id(0), pn = aie::program_id(1);
#if defined(INSTW_STAMP) && defined(__chess__)
    static int st_inv = 0;
    static unsigned st_keep[8], st_out;
    unsigned st_xw = 0, st_ww = 0, st_mac = 0, st_lut = 0, st_zw = 0, st_cm = 0;
    const unsigned st_in = instw_cyc();
    const unsigned st_gap = st_in - st_out;
#define INSTW_TS(t) const unsigned t = instw_cyc();
#define INSTW_TE(v, t) v += instw_cyc() - t;
#else
#define INSTW_TS(t)
#define INSTW_TE(v, t)
#endif
#if defined(__chess__) && defined(AIEHLC_PLAN_OP_SLOT_LO)
    static_assert(INSTW_SLOT_AL(0, 0) && INSTW_SLOT_AL(0, 1) && INSTW_SLOT_AL(0, 2) && INSTW_SLOT_AL(0, 3) && INSTW_SLOT_AL(1, 0) && INSTW_SLOT_AL(1, 1) && INSTW_SLOT_AL(1, 2) && INSTW_SLOT_AL(1, 3), "inst_w: an x / w plan slot is not 64 B aligned");
#endif
    const int8_t *pp = (const int8_t *)inst_p + pm * INSTW_PSZ;
    const int32_t *Bv = (const int32_t *)(pp);
    const int16_t *Mv = (const int16_t *)(pp + INSTW_OPC * 32);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
#if defined(INSTW_LUTB) && defined(__chess__) && INSTW_LUTB
    alignas(64) int16_t instw_lutab[512];
    aiehlc_lut8_set_at(instw_lutab, instw_lutcd, pp + INSTW_OPC * 48);
#define INSTW_LUT_APPLY(d, n) aiehlc_lut8_apply_at(instw_lutab, instw_lutcd, d, n)
#else
    aiehlc_lut8 L;
    aiehlc_lut8_set(L, pp + INSTW_OPC * 48);
#define INSTW_LUT_APPLY(d, n) aiehlc_lut8_apply(L, d, n)
#endif
    /* the 8-channel bias / multiplier of each plane repeated 8 times (lane i = pixel i / 8, channel i % 8), by concat */
    alignas(64) int32_t bpat[INSTW_OPC][64];
    alignas(64) int16_t mpat[INSTW_OPC][64];
#if INSTW_QFORM
    alignas(64) static int32_t accs[INSTW_OPC][INSTW_NT][64]; /* Q form: partial sums of every plane of the core */
#endif
    for (int j = 0; j < INSTW_OPC; j++) {
        const aie::vector<int32_t, 8> b8 = aie::load_v<8>(Bv + 8 * j);
        const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8);
        const aie::vector<int32_t, 32> b32 = aie::concat(b16, b16);
        aie::store_v(bpat[j], aie::concat(b32, b32));
        const aie::vector<int16_t, 8> m8 = aie::load_v<8>(Mv + 8 * j);
        const aie::vector<int16_t, 16> m16 = aie::concat(m8, m8);
        const aie::vector<int16_t, 32> m32 = aie::concat(m16, m16);
        aie::store_v(mpat[j], aie::concat(m32, m32));
    }
    for (int rb = 0; rb < INSTW_NROWB; rb++) { /* output blocks of ROWB rows of the core's band */
    INSTW_TS(t_z)
    int8_t *o = aie::store_buffer(z, {INSTW_ROWS * pn + INSTW_ROWB * rb, INSTW_OPC * pm * INSTW_IPX},
                                  {INSTW_ROWB, INSTW_OPC * INSTW_IPX}, {.depth = 2, .align = 64});
    INSTW_TE(st_zw, t_z)
    for (int q = 0; q < INSTW_ROWB; q++) {
        const int r = INSTW_ROWB * rb + q;
        const int R = INSTW_ROWS * pn + r;
        int8_t *orow = o + q * INSTW_OPC * INSTW_IPX;
#if INSTW_QFORM
        /* Q form: one input chunk at a time; the weight blocks come q-outer, plane-inner (gen order); the partial sums
           of the planes wait in accs between the chunks */
        for (int c = 0; c < INSTW_NX; c++) {
            INSTW_TS(t_x)
            const int8_t *xq = aie::load_buffer(x, {R, c * INSTW_XCH}, {1, INSTW_XCH}, INSTW_OPTS_X);
            INSTW_TE(st_xw, t_x)
            for (int j = 0; j < INSTW_OPC; j++) {
                INSTW_TS(t_w)
                const int8_t *wq = aie::load_buffer(w, {pm, ((INSTW_WR(r) * INSTW_NX + c) * INSTW_OPC + j) * INSTW_WQB}, {1, INSTW_WQB}, INSTW_OPTS_W);
                INSTW_TE(st_ww, t_w)
                INSTW_TS(t_m)
                /* Q MAC of this (chunk c, plane j): c == 0 starts the partial sums at the bias, the others reload
                   them from accs; the last chunk requantizes into the output row (inline: the prologue cannot hold
                   AIE API code on this front end) */
                {
                    int8_t *orow_j = orow + j * INSTW_IPX;
                    const aie::vector<int32_t, 64> bv = aie::load_v<64>(bpat[j]);
                    const aie::vector<int16_t, 64> mv = aie::load_v<64>(mpat[j]);
                    for (int tg = 0; tg < INSTW_TGF; tg++) {
                        aie::accum<acc32, 64> s0, s1, s2;
                        if (c == 0) {
                            s0.from_vector(bv, 0), s1.from_vector(bv, 0), s2.from_vector(bv, 0);
                        } else {
                            s0.from_vector(aie::load_v<64>(accs[j][3 * tg]), 0);
                            s1.from_vector(aie::load_v<64>(accs[j][3 * tg + 1]), 0);
                            s2.from_vector(aie::load_v<64>(accs[j][3 * tg + 2]), 0);
                        }
                        INSTW_MM m0(s0), m1(s1), m2(s2);
                        for (int cb = 0; cb < INSTW_XP; cb++) {
#pragma chess_prepare_for_pipelining
                            const aie::vector<int8_t, 64> b = aie::load_v<64>(wq + 64 * cb);
                            const int8_t *p = xq + cb * INSTW_PITCH + 192 * tg;
                            m0.mac(aie::load_v<64>(p), b);
                            m1.mac(aie::load_v<64>(p + 64), b);
                            m2.mac(aie::load_v<64>(p + 128), b);
                        }
                        const aie::accum<acc32, 64> qs[3] = {m0.to_accum(), m1.to_accum(), m2.to_accum()};
                        for (int k = 0; k < 3; k++) {
                            const int t = 3 * tg + k;
                            if (c == INSTW_NX - 1) {
                                const aie::vector<int8_t, 64> v = aiednn::micro::requant_s8_64<INSTW_S, INSTW_S1>(qs[k], mv);
                                int8_t *dst = orow_j + 64 * t;
                                if (64 * t + 64 <= INSTW_IPX)
                                    aie::store_unaligned_v(dst, v, 32);
                                else
                                    aie::store_unaligned_v(dst, v.extract<32>(0), 32);
                            } else {
                                aie::store_v(accs[j][t], qs[k].to_vector<int32_t>(0));
                            }
                        }
                    }
#if INSTW_TREM == 1 /* W 80 family: the last tile of a row (tile 3 TGF), one accumulator */
                    {
                        aie::accum<acc32, 64> s0;
                        if (c == 0) {
                            s0.from_vector(bv, 0);
                        } else {
                            s0.from_vector(aie::load_v<64>(accs[j][3 * INSTW_TGF]), 0);
                        }
                        INSTW_MM m0(s0);
                        for (int cb = 0; cb < INSTW_XP; cb++) {
#pragma chess_prepare_for_pipelining
                            const aie::vector<int8_t, 64> b = aie::load_v<64>(wq + 64 * cb);
                            m0.mac(aie::load_v<64>(xq + cb * INSTW_PITCH + 192 * INSTW_TGF), b);
                        }
                        const aie::accum<acc32, 64> q0 = m0.to_accum();
                        const int t = 3 * INSTW_TGF;
                        if (c == INSTW_NX - 1) {
                            const aie::vector<int8_t, 64> v = aiednn::micro::requant_s8_64<INSTW_S, INSTW_S1>(q0, mv);
                            int8_t *dst = orow_j + 64 * t;
                            if (64 * t + 64 <= INSTW_IPX)
                                aie::store_unaligned_v(dst, v, 32);
                            else
                                aie::store_unaligned_v(dst, v.extract<32>(0), 32);
                        } else {
                            aie::store_v(accs[j][t], q0.to_vector<int32_t>(0));
                        }
                    }
#elif INSTW_TREM == 2 /* the last 2 tiles of a row (W 40): a pass of two accumulators */
                    {
                        aie::accum<acc32, 64> s0, s1;
                        if (c == 0) {
                            s0.from_vector(bv, 0), s1.from_vector(bv, 0);
                        } else {
                            s0.from_vector(aie::load_v<64>(accs[j][3 * INSTW_TGF]), 0);
                            s1.from_vector(aie::load_v<64>(accs[j][3 * INSTW_TGF + 1]), 0);
                        }
                        INSTW_MM m0(s0), m1(s1);
                        for (int cb = 0; cb < INSTW_XP; cb++) {
#pragma chess_prepare_for_pipelining
                            const aie::vector<int8_t, 64> b = aie::load_v<64>(wq + 64 * cb);
                            const int8_t *p = xq + cb * INSTW_PITCH + 192 * INSTW_TGF;
                            m0.mac(aie::load_v<64>(p), b);
                            m1.mac(aie::load_v<64>(p + 64), b);
                        }
                        const aie::accum<acc32, 64> qs[2] = {m0.to_accum(), m1.to_accum()};
                        for (int k = 0; k < 2; k++) {
                            const int t = 3 * INSTW_TGF + k;
                            if (c == INSTW_NX - 1) {
                                const aie::vector<int8_t, 64> v = aiednn::micro::requant_s8_64<INSTW_S, INSTW_S1>(qs[k], mv);
                                int8_t *dst = orow_j + 64 * t;
                                if (64 * t + 64 <= INSTW_IPX)
                                    aie::store_unaligned_v(dst, v, 32);
                                else
                                    aie::store_unaligned_v(dst, v.extract<32>(0), 32);
                            } else {
                                aie::store_v(accs[j][t], qs[k].to_vector<int32_t>(0));
                            }
                        }
                    }
#elif INSTW_TREM != 0
#error "inst_w: the Q form remainder pass covers 1 or 2 tiles only (NT % 3)"
#endif
                }
                INSTW_TE(st_mac, t_m)
                aie::release(w);
            }
            aie::release(x);
        }
        INSTW_TS(t_l)
        if (INSTW_ACT)
            INSTW_LUT_APPLY(orow, INSTW_OPC * INSTW_IPX / 32);
        INSTW_TE(st_lut, t_l)
#else
        const int8_t *xc[INSTW_NX];
        INSTW_TS(t_x)
        for (int c = 0; c < INSTW_NX; c++)
            xc[c] = aie::load_buffer(x, {R, c * INSTW_XCH}, {1, INSTW_XCH}, INSTW_OPTS_X);
        INSTW_TE(st_xw, t_x)
        for (int j = 0; j < INSTW_OPC; j++) { /* output plane OPC pm + j */
            INSTW_TS(t_w)
            const int8_t *wp = aie::load_buffer(w, {pm, (INSTW_WR(r) * INSTW_OPC + j) * INSTW_WBLK}, {1, INSTW_WBLK}, INSTW_OPTS_W);
            INSTW_TE(st_ww, t_w)
            INSTW_TS(t_m)
            const aie::vector<int32_t, 64> bv = aie::load_v<64>(bpat[j]);
            const aie::vector<int16_t, 64> mv = aie::load_v<64>(mpat[j]);
#if INSTW_NOCOMP
            {
                const aie::vector<int8_t, 64> wv = aie::load_v<64>(wp);
                for (int tg = 0; tg < INSTW_TG; tg++)
                    for (int k = 0; k < 3; k++) {
                        const int t = 3 * tg + k;
                        if (t >= INSTW_NT)
                            continue;
                        const aie::vector<int8_t, 64> v = aie::add(wv, aie::load_v<64>(xc[0] + 192 * tg + 64 * k));
                        int8_t *dst = orow + j * INSTW_IPX + 64 * t;
                        if (64 * t + 64 <= INSTW_IPX)
                            aie::store_unaligned_v(dst, v, 32);
                        else
                            aie::store_unaligned_v(dst, v.extract<32>(0), 32);
                    }
            }
#else
            for (int tg = 0; tg < INSTW_TGF; tg++) { /* passes of three 8-px tiles: tiles 3 tg .. 3 tg + 2 */
                aie::accum<acc32, 64> s;
                s.from_vector(bv, 0);
                INSTW_MM m0(s), m1(s), m2(s);
                for (int c = 0; c < INSTW_NX; c++) {
#pragma chess_prepare_for_pipelining
                    for (int cb = 0; cb < INSTW_XP; cb++) {
                        const aie::vector<int8_t, 64> b = aie::load_v<64>(wp + (c * INSTW_XP + cb) * 64);
                        const int8_t *p = xc[c] + cb * INSTW_PITCH + 192 * tg;
                        m0.mac(aie::load_v<64>(p), b);
                        m1.mac(aie::load_v<64>(p + 64), b);
                        m2.mac(aie::load_v<64>(p + 128), b);
                    }
                }
                const aie::accum<acc32, 64> qs[3] = {m0.to_accum(), m1.to_accum(), m2.to_accum()};
                for (int k = 0; k < 3; k++) {
                    const int t = 3 * tg + k;
                    if (t >= INSTW_NT)
                        continue;
                    const aie::vector<int8_t, 64> v = aiednn::micro::requant_s8_64<INSTW_S, INSTW_S1>(qs[k], mv);
                    int8_t *dst = orow + j * INSTW_IPX + 64 * t;
                    if (64 * t + 64 <= INSTW_IPX)
                        aie::store_unaligned_v(dst, v, 32);
                    else
                        aie::store_unaligned_v(dst, v.extract<32>(0), 32);
                }
            }
#if INSTW_TREM == 1 /* W 80 family: the last tile of a row (tile 3 TGF), one accumulator, no tile computed unused */
            {
                aie::accum<acc32, 64> s;
                s.from_vector(bv, 0);
                INSTW_MM m0(s);
                for (int c = 0; c < INSTW_NX; c++) {
#pragma chess_prepare_for_pipelining
                    for (int cb = 0; cb < INSTW_XP; cb++) {
                        const aie::vector<int8_t, 64> b = aie::load_v<64>(wp + (c * INSTW_XP + cb) * 64);
                        m0.mac(aie::load_v<64>(xc[c] + cb * INSTW_PITCH + 192 * INSTW_TGF), b);
                    }
                }
                const int t = 3 * INSTW_TGF;
                const aie::vector<int8_t, 64> v = aiednn::micro::requant_s8_64<INSTW_S, INSTW_S1>(m0.to_accum(), mv);
                int8_t *dst = orow + j * INSTW_IPX + 64 * t;
                if (64 * t + 64 <= INSTW_IPX)
                    aie::store_unaligned_v(dst, v, 32);
                else
                    aie::store_unaligned_v(dst, v.extract<32>(0), 32);
            }
#elif INSTW_TREM == 2 /* the last 2 tiles of a row (W 40: tiles 3, 4): a pass of two accumulators, no tile computed unused */
            {
                aie::accum<acc32, 64> s;
                s.from_vector(bv, 0);
                INSTW_MM m0(s), m1(s);
                for (int c = 0; c < INSTW_NX; c++) {
#pragma chess_prepare_for_pipelining
                    for (int cb = 0; cb < INSTW_XP; cb++) {
                        const aie::vector<int8_t, 64> b = aie::load_v<64>(wp + (c * INSTW_XP + cb) * 64);
                        const int8_t *p = xc[c] + cb * INSTW_PITCH + 192 * INSTW_TGF;
                        m0.mac(aie::load_v<64>(p), b);
                        m1.mac(aie::load_v<64>(p + 64), b);
                    }
                }
                const aie::accum<acc32, 64> qs[2] = {m0.to_accum(), m1.to_accum()};
                for (int k = 0; k < 2; k++) {
                    const int t = 3 * INSTW_TGF + k;
                    const aie::vector<int8_t, 64> v = aiednn::micro::requant_s8_64<INSTW_S, INSTW_S1>(qs[k], mv);
                    int8_t *dst = orow + j * INSTW_IPX + 64 * t;
                    if (64 * t + 64 <= INSTW_IPX)
                        aie::store_unaligned_v(dst, v, 32);
                    else
                        aie::store_unaligned_v(dst, v.extract<32>(0), 32);
                }
            }
#elif INSTW_TREM != 0
#error "inst_w: the remainder pass covers 1 or 2 tiles only (NT % 3); other W needs its remainder form"
#endif
#endif
            INSTW_TE(st_mac, t_m)
            aie::release(w);
        }
        INSTW_TS(t_l)
        if (INSTW_ACT && !INSTW_NOCOMP)
            INSTW_LUT_APPLY(orow, INSTW_OPC * INSTW_IPX / 32); /* in place, one row of the block */
        INSTW_TE(st_lut, t_l)
        for (int c = 0; c < INSTW_NX; c++)
            aie::release(x);
#endif
#if defined(INSTW_STAMP) && defined(__chess__)
        if (st_inv == INSTW_STAMP + 1 && r == 0)
            for (int i = 0; i < 32; i++)
                orow[i] = ((const int8_t *)st_keep)[i];
#endif
    }
    INSTW_TS(t_c)
    aie::commit(z);
    INSTW_TE(st_cm, t_c)
    }
#if defined(INSTW_STAMP) && defined(__chess__)
    if (st_inv++ == INSTW_STAMP) {
        st_keep[0] = instw_cyc() - st_in, st_keep[1] = st_gap, st_keep[2] = st_xw, st_keep[3] = st_ww;
        st_keep[4] = st_mac, st_keep[5] = st_lut, st_keep[6] = st_zw, st_keep[7] = st_cm;
    }
    st_out = instw_cyc();
#endif
}
