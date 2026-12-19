/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* p2_desc.h -- P2 conv-tile + epilogue probe, shared by kernel and host. */
#ifndef P2_DESC_H
#define P2_DESC_H
#define P2_MAGIC 0x50324F4B
#define P2_RES_ADDR 0x7C000
#define P2_CQ 4      /* input blocks of 8 channels per tile (Cin 32) */
#define P2_NPAIR 64  /* tiles of 16 px x 16 co per run */
#define P2_NA 8      /* distinct A tiles (cycled) */
#define P2_S 26      /* requantize shift */
#define P2_R_MAGIC 0
#define P2_R_CYC 1 /* [0] sequential [1] interleaved [2] MAC+requant only [3] LUT only */
#define P2_R_BAD 9 /* [0] sequential [1] interleaved [2] hand-interleaved */
#endif
