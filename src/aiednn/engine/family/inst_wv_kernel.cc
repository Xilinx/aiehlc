/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * ONE-LAUNCH wide 1x1 conv (inst_wv): every output plane of a wide YOLO engine layer (Cin above 256, stride 1, no
 * fused add; SiLU or none) in one launch, on the engine's own P8 buffers, in place. The mesh splits the image's rows
 * over the mesh rows and the output planes over the mesh columns: each core computes OPC = CO / MESH planes of
 * ROWS = NR / MESH rows. Wide sibling of inst_cv_kernel.cc (the dataflow of p8w_s5_kernel.cc, generalised). The
 * geometry and the knobs are --defines of the build; inst_wv_defs.py prints them for one layer.
 *   INSTW_CB     input planes (Cin / 8)            INSTW_CO    output planes (Cout / 8, all of them in one launch)
 *   INSTW_NR     interior rows (H)                 INSTW_W     interior px per row (W)
 *   INSTW_ACT    1 = SiLU table, 0 = none          INSTW_MESH  mesh rows = columns (4)
 *   INSTW_IPX, INSTW_PITCH, INSTW_PLANE, INSTW_BASE   buffer positions (the aie_layout pragma needs literals;
 *                the test checks them against the arithmetic below)
 *   knobs: INSTW_QFORM  0 = non-Q form (default): whole input row, no partial sums; 1 = Q form: the row in NX chunks
 *                       of XP planes, the partial sums of the core's planes wait in accsA / accsB between chunks
 *          INSTW_XROW   non-Q: 1 = the whole row as one input block (default); 0 = NX chunk blocks, all held (XD >= NX)
 *          INSTW_XD / INSTW_WD   port depths (input / weight); INSTW_RING_X / INSTW_RING_W  MemTile rings
 *          INSTW_ROWB   rows per output block (default 1); INSTW_XCAP  bytes per input chunk (6144)
 *          INSTW_RESW   Q form: the column's weights resident once (one block for the launch)
 *          INSTW_WKEEP  weights held in the MemTile for the launch (default: when the column's stream fits 491520 B)
 * Non-Q form. x: one interior row R = the logical [CB planes][PITCH bytes]; the P8 byte of logical (R, cb, b) is
 *   BASE + PITCH R + PLANE cb + b. w: per column the block (r, j) = the packed weights of output plane OPC pm + j
 *   (CB * 64 bytes, mmul order), for every row r of the band (ROWS * OPC blocks per column, each acquired once).
 *   The first PWIN bytes of the column's stream hold the parameter block (B int32 x 8 per plane, M int16 x 8, SiLU
 *   table); PSZ = OPC * 48 + 256 rounded up to 64 bytes. PWIN = one weight block.
 * Q form. x: NX chunks per row (XP * PITCH <= XCAP bytes each), one held at a time. w: block (r, chunk, j) of
 *   WQB = XP * 64 bytes (>= PSZ: the port has one window size, and the parameter block shares it). PWIN = WQB.
 * Output. z: the core's ROWS rows x OPC planes x (8 W bytes), in ROWB-row store blocks; the last 8-px tile of a row
 *   stores its W % 8 px (32 B for W = 20).
 * Probes (build defines for timing or diagnosis; the output is WRONG with these, except where stated):
 *   INSTW_COPY=1   Q form: the data path only (chunk loads, output stores; no MAC, no requantize, no accs)
 *   INSTW_NOCOMP=1 non-Q: adds the weights and an x tile instead of the MAC (checks the stores only)
 *   INSTW_MACCB=n  MAC blocks per chunk (default XP, all of them)
 *   INSTW_NA=n     Q form: planes whose partial sums sit in accsA (default 2; the rest in accsB)
 *   INSTW_NO_XLAYOUT / INSTW_NO_ZLAYOUT   leave the aie_layout pragmas out (placement by the compiler)
 *   Opt-in speed knobs (default 0 = the kernel as before; the output is the same):
 *   INSTW_XREL=1   non-Q whole-row form: the input row is released BEFORE the SiLU table pass of its output row, so the
 *                  next row streams in while the table runs (the row buffer is single: nothing else overlaps its load)
 *   INSTW_LUTB=1   the table's second array at DMb 0x7F400 (the free 1 KB under the klog area, memory bank 3) instead of
 *                  beside the first on the stack (bank 0): the lookup reads both in one cycle (aiehlc_lut8.h, trap 3)
 *   INSTW_XINT=1   the input blocks carry the interior bytes of a plane row only (IPX instead of PITCH per plane: no pad
 *                  columns streamed or held; W a multiple of 8). The row is 9 % (80 px) / 17 % (40 px) smaller.
 *   INSTW_XROW=0 with INSTW_XD = NX + n: the row as NX chunk blocks, all held; the n spare buffers take the first chunks
 *                  of the NEXT row while this one is computed (the port depth is at most 4). INSTW_XREL applies too.
 *   INSTW_LUTB=2   as 1, and the first array alone on the stack (the unused copy of the second is not allocated: the
 *                  kernel's stack need falls by 1 KB)
 *   INSTW_LUTP=n   non-Q: the table pass per n output planes right after their requantize (instead of once per row
 *                  after the last plane): it runs while the next weight block streams in. n * IPX / 32 a multiple of 4.
 *   INSTW_WONCE=1  the column's weight stream is ONE round (the parameter window, then the core's weight blocks once),
 *                  held in the MemTile (.keep) and replayed for every row of the band, as the hand-written engine does:
 *                  no weight byte is read from DDR after the first launch. The kernel loads the round's parameter
 *                  window per row (rows after the first release it at once: the DMA program is one affine walk).
 *   INSTW_STAMP=n  klog cycle totals of invocation n of every core (TOT, XLD x wait, WLD w wait, MAC, LUT, ZST z wait,
 *                  ZCM commit); the timer is read in a noinline call (an inline read is scheduled across the lock
 *                  acquire and the wait lands in the next interval). Output unchanged; not together with INSTW_LUTB
 *                  beyond ~120 klog entries (the klog ring starts at 0x7F800).
 *   INSTW_STAMPL=1 with INSTW_STAMPO (non-Q form): the commit word (ZCM) holds the table-pass cycles of the ODD store
 *                  blocks alone (the second output buffer): which of the two output buffers shares a memory bank with a table
 *   INSTW_STAMPO=n the same totals without klog (probe; GOLDEN fails by design in one image): 8 words (TOT, GAP = the
 *                  go-lock idle since the previous invocation ended, XLD, WLD, MAC, LUT, ZST, ZCM) of invocation n,
 *                  written over the first 32 output bytes of the core in invocation n + 1; the test prints them.
 *                  ZH 1 or the Q form only. Works with INSTW_LUTB.
 *   The test-only probes INSTW_REARM, INSTW_RUN_PASSES, INSTW_REV and INSTW_SHARED_W are in inst_wv_test.cc.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "inst_wv_params.h" // INSTW_S, INSTW_S1 (layer constants); the per column B, M, SiLU table is in the w stream
