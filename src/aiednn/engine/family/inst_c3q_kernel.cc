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
 *   INST3_QP + INST3_ADD  the pass form with the fused add: the addend rides the x stream in NH segments per row
 *               (INST3_RRS / INST3_RSEG, see the res layout); INST3_RBC 2: weights as kernel constants, the addend as
 *               the core's own stream.  INST3_BQ 1: band form with the pass form's compute (add layers of 80-px rows)
 *   INST3_RPP n  pass form: n output rows per pass (one x block of CBS planes x (n + 2) padded rows and one weight block
 *               serve n rows; needs INST3_WONCE). The weight stream is 1 / n of the bytes: for the 20-px layers whose
 *               weights do not fit the core (116, 93) that stream was the layer time
 *   INST3_ADDP 1 | 2  the fused add as two (four) independent chains per 64 (128) byte step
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
#if defined(__chess__) && defined(INST3_STAMP) /* a timer read in its own call is not moved across a lock acquire (skill aiecoretimerlock) */
__attribute__((noinline)) static unsigned inst3_cyc() { return (unsigned)aie::tile::current().cycles(); }
#endif
/* INST3_LUTB=2 (opt-in, the output is the same): the SiLU table's second array at DMb INST3_LUTB_AT (default 0x7F400,
 * memory bank 3) and the first alone on the stack. The lookup reads both arrays in one cycle: 0.52 cycle per byte in
 * two 16 KB banks, 0.71 in one (aiehlc_lut8 L on the stack; skill aielutbankconflict). The stack need falls by 1 KB.
 * INST3_LUTB_AT = a free kilobyte of the layer's link outside bank 0 (the stack): the pass form's port buffers reach
 * the end of the data memory, so the address is the layer's (read the build log's buffer addresses / kernel.map).
 * A link whose port buffers or statics hold the address fails loudly. */
#if defined(__chess__) && defined(INST3_LUTB)
#if INST3_LUTB
#ifdef INST3_LUTB_AT
static int16_t chess_storage(DMb : INST3_LUTB_AT) inst3_lutcd[512];
#else
static int16_t chess_storage(DMb : 0x7F400) inst3_lutcd[512];
#endif
#endif
#endif
// AIEHLC_KERNEL_PROLOGUE_END

#ifndef INST3_ADD
#define INST3_ADD 0
#endif
#ifndef INST3_QP /* 1 = Form B: no band; one block of 3 rows x CBS channel blocks per pass, read in place */
#define INST3_QP 0
#endif
#ifndef INST3_QPL /* 1 = Form B on the engine's P8 layout: the block is CBS planes x 3 padded rows x PITCH bytes (needs INST3_QP) */
#define INST3_QPL 0
#endif
#ifndef INST3_XS0 /* x port shape: [CB][PLANE] for INST3_QPL (defs/--define), else [XR][XW] */
#define INST3_XS0 INST3_XR
#endif
#ifndef INST3_XS1
#define INST3_XS1 INST3_XW
#endif
#ifndef INST3_QPL3 /* 1 = case B: x port [CB][XR][PITCH], block {CBS, 3, PITCH} at {h*CBS, NROW*pn+y, 0} (needs INST3_QPL) */
#define INST3_QPL3 0
#endif
#ifndef INST3_QPT /* 1 = one accumulator per (plane, tile) (as committed); 3 = all three tiles of NT 3 in one group; 5 = five tile accumulators live together */
#define INST3_QPT 1
#endif
#ifndef INST3_QPSH /* 1 = with INST3_QPT 5 (one tile group, NT 5) or 3 (NT 3): aligned 64-B loads of the tile slots, the dx shifts by shuffle_down_fill */
#define INST3_QPSH 0
#endif
#ifndef INST3_XS2
#define INST3_XS2 1
#endif
#ifndef INST3_RBC /* 2 = with INST3_QP and INST3_ADD: the weights are kernel constants (inst_wc of inst_params.h, no w port) and the addend is one stream per core on the free core channel (layers whose weights are short: 32 -> 32) */
#define INST3_RBC 0
#endif
#ifndef INST3_DIRZ /* 1 = pass form: the row is requantized straight into the output block; the table and the add work there in place (no row buffer, no copy pass). Needs W = 8 NT */
#define INST3_DIRZ 0
#endif
#ifndef INST3_SLIM /* 1 = less core memory: the bias / multiplier patterns are built in registers (no pattern arrays on the stack) and the gathered addend row holds the IPX interior bytes only (not the pitch) */
#define INST3_SLIM 0
#endif
#ifndef INST3_RPP /* pass form, rows per pass: one x block of CBS planes x (RPP + 2) padded rows and ONE weight block serve RPP output rows (the weight stream is 1 / RPP of the bytes). Needs INST3_QPL3, INST3_WONCE, INST3_QPT 3 or 5 with INST3_QPSH, no add, RPP dividing ROWB */
#define INST3_RPP 1
#endif
#ifndef INST3_ADDP /* the fused add loop: 0 = one chain per 32 bytes; 1 = two independent 32-lane chains per 64-byte step (the engine's post_block form), software-pipelined; 2 = four chains per 128-byte step, every load before any store */
#define INST3_ADDP 0
#endif
#ifndef INST3_ADDPROBE /* probe of the pass form's add (GOLDEN fails by design): 1 = the addend is streamed but neither copied nor added, 2 = copied, not added */
#define INST3_ADDPROBE 0
#endif
#ifndef INST3_RDEPTH /* INST3_BQ with the add: core slots of the addend stream (1 is refused on a haloed kernel by the compiler of 2026-12-07) */
#define INST3_RDEPTH 2
#endif
#ifndef INST3_BQ /* 1 = band form (one padded row per round, INST3_BAND2) with the pass form's compute: whole-pitch rows, five tile accumulators, aligned loads. For an add layer whose pass form has more rounds than a rider's host may have (24) */
#define INST3_BQ 0
#endif
#if INST3_QPL3
#define INST3_XSHAPE aie::shape<INST3_XS0, INST3_XS1, INST3_XS2>
#else
#define INST3_XSHAPE aie::shape<INST3_XS0, INST3_XS1>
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
#if INST3_BQ /* a band row is CB planes x PITCH bytes (each plane's row 64-byte aligned) */
#define INST3_XW (INST3_CB * INST3_PITCH)
#else
#define INST3_XW (INST3_CB * INST3_IPX2)
#endif
#if INST3_RPP > 1 /* the block is [CBS][RPP + 2][PITCH]; xb is the block shifted to the output row's first padded row */
#define INST3_XAT(cbl, dy) ((cbl) * (INST3_RPP + 2) * INST3_PITCH + (dy) * INST3_PITCH)
#elif INST3_QPL /* byte offset of plane-block channel cbl, padded row dy, in a QPL block [CBS][3][PITCH] */
#define INST3_XAT(cbl, dy) ((cbl) * 3 * INST3_PITCH + (dy) * INST3_PITCH)
#else
#define INST3_XAT(cbl, dy) (((dy) * INST3_CBS + (cbl)) * INST3_IPX2)
#endif
/* INST3_QP: first output px of tile t. The last tile starts at W - 8 (not 8 t) so that its 8 px x 8 taps reads stay inside
   the 3-row block; its lanes 0..3 (px W-8 .. W-5) recompute px of tile t-1 with the same values. */
