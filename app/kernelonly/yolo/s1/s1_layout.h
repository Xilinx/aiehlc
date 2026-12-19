/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * S1 core memory layout (core addresses; the host's data-memory offset is
 * addr - 0x70000). Two neighbouring cores: A (layer model.2.m.0.m.0.cv1) and B
 * (cv2 + the fused residual add), B east of A, so B reads A's memory through
 * its WEST window (A's 0x7xxxx = B's 0x5xxxx) and A's locks as ids 16 + n.
 *
 * Rows are [CB][WST = 176][8] with the data at px 8..167 (64-B aligned) and an
 * 8-px zero-point border on each side, so neither core copies a row:
 *   A: input c7 rows stream in (shim -> S2MM ch0) into IN[4]; A writes c8 rows
 *      straight into OUT[4] (requantize, then the LUT in place). A releases only the two border input
 *      rows; B releases every other input row after copying it as its addend.
 *   B: reads OUT rows (3x3) and IN rows (addend) of A, writes c9 rows to O[2],
 *      which its MM2S ch0 streams to the shim.
 ******************************************************************************/
#pragma once

/* 0x70640 .. 0x70C00: the linker's statics (aieml.bcf leaves it free) */
#define S1_HDR 0x70600u    /* int32 words: [0] role (0 A, 1 B), [1] done magic, [2..7] cycle stats */
#define S1_LUTAB 0x70C00u  /* the 4-parallel LUT tables (built on the core from LUTRAW) */
#define S1_LUTCD 0x71000u
#define S1_LUTRAW 0x71400u /* LUT[256] int8, written by the host */
#define S1_WGT 0x71500u      /* 2 weight passes x 4736 B */
#define S1_IN 0x73A00u     /* A: 4 input rows [CB][WST][8] */
#define S1_OUT 0x79200u    /* A: 5 output rows [CB][WST][8] (B's 3x3 input) */
#define S1_ZROW 0x73A00u   /* B: a zero-point row (its top / bottom border) */
#define S1_O 0x75000u      /* B: 2 output rows [CB][W][8] */
#define S1_NIN 4
#define S1_NOUT 5 /* A also holds the previous row while its LUT runs under the next row's MACs */
#define S1_NO 2

/* locks: A's memory module (A uses 48 + id, B 16 + id), B's own (48 + id) */
#define S1_LK_IN_EMPTY 0
#define S1_LK_IN_FULL 1
#define S1_LK_OUT_EMPTY 2
#define S1_LK_OUT_FULL 3
#define S1_LK_O_EMPTY 0
#define S1_LK_O_FULL 1
#define S1_MAGIC 0x51A0D0E5
