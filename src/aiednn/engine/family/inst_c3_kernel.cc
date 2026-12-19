/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Instance-generic 3x3 stride-1 conv of a YOLO engine layer (SiLU or none; INST3_ADD 1 adds a fused residual
 * add), on the engine's own P8
 * buffers, in place. The arithmetic and the weight packing are those of p8c3_s1_kernel.cc (layer 117). Every
 * geometry number is a --define of the build (see instc3/defs.py):
 *   INST3_CB / INST3_CO   input / output planes (Cin / 8, Cout / 8; CB = CO in this kernel)
 *   INST3_NR / INST3_W    interior rows and px per row;  INST3_XR = NR + 2 padded rows
 *   INST3_IPX (8 W) output bytes per plane row;  INST3_IPX2 (8 (W + 2)) input bytes per plane row (px 0 .. W + 1)
 *   INST3_PITCH / INST3_PLANE / INST3_BASE   the P8 row pitch, plane stride and interior origin (aie_layout)
 *   INST3_ROWB  output rows per store block;  INST3_ACT 1 = SiLU table
 *   INST3_ADD   1 = fused residual add (the addend res, a third core input, rides the x stream: see the res port
 *               and INST3_ADDROW below); needs the rolling band (not INST3_FULLBAND)
 *               Build note: aiehlc's kernel analysis reads the __global__ parameter list as text and does not evaluate
 *               #if, so an INST3_ADD=0 build must be given the source with the INST3_ADD blocks removed
 *               (inst_c3_strip_add.py in this directory); INST3_ADD=1 builds take the file as it is.
 *   RING_X / RING_W  MemTile ring depths (tuning knobs)
 * Everything else is #define arithmetic below.
 *
 * Padded rows. The input is the P8 image with its zero-point border: padded row R (0 .. NR + 1) of plane cb holds
 * IPX2 bytes at R * PITCH + cb * PLANE. Output row y of the core needs padded rows y, y + 1, y + 2 of its band, so the
 * core keeps a rolling band of 3 padded rows in local memory and loads ONE new padded row per output row (no row
 * is read twice from the DMA). The band row stride is CB * IPX2 plus slack for the
 * overhang of the last 8-px tile (its reads stay inside the slack; the overhang lanes are never stored).
 *
 * Mesh. Core (pm, pn) computes the output planes OPC * pm .. OPC * pm + OPC - 1 (OPC = CO / MESH) of the output rows
 * NROW * pn .. NROW * pn + NROW - 1 (NROW = NR / MESH). Its weights are the port rows (2 pm OPC + 2 p + h) of
 * inst_w: each plane as two half blocks of 9 x CB/2 x 64 B (a port block is at most 8 KB), copied into a local plane
 * buffer; its bias / multiplier / SiLU table are column pm of inst_p.
 * Band. Two modes: INST3_FULLBAND 1 loads all NR + 2 padded rows once per image (one slot each); 0 keeps 3 slots and
 * shifts them down one row per output row (the slots keep constant indices: a modulo slot index made the MAC loop
 * about 100 times slower on the compiler of 2026-12-06).
 *
 * Output blocks. The core stores INST3_NBLK blocks of ROWB rows, each [ROWB][OPC planes][IPX] written in place.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "inst_params.h" // INST_S, INST_S1, inst_p[MESH][PSZ]: per column B, M, SiLU table (layer constants)
#if defined(__chess__) || defined(AIE_API_X86EMU_H)
#include "requant.h"  // aiednn micro-kernel: exact requantize (src/aiednn/micro); aie:: is only visible here
#endif
// AIEHLC_KERNEL_PROLOGUE_END

#ifndef INST3_ADD
#define INST3_ADD 0
#endif
#if INST3_ADD
/* INST3_RBC 1 (with INST3_ADD 1 and resident weights): the addend as its OWN stream, not a rider -- one broadcast
   stream per mesh column through a MemTile ring (the whole padded row of CO planes; the core takes its planes), on the
   core channel the weights used. INST3_RBC 2: the same, the addend as one stream per core (the rider's blocks; with
   two inputs left it takes the free core channel instead of riding). The weights are then constants of the kernel (inst_wc of inst_params.h, the order
   [plane][tap][cb][k][n]; inst_c3_gen_data.py with INST3_RBC=1): no w port. For layers whose rider cannot be planned
   (160-px rows: 42 rider rounds per core, a MemTile BD bank holds 24). RING_R: the ring of that stream. Default 0.
   Every INST3_RBC line sits in an `#if INST3_ADD` block, so the stripped ADD=0 copies do not change. */
