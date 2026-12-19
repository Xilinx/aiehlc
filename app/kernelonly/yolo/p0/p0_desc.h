/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* p0_desc.h -- shared by the P0 probe kernel and host (plain C). */
#ifndef P0_DESC_H
#define P0_DESC_H

#define P0_MAGIC 0x50304F4B
#define P0_RES_ADDR 0x7C000 /* p0_res (core view), aieml.bcf */
#define P0_RES_WORDS 512
#define P0_R_MAGIC 0
#define P0_R_CYC_LUT 1
#define P0_R_CYC 2   /* [NKB][3] cycles: 1x1, 3x3s1, 3x3s2 */
#define P0_R_LUT 64  /* int8[256] */
#define P0_R_SRS 128 /* int8[NSHIFT][64] */
#define P0_R_ADD 240 /* int8[64] */
#define P0_R_SINK 384
#define P0_R_EPI 320  /* int8[64] */
#define P0_R_EPIX 448 /* int32[64] */
#define P0_R_MM 256   /* int32[64] */

#define P0_NSHIFT 5
#define P0_SHIFTS {16, 24, 31, 34, 40}
#define P0_ADD_AV 9000
#define P0_ADD_AA (-5000)
#define P0_ADD_C 123456
#define P0_ADD_SH 14

#define P0_NKB 3
#define P0_KBS {2, 8, 16}
#define P0_REPS 64
#define P0_WST 24
#define P0_A_BYTES (3 * 16 * P0_WST * 8 + 256) /* 3x3: [3][kb][WST][8] + slack */
#define P0_B_BYTES (9 * 16 * 128)              /* [9][kb][2][64] */

#endif
