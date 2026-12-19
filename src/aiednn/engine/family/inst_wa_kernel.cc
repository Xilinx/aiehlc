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
 *   INSTW_ADD   1 = fused residual add (the addend res, a third core input riding the x stream, add3 / inst_c3
 *               form; engine order: requantize, SiLU table, then sat8(rsr(v Av + addend Aa + C, SH))). Build note:
 *               the aiehlc port parser reads __global__ parameters as text and ignores #if: an INSTW_ADD=0 build
 *               must be given the source with the INSTW_ADD blocks removed (inst_wa_strip_add.py); the default is 0.
 *   knobs: INSTW_XD / INSTW_WD (port depths), INSTW_RING_X / INSTW_RING_W (MemTile rings), INSTW_ROWB (rows per
 *   output block), INSTW_WKEEP (weights held in the MemTile for the group; default: when the column's whole weight
 *   stream fits 160 KB), INSTW_XCAP (bytes per input block, 6144)
 *   Data-memory knobs for a wide layer with the add rider (layer 47: x 4 x 6144 + w 2 x 8192 + the rider's 10240 B +
 *   the 6 KB bias / multiplier patterns do not fit the core), default 0 = the kernel as before:
 *   INSTW_SLIM  1 = the patterns of a plane are built in registers when the plane starts (no pattern arrays).
 *   INSTW_WH    1 = the weight block of a plane is taken as two halves (the input chunks 0 .. NX/2 - 1, then the
 *               rest): the weight window is half the size; the stream and its order are the same. Needs one tile
 *               pass per plane (W <= 24) and an even NX; not the Q form.
 * Everything else is derived with #define arithmetic: rows and planes per core, the input chunks of a row (XP planes
 * each, NX chunks held together), the 8-px tiles (NT, three accumulators per pass, TG passes), the weight block of
 * one (row, output plane) = CB * 64 bytes.
 *
 * Input. x: one interior row R = the logical [CB planes][PITCH bytes]; a row is acquired as NX chunks of XP planes
 *   (XP * PITCH <= XCAP bytes each), all held while the row's output planes are computed. The P8 byte of logical
 *   (R, cb, b) is BASE + PITCH R + PLANE cb + b; b < PITCH, px 0..W+1 of the 8 px multiples (pad px read, not stored).
 * Weights. w: per column the block (r, j) = the packed weights of output plane OPC pm + j (CB * 64 bytes), for every
 *   row r of the band: ROWS * OPC blocks per column. Streamed: each block is acquired once per row.
 *   INSTW_WONCE 1: the column's OPC blocks once in the stream ([MESH][OPC * CB * 64]), held in the MemTile (.keep)
 *   and replayed for every row (what the hand-written engine does); 0: ROWS copies, held when they fit 491520 B, else
 *   read from DDR through a MemTile ring for every row.
 * Output. z: the core's ROWS rows x OPC planes x (8 W bytes), in ROWB-row store blocks; the last 8-px tile of a row
 *   stores its W % 8 px (32 B for W = 20).
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "inst_w_params.h" // INSTW_S, INSTW_S1, inst_p[MESH][INSTW_PSZ]: per column B, M, SiLU table (layer constants)
#if defined(__chess__) || defined(AIE_API_X86EMU_H)
#include "requant.h"  // aiednn micro-kernel: exact requantize (src/aiednn/micro); aie:: is only visible here
#endif
#if INSTW_ADD && (defined(__chess__) || defined(AIE_API_X86EMU_H)) /* not in the host front end's parse */
/* the fused add of one output row block of n bytes (after the SiLU table): orow := sat8(rsr(orow Av + a Aa + C, SH)) */
__attribute__((noinline)) static void inst_add_row(int8_t *orow, const int8_t *ar, int n, aie::vector<int16_t, 32> av,
                                                   aie::vector<int16_t, 32> aa, aie::vector<int32_t, 32> cv) {
    for (int i = 0; i < n; i += 32) {
        aie::accum<acc32, 32> ra;
        ra.from_vector(cv, 0);
        ra = aie::mac(ra, aie::load_v<32>(orow + i), av);
        ra = aie::mac(ra, aie::load_unaligned_v<32>(ar + i), aa);
        aie::store_v(orow + i, ra.to_vector<int8_t>(INSTW_ASH));
    }
}
#endif
/* INSTW_LUTB=2 (opt-in, the output is the same): the SiLU table's second array at DMb 0x7F400 (memory bank 3, the free
 * 1 KB under the klog area; never together with klog) and the first alone on the stack. The lookup reads both arrays
 * in one cycle: 0.52 cycle per byte in two 16 KB banks, 0.71 in one (aiehlc_lut8 L on the stack; skill
 * aielutbankconflict). The stack need falls by 1 KB. A link whose buffers or statics hold 0x7F400 fails loudly. */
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
#ifndef INSTW_ADD
#define INSTW_ADD 0
#endif
#if INSTW_WONCE && !INSTW_WKEEP
#error "inst_w: INSTW_WONCE holds the column's blocks in the MemTile (at most 491520 B)"
#endif
#if INSTW_ADD && INSTW_QFORM
#error "inst_w: INSTW_ADD is not in the Q form"
#endif
#ifndef INSTW_SLIM
#define INSTW_SLIM 0
#endif
#ifndef INSTW_WH
#define INSTW_WH 0
#endif
#if (INSTW_SLIM || INSTW_WH) && (INSTW_QFORM || INSTW_NOCOMP)
#error "inst_w: INSTW_SLIM / INSTW_WH are not in the Q form and not with INSTW_NOCOMP"
#endif
#if INSTW_WH && (INSTW_TGF != 1 || INSTW_TREM != 0 || INSTW_NX % 2 != 0)
#error "inst_w: INSTW_WH needs one pass of three tiles per plane and an even number of input chunks"
#endif
#if INSTW_WH /* the weight blocks of one plane and the input chunks each covers */
#define INSTW_WPARTS 2
#else
#define INSTW_WPARTS 1
#endif
#define INSTW_WPB (INSTW_WBLK / INSTW_WPARTS)
#define INSTW_WPC (INSTW_NX / INSTW_WPARTS)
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