#ifndef INST3_RBC
#define INST3_RBC 0
#endif
#endif
#ifndef INST3_CF
#define INST3_CF 0
#endif
#ifndef INST3_CH2
#define INST3_CH2 0
#endif
#ifndef RING_X
#define RING_X 2
#endif
#ifndef RING_W
#define RING_W 1
#endif
#ifndef INST3_IPX
#define INST3_IPX (INST3_W * 8)
#endif
#ifndef INST3_IPX2
#define INST3_IPX2 ((INST3_W + 2) * 8)
#endif
#ifndef INST3_PITCH
#define INST3_PITCH (((INST3_W + 2 + 7) / 8) * 64)
#endif
#ifndef INST3_PLANE
#define INST3_PLANE ((INST3_NR + 2) * INST3_PITCH)
#endif
#ifndef INST3_BASE
#define INST3_BASE (INST3_PITCH + 8)
#endif
#ifndef INST3_FULLBAND
#define INST3_FULLBAND 0
#endif
#ifndef INST3_ROWB
#define INST3_ROWB 1
#endif
#define INST3_NROW (INST3_NR / INST3_MESH)
#define INST3_OPC (INST3_CO / INST3_MESH)
#define INST3_NT ((INST3_W + 7) / 8)
#define INST3_ROWP (64 * INST3_NT)
#define INST3_XW (INST3_CB * INST3_IPX2)
#ifndef INST3_BAND2
#define INST3_BAND2 0
#endif
#if INST3_BAND2
/* two static band rows: the slack is not needed when the row is a whole number of 8-px tiles (checked below) */
#define INST3_BROW INST3_XW
#else
#define INST3_BROW (INST3_XW + 128)
#endif
#define INST3_PL (9 * INST3_CB * 64)
#define INST3_CBH (INST3_CB / 2)
#define INST3_HB (9 * INST3_CBH * 64)
#define INST3_WBLK (INST3_OPC * INST3_PL)
#define INST3_PSZ ((INST3_OPC * 48 + 256 + 63) / 64 * 64)
#define INST3_NBLK (INST3_NROW / INST3_ROWB)
#define INST3_MM aie::mmul<8, 8, 8, int8_t, int8_t>
#ifndef INST3_WSTREAM
#define INST3_WSTREAM 0
#endif
#if INST3_WSTREAM
/* streamed weights: one port block per (output row, plane, half); a half is CBS input channel blocks (a port block
   is at most 8 KB, so a plane is one block up to CB 8 and two halves above) */
#ifndef INST3_NQ /* weight blocks per plane (a port block is at most 8 KB; defs.py may set it) */
#if 9 * INST3_CB * 64 > 8192 /* no ?: in a shape macro (the analysis refuses it): an #if */
#define INST3_NQ 2
#else
#define INST3_NQ 1
#endif
#endif
#define INST3_NH INST3_NQ
#define INST3_CBS (INST3_CB / INST3_NH)
#define INST3_BLKB (9 * INST3_CBS * 64)
#define INST3_WCOL (INST3_NROW * INST3_OPC * INST3_NH * INST3_BLKB) /* the column's whole stream per image */
#define INST3_WKEEP (INST3_WCOL <= 491520)                          /* held in the MemTile for the group (kept up to 480 KB per column) */
#if INST3_WKEEP
#define INST3_OPTS_WS {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64}
#else
#define INST3_OPTS_WS {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_W, .align = 64}
#endif
#else
#define INST3_WCOL INST3_WBLK /* resident: the column's OPC planes, two half blocks each */
#endif
/* the port shape: rows = mesh columns x INST3_WRF blocks per column group, cols = INST3_WCF bytes (both from the
   --define set of instc3/defs.py; no #if here, the aiehlc port analysis reads these macros as text) */
