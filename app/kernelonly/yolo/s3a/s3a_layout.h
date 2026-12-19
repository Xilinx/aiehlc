/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * S3a: yolo26m model.2.m.0's two bottlenecks (4 x 3x3, 2 residual adds) on the four
 * cores of mesh row 0, each reading its west neighbour's memory. Rows are
 * [CB][176][8], data at px 8 (64-B aligned), 8-px zero-point borders.
 *   core 0  L0 = m.0.cv1         in: own IN ring (shim DMA)        out: OUT ring (padded)
 *   core 1  L1 = m.0.cv2 + add   in: core 0 OUT, addend core 0 IN  out: OUT ring (padded)
 *   core 2  L2 = m.1.cv1         in: core 1 OUT                    out: OUT ring, each slot =
 *                                                                       [L2 row padded | L1 row aligned]
 *   core 3  L3 = m.1.cv2 + add   in: core 2 OUT (+ its L1 copy)    out: O ring -> shim DMA
 * Core addresses; host data-memory offset = addr - 0x70000.
 ******************************************************************************/
#pragma once

/* 0x70640 .. 0x70C00: the linker's statics (aieml.bcf leaves it free) */
#define S3_HDR 0x70600u /* int32: [0] role, [1] done magic, [2] total cycles, [3] busy, [4] conv, [5] post */
#define S3_LUTAB 0x70C00u
#define S3_LUTCD 0x71000u
#define S3_LUTRAW 0x71400u
#define S3_WGT 0x71500u /* 2 passes x 4736 B */
#define S3_ROWB (4 * 176 * 8) /* padded row */
#define S3_OUTB (4 * 160 * 8) /* aligned row */
#define S3_NIN 4
#define S3_NOUT 4
#define S3_NO 2
#define S3_IN 0x73A00u    /* core 0: 4 x ROWB */
#define S3_OUT0 0x79200u  /* core 0: 4 x ROWB */
#define S3_OUT1 0x73A00u  /* core 1: 4 x ROWB */
#define S3_ZROW1 0x79200u /* core 1: its zero-point row */
#define S3_OUT2 0x73A00u  /* core 2: 4 x (ROWB + OUTB) */
#define S3_SLOT2 (S3_ROWB + S3_OUTB)
#define S3_ZROW2 0x7E200u
#define S3_ZROW3 0x73A00u /* core 3 */
#define S3_O 0x75000u     /* core 3: 2 x OUTB */

#define S3_LK_IN_EMPTY 0
#define S3_LK_IN_FULL 1
#define S3_LK_OUT_EMPTY 2
#define S3_LK_OUT_FULL 3
#define S3_LK_O_EMPTY 4
#define S3_LK_O_FULL 5
#define S3_MAGIC 0x53A0D0E5
