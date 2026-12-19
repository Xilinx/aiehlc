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
// AIEHLC_OUT_GO (--define AIEHLC_OUT_GO=<a core lock id 0..15 the kernel does not use>; not defined: nothing
// changes). The output-go lock of an image group that moves its output BDs once per image (the host runtime's
// -DAIEHLC_OG_OUTGO=<the same id>, aie_runtime.c rt_og_go / rt_chgo_pump). The host hands a core the go's of every
// image at the call, so the core loads and computes image i + 1 while the last blocks of image i still drain.
// THE INVARIANT the kernel side keeps: no output block of a kernel call (an image) is handed to the core's DMA
// before the core has taken the host's opening of the lock for that image -- which the host gives only after the
// core's output channel went idle on the previous image and its BDs were moved. To have work during that wait,
// the core stops at its FIRST output commit of the call (AIEHLC_OUT_GO_AHEAD 1, the default); with --define
// AIEHLC_OUT_GO_AHEAD=2 and a ping-pong window whose lock is still closed, the first block is held back (stored,
// its buffer switched, its lock not released) and the core stops at its second commit (or at the end of the call).
// Lock values: 0 = no such group runs (every other launch: nothing is held back), 1 = closed, 2 = open for one
// image (2 -> 0 -> 1 in aiehlc_out_go_wait). The host writes the lock only while the core cannot be between the
// read below and the release: before the go's of a call, and at an image boundary, where the core has passed
// the wait for image i (its blocks are in DDR) and cannot pass it for image i + 1 (the lock is closed).
#if defined(AIEHLC_OUT_GO2) && !defined(AIEHLC_OUT_GO) /* one macro for both: --define AIEHLC_OUT_GO2=<lock id> */
#define AIEHLC_OUT_GO AIEHLC_OUT_GO2
#define AIEHLC_OUT_GO_AHEAD 2
#endif
#if defined(AIEHLC_OUT_GO) && defined(__chess__)
#include "aie_kernel_runtime.h"
#ifndef AIEHLC_OUT_GO_AHEAD
#define AIEHLC_OUT_GO_AHEAD 1 /* output blocks a core may finish before it waits for the host: 1 or 2 */
#endif
static int aiehlc_out_go_n;    /* output blocks committed in this kernel call (2: nothing to do any more) */
static int aiehlc_out_go_pend; /* the lock (+ 1) of the block held back, 0: none */
#define AIEHLC_OUT_GO_CALL() (aiehlc_out_go_n = 0)
static inline __attribute__((always_inline)) void aiehlc_out_go_wait() {
    acquire_greater_equal(48 + (AIEHLC_OUT_GO), 2);
    release(48 + (AIEHLC_OUT_GO), 1);
    if (aiehlc_out_go_pend)
        release(aiehlc_out_go_pend - 1, 1); /* the block held back goes first: the DMA takes the buffers in order */
    aiehlc_out_go_pend = 0;
}
/* a commit of an output block; 1: the block is held back here and the caller must not release the window */
template <typename W> static inline __attribute__((always_inline)) int aiehlc_out_go_commit(W *win) {
    if (aiehlc_out_go_n > 1)
        return 0;
    if (aiehlc_out_go_n++) { /* the second block of the call */
        aiehlc_out_go_wait();
        return 0;
    }
    chess_memory_fence();
    if (!(core_reg_read(AIE_KC_LOCK0_VALUE + (uint32_t)(AIEHLC_OUT_GO) * AIE_KC_LOCK_STRIDE) & 0x3Fu)) {
        aiehlc_out_go_n = 2; /* no group with the output go runs: this call commits as always */
        return 0;
    }
    /* Wait here, at the first block: the lock is open already; or one buffer (nothing can be computed ahead); or
     * AIEHLC_OUT_GO_AHEAD is not 2. Holding the first block back keeps the core busy but sends that block one
     * block's compute later when the lock opens meanwhile: it pays for a compute-bound kernel (yolo26m layer 0:
     * 435.2 -> 432.0 us per image) and costs where the output channel is the limit (layer 19: 69.9 -> 74.2). */
    if (AIEHLC_OUT_GO_AHEAD != 2 || win->heads[1] == 0 ||
        (core_reg_read(AIE_KC_LOCK0_VALUE + (uint32_t)(AIEHLC_OUT_GO) * AIE_KC_LOCK_STRIDE) & 0x3Fu) >= 2u) {
        aiehlc_out_go_wait();
        aiehlc_out_go_n = 2;
        return 0;
    }
    /* hold the first block back: window_release (adf/window/window.h, AIE2) without its lock release */
    aiehlc_out_go_pend = (int)win->lockids[1] + 1;
    win->heads[win->current_bufid] = win->head;
    win->current_bufid = 1 - win->current_bufid;
    return 1;
}
/* the end of a kernel call: a call of one output block still holds it */
#define AIEHLC_OUT_GO_END()                                                                                            \
    do {                                                                                                               \
        if (aiehlc_out_go_pend)                                                                                        \
            aiehlc_out_go_wait();                                                                                      \
    } while (0)