#define INST3_TB(t) (8 * (t) < INST3_W - 8 ? 8 * (t) : INST3_W - 8)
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
#ifndef INST3_WONCE /* 1 = pass form: the column's weights ONCE ([h][p] blocks), held in the MemTile and replayed for every row */
#define INST3_WONCE 0
#endif
#if INST3_WONCE
#define INST3_WCOL (INST3_OPC * INST3_NH * INST3_BLKB) /* one round of the column's blocks: the row loop replays it */
#else
#define INST3_WCOL (INST3_NROW * INST3_OPC * INST3_NH * INST3_BLKB) /* the column's whole stream per image */
#endif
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

#if INST3_QPL && !INST3_QP
#error "INST3_QPL needs INST3_QP"
#endif
#if INST3_QP && (!INST3_WSTREAM || INST3_BAND2)
#error "INST3_QP needs INST3_WSTREAM and no INST3_BAND2"
#endif
#if INST3_WONCE && (!INST3_QP || !INST3_WKEEP)
#error "INST3_WONCE is the pass form (INST3_QP) with the column's blocks held in the MemTile"
#endif
#if INST3_RBC && !(INST3_QP && INST3_ADD)
#error "INST3_RBC (this kernel) needs INST3_QP and INST3_ADD"
#endif
#if INST3_BQ
#if INST3_QP || !INST3_WSTREAM || !INST3_BAND2
#error "INST3_BQ is the band form: INST3_WSTREAM 1, INST3_BAND2 1, no INST3_QP"
#endif
#if INST3_NH != 1 || INST3_NT % 5 != 0 || INST3_W != 8 * INST3_NT
#error "INST3_BQ needs one weight block per plane (INST3_NQ 1) and W = 8 NT with NT a multiple of 5"
#endif
#endif
#if INST3_RPP > 1
#if !INST3_QPL3 || !INST3_WONCE || !INST3_QPSH || (INST3_QPT != 3 && INST3_QPT != 5)
#error "INST3_RPP needs the pass form on P8 (INST3_QPL3), INST3_WONCE, INST3_QPSH with INST3_QPT 3 or 5"
#endif
#if INST3_ADD && (INST3_RBC || INST3_SLIM || !INST3_DIRZ)
#error "INST3_RPP with the fused add: the rider form (no INST3_RBC) with INST3_DIRZ, without INST3_SLIM"
#endif
#if INST3_ROWB % INST3_RPP != 0 || (INST3_RPP * INST3_OPC * INST3_NT) % 2 != 0
#error "INST3_RPP must divide INST3_ROWB, and RPP x OPC x NT must be even (the table pass takes 128-byte steps)"
#endif
#if INST3_DIRZ && (INST3_RPP * INST3_OPC * INST3_IPX) % 128 != 0
#error "INST3_RPP with INST3_DIRZ: the RPP rows of the output block must be whole 128-byte steps of the table pass"
#endif
#endif
#if INST3_ADDP && (!INST3_ADD || INST3_IPX % (64 * INST3_ADDP) != 0)
#error "INST3_ADDP is the fused add (INST3_ADD) of rows that are whole 64-byte (ADDP 1) or 128-byte (ADDP 2) steps"
#endif
#if INST3_DIRZ && (!INST3_QP || (INST3_W != 8 * INST3_NT && INST3_RPP == 1))
#error "INST3_DIRZ is the pass form (INST3_QP) with W = 8 NT (a plane row of the output block is NT whole tiles; with INST3_RPP the shifted last tile of QPT 3 stays inside the row)"
#endif
#if INST3_OPC != 1 && INST3_OPC != 2 && INST3_OPC != 4
#error "this kernel takes 1, 2 or 4 output planes per mesh column (CO = MESH, 2 MESH or 4 MESH)"
#endif
#if INST3_XW % 32 != 0
#error "a padded row block must be a multiple of 32 bytes"
#endif

/* Form B: the input is a dense [row][channel block][px] tensor (XW bytes per row, the generator packs it so): the
   chunk sequence (y, h) is then one constant step; the P8 layout of the input needs five shim BD dimensions */
#if INST3_QPL3
#pragma aie_layout(x, 0, INST3_CB:INST3_PLANE, INST3_XR:INST3_PITCH, INST3_PITCH:1)
#elif INST3_QPL /* Form B on P8: the port is [CB planes][PLANE bytes]; a block is CBS planes of 3 rows = 3 x PITCH bytes */
#pragma aie_layout(x, 0, INST3_CB:INST3_PLANE, INST3_PLANE:1)
#elif INST3_QP
#if INST3_XWB != INST3_CB * INST3_IPX2
#error "INST3_XWB (defs.py) must be CB * IPX2: the aie_layout pragma takes one numeric token per stride"
#endif
#pragma aie_layout(x, 0, INST3_XR:INST3_XWB, INST3_CB:INST3_IPX2, INST3_IPX2:1)
#elif INST3_BQ /* band rows of the whole pitch: [row][plane][PITCH] */
#pragma aie_layout(x, 0, INST3_XR:INST3_PITCH, INST3_CB:INST3_PLANE, INST3_PITCH:1)
#elif !defined(INST3_NO_XLAYOUT)
#pragma aie_layout(x, 0, INST3_XR:INST3_PITCH, INST3_CB:INST3_PLANE, INST3_IPX2:1)
#endif
#if !defined(INST3_NO_ZLAYOUT)
#pragma aie_layout(z, INST3_BASE, INST3_NR:INST3_PITCH, INST3_CO:INST3_PLANE, INST3_IPX:1)
#endif
#if INST3_ADD && INST3_QP
/* Pass form: the addend rides the x stream, and a rider has its host's rounds: NH per output row. So the addend's
   interior row (PITCH bytes from the interior origin: W px, then pitch padding and the next row's left border) is read
   in NH segments of INST3_RSEG = PITCH / NH bytes, segment h in the round of pass h: the port is
   [NR * NH segments][CO planes x RSEG], round (y, h) of a core reads segment (NROW pn + y) NH + h of its planes
   (affine in the round, the cores of a mesh column side by side). INST3_RRS = NR * NH and INST3_RSEG are --defines
   (inst_c3_defs.py): the pragma takes one numeric token per count / stride. With INST3_RBC 2 the stream is the core's
   own (no rider) and NH is 1: one segment = the row.
   With INST3_RPP the rounds of a core are NH per group of RPP rows, so a segment is RPP rows x PITCH / NH bytes of the
   plane (the rows of a plane are contiguous): INST3_RSEG = RPP * PITCH / NH (a multiple of 16 is enough there: the
   segments are copied in 16-byte steps), INST3_RRS = NR * NH / RPP. */
