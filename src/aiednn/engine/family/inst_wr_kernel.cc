/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Instance-generic WIDE 1x1 conv of a YOLO engine layer, PASS FORM: two input rows per weight pass. The sibling of
 * inst_w_kernel.cc (same ports, macro names, data generator and tests) for the 20-px layers whose weight stream is the
 * layer time: inst_w replays the column's weights for every row of the core (5 x per image), this kernel once per ROW
 * PAIR (3 x for 5 rows: rows -1+0, 1+2, 3+4 of the band; the row above the band is loaded and not computed).
 *   x: the logical [CB planes][XR = NR + 1 rows][PITCH] (plane-major: the rows of a plane are contiguous in P8), logical
 *      row L = interior row L - 1, so a block of two rows never leaves the plane. A block = XP planes x 2 rows
 *      (XP * 2 * PITCH <= INSTW_XCAP bytes), NX = CB / XP blocks per row pair, two slots: the next block streams in
 *      under the compute.
 *   w: per column the blocks (c, j) = the packed weights of input chunk c, output plane OPC pm + j (XP * 64 bytes), ONE
 *      round held in the MemTile (.keep) and replayed for every row pair (the data order of INSTW_QFORM=1 with
 *      INSTW_WONCE=1 of inst_w_gen_data.py).
 *   z: the core's ROWS rows x OPC planes x IPX bytes, ONE store block per image.
 * Per (chunk, plane): six accumulator chains (2 rows x 3 tiles of 8 px) share every weight vector read; the partial
 * sums wait in memory between the chunks of a row pair only when NX > 1 (6 vectors per plane, loaded / stored once
 * per chunk boundary), the last chunk requantizes straight into the output block. The SiLU table pass runs per row pair.
 * Geometry defines as inst_w_kernel.cc, plus INSTW_XR (NR + 1) and INSTW_XBASE (BASE - PITCH) as literals (the port
 * shape and the aie_layout pragma take literals). Knobs: INSTW_XCAP (12288), INSTW_XD (2), INSTW_WD (4), INSTW_RING_X,
 * INSTW_LUTB (2: the table's second array at DMb 0x7F400, as inst_w_kernel.cc), INSTW_STAMP=n (the probe of
 * inst_w_kernel.cc: cycle totals of invocation n over the first 32 output bytes of invocation n + 1).
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "inst_w_params.h" // INSTW_S, INSTW_S1, inst_p[MESH][INSTW_PSZ]: per column B, M, SiLU table (layer constants)
#if defined(__chess__) && defined(INSTW_STAMP) /* a timer read in its own call is not moved across a lock acquire (skill aiecoretimerlock) */
__attribute__((noinline)) static unsigned instw_cyc() { return (unsigned)aie::tile::current().cycles(); }
#endif
#if defined(__chess__) && defined(INSTW_LUTB)
#if INSTW_LUTB
static int16_t chess_storage(DMb : 0x7F400) instw_lutcd[512];
#endif
#endif
#if defined(__chess__) || defined(AIE_API_X86EMU_H)
#include "requant.h"  // aiednn micro-kernel: exact requantize (src/aiednn/micro); aie:: is only visible here
typedef aie::mmul<8, 8, 8, int8_t, int8_t> INSTWR_MM;
#define INSTWR_BIAS(s, Bp) { const aie::vector<int32_t, 8> b8 = aie::load_v<8>(Bp); const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8); const aie::vector<int32_t, 32> b32 = aie::concat(b16, b16); (s).from_vector(aie::concat(b32, b32), 0); }
#define INSTWR_MULT(mv, Mp) const aie::vector<int16_t, 8> m8 = aie::load_v<8>(Mp); const aie::vector<int16_t, 16> m16 = aie::concat(m8, m8); const aie::vector<int16_t, 32> m32 = aie::concat(m16, m16); const aie::vector<int16_t, 64> mv = aie::concat(m32, m32);
/* one requantized tile into the output row: 64 bytes, or the 32 real bytes of the last tile of a W % 8 = 4 row */
#define INSTWR_OUT(dst, m, full) { const aie::vector<int8_t, 64> v = aiednn::micro::requant_s8_64<INSTW_S, INSTW_S1>((m).to_accum(), mv); if (full) aie::store_unaligned_v((dst), v, 32); else aie::store_unaligned_v((dst), v.extract<32>(0), 32); }
/* rows a, b (b = a + pitch bytes in the block) of one output plane over the xp input planes of one chunk: six chains,
   one weight vector read per input plane. xa: the block's plane 0 at row a; pstr: bytes from plane to plane in the
   block. first: start from the bias (else from the partial sums ps[6][64]); last: requantize into oa / ob (else store
   the partial sums). full2: the third tile of a row stores 64 bytes (else 32). */