#if defined(__chess__) || defined(AIE_API_X86EMU_H)
#include "requant.h"  // aiednn micro-kernel: exact requantize (src/aiednn/micro); aie:: is only visible here
#endif
#if defined(__chess__) && (defined(INSTW_STAMP) || defined(INSTW_STAMPO))
__attribute__((noinline)) static unsigned instw_cyc() { return (unsigned)aie::tile::current().cycles(); }
#endif
#if defined(__chess__) && defined(INSTW_LUTB)
#if INSTW_LUTB
static int16_t chess_storage(DMb : 0x7F400) instw_lutcd[512];
#endif
#endif
// AIEHLC_KERNEL_PROLOGUE_END

#ifndef INSTW_XD
#define INSTW_XD 1
#endif
#ifndef INSTW_WD
#define INSTW_WD 2
#endif
#ifndef INSTW_RING_X
#define INSTW_RING_X 1
#endif
#ifndef INSTW_RING_W
#define INSTW_RING_W 1
#endif
#ifndef INSTW_ROWB
#define INSTW_ROWB 1
#endif
#ifndef INSTW_XCAP
#define INSTW_XCAP 6144
#endif
#ifndef INSTW_NOCOMP
#define INSTW_NOCOMP 0
#endif
#ifndef INSTW_XREL
#define INSTW_XREL 0
#endif
#ifndef INSTW_LUTB
#define INSTW_LUTB 0
#endif
#ifndef INSTW_XINT
#define INSTW_XINT 0
#endif
#ifndef INSTW_LUTP
#define INSTW_LUTP 0
#endif
#ifndef INSTW_WONCE
#define INSTW_WONCE 0
#endif
#if INSTW_WONCE
#define INSTW_WR(r) 0 /* the round of row r in the column's stream: one round, replayed */
#else
#define INSTW_WR(r) r
#endif
#if INSTW_XINT
#define INSTW_XW INSTW_IPX
#else
#define INSTW_XW INSTW_PITCH
#endif
#if INSTW_LUTB == 2 && defined(__chess__)
#define INSTW_LUT_APPLY(d, n) aiehlc_lut8_apply_at(instw_lutab, instw_lutcd, d, n)
#elif INSTW_LUTB && defined(__chess__)
#define INSTW_LUT_APPLY(d, n) aiehlc_lut8_apply_at(L.ab, instw_lutcd, d, n)
#else
#define INSTW_LUT_APPLY(d, n) aiehlc_lut8_apply(L, d, n)
#endif
#define INSTW_ROWS (INSTW_NR / INSTW_MESH)
#define INSTW_OPC (INSTW_CO / INSTW_MESH)
/* ZH: z store blocks per row of the non-Q form (1 = one block of all OPC planes; 2 = two blocks of OPC/2 planes, the
   z buffers halve: layer 20's 16 planes need it to fit the data memory). Q form: ZH must be 1. */
