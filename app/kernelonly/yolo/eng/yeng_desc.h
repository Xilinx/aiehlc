/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* yeng_desc.h -- the YOLO engine's per-layer contract, shared by the AIE kernel,
 * the host driver and yolo_engine.py (which writes the bytes). Plain C, no
 * includes. doc/design/yolo_aie_engine.md has the full picture.
 *
 * DDR activations, "P8" block-planar: [CB][H + 2][WST][8] int8 per image, a
 * 1-pixel border holding the buffer's zero point. Channel c of pixel (h, w)
 * is at plane c / 8, row h + 1, column w + 1, lane c % 8.
 *
 * Mesh: row r takes spatial tile r (a band of output rows -- ROWS -- or of
 * output columns -- COLS), column c a share of the output channel blocks.
 *
 * Weight stream of a mesh column, per image and layer:
 *   head   YE_HEAD_BYTES: int32 words YH_* | LUT int8[256] at YE_LUT_OFF |
 *          per output channel i of the core: B int32 at YE_B_OFF + 4 i, M int16 at
 *          YE_M_OFF + 2 i (zero past the core's channels, to a whole pass)
 *   chunks {B int32[16], M int16[16], pad to 128} [tap][kc][nb][k 8][n 8] int8
 *          (B tiles), chunk (p, q) = pass p's NP
 *          output blocks x input blocks [q CQ, (q+1) CQ), all taps.
 *          RING: P chunks (q = 0). CHUNK: per group, q outer, p inner.
 *          WRES: the P x Q chunks once per image (resident), else per group.
 * Input stream of a mesh row, per image ("slots"):
 *   RING   one slot per input row: [CBI][WSTC][8] (RIN_PX px of each block);
 *          ADD: after the first K-1 rows, per output row: input row, addend row
 *   CHUNK  per group: Q chunk slots [CQ][ROWS_IN][WSTC][8], then (ADD) the
 *          group's addend [CBO][R][WSTC][8]
 * Output: one packet per RPP output rows per core: [RPP][CO][NPX][8] (core
 * MM2S ch0); a shim BD's iteration wrap is 6 bits, so at most 64 per layer.
 */
#ifndef YENG_DESC_H
#define YENG_DESC_H

#define YE_MAGIC 0x31474559 /* "YEG1" */
#define YE_HEAD_BYTES 512
#define YE_STAMP_OFF 224 /* kernel -> host cycle stamps (int32[4]), after the header words */
/* src/tool/ddrflow calibration: host -> kernel cycles to spin in place of one conv row (a YE_NOCOMPUTE kernel),
 * kernel -> host conv-row calls of the last image (a YE_CALIB kernel); between the header words and the stamps */
#define YE_CAL_DELAY_OFF 208
#define YE_CAL_NCALL_OFF 216
#define YE_LUT_OFF 256
#define YE_B_OFF 512
#define YE_M_OFF 1280
#define YE_MAX_CO 192    /* channels per core (head table; unused: params ride in chunks) */
#define YE_PRM_CHUNK 128 /* a chunk opens with its pass's B int32[16], M int16[16] */
#define YE_TILE 64

enum { YK_CONV = 1, YK_DW = 2, YK_POOL = 3, YK_UP = 4, YK_ATTN = 5, YK_IDLE = 6 };
enum { YM_RING = 0, YM_CHUNK = 1 };

enum {
    YH_MAGIC = 0,
    YH_LAYER,   /* engine layer index, for logs */
    YH_KIND,    /* YK_* */
    YH_MODE,    /* YM_* */
    YH_K,       /* kernel size 1 / 3 */
    YH_S,       /* stride 1 / 2 */
    YH_CBI,     /* input channel blocks */
    YH_CQ,      /* input blocks per chunk (RING: = CBI) */
    YH_Q,       /* chunks */
    YH_CO,      /* this core's output blocks */
    YH_NP,      /* output blocks per pass (1 / 2) */
    YH_P,       /* passes */
    YH_NPX,     /* output px this core emits per row */
    YH_MB,      /* M-blocks of 8 output px (MB * 8 >= NPX) */
    YH_WSTC,    /* core slot row stride, px (>= input px needed by MB * 8 outputs) */
    YH_RINPX,   /* input px per row the stream carries (<= WSTC) */
    YH_ROWS,    /* output rows of this core per image */
    YH_R,       /* CHUNK: output rows per group */
    YH_G,       /* CHUNK: groups */
    YH_ROWS_IN, /* CHUNK: input rows per group (RING: all input rows) */
    YH_WRES,    /* weights resident: chunks streamed once per image */
    YH_FLAGS,   /* YF_* */
    YH_SHIFT,   /* requant shift S */
    YH_AV,      /* ADD: out = sat8(v Av + a Aa + C + 2^(SH-1) >> SH) */
    YH_AA,
    YH_AC,
    YH_ASH,
    YH_CBA,   /* ADD: addend blocks in the stream (all output blocks of the layer) */
    YH_CB0,   /* ADD: this core's first output block within those */
    YH_NSLOT, /* input ring slots */
    YH_SLOT,  /* bytes per input slot */
    YH_CHUNK, /* bytes per weight chunk */
    YH_A_W,   /* core addresses (core view) */
    YH_A_RING,
    YH_A_ACC,
    YH_A_OUT,
    YH_A_RES,
    YH_OSLOT,   /* output slots */
    YH_ZIN,     /* input zero point (int8) */
    YH_RPP,     /* output rows per packet (CHUNK: R); an OUT slot holds one packet */
    YH_KS,      /* cascade chain length (1: no cascade). CHUNK only */
    YH_KPOS,    /* this core's position in its chain: 0 adds the bias, KS-1 runs the epilogue */
    YH_TPRE,    /* CHUNK input: blocks of each group before this core's K share (dropped) */
    YH_TPOST,   /* ... and after it */
    YH_A_TRASH, /* 2 KB the dropped stream bytes land on */
    YH_A_LUTCD, /* LUT cd table (1 KB) in a 16 KB bank apart from ye_lut_ab, else ye_lut_cd (0x71000) */
    YH_SHIFT1,  /* two-stage requant: S1 + 1 (acc -> int16 by S1, x M, -> int8 by SHIFT - S1); 0: one stage */
    YH_NWORDS
};

#define YF_LUT 1 /* v = LUT[p] (silu) */
#define YF_ADD 2 /* fused residual add */

#endif
