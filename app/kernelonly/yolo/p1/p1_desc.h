/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* p1_desc.h -- P1 LUT probe, shared by kernel and host. */
#ifndef P1_DESC_H
#define P1_DESC_H
#define P1_MAGIC 0x50314F4B
#define P1_RES_ADDR 0x7C000
#define P1_BYTES 16384 /* lookups per variant: 16 KB of int8 keys, in place */
#define P1_NV 7        /* LUT 1/2/4/8 per trip; qsilu3 (4/trip); requant alone; requant + qsilu3 fused */
#define P1_NACC 4096   /* epilogue tests: int32 accumulators -> int8 outputs */
#define P1_REQ_S 28
#define P1_R_MAGIC 0
#define P1_R_CYC 1 /* [P1_NV] cycles */
#define P1_R_BAD 8 /* [P1_NV] mismatching bytes vs the scalar reference */
#endif