#ifndef INSTW_ZH
#define INSTW_ZH 1
#endif
#define INSTW_OPCH (INSTW_OPC / INSTW_ZH)
#if INSTW_OPC % INSTW_ZH != 0
#error "inst_wv: INSTW_ZH must divide the planes per core"
#endif
#if INSTW_ZH > 1 && (INSTW_QFORM || !INSTW_XROW || INSTW_ROWB != 1)
#error "inst_wv: INSTW_ZH > 1 needs the non-Q whole-row form with ROWB 1"
#endif
#define INSTW_NT ((INSTW_W + 7) / 8)
#define INSTW_TG ((INSTW_NT + 2) / 3)
#define INSTW_TGF (INSTW_NT / 3)
#define INSTW_TREM (INSTW_NT % 3)
#define INSTW_XP (INSTW_XCAP / INSTW_PITCH)
#define INSTW_NX (INSTW_CB / INSTW_XP)
#define INSTW_XCH (INSTW_XP * INSTW_XW)
#define INSTW_WBLK (INSTW_CB * 64)
#ifndef INSTW_RESW
#define INSTW_RESW 0
#endif
#if INSTW_RESW || INSTW_WONCE
#define INSTW_WTOT (INSTW_PWIN + INSTW_OPC * INSTW_NX * INSTW_WQB) /* RESW: parameter window + the weights once */
#else
#if INSTW_QFORM /* the port shape must be a constant: no ternary here (the front end cannot fold it) */
#define INSTW_WTOT (INSTW_PWIN + INSTW_ROWS * INSTW_OPC * INSTW_NX * INSTW_WQB) /* window + the Q blocks */
#else
#define INSTW_WTOT (INSTW_PWIN + INSTW_ROWS * INSTW_OPC * INSTW_WBLK) /* window + the weight blocks */
#endif
#endif
#ifndef INSTW_WKEEP
#define INSTW_WKEEP (INSTW_WTOT <= 491520)
#endif
#define INSTW_PSZ ((INSTW_OPC * 48 + 256 + 63) / 64 * 64)
#define INSTW_NROWB (INSTW_ROWS / INSTW_ROWB)
#ifndef INSTW_QFORM
#define INSTW_QFORM 0
#endif
/* Q form: the weight block of one (input chunk, output plane): XP blocks of 64 B; the test refuses XP * 64 < PSZ
   (the parameter block shares the one port window; inst_wv_defs.py picks the chunk size) */
#define INSTW_WQB (INSTW_XP * 64)
/* the port has one window size: the Q weight block, or the non-Q weight block (the first PSZ bytes: the parameters) */
#if INSTW_QFORM /* the port has one window size: the Q weight block (padded to hold the parameter block) */
#define INSTW_PWIN INSTW_WQB
#else
#define INSTW_PWIN INSTW_WBLK
#endif
#if INSTW_RESW && !INSTW_QFORM
#error "inst_wv: INSTW_RESW needs the Q form"
#endif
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
#if INSTW_XINT && 64 * INSTW_NT > INSTW_IPX
#error "inst_wv: INSTW_XINT needs W a multiple of 8 (the 8-px tiles of a row would read past the interior)"
#endif
#if INSTW_LUTP && (INSTW_QFORM || INSTW_ZH != 1 || INSTW_OPC % INSTW_LUTP != 0 || (INSTW_LUTP * INSTW_IPX / 32) % 4 != 0)
#error "inst_wv: INSTW_LUTP needs the non-Q form with ZH 1, must divide the planes per core, and LUTP * IPX / 32 must be a multiple of 4"
#endif