__attribute__((always_inline)) static void instwr_pair(const int8_t *xa, int pitch, int pstr, const int8_t *wq, int xp, const int32_t *Bp, const int16_t *Mp, int32_t *ps, int first, int last, int8_t *oa, int8_t *ob, int full2) {
    aie::accum<acc32, 64> s0, s1, s2, s3, s4, s5;
    if (first) {
        INSTWR_BIAS(s0, Bp); INSTWR_BIAS(s1, Bp); INSTWR_BIAS(s2, Bp); INSTWR_BIAS(s3, Bp); INSTWR_BIAS(s4, Bp); INSTWR_BIAS(s5, Bp);
    } else {
        s0.from_vector(aie::load_v<64>(ps), 0); s1.from_vector(aie::load_v<64>(ps + 64), 0); s2.from_vector(aie::load_v<64>(ps + 128), 0);
        s3.from_vector(aie::load_v<64>(ps + 192), 0); s4.from_vector(aie::load_v<64>(ps + 256), 0); s5.from_vector(aie::load_v<64>(ps + 320), 0);
    }
    INSTWR_MM m0(s0), m1(s1), m2(s2), m3(s3), m4(s4), m5(s5);
    const int8_t *xb = xa + pitch;
    for (int cb = 0; cb < xp; cb++) {
#pragma chess_prepare_for_pipelining
        const aie::vector<int8_t, 64> b = aie::load_v<64>(wq + 64 * cb);
        const int8_t *p = xa + cb * pstr, *q = xb + cb * pstr;
        m0.mac(aie::load_v<64>(p), b); m1.mac(aie::load_v<64>(p + 64), b); m2.mac(aie::load_v<64>(p + 128), b);
        m3.mac(aie::load_v<64>(q), b); m4.mac(aie::load_v<64>(q + 64), b); m5.mac(aie::load_v<64>(q + 128), b);
    }
    if (last) {
        INSTWR_MULT(mv, Mp)
        INSTWR_OUT(oa, m0, 1) INSTWR_OUT(oa + 64, m1, 1) INSTWR_OUT(oa + 128, m2, full2)
        INSTWR_OUT(ob, m3, 1) INSTWR_OUT(ob + 64, m4, 1) INSTWR_OUT(ob + 128, m5, full2)
    } else {
        aie::store_v(ps, m0.to_accum().to_vector<int32_t>(0)); aie::store_v(ps + 64, m1.to_accum().to_vector<int32_t>(0)); aie::store_v(ps + 128, m2.to_accum().to_vector<int32_t>(0));
        aie::store_v(ps + 192, m3.to_accum().to_vector<int32_t>(0)); aie::store_v(ps + 256, m4.to_accum().to_vector<int32_t>(0)); aie::store_v(ps + 320, m5.to_accum().to_vector<int32_t>(0));
    }
}
/* one row (the lone first row of a band with an odd row count): three chains */
__attribute__((always_inline)) static void instwr_one(const int8_t *xa, int pstr, const int8_t *wq, int xp, const int32_t *Bp, const int16_t *Mp, int32_t *ps, int first, int last, int8_t *oa, int full2) {
    aie::accum<acc32, 64> s0, s1, s2;
    if (first) {
        INSTWR_BIAS(s0, Bp); INSTWR_BIAS(s1, Bp); INSTWR_BIAS(s2, Bp);
    } else {
        s0.from_vector(aie::load_v<64>(ps), 0); s1.from_vector(aie::load_v<64>(ps + 64), 0); s2.from_vector(aie::load_v<64>(ps + 128), 0);
    }
    INSTWR_MM m0(s0), m1(s1), m2(s2);
    for (int cb = 0; cb < xp; cb++) {
#pragma chess_prepare_for_pipelining
        const aie::vector<int8_t, 64> b = aie::load_v<64>(wq + 64 * cb);
        const int8_t *p = xa + cb * pstr;
        m0.mac(aie::load_v<64>(p), b); m1.mac(aie::load_v<64>(p + 64), b); m2.mac(aie::load_v<64>(p + 128), b);
    }
    if (last) {
        INSTWR_MULT(mv, Mp)
        INSTWR_OUT(oa, m0, 1) INSTWR_OUT(oa + 64, m1, 1) INSTWR_OUT(oa + 128, m2, full2)
    } else {
        aie::store_v(ps, m0.to_accum().to_vector<int32_t>(0)); aie::store_v(ps + 64, m1.to_accum().to_vector<int32_t>(0)); aie::store_v(ps + 128, m2.to_accum().to_vector<int32_t>(0));
    }
}
#endif
// AIEHLC_KERNEL_PROLOGUE_END

