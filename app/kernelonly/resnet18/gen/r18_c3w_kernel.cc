/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * r18_c3w: the WEIGHT-RESIDENT form of a ResNet-18 3x3 stride-1 member of family r18_c3 (16 output channels per core).
 * Same member as the band form (inst_c3_kernel.cc derived by r18_c3_derive.py): same ports x / w / res / z, same P8
 * images in place, one image per launch (the launch group replays it), same TVM (q31) requantize and fused add, same
 * macro names -- so inst_c3_test_m.cc and the chain take it. What differs:
 *   weights  the core's 16 output channels (2 planes) are loaded ONCE per launch, [CB][3 kh][3 kw][2 ct][8 ci][8 co]
 *            (INST3_WCOLS bytes per mesh row; r18_c3_gen_data.py with INST3_WS=1), held in the column's MemTile for
 *            the launch group (.keep), instead of a plane's blocks replayed per output row (INST3_WSTREAM: the band
 *            form moved NROW x the weight bytes per image).
 *   compute  the MAC core of the aiednn template src/aiednn/engine/conv2d/conv3x3_ws16.cc: a PT x 2 register block
 *            (PT px tiles of 8 x the 2 output planes), the kw taps from aligned 64-B loads + shuffle_down_fill, kernel
 *            rows 0-1 and 2 in two loops on the same accumulators; the accumulators start at the bias.
 *   x        a padded row is the whole P8 row of every input plane (INST3_IPX2 = INST3_PITCH: px 0 .. pitch - 1, the
 *            border included), so every tile is two aligned loads; the row is used in its DMA window (ring of 4
 *            on the core: rows y, y + 1, y + 2 held, one in flight), no band copies.
 * Core (pm, pn): planes OPC pm, OPC pm + 1 (OPC = 2), output rows NROW pn .. NROW pn + NROW - 1 (as the band form).
 * The helpers are file-scope statics on lines of their own: the chain prefixes them per member (net_gen3).
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "inst_params.h" // inst_p[MESH][INST3_PSZ]: per column int32 bias[8 OPC], 16 OPC unused bytes, a q31 record per plane
#if defined(__chess__) || defined(AIE_API_X86EMU_H)
#include "requant_q31.h" // aiednn micro-kernel: exact TVM requantize and fused add (src/aiednn/micro)
#endif
// AIEHLC_KERNEL_PROLOGUE_END

#ifndef INST3_ADD
#define INST3_ADD 0
#endif
#ifndef RING_X
#define RING_X 4
#endif
#ifndef INST3_IPX
#define INST3_IPX (INST3_W * 8)
#endif
#ifndef INST3_IPX2
#define INST3_IPX2 INST3_PITCH
#endif
#ifndef INST3_BASE
#define INST3_BASE (INST3_PITCH + 8)
#endif
#ifndef INST3_ROWB
#define INST3_ROWB 1
#endif
#define INST3_NROW (INST3_NR / INST3_MESH)
#define INST3_OPC (INST3_CO / INST3_MESH)
#define INST3_NT ((INST3_W + 7) / 8)
#define INST3_ROWP (64 * INST3_NT)
#define INST3_XW (INST3_CB * INST3_IPX2)
#define INST3_SL (INST3_PITCH / 8) /* slots of a plane row */
#define INST3_KWB (64 * INST3_OPC) /* weight bytes per (cb, kh, kw): OPC planes x 8 x 8 */
#define INST3_KHB (3 * INST3_KWB)
#define INST3_CBB (3 * INST3_KHB)
#define INST3_NBLK (INST3_NROW / INST3_ROWB)
/* AIEDNN_Q31_REC bytes per plane (the header is not visible to the host parse) */
#define INST3_Q31B (INST3_OPC * 144)
#if INST3_Q31B > 256
#define INST3_PSZ ((INST3_OPC * 48 + INST3_Q31B + 63) / 64 * 64)
#else
#define INST3_PSZ ((INST3_OPC * 48 + 256 + 63) / 64 * 64)
#endif
/* the port shape of the weights: rows = mesh columns x INST3_WRF (OPC / 2), cols = INST3_WCF bytes (literal defines:
   the port analysis reads these macros as text) */
#define INST3_WROWS (INST3_MESH * INST3_WRF)
#define INST3_WCOLS INST3_WCF
/* one mesh row's weights (the member test allocates MESH x INST3_WCOL) */
#define INST3_WCOL (INST3_WRF * INST3_WCOLS)