#else
#define AIEHLC_OUT_GO_CALL() ((void)0)
#define AIEHLC_OUT_GO_END() ((void)0)
#define aiehlc_out_go_commit(win) (0)
#endif
struct aiehlc_cursor_local {
    aiehlc_blk_cursor &home;
    aiehlc_blk_cursor c;
    explicit aiehlc_cursor_local(aiehlc_blk_cursor &h) : home(h), c(h) { AIEHLC_OUT_GO_CALL(); }
    ~aiehlc_cursor_local() {
        home = c;
        AIEHLC_OUT_GO_END();
    }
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
// implementation of the four calls (aie_block_io_calls.h, included at the end of this header).

// The launch header (doc/design/launch_header.md): the first 64 bytes of the block an input loads with
// {.header = true}, written by the host for every launch (aiehlc_launch_header_* in aiehlc_plan.h). mode picks
// one of the kernel's {.modes = n} functions, valid says how much of the fixed-size launch is data, arg[] carries
// the launch's scalars. The kernel analysis traced the block schedule the same for every mode and valid length.
// aie::launch_header(block) / aie::launch_hdr are rewritten to these by the pipeline.
struct aiehlc_launch_hdr {
    uint32_t mode, valid, arg[14];
};
#ifndef AIE_LAUNCH_HEADER_REGION /* the header's region at the block start: one shim burst (64 bytes used) */
#define AIE_LAUNCH_HEADER_REGION 1024
#endif
#ifdef AIEHLC_LAUNCH_HEADER_AT
static inline const aiehlc_launch_hdr &aiehlc_launch_header(const void *block) {
    return *(const aiehlc_launch_hdr *)((const int8_t *)block + AIEHLC_LAUNCH_HEADER_AT);
}
#endif

#endif // AIE_BLOCK_IO_H

// Core-to-core cascade (aie::cascade_write / cascade_read, rewritten to aiehlc_cascade_*).
#include "aie_cascade.h"

// The four block calls (aie_block_io_calls.h). One kernel per core program: defined here, once. A kernel
// program (aiehlc --single-elf with dataflow-plan kernels) defines AIEHLC_BLOCK_IO_CALLS_LATER ahead of the
// first include and AIEHLC_BLOCK_IO_MEMBER around each member kernel: every member then gets its own copy
// of the calls, inside its namespace, bound to its own plan (its aiehlc_plan_<kernel>.h).
#if !defined(AIEHLC_BLOCK_IO_CALLS_LATER)
#ifndef AIE_BLOCK_IO_CALLS_ONCE
#define AIE_BLOCK_IO_CALLS_ONCE
#include "aie_block_io_calls.h"
#endif
#elif defined(AIEHLC_BLOCK_IO_MEMBER)
#include "aie_block_io_calls.h"
#endif