#pragma aie_layout(res, INST3_BASE, INST3_RRS:INST3_RSEG, INST3_CO:INST3_PLANE, INST3_RSEG:1)
#define INST3_OPTS_R {.depth = 2, .stage = aie::stage::memtile_ring}
#if INST3_RSEG % 16 != 0 || (INST3_RPP == 1 && INST3_RSEG % 32 != 0) || INST3_RSEG * INST3_NH != INST3_PITCH * INST3_RPP || INST3_RRS * INST3_RPP != INST3_NR * INST3_NH
#error "INST3_RSEG must be RPP * PITCH / NH and a multiple of 32 (16 with INST3_RPP), INST3_RRS must be NR * NH / RPP"
#endif
#if INST3_RBC && INST3_NH != 1
#error "INST3_RBC takes one weight block per plane (INST3_NQ 1): inst_wc is [plane][tap][cb][k][n]"
#endif
#elif INST3_ADD
/* the addend is read in place from its engine P8 buffer (add_blk 0, same pitch), in PADDED rows: padded row k
   (k = 0 .. NR + 1) at round k of the core, so its offsets are affine in the round (the rider needs that) */
#pragma aie_layout(res, 8, INST3_XR:INST3_PITCH, INST3_CO:INST3_PLANE, INST3_IPX:1)
#if INST3_BQ /* the addend row is copied out and released in its round: one slot */
#define INST3_OPTS_R {.depth = INST3_RDEPTH, .stage = aie::stage::memtile_ring}
#else
#define INST3_OPTS_R {.depth = 2, .stage = aie::stage::memtile_ring}
#endif
#if INST3_FULLBAND
#error "INST3_ADD needs the rolling band (not INST3_FULLBAND): the rider round of each output row sits in its x round"
#endif
#endif

#define INST3_OPTS_W {.depth = 2, .stage = aie::stage::memtile_ring, .ring = RING_W, .align = 64}
#if INST3_BQ /* the row in its window is read with aligned 64-B loads */
#define INST3_OPTS_X {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X, .align = 64}
#else
#define INST3_OPTS_X {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X}
#endif
/* INST3_QPSH: the x window is read with aligned 64-B loads, so its slots are declared 64-byte aligned */
#if INST3_QPSH
#define INST3_OPTS_XB {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X, .align = 64}
#else
#define INST3_OPTS_XB INST3_OPTS_X
#endif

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

#if INST3_ADD && INST3_ADDP == 2
/* the fused add of one plane row SC with the addend row AR, four independent chains per 128-byte step: the four
   output and four addend pieces are loaded before the first store, so the chains overlap whatever the compiler
   assumes about the two pointers (two chains per step ran 18 cycles per 64 bytes: one chain's latency) */
#define INST3_ADDCH(K)                                                                                          \
    aie::accum<acc32, 32> ra##K;                                                                                \
    ra##K.from_vector(add_cv, 0);                                                                               \
    ra##K = aie::mac(ra##K, av##K, add_av);                                                                     \
    ra##K = aie::mac(ra##K, ar##K, add_aa);
#define INST3_ADDROW(SC, AR)                                                                                    \
    {                                                                                                           \
        int8_t *__restrict ad_ = (SC);                                                                          \
        const int8_t *__restrict aa_ = (AR);                                                                    \
        for (int i = 0; i < INST3_IPX; i += 128)                                                                \
            chess_prepare_for_pipelining chess_loop_range(2, ) {                                                \
                const aie::vector<int8_t, 32> av0 = aie::load_v<32>(ad_ + i), av1 = aie::load_v<32>(ad_ + i + 32), \
                                              av2 = aie::load_v<32>(ad_ + i + 64), av3 = aie::load_v<32>(ad_ + i + 96); \
                const aie::vector<int8_t, 32> ar0 = aie::load_v<32>(aa_ + i), ar1 = aie::load_v<32>(aa_ + i + 32), \
                                              ar2 = aie::load_v<32>(aa_ + i + 64), ar3 = aie::load_v<32>(aa_ + i + 96); \
                INST3_ADDCH(0)                                                                                  \
                INST3_ADDCH(1)                                                                                  \
                INST3_ADDCH(2)                                                                                  \
                INST3_ADDCH(3)                                                                                  \
                aie::store_v(ad_ + i, ra0.to_vector<int8_t>(INST_ADD_SH));                                      \
                aie::store_v(ad_ + i + 32, ra1.to_vector<int8_t>(INST_ADD_SH));                                 \
                aie::store_v(ad_ + i + 64, ra2.to_vector<int8_t>(INST_ADD_SH));                                 \
                aie::store_v(ad_ + i + 96, ra3.to_vector<int8_t>(INST_ADD_SH));                                 \
            }                                                                                                   \
    }
#elif INST3_ADD && INST3_ADDP
/* the fused add of one plane row SC (IPX bytes, after the requantize and the SiLU table) with the addend row AR:
   SC := sat8(rsr(SC Av + AR Aa + C, SH)); two independent 32-lane chains per step and restrict pointers, so the loop
   software-pipelines (one chain per step ran 17 cycles per 32 bytes: load, two MACs and the shift in series) */
#define INST3_ADDROW(SC, AR)                                                                                    \
    {                                                                                                           \
        int8_t *__restrict ad_ = (SC);                                                                          \
        const int8_t *__restrict aa_ = (AR);                                                                    \
        for (int i = 0; i < INST3_IPX; i += 64)                                                                 \
            chess_prepare_for_pipelining chess_loop_range(2, ) {                                                \
                aie::accum<acc32, 32> ra0, ra1;                                                                 \
                ra0.from_vector(add_cv, 0);                                                                     \
                ra1.from_vector(add_cv, 0);                                                                     \
                ra0 = aie::mac(ra0, aie::load_v<32>(ad_ + i), add_av);                                          \
                ra1 = aie::mac(ra1, aie::load_v<32>(ad_ + i + 32), add_av);                                     \
                ra0 = aie::mac(ra0, aie::load_v<32>(aa_ + i), add_aa);                                          \
                ra1 = aie::mac(ra1, aie::load_v<32>(aa_ + i + 32), add_aa);                                     \
                aie::store_v(ad_ + i, ra0.to_vector<int8_t>(INST_ADD_SH));                                      \
                aie::store_v(ad_ + i + 32, ra1.to_vector<int8_t>(INST_ADD_SH));                                 \
            }                                                                                                   \
    }
#elif INST3_ADD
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
#endif
#if INST3_ADD
#define INST3_RESLOAD(K) aie::load_buffer(res, {INST3_NROW * pn + (K), INST3_OPC * pm * INST3_IPX}, \
                                          {1, INST3_OPC * INST3_IPX}, INST3_OPTS_R)
#if INST3_BQ /* band form: padded addend row K of the core (rider round K) copied into the local row K & 1, released */
#define INST3_RESCOPY(K)                                                                                        \
    {                                                                                                           \
        const int8_t *ag = INST3_RESLOAD(K);                                                                    \
        for (int p = 0; p < INST3_OPC; p++)                                                                     \
            for (int k = 0; k < INST3_IPX; k += 32)                                                             \
                aie::store_v(arow[(K) & 1][p] + k, aie::load_v<32>(ag + p * INST3_IPX + k));                    \
        aie::release(res);                                                                                      \
    }