#if INST3_OPC != 2
#error "r18_c3w: 2 output planes per mesh column (a wider layer runs as parts of 64 channels)"
#endif
#if INST3_CB % INST3_WRF != 0 || INST3_WRF * INST3_WCF != INST3_CB * INST3_CBB
#error "r18_c3w: the weights [CB][3][3][2][8][8] of a mesh row as INST3_WRF blocks of CB / WRF input-channel blocks"
#endif
#if INST3_IPX2 != INST3_PITCH || INST3_PITCH % 64 != 0 || INST3_ROWP > INST3_PITCH
#error "r18_c3w: a padded row is the whole P8 row (INST3_IPX2 = INST3_PITCH), whole 64-B tiles"
#endif
#if INST3_ACT
#error "r18_c3w: no activation table (ResNet-18: the requantize clamps)"
#endif
#if INST3_NROW % INST3_ROWB != 0
#error "the output block rows must divide the core's rows (INST3_ROWB)"
#endif

// AIEHLC_KERNEL_PROLOGUE_BEGIN
#if defined(__chess__)
#define INST3_WSMM aie::mmul<8, 8, 8, int8_t, int8_t>
#define INST3_WSV aie::vector<int8_t, 64>
/* tile I of a group's row data (I = PT: the tile after the group, for the kw shifts; LAST: no such tile in the row --
   reuse tile PT - 1: its shifted-in bytes only reach px past W) */
