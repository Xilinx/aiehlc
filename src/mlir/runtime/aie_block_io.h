/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Kernel-side block-load convention for __global__(op, map) kernels:
//
//   const int8_t *x = aie::load_buffer(win_a, {ih0, iw0, 0}, {IH_T, IW_T, C});
//   int8_t *y       = aie::store_buffer(win_c, {oh0, ow0, oc0}, {OH_T, OW_T, OC_T});
//   ... compute ...
//   aie::release(win_a);   aie::commit(win_c);
//
// Offsets/shapes are ELEMENT coordinates of the port's whole tensor (as in
// Triton's block pointers). The data still arrives by DMA in a fixed order, so
// a load/store does not choose WHAT arrives: it acquires the port's next window
// and CHECKS that the requested block is the one the DMA delivers there. The
// expected block comes from the compiler-derived aiehlc_desc_<port> (emitted
// by convautotile from the same numbers as the port's DMA descriptor), so a
// mismatch -- a wrong offset, shape, or loop order -- is reported with klog tag
// "BLKE" instead of silently computing on the wrong data.
//
// The aiehlc pipeline rewrites the aie:: calls to the functions below (the
// kernel TU's `namespace aie` belongs to the AIE API). Design:
// doc/design/op_mapping_programming_model.md.
#ifndef AIE_BLOCK_IO_H
#define AIE_BLOCK_IO_H

#include <stdint.h>

// bfloat16 ports: on the core a bfloat16 tensor travels in a 16-bit window
// (the pipeline carries it as i16; the kernel works on its blocks through
// `bfloat16` pointers, chess's native type). ADF has no bfloat16 window type.
#ifdef __chess__
typedef input_window_int16 input_window_bfloat16;
typedef output_window_int16 output_window_bfloat16;
// float16 likewise (ADF has no float16 window); fp32 ports use ADF's input_window_float as they are.
typedef input_window_int16 input_window_float16;
typedef output_window_int16 output_window_float16;
#endif

// The kernel-side declarations (op, block sizes, one descriptor + cursor per
// port) are emitted by convautotile::kernelTUDecls from the same Derived
// numbers the ports' GemmSpace / DMA are built from.

// The op of __global__(conv, map): `conv.kh` etc. in the kernel body.
struct aiehlc_conv2d_t {
    int h, w, c, k, kh, kw, stride, pad;
};
// Per-port block descriptor: the block a port delivers in round (i, j) on core
// (p0, p1) is offset[d] = base_p0[d]*p0 + base_p1[d]*p1 + step_i[d]*i +
// step_j[d]*j, shape[d]; rounds run i outer, j inner (the DMA order).
struct aiehlc_blk_desc {
    int rank;
    int shape[4];
    int base_p0[4];
    int base_p1[4];
    int step_i[4];
    int step_j[4];
    int rounds_i;
    int rounds_j;
    // > 0: the kernel computes on the shared-operand logical grid ({.share}, dmaphop_dataflow_plan.md):
    // base_p0 / base_p1 apply to (p0 / 2, p1 + remap_cols (p0 % 2)) instead of (p0, p1).
    int remap_cols;
};
// `map.oh_t` etc. in the kernel body: the mapping's block sizes.
struct aiehlc_kernel_view_t {
    int oh, ow, oh_per_core, oc_per_core, oh_t, ow_t, ih_t, iw_t, c_align;
};
// Blocks handed out on one port (persists across kernel calls): the round (i, j) of the next block,
// wrapping per launch.
struct aiehlc_blk_cursor {
    int n;    // blocks taken (load_buffer / store_buffer)
    int i, j; // round (i outer, j inner) of the next block -- kept running, so a check divides nothing
    int r;    // blocks handed back (release / commit)
};
// A port's cursor for the duration of one kernel call: the pipeline's rewrite declares one per port at the
// top of the kernel body and passes `.c` to every block call, so the counts live in registers (a local)
// and are written back when the call returns.
struct aiehlc_cursor_local {
    aiehlc_blk_cursor &home;
    aiehlc_blk_cursor c;
    explicit aiehlc_cursor_local(aiehlc_blk_cursor &h) : home(h), c(h) {}
    ~aiehlc_cursor_local() { home = c; }
};
// A block offset or shape: {d0, d1, d2[, d3]}.
struct aiehlc_blk {
    int v[4];
};