#define INST3_WROWS (INST3_MESH * INST3_WRF)
#define INST3_WCOLS INST3_WCF

#if INST3_OPC != 1 && INST3_OPC != 2 && INST3_OPC != 4
#error "this kernel takes 1, 2 or 4 output planes per mesh column (CO = MESH, 2 MESH or 4 MESH)"
#endif
#if INST3_XW % 32 != 0
#error "a padded row block must be a multiple of 32 bytes"
#endif

#if !defined(INST3_NO_XLAYOUT)
#pragma aie_layout(x, 0, INST3_XR:INST3_PITCH, INST3_CB:INST3_PLANE, INST3_IPX2:1)
#endif
#if !defined(INST3_NO_ZLAYOUT)
#pragma aie_layout(z, INST3_BASE, INST3_NR:INST3_PITCH, INST3_CO:INST3_PLANE, INST3_IPX:1)
#endif
#if INST3_ADD
/* the addend is read in place from its engine P8 buffer (add_blk 0, same pitch), in PADDED rows: padded row k
   (k = 0 .. NR + 1) at round k of the core, so its offsets are affine in the round (the rider needs that) */
#pragma aie_layout(res, 8, INST3_XR:INST3_PITCH, INST3_CO:INST3_PLANE, INST3_IPX:1)
#if INST3_RBC != 1 /* the per-core stream (the definition as it was, first): the rider, or INST3_RBC 2 */
#define INST3_OPTS_R {.depth = 2, .stage = aie::stage::memtile_ring}
#else
#if INST3_WSTREAM
#error "INST3_RBC takes the resident weights as kernel constants (not INST3_WSTREAM)"
#endif
#ifndef RING_R
#define RING_R RING_X
#endif
#define INST3_OPTS_R {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_R}
#endif
#if INST3_FULLBAND
#error "INST3_ADD needs the rolling band (not INST3_FULLBAND): the rider round of each output row sits in its x round"
#endif
#endif

#define INST3_OPTS_W {.depth = 2, .stage = aie::stage::memtile_ring, .ring = RING_W, .align = 64}
#define INST3_OPTS_X {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X}

/* load padded row R of the core's band into slot SLOT: one block of CB planes, copied whole; the slack is zeroed */
#define INST3_COPYROW(DST, SRC)                                                                                 \
    for (int k = 0; k < INST3_BROW; k += 32)                                                                    \
        aie::store_v(band[DST] + k, aie::load_v<32>(band[SRC] + k));

#define INST3_LOADROW(SLOT, R)                                                                                  \
    {                                                                                                           \
        const int8_t *xr = aie::load_buffer(x, {(R), 0}, {1, INST3_XW}, INST3_OPTS_X);                          \
        for (int k = 0; k < INST3_XW; k += 32)                                                                  \
            aie::store_v(band[SLOT] + k, aie::load_v<32>(xr + k));                                              \
        aie::release(x);                                                                                        \
        for (int k = INST3_XW; k < INST3_BROW; k += 32)                                                         \
            aie::store_v(band[SLOT] + k, aie::zeros<int8_t, 32>());                                             \
    }

#if INST3_ADD
/* the fused add of one plane row SC (IPX bytes, after the requantize and the SiLU table) with the addend row AR:
   SC := sat8(rsr(SC Av + AR Aa + C, SH)) in 32-lane halves (the engine's post_block, eng/kernel.cc:660-675) */
#define INST3_ADDROW(SC, AR)                                                                                    \
    for (int i = 0; i < INST3_IPX; i += 32) {                                                                   \
        aie::accum<acc32, 32> ra;                                                                               \
        ra.from_vector(add_cv, 0);                                                                              \
        ra = aie::mac(ra, aie::load_v<32>((SC) + i), add_av);                                           \
        ra = aie::mac(ra, aie::load_v<32>((AR) + i), add_aa);                                           \
        aie::store_v((SC) + i, ra.to_vector<int8_t>(INST_ADD_SH));                                                  \
    }
/* the addend row of padded row K of the core (rider round K) */
#if INST3_RBC != 1
#define INST3_RESLOAD(K) aie::load_buffer(res, {INST3_NROW * pn + (K), INST3_OPC * pm * INST3_IPX}, \
                                          {1, INST3_OPC * INST3_IPX}, INST3_OPTS_R)