#if INSTW_ADD
/* the addend is read in place from its engine P8 buffer, the same geometry as z (planes CO, PLANE stride) */
#pragma aie_layout(res, INSTW_BASE, INSTW_NR:INSTW_PITCH, INSTW_CO:INSTW_PLANE, INSTW_IPX:1)
#ifndef INSTW_RD
#define INSTW_RD 2 /* rider slots (the core chain: rounds x (1 + host chunks) BDs <= 16) */
#endif
#define INSTW_OPTS_R {.depth = INSTW_RD, .stage = aie::stage::memtile_ring}
#endif

/* the aligned loads need every x / w slot of every core 64 B aligned (load_v drops the low address bits) */
#define INSTW_SLOT_AL(o, pm) ((AIEHLC_PLAN_VIEW(o, pm) + AIEHLC_PLAN_OP_SLOT_LO(o, pm)) % 64 == 0 && AIEHLC_PLAN_OP_SLOT_STRIDE(o, pm) % 64 == 0)



__global__ void layer_instw(aie::port<input_window_int8 *, aie::shape<INSTW_NR, INSTW_CB * INSTW_PITCH>> x,
                            aie::port<input_window_int8 *, aie::shape<INSTW_MESH, INSTW_WSHAPE>> w,
#if INSTW_ADD
                            aie::port<input_window_int8 *, aie::shape<INSTW_NR, INSTW_CO * INSTW_IPX>> res,
#endif
                            aie::port<output_window_int8 *, aie::shape<INSTW_NR, INSTW_CO * INSTW_IPX>> z) {
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> INSTW_MM;
    const int pm = aie::program_id(0), pn = aie::program_id(1);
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
#if INSTW_ADD /* the addend constants (inst_wa_gen_data.py: the layer's AV, AA, C, SH) */
    const aie::vector<int16_t, 32> add_av = aie::broadcast<int16_t, 32>((int16_t)INSTW_AV);
    const aie::vector<int16_t, 32> add_aa = aie::broadcast<int16_t, 32>((int16_t)INSTW_AA);
    const aie::vector<int32_t, 32> add_cv = aie::broadcast<int32_t, 32>((int32_t)INSTW_AC);
#endif
#if !INSTW_SLIM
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
#endif
    for (int rb = 0; rb < INSTW_NROWB; rb++) { /* output blocks of ROWB rows of the core's band */
    int8_t *o = aie::store_buffer(z, {INSTW_ROWS * pn + INSTW_ROWB * rb, INSTW_OPC * pm * INSTW_IPX},
                                  {INSTW_ROWB, INSTW_OPC * INSTW_IPX}, {.depth = 2, .align = 64});
    for (int q = 0; q < INSTW_ROWB; q++) {
        const int r = INSTW_ROWB * rb + q;
        const int R = INSTW_ROWS * pn + r;
        int8_t *orow = o + q * INSTW_OPC * INSTW_IPX;
#if INSTW_ADD
        const int8_t *ar = aie::load_buffer(res, {R, INSTW_OPC * pm * INSTW_IPX}, {1, INSTW_OPC * INSTW_IPX}, INSTW_OPTS_R);
#endif
#if INSTW_QFORM
        /* Q form: one input chunk at a time; the weight blocks come q-outer, plane-inner (gen order); the partial sums
           of the planes wait in accs between the chunks */
        for (int c = 0; c < INSTW_NX; c++) {
            const int8_t *xq = aie::load_buffer(x, {R, c * INSTW_XCH}, {1, INSTW_XCH}, INSTW_OPTS_X);
            for (int j = 0; j < INSTW_OPC; j++) {
                const int8_t *wq = aie::load_buffer(w, {pm, ((INSTW_WR(r) * INSTW_NX + c) * INSTW_OPC + j) * INSTW_WQB}, {1, INSTW_WQB}, INSTW_OPTS_W);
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
                aie::release(w);
            }
            aie::release(x);
        }
        if (INSTW_ACT)
            INSTW_LUT_APPLY(orow, INSTW_OPC * INSTW_IPX / 32);
#else
        const int8_t *xc[INSTW_NX];
        for (int c = 0; c < INSTW_NX; c++)
            xc[c] = aie::load_buffer(x, {R, c * INSTW_XCH}, {1, INSTW_XCH}, INSTW_OPTS_X);
        for (int j = 0; j < INSTW_OPC; j++) { /* output plane OPC pm + j */
#if !INSTW_WH
            const int8_t *wp = aie::load_buffer(w, {pm, (INSTW_WR(r) * INSTW_OPC + j) * INSTW_WBLK}, {1, INSTW_WBLK}, INSTW_OPTS_W);
#endif
#if INSTW_SLIM /* the plane's bias / multiplier patterns in registers (no pattern arrays on the stack) */
            const aie::vector<int32_t, 8> pb8 = aie::load_v<8>(Bv + 8 * j);
            const aie::vector<int32_t, 16> pb16 = aie::concat(pb8, pb8);
            const aie::vector<int32_t, 32> pb32 = aie::concat(pb16, pb16);
            const aie::vector<int32_t, 64> bv = aie::concat(pb32, pb32);
            const aie::vector<int16_t, 8> qm8 = aie::load_v<8>(Mv + 8 * j);
            const aie::vector<int16_t, 16> qm16 = aie::concat(qm8, qm8);
            const aie::vector<int16_t, 32> qm32 = aie::concat(qm16, qm16);
            const aie::vector<int16_t, 64> mv = aie::concat(qm32, qm32);
#else
            const aie::vector<int32_t, 64> bv = aie::load_v<64>(bpat[j]);
            const aie::vector<int16_t, 64> mv = aie::load_v<64>(mpat[j]);
#endif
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
#if INSTW_WH /* the plane's weights as two blocks: block wh holds the weights of the input chunks WPC wh .. WPC wh + WPC - 1 */
                for (int wh = 0; wh < INSTW_WPARTS; wh++) {
                    const int8_t *wp = aie::load_buffer(w, {pm, (INSTW_WR(r) * INSTW_OPC + j) * INSTW_WBLK + wh * INSTW_WPB}, {1, INSTW_WPB}, INSTW_OPTS_W);
                    for (int c = 0; c < INSTW_WPC; c++) {
#pragma chess_prepare_for_pipelining
                        for (int cb = 0; cb < INSTW_XP; cb++) {
                            const aie::vector<int8_t, 64> b = aie::load_v<64>(wp + (c * INSTW_XP + cb) * 64);
                            const int8_t *p = xc[INSTW_WPC * wh + c] + cb * INSTW_PITCH + 192 * tg;
                            m0.mac(aie::load_v<64>(p), b);
                            m1.mac(aie::load_v<64>(p + 64), b);
                            m2.mac(aie::load_v<64>(p + 128), b);
                        }
                    }
                    aie::release(w);
                }
#else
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
#endif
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
#if !INSTW_WH
            aie::release(w);
#endif
        }
        if (INSTW_ACT && !INSTW_NOCOMP)
            INSTW_LUT_APPLY(orow, INSTW_OPC * INSTW_IPX / 32); /* in place, one row of the block */
#if INSTW_ADD /* engine order: after the SiLU table: orow := sat8(rsr(orow Av + addend Aa + C, SH)) */
        inst_add_row(orow, ar, INSTW_OPC * INSTW_IPX, add_av, add_aa, add_cv); /* noinline: one copy of the add code (16 KB program memory) */
        aie::release(res);
#endif
        for (int c = 0; c < INSTW_NX; c++)
            aie::release(x);
#endif
    }
    aie::commit(z);
    }
}