#ifndef INSTW_COPY
#define INSTW_COPY 0
#endif
#ifndef INSTW_XROW
#define INSTW_XROW 1
#endif
#ifndef INSTW_MACCB /* timing probe: MAC blocks per chunk (default XP = all; less = wrong output) */
#define INSTW_MACCB INSTW_XP
#endif
#ifndef INSTW_NA
#define INSTW_NA 2 /* planes whose partial sums sit in accsA */
#endif
#if (defined(INSTW_STAMP) || defined(INSTW_STAMPO)) && defined(__chess__)
#define INSTW_TS(t) const unsigned t = instw_cyc();
#define INSTW_TE(v, t) v += instw_cyc() - t;
#else
#define INSTW_TS(t)
#define INSTW_TE(v, t)
#endif
#define INSTW_ACC(j, t) ((j) < INSTW_NA ? accsA[(j)][(t)] : accsB[(j) - INSTW_NA][(t)])
#define INSTW_OPTS_X {.depth = INSTW_XD, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = INSTW_RING_X, .align = 64}
#define INSTW_OPTS_WR {.depth = 1, .resident = true, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 1, .align = 64}
#if INSTW_WKEEP
#define INSTW_OPTS_W {.depth = INSTW_WD, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64}
#else
#define INSTW_OPTS_W {.depth = INSTW_WD, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = INSTW_RING_W, .align = 64}
#endif

/* the buffer positions are defines of the build (the aie_layout pragma takes literals only) */
#if !defined(INSTW_NO_XLAYOUT)
#if INSTW_XINT
#pragma aie_layout(x, INSTW_BASE, INSTW_NR:INSTW_PITCH, INSTW_CB:INSTW_PLANE, INSTW_IPX:1)
#else
#pragma aie_layout(x, INSTW_BASE, INSTW_NR:INSTW_PITCH, INSTW_CB:INSTW_PLANE, INSTW_PITCH:1)
#endif
#endif
#if !defined(INSTW_NO_ZLAYOUT)
#pragma aie_layout(z, INSTW_BASE, INSTW_NR:INSTW_PITCH, INSTW_CO:INSTW_PLANE, INSTW_IPX:1)
#endif

/* the aligned loads need every x / w slot of every core 64 B aligned (load_v drops the low address bits) */
#define INSTW_SLOT_AL(o, pm) ((AIEHLC_PLAN_VIEW(o, pm) + AIEHLC_PLAN_OP_SLOT_LO(o, pm)) % 64 == 0 && AIEHLC_PLAN_OP_SLOT_STRIDE(o, pm) % 64 == 0)