#else /* the mesh column's stream: the whole row of CO planes, the core's planes at OPC pm */
#define INST3_RESLOAD(K) ((const int8_t *)aie::load_buffer(res, {INST3_NROW * pn + (K), 0}, {1, INST3_CO * INST3_IPX}, INST3_OPTS_R) + \
                          INST3_OPC * pm * INST3_IPX)
#endif
#endif

#define INST3_LOADROWP(DST, R)                                                                                  \
    {                                                                                                           \
        const int8_t *xr = aie::load_buffer(x, {(R), 0}, {1, INST3_XW}, INST3_OPTS_X);                          \
        for (int k = 0; k < INST3_XW; k += 32)                                                                  \
            aie::store_v((DST) + k, aie::load_v<32>(xr + k));                                                   \
        aie::release(x);                                                                                        \
        for (int k = INST3_XW; k < INST3_BROW; k += 32)                                                         \
            aie::store_v((DST) + k, aie::zeros<int8_t, 32>());                                                  \
    }

/* requantize the accumulator RR of plane p, tile t: two 32-lane halves (4 px x 8 ch each) into the plane row */
#define INST3_REQ(RR, p, t)                                                                                     \
    for (int hh = 0; hh < 2; hh++) {                                                                            \
        const aie::vector<int8_t, 32> q32 = aiednn::micro::requant_s8_32<INST_S, INST_S1>(RR.extract<32>(hh), mv[p]);  \
        aie::store_v(sc[p] + (t) * 64 + hh * 32, q32);                       \
    }