#endif
#if INST3_QP /* pass form: segment H of the addend row of output row Y (the core's OPC planes) */
#if INST3_RPP > 1 /* segment H of the RPP rows from output row Y on: the row group's round H */
#define INST3_RESLOADQ(Y, H) aie::load_buffer(res, {(INST3_NROW / INST3_RPP * pn + (Y) / INST3_RPP) * INST3_NH + (H), INST3_OPC * pm * INST3_RSEG}, \
                                              {1, INST3_OPC * INST3_RSEG}, INST3_OPTS_R)
#else
#define INST3_RESLOADQ(Y, H) aie::load_buffer(res, {(INST3_NROW * pn + (Y)) * INST3_NH + (H), INST3_OPC * pm * INST3_RSEG}, \
                                              {1, INST3_OPC * INST3_RSEG}, INST3_OPTS_R)
#endif
#endif
#endif

/* requantize the accumulator RR of plane p, tile t: two 32-lane halves (4 px x 8 ch each) into the plane row */
#define INST3_REQP(RR, p, t)                                                                                    \
    for (int hh = 0; hh < 2; hh++) {                                                                            \
        const aie::vector<int8_t, 32> q32 = aiednn::micro::requant_s8_32<INST_S, INST_S1>(RR.extract<32>(hh), mv[p]);  \
        aie::store_v(sc[p] + INST3_TB(t) * 8 + hh * 32, q32);               \
    }

/* QPT groups: the partial sum of tile T of plane P (h > 0) and the store of a group member (h = NH - 1: requantize) */
#define INST3_QINIT(A, P, T)                                                                                    \
    {                                                                                                           \
        aie::accum<acc32, 32> s0, s1;                                                                           \
        s0.from_vector(aie::load_v<32>(qacc[P][T]), 0);                                                         \
        s1.from_vector(aie::load_v<32>(qacc[P][T] + 32), 0);                                                    \
        A.insert(0, s0);                                                                                        \
        A.insert(1, s1);                                                                                        \
    }
#define INST3_QOUT(RR, h, p, t)                                                                                 \
    if ((h) < INST3_NH - 1) {                                                                                   \
        aie::store_v(qacc[p][t], RR.extract<32>(0).to_vector<int32_t>(0));                                     \
        aie::store_v(qacc[p][t] + 32, RR.extract<32>(1).to_vector<int32_t>(0));                                \
    } else {                                                                                                    \
        INST3_REQP(RR, p, t)                                                                                    \
    }

/* INST3_QPSH: the five tile MACs of one tap column (dy, cbl) at dx, from the aligned slots A0..A5 (tile k at byte 64 k, dx 8 bytes per px) */
#define INST3_SH0(X, Y) X
#define INST3_SH8(X, Y) aie::shuffle_down_fill(X, Y, 8)
#define INST3_SH16(X, Y) aie::shuffle_down_fill(X, Y, 16)
#define INST3_SHMAC(WS, DYV, CBL, DX, SH)                                                                       \
    {                                                                                                           \
        const aie::vector<int8_t, 64> wv = aie::load_v<64>((WS) + (((DYV) * 3 + (DX)) * INST3_CBS + (CBL)) * 64); \
        m0.mac(SH(A0, A1), wv);                                                                                 \
        m1.mac(SH(A1, A2), wv);                                                                                 \
        m2.mac(SH(A2, A3), wv);                                                                                 \
        m3.mac(SH(A3, A4), wv);                                                                                 \
        m4.mac(SH(A4, A5), wv);                                                                                 \
    }

/* INST3_QPT 3 / INST3_QPSH: the three tile MACs of one tap (dy, cbl) at dx; E0..E2 are the operands of tiles 0..2 */
#define INST3_SHMAC3(WS, DYV, CBL, DX, E0, E1, E2)                                                              \
    {                                                                                                           \
        const aie::vector<int8_t, 64> wv = aie::load_v<64>((WS) + (((DYV) * 3 + (DX)) * INST3_CBS + (CBL)) * 64); \
        m0.mac(E0, wv);                                                                                         \
        m1.mac(E1, wv);                                                                                         \
        m2.mac(E2, wv);                                                                                         \
    }

#define INST3_REQ(RR, p, t)                                                                                     \
    for (int hh = 0; hh < 2; hh++) {                                                                            \
        const aie::vector<int8_t, 32> q32 = aiednn::micro::requant_s8_32<INST_S, INST_S1>(RR.extract<32>(hh), mv[p]);  \
        aie::store_v(sc[p] + (t) * 64 + hh * 32, q32);                       \
    }

__global__ void layer_inst3(
#if INST3_QPL3 /* literal shapes: the trace front end parses the port declaration as text */
                            aie::port<input_window_int8 *, aie::shape<INST3_XS0, INST3_XS1, INST3_XS2>> x,
#else
                            aie::port<input_window_int8 *, aie::shape<INST3_XS0, INST3_XS1>> x,
#endif
#if INST3_QP && INST3_ADD && INST3_RBC /* the weights are kernel constants (no port for them; keep port names out of comments here: the port parser reads text) */
#else
                            aie::port<input_window_int8 *, aie::shape<INST3_WROWS, INST3_WCOLS>> w,
#endif
#if INST3_ADD && INST3_QP
                            aie::port<input_window_int8 *, aie::shape<INST3_RRS, INST3_CO * INST3_RSEG>> res,
#elif INST3_ADD
                            aie::port<input_window_int8 *, aie::shape<INST3_XR, INST3_CO * INST3_IPX>> res,
#endif
                            aie::port<output_window_int8 *, aie::shape<INST3_NR, INST3_CO * INST3_IPX>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
#ifdef INST3_STAMP /* probe (pass form): cycle totals of invocation INST3_STAMP of every core (all, the gap since the previous invocation ended, the addend waits, x wait, w wait, MAC, table + add + store, z wait), written as 8 words over the first 32 output bytes of the core in invocation INST3_STAMP + 1 (GOLDEN fails by design; the test prints them). No klog: its ring is under this kernel's port buffers */
    static int st_inv = 0;
    static unsigned st_keep[8], st_out;
    unsigned st_r0 = 0, st_rw = 0, st_xw = 0, st_ww = 0, st_mac = 0, st_ep = 0, st_zw = 0;
#ifdef __chess__
#define INST3_NOW() inst3_cyc()
#else
#define INST3_NOW() ((unsigned)aie::tile::current().cycles())
#endif
    const unsigned st_in = INST3_NOW();
    st_r0 = st_in - st_out;
#endif
    /* the column's weights stay in the port block for the whole launch (released at the end) */
    /* the column's weights: OPC planes, each as two half blocks (a port block is at most 8 KB); copied into wl as
       [plane][tap][cb][k][n], the order the mmul operands are read in */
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
    const int8_t *pp = (const int8_t *)inst_p + pm * INST3_PSZ;
    const int32_t *Bv = (const int32_t *)pp;
    const int16_t *Mv = (const int16_t *)(pp + INST3_OPC * 32);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
#if defined(INST3_LUTB) && defined(__chess__) && INST3_LUTB
    alignas(64) int16_t inst3_lutab[512];
    aiehlc_lut8_set_at(inst3_lutab, inst3_lutcd, pp + INST3_OPC * 48);
#define INST3_LUT_APPLY(d, n) aiehlc_lut8_apply_at(inst3_lutab, inst3_lutcd, d, n)
#else
    aiehlc_lut8 L;
    aiehlc_lut8_set(L, pp + INST3_OPC * 48);
#define INST3_LUT_APPLY(d, n) aiehlc_lut8_apply(L, d, n)
#endif
#if !INST3_SLIM
    alignas(64) int32_t bpat[INST3_OPC][32];
    alignas(64) int16_t mpat[INST3_OPC][32];
    for (int p = 0; p < INST3_OPC; p++)
        for (int i = 0; i < 32; i++) { /* lane i of a 32-lane half is (pixel i / 8, channel i % 8) */
            bpat[p][i] = Bv[8 * p + (i & 7)];
            mpat[p][i] = Mv[8 * p + (i & 7)];
        }
#endif
    aie::accum<acc32, 64> binit[INST3_OPC]; /* the bias starts each plane's accumulator */
    aie::vector<int16_t, 32> mv[INST3_OPC];
    for (int p = 0; p < INST3_OPC; p++) {
#if INST3_SLIM /* lane i of a 32-lane half is (pixel i / 8, channel i % 8): the plane's 8 values four times */
        const aie::vector<int32_t, 8> b8 = aie::load_v<8>(Bv + 8 * p);
        const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8);
        const aie::vector<int32_t, 32> bv = aie::concat(b16, b16);
        const aie::vector<int16_t, 8> m8 = aie::load_v<8>(Mv + 8 * p);
        const aie::vector<int16_t, 16> m16 = aie::concat(m8, m8);
        mv[p] = aie::concat(m16, m16);
#else
        const aie::vector<int32_t, 32> bv = aie::load_v<32>(bpat[p]);
        mv[p] = aie::load_v<32>(mpat[p]);
#endif
        aie::accum<acc32, 32> bh;
        bh.from_vector(bv, 0);
        binit[p].insert(0, bh);
        binit[p].insert(1, bh);
    }