// AIEHLC_BLOCK_CHECK (default 1): check every block on the core. A dataflow-plan build (aiehlc_plan.h)
// sets it to 0 -- the kernel analysis has already proved every block of every core on x86, and the
// per-block check sits in the tile loop of kernels tuned to the cycle. -DAIEHLC_BLOCK_CHECK=1 restores it.
#ifndef AIEHLC_BLOCK_CHECK
#define AIEHLC_BLOCK_CHECK 1
#endif
// 1 when (off, shape) is the block port `d` delivers next on core (p0, p1).
static inline int aiehlc_blk_check(const aiehlc_blk_desc &d, aiehlc_blk_cursor &cur, int p0, int p1,
                                   const aiehlc_blk &off, const aiehlc_blk &shape) {
    if (!AIEHLC_BLOCK_CHECK)
        return 1;
    if (d.remap_cols > 0) {
        p1 += d.remap_cols * (p0 & 1);
        p0 >>= 1;
    }
    // The round (i, j) wraps per launch with no division (no hardware divide on the AIE scalar unit) and
    // never overflows -- a resident run(-1) graph checks blocks forever.
    const int i = cur.i, j = cur.j, round = i * d.rounds_j + j;
    if (++cur.j >= d.rounds_j) { // next round; wraps per launch (no division on the core)
        cur.j = 0;
        if (++cur.i >= d.rounds_i)
            cur.i = 0;
    }
    int ok = 1;
    for (int k = 0; k < d.rank; ++k) {
        const int want = d.base_p0[k] * p0 + d.base_p1[k] * p1 + d.step_i[k] * i + d.step_j[k] * j;
        if (off.v[k] != want || shape.v[k] != d.shape[k]) {
            klog("BLKE", (k << 16) | round); // dim k, round
            klog("BLKW", want);              // expected offset
            klog("BLKG", off.v[k]);          // requested offset
            ok = 0;
        }
    }
    return ok;
}

// A block's address, converting to the pointer type the kernel assigns it to
// (`const int8_t *`, `const bfloat16 *`, ...) -- as in the kernel analysis and kemu.
// part(i): rows [i R / n, (i + 1) R / n) of a block loaded with {.parts = n} (back to back in a window;
// a dataflow-plan port puts them in different memory banks, PART_STRIDE apart -- aie_block_io_plan.h).
struct aiehlc_block_ptr {
    int8_t *p;
    int part_bytes;
    template <typename T> operator T *() const { return (T *)p; }
    int8_t *part(int i) const { return p + i * part_bytes; }
};
// Element bytes of an input window type (window structs hold vector-typed pointers, so not sizeof).
static inline int aiehlc_elem_bytes(input_window_int8 *) { return 1; }
static inline int aiehlc_elem_bytes(input_window_uint8 *) { return 1; }
static inline int aiehlc_elem_bytes(input_window_int16 *) { return 2; }
static inline int aiehlc_elem_bytes(input_window_int32 *) { return 4; }
static inline int aiehlc_elem_bytes(input_window_float *) { return 4; }
// The generated window behind a port (every port without a dataflow plan).
template <typename W>
static inline aiehlc_block_ptr aiehlc_window_load(W *win, const aiehlc_blk_desc &d, aiehlc_blk_cursor &cur, int p0,
                                                  int p1, aiehlc_blk off, aiehlc_blk shape, int parts = 1) {
    aiehlc_blk_check(d, cur, p0, p1, off, shape);
    int bytes = aiehlc_elem_bytes(win);
    for (int k = 0; k < d.rank; ++k)
        bytes *= shape.v[k];
    return {(int8_t *)acquire_input_window(win), parts > 1 ? bytes / parts : 0};
}

// The pipeline's rewrite passes every block call the port, its descriptor, its cursor (a local copy) and
// this core's program_id: aiehlc_load_buffer(P, desc, cur, pid0, pid1, off, shape[, parts]),
// aiehlc_release(P, desc, cur, pid0, pid1), ... A dataflow plan with neighbour-shared operands (the
// generated aiehlc_plan.h, included before this header, defines AIEHLC_PLAN_SHARED) brings its own
// implementation of the four calls.
#if defined(AIEHLC_PLAN_SHARED)
#include "aie_block_io_plan.h"
#else
template <typename W>
static inline aiehlc_block_ptr aiehlc_load_buffer(W *win, const aiehlc_blk_desc &d, aiehlc_blk_cursor &cur, int p0,
                                                  int p1, aiehlc_blk off, aiehlc_blk shape, int parts = 1) {
    return aiehlc_window_load(win, d, cur, p0, p1, off, shape, parts);
}
template <typename W>
static inline aiehlc_block_ptr aiehlc_store_buffer(W *win, const aiehlc_blk_desc &d, aiehlc_blk_cursor &cur, int p0,
                                                   int p1, aiehlc_blk off, aiehlc_blk shape) {
    aiehlc_blk_check(d, cur, p0, p1, off, shape);
    return {(int8_t *)acquire_output_window(win), 0};
}
template <typename W> static inline void aiehlc_release(W *win) { release_input_window(win); }
template <typename W> static inline void aiehlc_commit(W *win) { release_output_window(win); }
template <typename W>
static inline void aiehlc_release(W *win, const aiehlc_blk_desc &, aiehlc_blk_cursor &c, int, int) {
    c.r++;
    release_input_window(win);
}
template <typename W>
static inline void aiehlc_commit(W *win, const aiehlc_blk_desc &, aiehlc_blk_cursor &c, int, int) {
    c.r++;
    release_output_window(win);
}
#endif // dataflow plan

#endif // AIE_BLOCK_IO_H