__global__ void layer_inst3(aie::port<input_window_int8 *, aie::shape<INST3_XR, INST3_XW>> x,
#if INST3_ADD && INST3_RBC
#else
                            aie::port<input_window_int8 *, aie::shape<INST3_WROWS, INST3_WCOLS>> w,
#endif
#if INST3_ADD
                            aie::port<input_window_int8 *, aie::shape<INST3_XR, INST3_CO * INST3_IPX>> res,
#endif
                            aie::port<output_window_int8 *, aie::shape<INST3_NR, INST3_CO * INST3_IPX>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    /* the column's weights stay in the port block for the whole launch (released at the end) */
    /* the column's weights: OPC planes, each as two half blocks (a port block is at most 8 KB); copied into wl as
       [plane][tap][cb][k][n], the order the mmul operands are read in */
#if INST3_ADD && INST3_RBC /* the column's planes of the constant weights (the order of wl below) */
    const int8_t *wl[INST3_OPC];
    for (int p = 0; p < INST3_OPC; p++)
        wl[p] = inst_wc + (INST3_OPC * pm + p) * INST3_PL;
#else
#if !INST3_WSTREAM
    alignas(64) int8_t wl[INST3_OPC][INST3_PL];
    for (int p = 0; p < INST3_OPC; p++)
        for (int h = 0; h < 2; h++) {
            const int8_t *ws = aie::load_buffer(w, {(INST3_OPC * pm + p) * 2 + h, 0}, {1, INST3_HB}, INST3_OPTS_W);
            for (int tap = 0; tap < 9; tap++)
                for (int cbl = 0; cbl < INST3_CBH; cbl++)
                    for (int hh = 0; hh < 64; hh += 32)
                        aie::store_v(wl[p] + (tap * INST3_CB + INST3_CBH * h + cbl) * 64 + hh,
                                     aie::load_v<32>(ws + (tap * INST3_CBH + cbl) * 64 + hh));
            aie::release(w);
        }
#endif
#endif
    const int8_t *pp = (const int8_t *)inst_p + pm * INST3_PSZ;
    const int32_t *Bv = (const int32_t *)pp;
    const int16_t *Mv = (const int16_t *)(pp + INST3_OPC * 32);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    aiehlc_lut8 L;
    aiehlc_lut8_set(L, pp + INST3_OPC * 48);
    alignas(64) int32_t bpat[INST3_OPC][32];
    alignas(64) int16_t mpat[INST3_OPC][32];
    for (int p = 0; p < INST3_OPC; p++)
        for (int i = 0; i < 32; i++) { /* lane i of a 32-lane half is (pixel i / 8, channel i % 8) */
            bpat[p][i] = Bv[8 * p + (i & 7)];
            mpat[p][i] = Mv[8 * p + (i & 7)];
        }
    aie::accum<acc32, 64> binit[INST3_OPC]; /* the bias starts each plane's accumulator */
    aie::vector<int16_t, 32> mv[INST3_OPC];
    for (int p = 0; p < INST3_OPC; p++) {
        const aie::vector<int32_t, 32> bv = aie::load_v<32>(bpat[p]);
        mv[p] = aie::load_v<32>(mpat[p]);
        aie::accum<acc32, 32> bh;
        bh.from_vector(bv, 0);
        binit[p].insert(0, bh);
        binit[p].insert(1, bh);
    }
#if INST3_FULLBAND
    alignas(64) static int8_t band[INST3_NROW + 2][INST3_BROW];
#elif INST3_BAND2
    alignas(64) static int8_t band[2][INST3_BROW];
#else
    alignas(64) static int8_t band[3][INST3_BROW];
#endif
#if INST3_ADD
    const aie::vector<int16_t, 32> add_av = aie::broadcast<int16_t, 32>((int16_t)INST_ADD_AV);
    const aie::vector<int16_t, 32> add_aa = aie::broadcast<int16_t, 32>((int16_t)INST_ADD_AA);
    const aie::vector<int32_t, 32> add_cv = aie::broadcast<int32_t, 32>(INST_ADD_C);
#endif
    alignas(64) static int8_t sc[INST3_OPC][INST3_ROWP]; /* one output row, requantized: INST3_NT tiles of 8 px per plane */
#if INST3_WSTREAM && INST3_NH > 1
    alignas(64) static int32_t sacc[INST3_NT][64]; /* partial sums of one plane's tiles between its weight blocks */
#endif
#if INST3_ADD
    const int8_t *ar_cur = 0; /* the addend row of the output row being computed (rider round y + 1) */
#endif
#if INST3_FULLBAND
    for (int r = 0; r < INST3_NROW + 2; r++) {
        INST3_LOADROW(r, INST3_NROW * pn + r)
    }
#else
#if INST3_ADD /* round 0: addend padded row 0 (the border, unused): acquired and released */
    {
        const int8_t *r0 = INST3_RESLOAD(0);
        (void)r0;
        aie::release(res);
    }
#endif
    INST3_LOADROW(0, INST3_NROW * pn + 0)
#if INST3_ADD /* round 1: addend padded row 1 = output row 0's addend, held until output row 0 is done */
    ar_cur = INST3_RESLOAD(1);
#endif
    INST3_LOADROW(1, INST3_NROW * pn + 1)
#endif
    for (int rb = 0; rb < INST3_NBLK; rb++) {
        int8_t *o = aie::store_buffer(z, {INST3_NROW * pn + INST3_ROWB * rb, INST3_OPC * pm * INST3_IPX},
                                      {INST3_ROWB, INST3_OPC * INST3_IPX}, {.depth = 2, .align = 64});
        for (int q = 0; q < INST3_ROWB; q++) {
            const int y = INST3_ROWB * rb + q; /* output row of the core: padded rows y, y + 1, y + 2 */
#if INST3_BAND2
            /* band rows 0 (padded row y) and 1 (y + 1) are static; row y + 2 is used in its DMA window until the row is done */
#if INST3_ADD /* rider round y + 2 (its host round, before the host's row): padded addend row y + 2 */
            const int8_t *ar_next = INST3_RESLOAD(y + 2);
#endif
            const int8_t *xr = aie::load_buffer(x, {INST3_NROW * pn + y + 2, 0}, {1, INST3_XW}, INST3_OPTS_X);
            const int8_t *rp[3] = {band[0], band[1], xr};
#else
#if INST3_CF && INST3_BAND2
#error "INST3_CF needs the rolling band of three slots (not INST3_BAND2)"
#endif
#if !INST3_FULLBAND
            /* fixed slots: slot 0 = padded row y, slot 1 = y + 1, slot 2 = y + 2. Rows shift down, then row y + 2 loads */
#if !INST3_CF
            if (y > 0) {
                INST3_COPYROW(0, 1)
                INST3_COPYROW(1, 2)
            }
#endif
#if INST3_ADD /* rider round y + 2 (its host round, before the host's row): padded addend row y + 2 */
            const int8_t *ar_next = INST3_RESLOAD(y + 2);
#endif
#if INST3_CF
            INST3_LOADROWP(band[(y + 2) % 3], INST3_NROW * pn + y + 2)
#else
            INST3_LOADROW(2, INST3_NROW * pn + y + 2)
#endif
#endif
#if INST3_FULLBAND
            const int8_t *rp[3] = {band[y], band[y + 1], band[y + 2]};
#else
#if INST3_CF
            const int8_t *rp[3] = {band[y % 3], band[(y + 1) % 3], band[(y + 2) % 3]};
#else
            const int8_t *rp[3] = {band[0], band[1], band[2]};
#endif
#endif
#endif
            int8_t *orow = o + q * INST3_OPC * INST3_IPX;
#if INST3_WSTREAM
#if INST3_CH2
#if INST3_OPC != 2 || INST3_NH != 1
#error "INST3_CH2 takes two output planes per core and one weight block per plane"
#endif
            {
                /* two planes per tile loop: both plane blocks of the row are held; m0 and m1 are independent chains */
                const int8_t *ws0 = aie::load_buffer(w, {pm, ((y * INST3_OPC + 0) * INST3_NH) * INST3_BLKB}, {1, INST3_BLKB}, INST3_OPTS_WS);
                const int8_t *ws1 = aie::load_buffer(w, {pm, ((y * INST3_OPC + 1) * INST3_NH) * INST3_BLKB}, {1, INST3_BLKB}, INST3_OPTS_WS);
                for (int t = 0; t < INST3_NT; t++) { /* pixels 8 t .. 8 t + 7 of both planes */
                    INST3_MM m0(binit[0]);
                    INST3_MM m1(binit[1]);
#if !defined(INST3_NOCOMP)
                    for (int dy = 0; dy < 3; dy++)
                        for (int dx = 0; dx < 3; dx++)
                            for (int cbl = 0; cbl < INST3_CBS; cbl++) {
                                const aie::vector<int8_t, 64> a =
                                    aie::load_unaligned_v<64>(rp[dy] + cbl * INST3_IPX2 + t * 64 + dx * 8, 8);
                                const int off = ((dy * 3 + dx) * INST3_CBS + cbl) * 64;
                                m0.mac(a, aie::load_v<64>(ws0 + off));
                                m1.mac(a, aie::load_v<64>(ws1 + off));
                            }
#endif
                    const aie::accum<acc32, 64> r0 = m0.to_accum();
                    const aie::accum<acc32, 64> r1 = m1.to_accum();
                    INST3_REQ(r0, 0, t)
                    INST3_REQ(r1, 1, t)
                }
                aie::release(w);
                aie::release(w);
            }
#else
            for (int p = 0; p < INST3_OPC; p++) { /* plane p: its NH blocks of this row, one block at a time (depth 2) */
                for (int h = 0; h < INST3_NH; h++) {
                    const int8_t *ws = aie::load_buffer(w, {pm, ((y * INST3_OPC + p) * INST3_NH + h) * INST3_BLKB},
                                                        {1, INST3_BLKB}, INST3_OPTS_WS);
                    for (int t = 0; t < INST3_NT; t++) { /* pixels 8 t .. 8 t + 7 */
#if !defined(INST3_NOCOMP) /* probe: rows and weights are loaded and the output stored, no MAC / epilogue */
                        aie::accum<acc32, 64> ai = binit[p];
#if INST3_NH > 1
                        if (h > 0) { /* the partial sums of the earlier blocks */
                            aie::accum<acc32, 32> s0, s1;
                            s0.from_vector(aie::load_v<32>(sacc[t]), 0);
                            s1.from_vector(aie::load_v<32>(sacc[t] + 32), 0);
                            ai.insert(0, s0);
                            ai.insert(1, s1);
                        }
#endif
                        INST3_MM m(ai);
                        for (int dy = 0; dy < 3; dy++)
                            for (int dx = 0; dx < 3; dx++)
                                for (int cbl = 0; cbl < INST3_CBS; cbl++)
                                    m.mac(aie::load_unaligned_v<64>(rp[dy] + (h * INST3_CBS + cbl) * INST3_IPX2 + t * 64 + dx * 8, 8),
                                          aie::load_v<64>(ws + ((dy * 3 + dx) * INST3_CBS + cbl) * 64));
                        const aie::accum<acc32, 64> r = m.to_accum();
#if INST3_NH > 1
                        if (h < INST3_NH - 1) {
                            aie::store_v(sacc[t], r.extract<32>(0).to_vector<int32_t>(0));
                            aie::store_v(sacc[t] + 32, r.extract<32>(1).to_vector<int32_t>(0));
                        } else {
                            INST3_REQ(r, p, t)
                        }
#else
                        INST3_REQ(r, p, t)
#endif
#endif
                    }
                    aie::release(w);
                }
            }
#endif
#else
            for (int t = 0; t < INST3_NT; t++) { /* pixels 8 t .. 8 t + 7 */
                INST3_MM m0(binit[0]);
#if INST3_OPC >= 2
                INST3_MM m1(binit[1]);
#endif
#if INST3_OPC == 4
                INST3_MM m2(binit[2]), m3(binit[3]);
#endif
#if !defined(INST3_NOCOMP)
                for (int dy = 0; dy < 3; dy++)
                    for (int dx = 0; dx < 3; dx++)
                        for (int cb = 0; cb < INST3_CB; cb++) {
                            const aie::vector<int8_t, 64> a =
                                aie::load_unaligned_v<64>(rp[dy] + cb * INST3_IPX2 + t * 64 + dx * 8, 8);
                            const int off = ((dy * 3 + dx) * INST3_CB + cb) * 64;
                            m0.mac(a, aie::load_v<64>(wl[0] + off));
#if INST3_OPC >= 2
                            m1.mac(a, aie::load_v<64>(wl[1] + off));
#endif
#if INST3_OPC == 4
                            m2.mac(a, aie::load_v<64>(wl[2] + off));
                            m3.mac(a, aie::load_v<64>(wl[3] + off));
#endif
                        }
#endif
                const aie::accum<acc32, 64> r0 = m0.to_accum();
                INST3_REQ(r0, 0, t)
#if INST3_OPC >= 2
                const aie::accum<acc32, 64> r1 = m1.to_accum();
                INST3_REQ(r1, 1, t)
#endif
#if INST3_OPC == 4
                const aie::accum<acc32, 64> r2 = m2.to_accum(), r3 = m3.to_accum();
                INST3_REQ(r2, 2, t)
                INST3_REQ(r3, 3, t)
#endif
            }
#endif
#if INST3_BAND2 /* the row y + 1 becomes the oldest; the newest row (still in its window) enters the band */
            INST3_COPYROW(0, 1)
            for (int k = 0; k < INST3_XW; k += 32)
                aie::store_v(band[1] + k, aie::load_v<32>(xr + k));
            aie::release(x);
#endif
#if INST3_ACT
            aiehlc_lut8_apply(L, &sc[0][0], INST3_OPC * INST3_ROWP / 32);
#endif
#if INST3_ADD /* after the SiLU table (engine order: LUT, then the add) */
            for (int p = 0; p < INST3_OPC; p++)
                INST3_ADDROW(sc[p], ar_cur + p * INST3_IPX)
#endif
            for (int p = 0; p < INST3_OPC; p++)
                for (int i = 0; i < INST3_IPX; i += 32) /* pixels 0 .. W - 1 of the plane row; the overhang is dropped */
                    aie::store_v(orow + p * INST3_IPX + i, aie::load_v<32>(sc[p] + i));
#if INST3_ADD /* the oldest addend window (row y + 1, used above) is released; row y + 2 is held for the next row */
            aie::release(res);
            ar_cur = ar_next;
#endif
        }
        aie::commit(z);
    }
#if INST3_ADD /* the last round's addend row (padded row NR + 1) is not used */
    aie::release(res);
#endif
}