#if INST3_QP /* Form B: no band */
#elif INST3_FULLBAND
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
#if INST3_RPP > 1 /* the RPP rows of a pass: requantized rows and partial sums per row (sc / qacc name one row's part) */
#if !INST3_DIRZ
    alignas(64) static int8_t scb[INST3_RPP][INST3_OPC][INST3_ROWP];
#endif
    alignas(64) static int32_t qaccb[INST3_RPP][INST3_OPC][INST3_NT][64];
#elif !INST3_DIRZ
    alignas(64) static int8_t sc[INST3_OPC][INST3_ROWP]; /* one output row, requantized: INST3_NT tiles of 8 px per plane */
#endif
#if INST3_RPP > 1
#elif INST3_QP /* Form B: the partial sums of every plane and tile between the passes h of one row */
    alignas(64) static int32_t qacc[INST3_OPC][INST3_NT][64];
#elif INST3_WSTREAM && INST3_NH > 1
    alignas(64) static int32_t sacc[INST3_NT][64]; /* partial sums of one plane's tiles between its weight blocks */
#endif
#if INST3_ADD && INST3_QP && INST3_RPP > 1
    alignas(64) static int8_t arow[INST3_OPC][INST3_RPP * INST3_PITCH]; /* the addend bytes of the RPP rows of each plane, gathered from the NH segments */
#elif INST3_ADD && INST3_QP && INST3_SLIM
    alignas(64) static int8_t arow[INST3_OPC][INST3_IPX]; /* the interior bytes of the addend row, gathered from its NH segments */
#elif INST3_ADD && INST3_QP
    alignas(64) static int8_t arow[INST3_OPC][INST3_PITCH]; /* the addend row of the output row, gathered from its NH segments */
#elif INST3_ADD && INST3_BQ
    alignas(64) static int8_t arow[2][INST3_OPC][INST3_IPX]; /* the addend rows y + 1 (in use) and y + 2, by row parity */
#elif INST3_ADD
    const int8_t *ar_cur = 0; /* the addend row of the output row being computed (rider round y + 1) */
#endif
#if INST3_QP /* Form B: no prologue, every row loads its blocks */
#elif INST3_FULLBAND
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
#if INST3_ADD && INST3_BQ /* round 1: addend padded row 1 = output row 0's addend */
    INST3_RESCOPY(1)
#elif INST3_ADD /* round 1: addend padded row 1 = output row 0's addend, held until output row 0 is done */
    ar_cur = INST3_RESLOAD(1);
#endif
    INST3_LOADROW(1, INST3_NROW * pn + 1)
