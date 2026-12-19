/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * dk: the dataflow-engine core program (yolo26m_dataflow_engine.md). Every core runs
 * the same ELF; what it computes and where its rows come from / go to is this
 * descriptor, written by the host into DK_DESC before launch. All addresses are
 * CORE addresses as this core sees them (a neighbour's memory through its window:
 * own 0x7xxxx, west 0x5xxxx, north 0x6xxxx, south 0x4xxxx) and all lock ids are this
 * core's ids (own 48 + n, west 16 + n, north 32 + n, south 0 + n).
 *
 * Per output row oh (0 .. H - 1):
 *   inputs   acquire FULL so data rows up to min(oh + halo, H - 1) are present
 *   outputs  acquire EMPTY (value = its consumer count)
 *   ops      conv 1x1 / 3x3 s1 (+ fused add) into an output slot, then SiLU LUT
 *   copies   input row oh blocks into an output slot (forwarding an addend)
 *   outputs  release every consumer's FULL lock
 *   inputs   release EMPTY of the rows no later output row reads
 * Row slot of data row y in a ring: base + ((y + row_off) % nslot) * slot.
 ******************************************************************************/
#pragma once
#include <stdint.h>

#define DK_DESC 0x70A00u /* descriptor (int32 words) */
#define DK_ARENA 0x71000u /* host-laid-out: LUT tables, weights, rings */
#define DK_MAGIC 0xD0C0DE01

#define DK_NIN 3
#define DK_NOP 3
#define DK_NOUT 2
#define DK_NCOPY 2
#define DK_NSEG 2

typedef struct {
    int32_t addr, slot, nslot, row_off, rows_total; /* rows_total: rows the ring ever carries */
    int32_t halo;                                    /* 1: 3x3 reader (rows oh - 1 .. oh + 1), 0: row oh only */
    int32_t lk_full, lk_empty;                       /* -1: none (no acquire / this core never frees) */
    int32_t zrow;                                    /* zero-point row for data rows outside 0 .. H - 1 (0: none) */
} dk_in;

typedef struct {
    int32_t in, off, stride, ncb; /* source: input index, byte offset in the slot, block stride, blocks */
} dk_seg;

typedef struct {
    int32_t k;                /* 0: unused, 1: 1x1, 3: 3x3 s1 */
    dk_seg seg[DK_NSEG];      /* 3x3: one segment, offset = the block's padded px 0 */
    int32_t wgt, npass, shift, lutab, lutcd; /* shift: S | (S1 + 1) << 8 (S1 + 1 = 0: one-stage requant) */
    int32_t out, dst_off, dst_stride; /* output index, byte offset of block 0 in the slot, block stride */
    int32_t add_in, add_off, add_stride, av, aa, ac, ash; /* add_in -1: no add */
} dk_op;

typedef struct {
    int32_t in, src_off, src_stride, out, dst_off, dst_stride, nblk; /* in -1: unused */
} dk_copy;

typedef struct {
    int32_t addr, slot, nslot;          /* own ring; 0 addr: unused */
    int32_t lk_empty, empty_val;        /* acquire EMPTY by empty_val (one per consumer) */
    int32_t nfull, lk_full[4];          /* release each consumer's FULL */
    int32_t brd_off, brd_n, brd_stride, brd_z; /* border blocks filled at start (8-px zero-point borders) */
} dk_out;

typedef struct {
    int32_t magic, done, st[6];
    int32_t H, nin, nop, nout, ncopy, W, pad_[2]; /* W: px per row unit (0 = 160; 80 = half rows) */
    dk_in in[DK_NIN];
    dk_op op[DK_NOP];
    dk_out out[DK_NOUT];
    dk_copy copy[DK_NCOPY];
} dk_desc;