#ifndef INSTW_XD
#define INSTW_XD 2
#endif
#ifndef INSTW_WD
#define INSTW_WD 4
#endif
#ifndef INSTW_RING_X
#define INSTW_RING_X 1
#endif
#ifndef INSTW_XCAP
#define INSTW_XCAP 12288
#endif
#define INSTW_QFORM 1 /* the weight order of the data: (input chunk, output plane) blocks */
#define INSTW_WONCE 1
#define INSTW_ROWS (INSTW_NR / INSTW_MESH)
#define INSTW_OPC (INSTW_CO / INSTW_MESH)
#define INSTW_NT ((INSTW_W + 7) / 8)
#define INSTW_ODD (INSTW_ROWS % 2)
#define INSTW_NG ((INSTW_ROWS + 1) / 2)
#define INSTW_XP (INSTW_XCAP / (2 * INSTW_PITCH))
#define INSTW_NX (INSTW_CB / INSTW_XP)
#define INSTW_WQB (INSTW_XP * 64)
#define INSTW_WSHAPE INSTW_NX * INSTW_OPC * INSTW_WQB
#define INSTW_WTOT (INSTW_NX * INSTW_OPC * INSTW_WQB)
#define INSTW_PSZ ((INSTW_OPC * 48 + 256 + 63) / 64 * 64)
#define INSTW_ZROW (INSTW_OPC * INSTW_IPX)
#define INSTW_FULL2 (64 * INSTW_NT <= INSTW_IPX)

#if INSTW_CO % INSTW_MESH != 0 || INSTW_NR % INSTW_MESH != 0
#error "inst_wr: Cout and the rows must split evenly over the mesh"
#endif
#if INSTW_CB % INSTW_XP != 0
#error "inst_wr: Cin / 8 must be a multiple of the planes of an input block (XCAP / (2 PITCH))"
#endif
#if INSTW_NT != 3 || 64 * INSTW_NT > INSTW_PITCH
#error "inst_wr: rows of three 8-px tiles (W 17 .. 24) inside the pitch: six chains for a row pair"
#endif
#if INSTW_XR != INSTW_NR + 1 || INSTW_XBASE != INSTW_BASE - INSTW_PITCH
#error "inst_wr: INSTW_XR must be NR + 1 and INSTW_XBASE must be BASE - PITCH (logical row L = interior row L - 1)"
#endif
#if INSTW_OPC % 8 != 0
#error "inst_wr: the output planes of a core must be a multiple of eight (the partial sums are eight statics)"
#endif
#if INSTW_WTOT > 491520
#error "inst_wr: the column's weight round is held in the MemTile (at most 491520 B)"
#endif
#if (INSTW_ZROW * 2) % 32 != 0 || (INSTW_ODD && INSTW_ZROW % 32 != 0)
#error "inst_wr: the table pass takes whole 32-byte steps of a row pair (of the lone row)"
#endif

#ifndef INSTW_XPATH /* 1 = the input straight from the shim to the cores of the mesh row (no MemTile stage); 0 = through a MemTile ring of INSTW_RING_X blocks */
#define INSTW_XPATH 0
#endif
#if INSTW_XPATH
#define INSTW_OPTS_X {.depth = INSTW_XD, .share = aie::share::broadcast, .align = 64}
#else
#define INSTW_OPTS_X {.depth = INSTW_XD, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = INSTW_RING_X, .align = 64}
#endif
#define INSTW_OPTS_W {.depth = INSTW_WD, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64}

/* the buffer positions are defines of the build (the aie_layout pragma takes literals only) */
#pragma aie_layout(x, INSTW_XBASE, INSTW_CB:INSTW_PLANE, INSTW_XR:INSTW_PITCH, INSTW_PITCH:1)
#pragma aie_layout(z, INSTW_BASE, INSTW_NR:INSTW_PITCH, INSTW_CO:INSTW_PLANE, INSTW_IPX:1)

/* the aligned loads need every x / w slot of every core 64 B aligned (load_v drops the low address bits) */
#define INSTW_SLOT_AL(o, pm) ((AIEHLC_PLAN_VIEW(o, pm) + AIEHLC_PLAN_OP_SLOT_LO(o, pm)) % 64 == 0 && AIEHLC_PLAN_OP_SLOT_STRIDE(o, pm) % 64 == 0)