#endif
    for (int rb = 0; rb < INST3_NBLK; rb++) {
#ifdef INST3_STAMP
        const unsigned st_z0 = INST3_NOW();
#endif
        int8_t *o = aie::store_buffer(z, {INST3_NROW * pn + INST3_ROWB * rb, INST3_OPC * pm * INST3_IPX},
                                      {INST3_ROWB, INST3_OPC * INST3_IPX}, {.depth = 2, .align = 64});
#ifdef INST3_STAMP
        st_zw += INST3_NOW() - st_z0;
#endif
#if INST3_RPP > 1 /* q is the first of the RPP output rows of a pass */
        for (int q = 0; q < INST3_ROWB; q += INST3_RPP) {
#else
        for (int q = 0; q < INST3_ROWB; q++) {
#endif
            const int y = INST3_ROWB * rb + q; /* output row of the core: padded rows y, y + 1, y + 2 */
#if INST3_QP
            /* Form B: row y in NH passes h. Pass h reads its 3 padded rows x CBS channel blocks as one block, in place, and
               the weight block of each plane (stream order [y][h][p]); the partial sums persist in qacc between passes */
            int8_t *orow = o + q * INST3_OPC * INST3_IPX;
#if INST3_DIRZ && INST3_RPP == 1 /* the plane rows of the output block take the requantized tiles */
            int8_t *sc[INST3_OPC];
            for (int p = 0; p < INST3_OPC; p++)
                sc[p] = orow + p * INST3_IPX;
#endif
            for (int h = 0; h < INST3_NH; h++) {
#if INST3_ADD /* the addend segment of this round (the rider's chunk comes before its host's): copied, released */
                {
#ifdef INST3_STAMP
                    const unsigned st_a0 = INST3_NOW();
#endif
                    const int8_t *ag = INST3_RESLOADQ(y, h);
#ifdef INST3_STAMP
                    st_rw += INST3_NOW() - st_a0;
#endif
#if INST3_RPP > 1 /* segment h of the RPP rows of each plane (RSEG is a multiple of 16) */
                    for (int p = 0; p < INST3_OPC; p++) {
                        const int8_t *__restrict gs = ag + p * INST3_RSEG;
                        int8_t *__restrict gd = arow[p] + h * INST3_RSEG;
                        for (int k = 0; k < INST3_RSEG; k += 16)
                            chess_prepare_for_pipelining aie::store_v(gd + k, aie::load_v<16>(gs + k));
                    }
#elif INST3_ADDPROBE != 1
#if INST3_SLIM /* the segment's bytes inside the IPX interior bytes of the row */
                    /* the count is fixed per pass, so the copy is a hardware loop (with the two conditions in the loop
                       test it was a branch loop of 14 cycles per 32 bytes: 11 k cycles per image on layer 16) */
                    const int seg_n = (h + 1) * INST3_RSEG <= INST3_IPX ? INST3_RSEG : INST3_IPX - h * INST3_RSEG;
                    for (int p = 0; p < INST3_OPC; p++) {
                        const int8_t *__restrict gs = ag + p * INST3_RSEG;
                        int8_t *__restrict gd = arow[p] + h * INST3_RSEG;
                        for (int k = 0; k < seg_n; k += 32)
                            chess_prepare_for_pipelining aie::store_v(gd + k, aie::load_v<32>(gs + k));
                    }
#else
                    for (int p = 0; p < INST3_OPC; p++)
                        for (int k = 0; k < INST3_RSEG; k += 32)
                            aie::store_v(arow[p] + h * INST3_RSEG + k, aie::load_v<32>(ag + p * INST3_RSEG + k));
#endif
#else
                    (void)ag;
#endif
                    aie::release(res);
                }
#endif
#ifdef INST3_STAMP
                const unsigned st_x0 = INST3_NOW();
#endif
#if INST3_RPP > 1 /* CBS planes x (RPP + 2) padded rows: the rows of all RPP output rows of this pass */
                const int8_t *xg = aie::load_buffer(x, {h * INST3_CBS, INST3_NROW * pn + y, 0},
                                                    {INST3_CBS, INST3_RPP + 2, INST3_PITCH}, INST3_OPTS_XB);
#elif INST3_QPL3
                const int8_t *xb = aie::load_buffer(x, {h * INST3_CBS, INST3_NROW * pn + y, 0},
                                                    {INST3_CBS, 3, INST3_PITCH}, INST3_OPTS_XB);
#elif INST3_QPL
                const int8_t *xb = aie::load_buffer(x, {h * INST3_CBS, (INST3_NROW * pn + y) * INST3_PITCH},
                                                    {INST3_CBS, 3 * INST3_PITCH}, INST3_OPTS_X);
#else
                const int8_t *xb = aie::load_buffer(x, {INST3_NROW * pn + y, h * INST3_CBS * INST3_IPX2},
                                                    {3, INST3_CBS * INST3_IPX2}, INST3_OPTS_X);
#endif
#ifdef INST3_STAMP
                st_xw += INST3_NOW() - st_x0;
#endif
                for (int p = 0; p < INST3_OPC; p++) {
#ifdef INST3_STAMP
                    const unsigned st_w0 = INST3_NOW();
#endif
#if INST3_ADD && INST3_RBC /* the plane's weights are constants of the kernel (the block order of NH 1) */
                    const int8_t *ws = inst_wc + (INST3_OPC * pm + p) * INST3_PL;
#elif INST3_WONCE /* the held round: block (h, p) of the column, the same for every row */
                    const int8_t *ws = aie::load_buffer(w, {pm, (h * INST3_OPC + p) * INST3_BLKB}, {1, INST3_BLKB}, INST3_OPTS_WS);
#else
                    const int8_t *ws = aie::load_buffer(w, {pm, ((y * INST3_NH + h) * INST3_OPC + p) * INST3_BLKB},
                                                        {1, INST3_BLKB}, INST3_OPTS_WS);
#endif
#ifdef INST3_STAMP
                    const unsigned st_m0 = INST3_NOW();
                    st_ww += st_m0 - st_w0;
#endif
#if INST3_RPP > 1 /* the weight block serves every row of the pass: row r reads the block from its padded row r on */
                    for (int r = 0; r < INST3_RPP; r++) {
                    const int8_t *const xb = xg + r * INST3_PITCH;
                    int32_t (*const qacc)[INST3_NT][64] = qaccb[r];
#if INST3_DIRZ /* row r of the pass in the output block: [OPC planes][IPX] */
                    int8_t (*const sc)[INST3_IPX] = (int8_t (*)[INST3_IPX])(orow + r * INST3_OPC * INST3_IPX);
#else
                    int8_t (*const sc)[INST3_ROWP] = scb[r];
#endif
#endif
#if INST3_QPT == 1
                    for (int t = 0; t < INST3_NT; t++) {
                        aie::accum<acc32, 64> ai = binit[p];
                        if (h > 0) {
                            aie::accum<acc32, 32> s0, s1;
                            s0.from_vector(aie::load_v<32>(qacc[p][t]), 0);
                            s1.from_vector(aie::load_v<32>(qacc[p][t] + 32), 0);
                            ai.insert(0, s0);
                            ai.insert(1, s1);
                        }
                        INST3_MM m(ai);
                        for (int dy = 0; dy < 3; dy++)
                            for (int dx = 0; dx < 3; dx++)
                                for (int cbl = 0; cbl < INST3_CBS; cbl++)
                                    m.mac(aie::load_unaligned_v<64>(xb + INST3_XAT(cbl, dy) + INST3_TB(t) * 8 + dx * 8, 8),
                                          aie::load_v<64>(ws + ((dy * 3 + dx) * INST3_CBS + cbl) * 64));
                        const aie::accum<acc32, 64> r = m.to_accum();
                        if (h < INST3_NH - 1) {
                            aie::store_v(qacc[p][t], r.extract<32>(0).to_vector<int32_t>(0));
                            aie::store_v(qacc[p][t] + 32, r.extract<32>(1).to_vector<int32_t>(0));
                        } else {
                            INST3_REQP(r, p, t)
                        }
                    }
#elif INST3_QPT == 5 /* five tile accumulators live: one weight block read feeds five MACs per tap */
#if INST3_NT % 5 != 0
#error "INST3_QPT 5 needs NT a multiple of 5"
#endif
                    for (int tg = 0; tg < INST3_NT; tg += 5) {
                        aie::accum<acc32, 64> a0 = binit[p], a1 = binit[p], a2 = binit[p], a3 = binit[p], a4 = binit[p];
                        if (h > 0) {
                            INST3_QINIT(a0, p, tg + 0)
                            INST3_QINIT(a1, p, tg + 1)
                            INST3_QINIT(a2, p, tg + 2)
                            INST3_QINIT(a3, p, tg + 3)
                            INST3_QINIT(a4, p, tg + 4)
                        }
                        INST3_MM m0(a0), m1(a1), m2(a2), m3(a3), m4(a4);
#if INST3_QPSH
#if INST3_W != 8 * INST3_NT
#error "INST3_QPSH needs W = 8 NT (tile t starts at byte 64 t of the row, no clamped last tile)"
#endif
                        for (int dy = 0; dy < 3; dy++)
                            for (int cbl = 0; cbl < INST3_CBS; cbl++) {
                                const int8_t *ap = xb + INST3_XAT(cbl, dy) + tg * 64;
                                const aie::vector<int8_t, 64> A0 = aie::load_v<64>(ap), A1 = aie::load_v<64>(ap + 64),
                                                              A2 = aie::load_v<64>(ap + 128), A3 = aie::load_v<64>(ap + 192),
                                                              A4 = aie::load_v<64>(ap + 256), A5 = aie::load_v<64>(ap + 320);
                                INST3_SHMAC(ws, dy, cbl, 0, INST3_SH0)
                                INST3_SHMAC(ws, dy, cbl, 1, INST3_SH8)
                                INST3_SHMAC(ws, dy, cbl, 2, INST3_SH16)
                            }
#else
                        for (int dy = 0; dy < 3; dy++)
                            for (int dx = 0; dx < 3; dx++)
                                for (int cbl = 0; cbl < INST3_CBS; cbl++) {
                                    const int8_t *ap = xb + INST3_XAT(cbl, dy) + dx * 8;
                                    const aie::vector<int8_t, 64> wv = aie::load_v<64>(ws + ((dy * 3 + dx) * INST3_CBS + cbl) * 64);
                                    m0.mac(aie::load_unaligned_v<64>(ap + INST3_TB(tg + 0) * 8, 8), wv);
                                    m1.mac(aie::load_unaligned_v<64>(ap + INST3_TB(tg + 1) * 8, 8), wv);
                                    m2.mac(aie::load_unaligned_v<64>(ap + INST3_TB(tg + 2) * 8, 8), wv);
                                    m3.mac(aie::load_unaligned_v<64>(ap + INST3_TB(tg + 3) * 8, 8), wv);
                                    m4.mac(aie::load_unaligned_v<64>(ap + INST3_TB(tg + 4) * 8, 8), wv);
                                }
#endif /* INST3_QPSH */
                        const aie::accum<acc32, 64> r0 = m0.to_accum(), r1 = m1.to_accum(), r2 = m2.to_accum(),
                                                    r3 = m3.to_accum(), r4 = m4.to_accum();
                        INST3_QOUT(r0, h, p, tg + 0)
                        INST3_QOUT(r1, h, p, tg + 1)
                        INST3_QOUT(r2, h, p, tg + 2)
                        INST3_QOUT(r3, h, p, tg + 3)
                        INST3_QOUT(r4, h, p, tg + 4)
                    }
#elif INST3_QPT == 3 /* one group of the three tiles (NT 3): one weight block read feeds three MACs per tap */
#if INST3_NT != 3
#error "INST3_QPT 3 needs NT 3"
#endif
                    {
                        aie::accum<acc32, 64> a0 = binit[p], a1 = binit[p], a2 = binit[p];
                        if (h > 0) {
                            INST3_QINIT(a0, p, 0)
                            INST3_QINIT(a1, p, 1)
                            INST3_QINIT(a2, p, 2)
                        }
                        INST3_MM m0(a0), m1(a1), m2(a2);
#if INST3_QPSH
#if INST3_W == 20 /* tile starts 0, 8, 12 (the last tile is shifted 4 px): slots A0 A1 A2; tile 2 reads (A1, A2) at 32 + 8 dx */
                        for (int dy = 0; dy < 3; dy++)
                            for (int cbl = 0; cbl < INST3_CBS; cbl++) {
                                const int8_t *ap = xb + INST3_XAT(cbl, dy);
                                const aie::vector<int8_t, 64> A0 = aie::load_v<64>(ap), A1 = aie::load_v<64>(ap + 64),
                                                              A2 = aie::load_v<64>(ap + 128);
                                INST3_SHMAC3(ws, dy, cbl, 0, A0, A1, aie::shuffle_down_fill(A1, A2, 32))
                                INST3_SHMAC3(ws, dy, cbl, 1, aie::shuffle_down_fill(A0, A1, 8), aie::shuffle_down_fill(A1, A2, 8),
                                             aie::shuffle_down_fill(A1, A2, 40))
                                INST3_SHMAC3(ws, dy, cbl, 2, aie::shuffle_down_fill(A0, A1, 16), aie::shuffle_down_fill(A1, A2, 16),
                                             aie::shuffle_down_fill(A1, A2, 48))
                            }
#elif INST3_W == 24 /* tile starts 0, 8, 16: slots A0 .. A3 */
                        for (int dy = 0; dy < 3; dy++)
                            for (int cbl = 0; cbl < INST3_CBS; cbl++) {
                                const int8_t *ap = xb + INST3_XAT(cbl, dy);
                                const aie::vector<int8_t, 64> A0 = aie::load_v<64>(ap), A1 = aie::load_v<64>(ap + 64),
                                                              A2 = aie::load_v<64>(ap + 128), A3 = aie::load_v<64>(ap + 192);
                                INST3_SHMAC3(ws, dy, cbl, 0, A0, A1, A2)
                                INST3_SHMAC3(ws, dy, cbl, 1, aie::shuffle_down_fill(A0, A1, 8), aie::shuffle_down_fill(A1, A2, 8),
                                             aie::shuffle_down_fill(A2, A3, 8))
                                INST3_SHMAC3(ws, dy, cbl, 2, aie::shuffle_down_fill(A0, A1, 16), aie::shuffle_down_fill(A1, A2, 16),
                                             aie::shuffle_down_fill(A2, A3, 16))
                            }
#else
#error "INST3_QPSH with INST3_QPT 3 needs W 20 or 24"
#endif
#else
                        for (int dy = 0; dy < 3; dy++)
                            for (int dx = 0; dx < 3; dx++)
                                for (int cbl = 0; cbl < INST3_CBS; cbl++) {
                                    const int8_t *ap = xb + INST3_XAT(cbl, dy) + dx * 8;
                                    const aie::vector<int8_t, 64> wv = aie::load_v<64>(ws + ((dy * 3 + dx) * INST3_CBS + cbl) * 64);
                                    m0.mac(aie::load_unaligned_v<64>(ap + INST3_TB(0) * 8, 8), wv);
                                    m1.mac(aie::load_unaligned_v<64>(ap + INST3_TB(1) * 8, 8), wv);
                                    m2.mac(aie::load_unaligned_v<64>(ap + INST3_TB(2) * 8, 8), wv);
                                }
#endif /* INST3_QPSH */
                        const aie::accum<acc32, 64> r0 = m0.to_accum(), r1 = m1.to_accum(), r2 = m2.to_accum();
                        INST3_QOUT(r0, h, p, 0)
                        INST3_QOUT(r1, h, p, 1)
                        INST3_QOUT(r2, h, p, 2)
                    }
#else
#error "INST3_QPT is 1, 3 or 5"
#endif
#if INST3_RPP > 1
                    }
#endif
#ifdef INST3_STAMP
                    st_mac += INST3_NOW() - st_m0;
#endif
#if INST3_ADD && INST3_RBC
#else
                    aie::release(w);
#endif
                }
                aie::release(x);
            }
#else
#if INST3_BAND2
            /* band rows 0 (padded row y) and 1 (y + 1) are static; row y + 2 is used in its DMA window until the row is done */
#if INST3_ADD && INST3_BQ /* rider round y + 2: padded addend row y + 2 (the next output row's) */
            INST3_RESCOPY(y + 2)
#elif INST3_ADD /* rider round y + 2 (its host round, before the host's row): padded addend row y + 2 */
            const int8_t *ar_next = INST3_RESLOAD(y + 2);
#endif
            const int8_t *xr = aie::load_buffer(x, {INST3_NROW * pn + y + 2, 0}, {1, INST3_XW}, INST3_OPTS_X);
            const int8_t *rp[3] = {band[0], band[1], xr};
#else
#if !INST3_FULLBAND
            /* fixed slots: slot 0 = padded row y, slot 1 = y + 1, slot 2 = y + 2. Rows shift down, then row y + 2 loads */
            if (y > 0) {
                INST3_COPYROW(0, 1)
                INST3_COPYROW(1, 2)
            }
#if INST3_ADD /* rider round y + 2 (its host round, before the host's row): padded addend row y + 2 */
            const int8_t *ar_next = INST3_RESLOAD(y + 2);
#endif
            INST3_LOADROW(2, INST3_NROW * pn + y + 2)
#endif
#if INST3_FULLBAND
            const int8_t *rp[3] = {band[y], band[y + 1], band[y + 2]};
#else
            const int8_t *rp[3] = {band[0], band[1], band[2]};
#endif
#endif
            int8_t *orow = o + q * INST3_OPC * INST3_IPX;
#if INST3_BQ
            for (int p = 0; p < INST3_OPC; p++) { /* plane p: its weight block of this row; five tile accumulators per group */
                const int8_t *ws = aie::load_buffer(w, {pm, (y * INST3_OPC + p) * INST3_BLKB}, {1, INST3_BLKB}, INST3_OPTS_WS);
                for (int tg = 0; tg < INST3_NT; tg += 5) {
                    INST3_MM m0(binit[p]), m1(binit[p]), m2(binit[p]), m3(binit[p]), m4(binit[p]);
                    for (int dy = 0; dy < 3; dy++)
                        for (int cbl = 0; cbl < INST3_CBS; cbl++) {
                            const int8_t *ap = rp[dy] + cbl * INST3_PITCH + tg * 64;
                            const aie::vector<int8_t, 64> A0 = aie::load_v<64>(ap), A1 = aie::load_v<64>(ap + 64),
                                                          A2 = aie::load_v<64>(ap + 128), A3 = aie::load_v<64>(ap + 192),
                                                          A4 = aie::load_v<64>(ap + 256), A5 = aie::load_v<64>(ap + 320);
                            INST3_SHMAC(ws, dy, cbl, 0, INST3_SH0)
                            INST3_SHMAC(ws, dy, cbl, 1, INST3_SH8)
                            INST3_SHMAC(ws, dy, cbl, 2, INST3_SH16)
                        }
                    const aie::accum<acc32, 64> r0 = m0.to_accum(), r1 = m1.to_accum(), r2 = m2.to_accum(),
                                                r3 = m3.to_accum(), r4 = m4.to_accum();
                    INST3_REQ(r0, p, tg + 0)
                    INST3_REQ(r1, p, tg + 1)
                    INST3_REQ(r2, p, tg + 2)
                    INST3_REQ(r3, p, tg + 3)
                    INST3_REQ(r4, p, tg + 4)
                }
                aie::release(w);
            }
#elif INST3_WSTREAM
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
#endif /* INST3_QP */
#ifdef INST3_STAMP
            const unsigned st_e0 = INST3_NOW();
#endif
#if INST3_RPP > 1 /* the RPP rows of the pass: one table pass over them, then the interior bytes into the output block */
#if INST3_ACT && INST3_DIRZ
            INST3_LUT_APPLY(orow, INST3_RPP * INST3_OPC * INST3_IPX / 32);
#elif INST3_ACT
            INST3_LUT_APPLY(&scb[0][0][0], INST3_RPP * INST3_OPC * INST3_ROWP / 32);
#endif
#if !INST3_DIRZ
            for (int r = 0; r < INST3_RPP; r++)
                for (int p = 0; p < INST3_OPC; p++)
                    for (int i = 0; i < INST3_IPX; i += 32)
                        aie::store_v(orow + (r * INST3_OPC + p) * INST3_IPX + i, aie::load_v<32>(scb[r][p] + i));
#endif
#elif INST3_ACT && INST3_DIRZ
            INST3_LUT_APPLY(orow, INST3_OPC * INST3_IPX / 32);
#elif INST3_ACT
            INST3_LUT_APPLY(&sc[0][0], INST3_OPC * INST3_ROWP / 32);
#endif
#if INST3_ADD && INST3_QP && INST3_RPP > 1 /* after the SiLU table: row r of plane p against its gathered addend row */
            for (int r = 0; r < INST3_RPP; r++)
                for (int p = 0; p < INST3_OPC; p++)
                    INST3_ADDROW(orow + (r * INST3_OPC + p) * INST3_IPX, arow[p] + r * INST3_PITCH)
#elif INST3_ADD && INST3_QP && INST3_ADDPROBE /* probe: no add (GOLDEN fails by design) */
#elif INST3_ADD && INST3_QP /* after the SiLU table (engine order: LUT, then the add): the gathered addend row */
            for (int p = 0; p < INST3_OPC; p++)
                INST3_ADDROW(sc[p], arow[p])
#elif INST3_ADD && INST3_BQ /* the copied addend row y + 1 */
            for (int p = 0; p < INST3_OPC; p++)
                INST3_ADDROW(sc[p], arow[(y + 1) & 1][p])
#elif INST3_ADD /* after the SiLU table (engine order: LUT, then the add) */
            for (int p = 0; p < INST3_OPC; p++)
                INST3_ADDROW(sc[p], ar_cur + p * INST3_IPX)
#endif
#if !INST3_DIRZ && INST3_RPP == 1
            for (int p = 0; p < INST3_OPC; p++)
                for (int i = 0; i < INST3_IPX; i += 32) /* pixels 0 .. W - 1 of the plane row; the overhang is dropped */
                    aie::store_v(orow + p * INST3_IPX + i, aie::load_v<32>(sc[p] + i));
#endif
#ifdef INST3_STAMP
            st_ep += INST3_NOW() - st_e0;
            if (st_inv == INST3_STAMP + 1 && y == 0)
                for (int i = 0; i < 32; i++)
                    orow[i] = ((const int8_t *)st_keep)[i];
#endif
#if INST3_ADD && !INST3_QP && !INST3_BQ /* the oldest addend window (row y + 1, used above) is released; row y + 2 is held for the next row */
            aie::release(res);
            ar_cur = ar_next;
#endif
        }
        aie::commit(z);
    }
#if INST3_ADD && !INST3_QP && !INST3_BQ /* the last round's addend row (padded row NR + 1) is not used */
    aie::release(res);
#endif
#ifdef INST3_STAMP
    if (st_inv++ == INST3_STAMP) {
        st_keep[0] = INST3_NOW() - st_in, st_keep[1] = st_r0, st_keep[2] = st_rw, st_keep[3] = st_xw;
        st_keep[4] = st_ww, st_keep[5] = st_mac, st_keep[6] = st_ep, st_keep[7] = st_zw;
    }
    st_out = INST3_NOW();
#endif
}