/* (the chain prefixes file-scope statics that start a line: net_gen3 STATIC_FN_RE) */
// clang-format off
template <int I, int PT, bool LAST>
static inline INST3_WSV inst3w_ld(const int8_t *__restrict p, INST3_WSV prev) {
    // clang-format on
    if constexpr (I > PT || (I == PT && LAST))
        return prev;
    else
        return aie::load_v<64>(p + 64 * I);
}
#define INST3_WMAC2(I, A, B0, B1)                                                                                      \
    if constexpr (PT > I) {                                                                                            \
        (c##I##0).mac(A, B0);                                                                                          \
        (c##I##1).mac(A, B1);                                                                                          \
    }
#define INST3_WKH(RP, WP)                                                                                              \
    {                                                                                                                  \
        const INST3_WSV v0 = aie::load_v<64>(RP);                                                                      \
        const INST3_WSV v1 = inst3w_ld<1, PT, LAST>(RP, v0);                                                           \
        const INST3_WSV v2 = inst3w_ld<2, PT, LAST>(RP, v1);                                                           \
        const INST3_WSV v3 = inst3w_ld<3, PT, LAST>(RP, v2);                                                           \
        const INST3_WSV v4 = inst3w_ld<4, PT, LAST>(RP, v3);                                                           \
        {                                                                                                              \
            const INST3_WSV b0 = aie::load_v<64>(WP), b1 = aie::load_v<64>((WP) + 64);                                 \
            INST3_WMAC2(0, v0, b0, b1)                                                                                 \
            INST3_WMAC2(1, v1, b0, b1)                                                                                 \
            INST3_WMAC2(2, v2, b0, b1)                                                                                 \
            INST3_WMAC2(3, v3, b0, b1)                                                                                 \
        }                                                                                                              \
        {                                                                                                              \
            const INST3_WSV b0 = aie::load_v<64>((WP) + 128), b1 = aie::load_v<64>((WP) + 192);                        \
            INST3_WMAC2(0, aie::shuffle_down_fill(v0, v1, 8), b0, b1)                                                  \
            INST3_WMAC2(1, aie::shuffle_down_fill(v1, v2, 8), b0, b1)                                                  \
            INST3_WMAC2(2, aie::shuffle_down_fill(v2, v3, 8), b0, b1)                                                  \
            INST3_WMAC2(3, aie::shuffle_down_fill(v3, v4, 8), b0, b1)                                                  \
        }                                                                                                              \
        {                                                                                                              \
            const INST3_WSV b0 = aie::load_v<64>((WP) + 256), b1 = aie::load_v<64>((WP) + 320);                        \
            INST3_WMAC2(0, aie::shuffle_down_fill(v0, v1, 16), b0, b1)                                                 \
            INST3_WMAC2(1, aie::shuffle_down_fill(v1, v2, 16), b0, b1)                                                 \
            INST3_WMAC2(2, aie::shuffle_down_fill(v2, v3, 16), b0, b1)                                                 \
            INST3_WMAC2(3, aie::shuffle_down_fill(v3, v4, 16), b0, b1)                                                 \
        }                                                                                                              \
    }
/* accumulator (tile I, plane J) -> requantized into the staging row of plane J at px 8 (T0 + I) */
#define INST3_WREQ(I, J)                                                                                               \
    if constexpr (PT > I) {                                                                                            \
        const aie::accum<acc32, 64> r = (c##I##J).to_accum();                                                          \
        aie::store_v(o + J * INST3_ROWP + 64 * (T0 + I), aiednn::micro::requant_q31_s8_32(r.extract<32>(0), kq[J]));   \
        aie::store_v(o + J * INST3_ROWP + 64 * (T0 + I) + 32,                                                          \
                     aiednn::micro::requant_q31_s8_32(r.extract<32>(1), kq[J]));                                       \
    }
/* One accumulator group: px tiles T0 .. T0 + PT - 1 of one output row x the core's 2 planes. r0 / r1 / r2: padded
   rows y, y + 1, y + 2 (CB planes of INST3_PITCH bytes); w: the core's weights; pp: the core's parameter record
   bv: the 2 planes' bias patterns, kq: their requantize constants (expanded once per launch); o: the output
   row [2 planes][IPX] */
template <int T0, int PT>
__attribute__((noinline)) static void inst3w_group(const int8_t *__restrict r0, const int8_t *__restrict r1,
                                                   const int8_t *__restrict r2, const int8_t *const *wq,
                                                   const int32_t *__restrict bv, const aiednn::micro::q31_regs *kq,
                                                   int8_t *__restrict o) {
    constexpr bool LAST = 8 * (T0 + PT) >= INST3_SL;
    aie::accum<acc32, 64> bz0, bz1;
    bz0.from_vector(aie::load_v<64>(bv), 0);
    bz1.from_vector(aie::load_v<64>(bv + 64), 0);
    r0 += 64 * T0;
    r1 += 64 * T0;
    r2 += 64 * T0;
    INST3_WSMM c00(bz0), c01(bz1), c10(bz0), c11(bz1), c20(bz0), c21(bz1), c30(bz0), c31(bz1);
    /* the weights are INST3_WRF blocks of CB / WRF input-channel blocks (wq[0 ..]): each is one pair of loops, kernel
       rows 0-1 then kernel row 2, on the same accumulators */
    for (int hf = 0; hf < INST3_WRF; hf++) {
        const int8_t *__restrict wk = wq[hf];
        const int8_t *__restrict w2 = wk + 2 * INST3_KHB;
        const int8_t *__restrict q2 = r2;
        for (int cb = 0; cb < INST3_CB / INST3_WRF; cb++)
            chess_prepare_for_pipelining chess_loop_range(INST3_CB / INST3_WRF, INST3_CB / INST3_WRF) {
                INST3_WKH(r0, wk)
                INST3_WKH(r1, wk + INST3_KHB)
                r0 += INST3_PITCH;
                r1 += INST3_PITCH;
                wk += INST3_CBB;
            }
        for (int cb = 0; cb < INST3_CB / INST3_WRF; cb++)
            chess_prepare_for_pipelining chess_loop_range(INST3_CB / INST3_WRF, INST3_CB / INST3_WRF) {
                INST3_WKH(q2, w2)
                q2 += INST3_PITCH;
                w2 += INST3_CBB;
            }
        r2 = q2;
    }
    INST3_WREQ(0, 0)
    INST3_WREQ(0, 1)
    INST3_WREQ(1, 0)
    INST3_WREQ(1, 1)
    INST3_WREQ(2, 0)
    INST3_WREQ(2, 1)
    INST3_WREQ(3, 0)
    INST3_WREQ(3, 1)
}
#if INST3_ADD
/* The fused add of the core's OPC plane rows (requantized: [OPC][ROWP], the output row or the staging row) with the
   addend rows (ar: [OPC][IPX]): add_q31_s8_32 of requant_q31.h -- the same operations in the same order -- with its
   constants broadcast once per row and the 32-lane steps of a plane in one pipelined loop (per call the broadcasts cost
   ~25 k cycles per image of the core: counter build ch25p, 2026-12-12). */
__attribute__((noinline)) static void inst3w_addrows(int8_t *__restrict sc, const int8_t *__restrict ar) {
    constexpr int32_t sml = (int32_t)(int16_t)(uint16_t)((uint32_t)INST_CMB_SM & 0xFFFFu),
                      smh = (INST_CMB_SM - sml) >> 16;
    constexpr int32_t rml = (int32_t)(int16_t)(uint16_t)((uint32_t)INST_CMB_RM & 0xFFFFu),
                      rmh = (INST_CMB_RM - rml) >> 16;
    const aie::vector<int32_t, 32> sw0 = aie::broadcast<int32_t, 32>((int32_t)(128 - INST_CMB_SZP) << INST_CMB_SL);
    const aie::vector<int32_t, 32> rw0 = aie::broadcast<int32_t, 32>((int32_t)(128 - INST_CMB_RZR) << INST_CMB_RL);
    const aie::vector<int16_t, 32> sw1 = aie::broadcast<int16_t, 32>((int16_t)(1 << INST_CMB_SL));
    const aie::vector<int16_t, 32> rw1 = aie::broadcast<int16_t, 32>((int16_t)(1 << INST_CMB_RL));
    const aie::vector<int16_t, 32> smlv = aie::broadcast<int16_t, 32>((int16_t)sml),
                                   smhv = aie::broadcast<int16_t, 32>((int16_t)smh);
    const aie::vector<int16_t, 32> rmlv = aie::broadcast<int16_t, 32>((int16_t)rml),
                                   rmhv = aie::broadcast<int16_t, 32>((int16_t)rmh);
    const aie::vector<int32_t, 32> srv = aie::broadcast<int32_t, 32>((int32_t)1 << (INST_CMB_SS - 17));
    const aie::vector<int32_t, 32> rrv = aie::broadcast<int32_t, 32>((int32_t)1 << (INST_CMB_RS - 17));
    const aie::vector<int32_t, 32> c128 = aie::broadcast<int32_t, 32>(128);
#define INST3_ADD32(OFF, RES)                                                                                          \
    {                                                                                                                  \
        aie::accum<acc32, 32> ws, wr;                                                                                  \
        ws.from_vector(sw0, 0);                                                                                        \
        ws = aie::mac(ws, aie::load_v<32>(sc + (OFF)), sw1);                                                           \
        wr.from_vector(rw0, 0);                                                                                        \
        wr = aie::mac(wr, aie::load_v<32>(ar + (OFF)), rw1);                                                           \
        const aie::vector<int32_t, 32> xs = ws.template to_vector<int32_t>(0), xr = wr.template to_vector<int32_t>(0); \
        aie::accum<acc64, 32> ps, pr;                                                                                  \
        ps.from_vector(aie::add(aie::mul(xs, smlv).template to_vector<int32_t>(16), srv), 0);                          \
        ps = aie::mac(ps, xs, smhv);                                                                                   \
        pr.from_vector(aie::add(aie::mul(xr, rmlv).template to_vector<int32_t>(16), rrv), 0);                          \
        pr = aie::mac(pr, xr, rmhv);                                                                                   \
        aie::accum<acc32, 32> tt;                                                                                      \
        tt.from_vector(aie::sub(aie::add(ps.template to_vector<int32_t>(INST_CMB_SS - 16),                             \
                                         pr.template to_vector<int32_t>(INST_CMB_RS - 16)),                            \
                                c128),                                                                                 \
                       0);                                                                                             \
        RES = tt.template to_vector<int8_t>(0);                                                                        \
    }
    /* both planes in one loop (the output row and the addend row are [OPC][IPX] each), two independent 32-lane chains
       per step: one chain is a sequence of dependent multiplies and shifts (latency-bound: ~19 k cycles per image of
       the core with one chain, counter build ch25q) */
    for (int i = 0; i < INST3_OPC * INST3_ROWP; i += 64)
        chess_prepare_for_pipelining chess_loop_range(INST3_OPC * INST3_ROWP / 64, INST3_OPC * INST3_ROWP / 64) {
            aie::vector<int8_t, 32> v0, v1;
            INST3_ADD32(i, v0)
            INST3_ADD32(i + 32, v1)
            aie::store_v(sc + i, v0);
            aie::store_v(sc + i + 32, v1);
        }
}
#endif
#endif
// AIEHLC_KERNEL_PROLOGUE_END

// clang-format off
#if !defined(INST3_NO_XLAYOUT)
#pragma aie_layout(x, 0, INST3_XR:INST3_PITCH, INST3_CB:INST3_PLANE, INST3_IPX2:1)
#endif
#if !defined(INST3_NO_ZLAYOUT)
#pragma aie_layout(z, INST3_BASE, INST3_NR:INST3_PITCH, INST3_CO:INST3_PLANE, INST3_IPX:1)
#endif
// clang-format on
#if INST3_ADD
/* the addend is read in place from its P8 buffer, in PADDED rows: padded row k (k = 0 .. NROW + 1) of the core at
   round k (it rides the x stream: the rider's offsets are affine in the round) */
// clang-format off
#pragma aie_layout(res, 8, INST3_XR:INST3_PITCH, INST3_CO:INST3_PLANE, INST3_IPX:1)
// clang-format on
/* the addend row is copied into arow and released in its round (as the band form: the rider shares the x stream, a
   held addend window stalls it -- board 64 -> 75 us) */
#define INST3_OPTS_R {.depth = 2, .stage = aie::stage::memtile_ring}
#define INST3_RESLOAD(K)                                                                                               \
    aie::load_buffer(res, {INST3_NROW * pn + (K), INST3_OPC * pm * INST3_IPX}, {1, INST3_OPC * INST3_IPX}, INST3_OPTS_R)
/* padded addend row K of the core: copied into arow[K & 1] and released in its round (OPC 2) */
#define INST3_RESCOPY(K)                                                                                               \
    {                                                                                                                  \
        const int8_t *ag = INST3_RESLOAD(K);                                                                           \
        for (int p = 0; p < INST3_OPC; p++)                                                                            \
            for (int k = 0; k < INST3_IPX; k += 32)                                                                    \
                aie::store_v(arow[(K) & 1] + p * INST3_ROWP + k, aie::load_v<32>(ag + p * INST3_IPX + k));             \
        aie::release(res);                                                                                             \
    }
#endif
/* the weights' two core buffers (a halo kernel's window is ping-pong): WRF 1 -- this launch's block and the next one's;
   WRF 2 (128 input channels) -- the two input-channel halves of the block, both held (9.2 KB each: one 18.4 KB block
   double-buffered does not fit beside the plan's x slots, CoreMemAllocator) */
#define INST3_OPTS_W                                                                                                   \
    {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64}
/* x: rows y, y + 1, y + 2 held + one in flight */
#define INST3_OPTS_X                                                                                                   \
    {.depth = 4, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X, .align = 64}

/* the weights are port 0 (the band form's x, w order swapped; net_r18.gen_single swaps the member test's launch and
   arrange calls): the core-memory allocator places the ports in order, and the big weight buffers placed first leave
   the 4-plane form room for its x ring (36.9 KB of weights + 12 KB of x rows + the rest in 64 KB) */
#pragma halo_input_window
__global__ void layer_inst3(aie::port<input_window_int8 *, aie::shape<INST3_WROWS, INST3_WCOLS>> w,
                            aie::port<input_window_int8 *, aie::shape<INST3_XR, INST3_XW>> x,
#if INST3_ADD
                            aie::port<input_window_int8 *, aie::shape<INST3_XR, INST3_CO * INST3_IPX>> res,
#endif
                            aie::port<output_window_int8 *, aie::shape<INST3_NR, INST3_CO * INST3_IPX>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    const int8_t *pp = (const int8_t *)inst_p + pm * INST3_PSZ;
    aie::set_rounding(aie::rounding_mode::floor); /* requant_q31.h: every rounding constant is explicit */
    aie::set_saturation(aie::saturation_mode::saturate);
#if INST3_ADD
#endif
    /* the 2 planes' bias patterns (lane i = px i / 8, channel i % 8) and requantize constants, once per launch */
#if INST3_ROWP != INST3_IPX
    alignas(64) static int8_t sc[INST3_OPC][INST3_ROWP]; /* one output row, requantized, per plane (W % 8 != 0) */
#endif
#if defined(__chess__)
    alignas(64) static int32_t bv[INST3_OPC][64];
    alignas(64) static aiednn::micro::q31_regs kq[INST3_OPC];
    for (int p = 0; p < INST3_OPC; p++) {
        const aie::vector<int32_t, 8> b8 = aie::load_v<8>((const int32_t *)pp + 8 * p);
        const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8);
        const aie::vector<int32_t, 32> b32 = aie::concat(b16, b16);
        aie::store_v(bv[p], aie::concat(b32, b32));
        kq[p] = aiednn::micro::q31_load(pp + INST3_OPC * 48 + p * AIEDNN_Q31_REC);
    }
#endif
    const int8_t *wt = aie::load_buffer(w, {INST3_WRF * pm, 0}, {1, INST3_WCOLS}, INST3_OPTS_W);
    const int8_t *wq[INST3_WRF]; /* the core's INST3_WRF weight blocks, all held for the launch */
    wq[0] = wt;
    for (int q = 1; q < INST3_WRF; q++)
        wq[q] = aie::load_buffer(w, {INST3_WRF * pm + q, 0}, {1, INST3_WCOLS}, INST3_OPTS_W);
#if INST3_ADD /* round 0: addend padded row 0 (the border, unused): acquired and released */
    {
        const int8_t *r0 = INST3_RESLOAD(0);
        (void)r0;
        aie::release(res);
    }
#endif
    const int8_t *ra = aie::load_buffer(x, {INST3_NROW * pn + 0, 0}, {1, INST3_XW}, INST3_OPTS_X);
#if INST3_ADD /* round 1: addend padded row 1 = output row 0's addend */
    alignas(64) static int8_t arow[2][INST3_OPC * INST3_ROWP]; /* addend rows y + 1 (in use), y + 2: [OPC][ROWP] */
    INST3_RESCOPY(1)
#endif
    const int8_t *rb = aie::load_buffer(x, {INST3_NROW * pn + 1, 0}, {1, INST3_XW}, INST3_OPTS_X);
    for (int rbk = 0; rbk < INST3_NBLK; rbk++) {
        int8_t *o = aie::store_buffer(z, {INST3_NROW * pn + INST3_ROWB * rbk, INST3_OPC * pm * INST3_IPX},
                                      {INST3_ROWB, INST3_OPC * INST3_IPX}, {.depth = 2, .align = 64});
        for (int q = 0; q < INST3_ROWB; q++) {
            const int y = INST3_ROWB * rbk + q; /* output row of the core: padded rows y, y + 1, y + 2 */
#if INST3_ADD                                   /* rider round y + 2 (before the host's row): padded addend row y + 2 */
            INST3_RESCOPY(y + 2)
#endif
            const int8_t *rc = aie::load_buffer(x, {INST3_NROW * pn + y + 2, 0}, {1, INST3_XW}, INST3_OPTS_X);
            int8_t *orow = o + q * INST3_OPC * INST3_IPX;
#if INST3_ROWP == INST3_IPX /* whole 8-px tiles: requantized straight into the output row */
            int8_t *dst = orow;
#else
            int8_t *dst = &sc[0][0];
#endif
#if defined(__chess__)
            if constexpr (INST3_NT <= 4) {
                inst3w_group<0, INST3_NT>(ra, rb, rc, wq, &bv[0][0], kq, dst);
            } else {
                inst3w_group<0, 4>(ra, rb, rc, wq, &bv[0][0], kq, dst);
                inst3w_group<4, INST3_NT - 4>(ra, rb, rc, wq, &bv[0][0], kq, dst);
            }

#endif
#if INST3_ADD && defined(__chess__)
            inst3w_addrows(dst, arow[(y + 1) & 1]);
#endif
#if INST3_ROWP != INST3_IPX /* W not whole 8-px tiles: the staged row's px 0 .. W - 1 of each plane */
            for (int p = 0; p < INST3_OPC; p++)
                for (int i = 0; i < INST3_IPX; i += 32)
                    aie::store_v(orow + p * INST3_IPX + i, aie::load_v<32>(sc[p] + i));
#endif
            aie::release(x);
            ra = rb;
            rb = rc;
#if INST3_ADD /* the addend row of this output row is done: row y + 2 becomes the one in use */
#endif
        }
        aie::commit(z);
    }
    aie::release(x);
    aie::release(x);
#if INST3_ADD /* padded addend row NROW + 1 (the bottom border of the core's rows, unused) */
#endif
    for (int q = 0; q < INST3_WRF; q++)
        aie::release(w);
}