__global__ void layer_instw(aie::port<input_window_int8 *, aie::shape<INSTW_CB, INSTW_XR, INSTW_PITCH>> x,
                            aie::port<input_window_int8 *, aie::shape<INSTW_MESH, INSTW_WSHAPE>> w,
                            aie::port<output_window_int8 *, aie::shape<INSTW_NR, INSTW_CO * INSTW_IPX>> z) {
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
    static_assert(INSTW_SLOT_AL(0, 0) && INSTW_SLOT_AL(0, 1) && INSTW_SLOT_AL(0, 2) && INSTW_SLOT_AL(0, 3) && INSTW_SLOT_AL(1, 0) && INSTW_SLOT_AL(1, 1) && INSTW_SLOT_AL(1, 2) && INSTW_SLOT_AL(1, 3), "inst_wr: an x / w plan slot is not 64 B aligned");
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
#if INSTW_NX > 1
    /* the partial sums of a row pair between its chunks, in eight statics (the linker places each static whole: the
       free data memory is a hole below the port buffers and one above them; skill stride2passalign) */
#define INSTW_PSD(n) alignas(64) static int32_t instw_ps##n[INSTW_OPC / 8][6 * 64];
    INSTW_PSD(0) INSTW_PSD(1) INSTW_PSD(2) INSTW_PSD(3) INSTW_PSD(4) INSTW_PSD(5) INSTW_PSD(6) INSTW_PSD(7)
    int32_t *const instw_pst[8] = {instw_ps0[0], instw_ps1[0], instw_ps2[0], instw_ps3[0], instw_ps4[0], instw_ps5[0], instw_ps6[0], instw_ps7[0]};
#define INSTW_PS(j) (instw_pst[(j) / (INSTW_OPC / 8)] + ((j) % (INSTW_OPC / 8)) * 6 * 64)
#else
#define INSTW_PS(j) ((int32_t *)0)
#endif
    INSTW_TS(t_z)
    int8_t *o = aie::store_buffer(z, {INSTW_ROWS * pn, INSTW_OPC * pm * INSTW_IPX}, {INSTW_ROWS, INSTW_OPC * INSTW_IPX}, {.depth = 2, .align = 64});
    INSTW_TE(st_zw, t_z)
    for (int g = 0; g < INSTW_NG; g++) { /* row pair g: the band's rows 2 g - ODD and 2 g - ODD + 1 (row -1 is not computed) */
        const int lone = INSTW_ODD && g == 0;
        const int r1 = 2 * g - INSTW_ODD + 1; /* the pair's second row, within the band */
        int8_t *ob = o + r1 * INSTW_ZROW, *oa = ob - INSTW_ZROW;
        for (int c = 0; c < INSTW_NX; c++) {
            INSTW_TS(t_x)
            const int8_t *xq = aie::load_buffer(x, {c * INSTW_XP, INSTW_ROWS * pn + r1, 0}, {INSTW_XP, 2, INSTW_PITCH}, INSTW_OPTS_X);
            INSTW_TE(st_xw, t_x)
            for (int j = 0; j < INSTW_OPC; j++) { /* output plane OPC pm + j */
                INSTW_TS(t_w)
                const int8_t *wq = aie::load_buffer(w, {pm, (c * INSTW_OPC + j) * INSTW_WQB}, {1, INSTW_WQB}, INSTW_OPTS_W);
                INSTW_TE(st_ww, t_w)
                INSTW_TS(t_m)
                if (lone)
                    instwr_one(xq + INSTW_PITCH, 2 * INSTW_PITCH, wq, INSTW_XP, Bv + 8 * j, Mv + 8 * j, INSTW_PS(j), c == 0, c == INSTW_NX - 1, ob + j * INSTW_IPX, INSTW_FULL2);
                else
                    instwr_pair(xq, INSTW_PITCH, 2 * INSTW_PITCH, wq, INSTW_XP, Bv + 8 * j, Mv + 8 * j, INSTW_PS(j), c == 0, c == INSTW_NX - 1, oa + j * INSTW_IPX, ob + j * INSTW_IPX, INSTW_FULL2);
                INSTW_TE(st_mac, t_m)
                aie::release(w);
            }
            aie::release(x);
        }
        INSTW_TS(t_l)
        if (INSTW_ACT) {
            if (lone)
                INSTW_LUT_APPLY(ob, INSTW_ZROW / 32);
            else
                INSTW_LUT_APPLY(oa, 2 * INSTW_ZROW / 32);
        }
        INSTW_TE(st_lut, t_l)
    }
#if defined(INSTW_STAMP) && defined(__chess__)
    if (st_inv == INSTW_STAMP + 1)
        for (int i = 0; i < 32; i++)
            o[i] = ((const int8_t *)st_keep)[i];
#endif
    INSTW_TS(t_c)
    aie::commit(z);
    INSTW_TE(st_cm, t_c)
#if defined(INSTW_STAMP) && defined(__chess__)
    if (st_inv++ == INSTW_STAMP) {
        st_keep[0] = instw_cyc() - st_in, st_keep[1] = st_gap, st_keep[2] = st_xw, st_keep[3] = st_ww;
        st_keep[4] = st_mac, st_keep[5] = st_lut, st_keep[6] = st_zw, st_keep[7] = st_cm;
    }
    st_out = instw_cyc();
#endif
}