__global__ void layer_instw(aie::port<input_window_int8 *, aie::shape<INSTW_NR, INSTW_CB * INSTW_XW>> x,
                            aie::port<input_window_int8 *, aie::shape<INSTW_MESH, INSTW_WTOT>> w,
                            aie::port<output_window_int8 *, aie::shape<INSTW_NR, INSTW_CO * INSTW_IPX>> z) {
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> INSTW_MM;
    const int pm = aie::program_id(0), pn = aie::program_id(1);
#if (defined(INSTW_STAMP) || defined(INSTW_STAMPO)) && defined(__chess__)
    static int st_inv = 0;
    unsigned c_x = 0, c_w = 0, c_m = 0, c_l = 0, c_z = 0, c_c = 0, c_t = 0;
#endif
#if defined(INSTW_STAMPO) && defined(__chess__)
    static unsigned st_keep[8], st_out;
#ifdef INSTW_STAMPL
    unsigned st_lodd = 0;
#endif
    const unsigned st_gap = instw_cyc() - st_out;
#endif
    INSTW_TS(t_all)
#if defined(__chess__) && defined(AIEHLC_PLAN_OP_SLOT_LO)
    static_assert(INSTW_SLOT_AL(0, 0) && INSTW_SLOT_AL(0, 1) && INSTW_SLOT_AL(0, 2) && INSTW_SLOT_AL(0, 3) && INSTW_SLOT_AL(1, 0) && INSTW_SLOT_AL(1, 1) && INSTW_SLOT_AL(1, 2) && INSTW_SLOT_AL(1, 3), "inst_w: an x / w plan slot is not 64 B aligned");
#endif
#if INSTW_RESW
    /* RESW: the column's whole stream (parameters, then the core's weights once) is one resident block */
    const int8_t *pp = aie::load_buffer(w, {pm, 0}, {1, INSTW_WTOT}, INSTW_OPTS_WR);
    const int8_t *wres = pp + INSTW_PWIN;
#else
    alignas(64) static int8_t prm[INSTW_PSZ]; /* static: data memory, not the 3 KB stack (the stack need is ~3.2 KB at 16 planes) */
    {
        const int8_t *win = aie::load_buffer(w, {pm, 0}, {1, INSTW_PWIN}, INSTW_OPTS_W);
        for (int k = 0; k < INSTW_PSZ / 64; k++)
            aie::store_v(prm + 64 * k, aie::load_v<64>(win + 64 * k));
        aie::release(w);
    }
    const int8_t *pp = prm;
#endif
    const int32_t *Bv = (const int32_t *)(pp);
    const int16_t *Mv = (const int16_t *)(pp + INSTW_OPC * 32);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
#if INSTW_LUTB == 2 && defined(__chess__)
    alignas(64) int16_t instw_lutab[512];
    aiehlc_lut8_set_at(instw_lutab, instw_lutcd, pp + INSTW_OPC * 48);
#else
    aiehlc_lut8 L;
#endif
#if INSTW_LUTB == 2 && defined(__chess__)
#elif INSTW_LUTB && defined(__chess__)
    aiehlc_lut8_set_at(L.ab, instw_lutcd, pp + INSTW_OPC * 48);
#else
    aiehlc_lut8_set(L, pp + INSTW_OPC * 48);
#endif
    /* the 8-channel bias / multiplier of each plane repeated 8 times (lane i = pixel i / 8, channel i % 8), by concat */
#if INSTW_QFORM && !INSTW_COPY
    /* Q form: partial sums of every plane of the core, in two arrays: DMb has two free gaps (the 20 KB array does not
       fit the one contiguous gap left by the resident weights); planes 0 .. NA-1 in accsA, the rest in accsB */
    alignas(64) static int32_t accsA[INSTW_NA][INSTW_NT][64];
    alignas(64) static int32_t accsB[INSTW_OPC - INSTW_NA][INSTW_NT][64];
#endif
    for (int rb = 0; rb < INSTW_NROWB; rb++) { /* output blocks of ROWB rows of the core's band */
#if INSTW_ZH > 1 && !INSTW_QFORM
    int8_t *o = 0; /* ZH > 1: the store block of each row half is acquired in the row loop below */
#else
    INSTW_TS(t_z)
    int8_t *o = aie::store_buffer(z, {INSTW_ROWS * pn + INSTW_ROWB * rb, INSTW_OPC * pm * INSTW_IPX},
                                  {INSTW_ROWB, INSTW_OPC * INSTW_IPX}, {.depth = 2, .align = 64});
    INSTW_TE(c_z, t_z)
#endif
    for (int q = 0; q < INSTW_ROWB; q++) {
        const int r = INSTW_ROWB * rb + q;
        const int R = INSTW_ROWS * pn + r;
#if INSTW_ZH > 1 && !INSTW_QFORM
        int8_t *orow = 0;
#else
        int8_t *orow = o + q * INSTW_OPC * INSTW_IPX;
#endif
#if INSTW_QFORM
        /* Q form: one input chunk at a time; the weight blocks come q-outer, plane-inner (gen order); the partial sums
           of the planes wait in accs between the chunks */
#if INSTW_WONCE && !INSTW_RESW
        if (r > 0) { /* the replayed round opens with the parameter window: take it and let it go */
            (void)aie::load_buffer(w, {pm, 0}, {1, INSTW_PWIN}, INSTW_OPTS_W);
            aie::release(w);
        }
#endif
        for (int c = 0; c < INSTW_NX; c++) {
            INSTW_TS(t_x)
            const int8_t *xq = aie::load_buffer(x, {R, c * INSTW_XCH}, {1, INSTW_XCH}, INSTW_OPTS_X);
            INSTW_TE(c_x, t_x)
            for (int j = 0; j < INSTW_OPC; j++) {
#if INSTW_RESW
                const int8_t *wq = wres + (c * INSTW_OPC + j) * INSTW_WQB;
#else
                INSTW_TS(t_w)
                const int8_t *wq = aie::load_buffer(w, {pm, INSTW_PWIN + ((INSTW_WR(r) * INSTW_NX + c) * INSTW_OPC + j) * INSTW_WQB}, {1, INSTW_WQB}, INSTW_OPTS_W);
                INSTW_TE(c_w, t_w)
#endif
                INSTW_TS(t_m)
                /* Q MAC of this (chunk c, plane j): c == 0 starts the partial sums at the bias, the others reload
                   them from accs; the last chunk requantizes into the output row (inline: the prologue cannot hold
                   AIE API code on this front end) */
#if INSTW_COPY /* timing probe: the data path only (x chunk loads, output stores); no MAC, no requantize, no accs */
                {
                    int8_t *orow_j = orow + j * INSTW_IPX;
                    for (int t = 0; t < INSTW_NT; t++)
                        aie::store_v(orow_j + 64 * t, aie::load_v<64>(xq + (j % INSTW_XP) * INSTW_XW + 64 * t));
                }
#else
                {
                    int8_t *orow_j = orow + j * INSTW_IPX;
                    /* the 8-channel bias / multiplier of plane j repeated 8 times (lane i = px i / 8, channel i % 8) */
                    const aie::vector<int32_t, 8> b8 = aie::load_v<8>(Bv + 8 * j);
                    const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8);
                    const aie::vector<int32_t, 32> b32 = aie::concat(b16, b16);
                    const aie::vector<int32_t, 64> bv = aie::concat(b32, b32);
                    const aie::vector<int16_t, 8> m8 = aie::load_v<8>(Mv + 8 * j);
                    const aie::vector<int16_t, 16> m16 = aie::concat(m8, m8);
                    const aie::vector<int16_t, 32> m32 = aie::concat(m16, m16);
                    const aie::vector<int16_t, 64> mv = aie::concat(m32, m32);
                    for (int tg = 0; tg < INSTW_TGF; tg++) {
                        aie::accum<acc32, 64> s0, s1, s2;
                        if (c == 0) {
                            s0.from_vector(bv, 0), s1.from_vector(bv, 0), s2.from_vector(bv, 0);
                        } else {
                            s0.from_vector(aie::load_v<64>(INSTW_ACC(j, 3 * tg)), 0);
                            s1.from_vector(aie::load_v<64>(INSTW_ACC(j, 3 * tg + 1)), 0);
                            s2.from_vector(aie::load_v<64>(INSTW_ACC(j, 3 * tg + 2)), 0);
                        }
                        INSTW_MM m0(s0), m1(s1), m2(s2);
                        for (int cb = 0; cb < INSTW_MACCB; cb++) {
#pragma chess_prepare_for_pipelining
                            const aie::vector<int8_t, 64> b = aie::load_v<64>(wq + 64 * cb);
                            const int8_t *p = xq + cb * INSTW_XW + 192 * tg;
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
                                aie::store_v(INSTW_ACC(j, t), qs[k].to_vector<int32_t>(0));
                            }
                        }
                    }
#if INSTW_TREM == 1 /* W 80 family: the last tile of a row (tile 3 TGF), one accumulator */
                    {
                        aie::accum<acc32, 64> s0;
                        if (c == 0) {
                            s0.from_vector(bv, 0);
                        } else {
                            s0.from_vector(aie::load_v<64>(INSTW_ACC(j, 3 * INSTW_TGF)), 0);
                        }
                        INSTW_MM m0(s0);
                        for (int cb = 0; cb < INSTW_MACCB; cb++) {
#pragma chess_prepare_for_pipelining
                            const aie::vector<int8_t, 64> b = aie::load_v<64>(wq + 64 * cb);
                            m0.mac(aie::load_v<64>(xq + cb * INSTW_XW + 192 * INSTW_TGF), b);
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
                            aie::store_v(INSTW_ACC(j, t), q0.to_vector<int32_t>(0));
                        }
                    }
#elif INSTW_TREM == 2 /* the last 2 tiles of a row (W 40): a pass of two accumulators */
                    {
                        aie::accum<acc32, 64> s0, s1;
                        if (c == 0) {
                            s0.from_vector(bv, 0), s1.from_vector(bv, 0);
                        } else {
                            s0.from_vector(aie::load_v<64>(INSTW_ACC(j, 3 * INSTW_TGF)), 0);
                            s1.from_vector(aie::load_v<64>(INSTW_ACC(j, 3 * INSTW_TGF + 1)), 0);
                        }
                        INSTW_MM m0(s0), m1(s1);
                        for (int cb = 0; cb < INSTW_MACCB; cb++) {
#pragma chess_prepare_for_pipelining
                            const aie::vector<int8_t, 64> b = aie::load_v<64>(wq + 64 * cb);
                            const int8_t *p = xq + cb * INSTW_XW + 192 * INSTW_TGF;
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
                                aie::store_v(INSTW_ACC(j, t), qs[k].to_vector<int32_t>(0));
                            }
                        }
                    }
#elif INSTW_TREM != 0
#error "inst_w: the Q form remainder pass covers 1 or 2 tiles only (NT % 3)"
#endif
                }
#endif
                INSTW_TE(c_m, t_m)
#if !INSTW_RESW
                aie::release(w);
#endif
            }
            aie::release(x);
        }
        INSTW_TS(t_l)
        if (INSTW_ACT)
            INSTW_LUT_APPLY(orow, INSTW_OPC * INSTW_IPX / 32);
        INSTW_TE(c_l, t_l)
#else
        const int8_t *xc[INSTW_NX];
#if INSTW_XROW /* the whole row of all chunks as ONE block (a core port holds 1 or 2 buffers) */
        INSTW_TS(t_x)
        const int8_t *xrow = aie::load_buffer(x, {R, 0}, {1, INSTW_CB * INSTW_XW}, INSTW_OPTS_X);
        INSTW_TE(c_x, t_x)
        for (int c = 0; c < INSTW_NX; c++)
            xc[c] = xrow + c * INSTW_XCH;
#else
        for (int c = 0; c < INSTW_NX; c++)
            xc[c] = aie::load_buffer(x, {R, c * INSTW_XCH}, {1, INSTW_XCH}, INSTW_OPTS_X);
#endif
#if INSTW_WONCE
        if (r > 0) { /* the replayed round opens with the parameter window: take it and let it go */
            (void)aie::load_buffer(w, {pm, 0}, {1, INSTW_PWIN}, INSTW_OPTS_W);
            aie::release(w);
        }
#endif
#if INSTW_ZH > 1
        for (int hz = 0; hz < INSTW_ZH; hz++) { /* one z store block per plane half: planes hz * OPCH .. */
        int8_t *oh = aie::store_buffer(z, {R, (INSTW_OPC * pm + hz * INSTW_OPCH) * INSTW_IPX},
                                       {1, INSTW_OPCH * INSTW_IPX}, {.depth = 2, .align = 64});
        orow = oh - hz * INSTW_OPCH * INSTW_IPX; /* global plane j then addresses oh + (j - hz OPCH) * IPX */
        for (int j = hz * INSTW_OPCH; j < (hz + 1) * INSTW_OPCH; j++) {
#else
        for (int j = 0; j < INSTW_OPC; j++) { /* output plane OPC pm + j */
#endif
            INSTW_TS(t_w)
            const int8_t *wp = aie::load_buffer(w, {pm, INSTW_PWIN + (INSTW_WR(r) * INSTW_OPC + j) * INSTW_WBLK}, {1, INSTW_WBLK}, INSTW_OPTS_W);
            INSTW_TE(c_w, t_w)
            INSTW_TS(t_m)
            /* the 8-channel bias / multiplier of plane j repeated 8 times (lane i = px i / 8, channel i % 8) */
            const aie::vector<int32_t, 8> b8 = aie::load_v<8>(Bv + 8 * j);
            const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8);
            const aie::vector<int32_t, 32> b32 = aie::concat(b16, b16);
            const aie::vector<int32_t, 64> bv = aie::concat(b32, b32);
            const aie::vector<int16_t, 8> m8 = aie::load_v<8>(Mv + 8 * j);
            const aie::vector<int16_t, 16> m16 = aie::concat(m8, m8);
            const aie::vector<int16_t, 32> m32 = aie::concat(m16, m16);
            const aie::vector<int16_t, 64> mv = aie::concat(m32, m32);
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
                    for (int cb = 0; cb < INSTW_MACCB; cb++) {
                        const aie::vector<int8_t, 64> b = aie::load_v<64>(wp + (c * INSTW_XP + cb) * 64);
                        const int8_t *p = xc[c] + cb * INSTW_XW + 192 * tg;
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
                    for (int cb = 0; cb < INSTW_MACCB; cb++) {
                        const aie::vector<int8_t, 64> b = aie::load_v<64>(wp + (c * INSTW_XP + cb) * 64);
                        m0.mac(aie::load_v<64>(xc[c] + cb * INSTW_XW + 192 * INSTW_TGF), b);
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
                    for (int cb = 0; cb < INSTW_MACCB; cb++) {
                        const aie::vector<int8_t, 64> b = aie::load_v<64>(wp + (c * INSTW_XP + cb) * 64);
                        const int8_t *p = xc[c] + cb * INSTW_XW + 192 * INSTW_TGF;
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
            INSTW_TE(c_m, t_m)
            aie::release(w);
#if INSTW_LUTP
            if (INSTW_ACT && !INSTW_NOCOMP && (j + 1) % INSTW_LUTP == 0)
                INSTW_LUT_APPLY(orow + (j + 1 - INSTW_LUTP) * INSTW_IPX, INSTW_LUTP * INSTW_IPX / 32);
#endif
        }
#if INSTW_ZH > 1
        if (INSTW_ACT && !INSTW_NOCOMP)
            INSTW_LUT_APPLY(orow + hz * INSTW_OPCH * INSTW_IPX, INSTW_OPCH * INSTW_IPX / 32);
        aie::commit(z);
        }
#else
#if INSTW_XREL && INSTW_XROW
        aie::release(x);
#endif
#if INSTW_XREL && !INSTW_XROW
        for (int c = 0; c < INSTW_NX; c++)
            aie::release(x);
#endif
        INSTW_TS(t_l)
#if !INSTW_LUTP
        if (INSTW_ACT && !INSTW_NOCOMP)
            INSTW_LUT_APPLY(orow, INSTW_OPC * INSTW_IPX / 32); /* in place, one row of the block */
#endif
        INSTW_TE(c_l, t_l)
#if defined(INSTW_STAMPL) && defined(INSTW_STAMPO) && defined(__chess__)
        if (rb & 1)
            st_lodd += instw_cyc() - t_l; /* probe: the table pass of the odd store blocks alone (the second output buffer) */
#endif
#endif
#if INSTW_XROW
#if !INSTW_XREL || INSTW_ZH > 1
        aie::release(x);
#endif
#else
#if !INSTW_XREL || INSTW_ZH > 1
        for (int c = 0; c < INSTW_NX; c++)
            aie::release(x);
#endif
#endif
#endif
    }
#if INSTW_ZH == 1 || INSTW_QFORM
#if defined(INSTW_STAMPO) && defined(__chess__)
    if (st_inv == INSTW_STAMPO + 1 && rb == 0)
        for (int i = 0; i < 32; i++)
            o[i] = ((const int8_t *)st_keep)[i];
#endif
    INSTW_TS(t_c)
    aie::commit(z);
    INSTW_TE(c_c, t_c)
#endif
    }
    INSTW_TE(c_t, t_all)
#if defined(INSTW_STAMP) && defined(__chess__)
    if (st_inv++ == INSTW_STAMP) {
        klog("TOT ", (int32_t)c_t);
        klog("XLD ", (int32_t)c_x);
        klog("WLD ", (int32_t)c_w);
        klog("MAC ", (int32_t)c_m);
        klog("LUT ", (int32_t)c_l);
        klog("ZST ", (int32_t)c_z);
        klog("ZCM ", (int32_t)c_c);
    }
#endif
#if defined(INSTW_STAMPO) && defined(__chess__)
    if (st_inv++ == INSTW_STAMPO) {
        st_keep[0] = c_t, st_keep[1] = st_gap, st_keep[2] = c_x, st_keep[3] = c_w;
        st_keep[4] = c_m, st_keep[5] = c_l, st_keep[6] = c_z, st_keep[7] = c_c;
#ifdef INSTW_STAMPL
        st_keep[7] = st_lodd; /* in the commit slot (ZCM) */
#endif
    }
    st_out = instw_cyc();
#endif
#if INSTW_RESW
    aie::release(w); /* after every row block: the resident weights serve all of them */
#endif
}
