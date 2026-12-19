// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// gemm_plan_config.cc -- the knobs of the 2 x 8 shared-operand GEMM (gemm_plan_body.cc) and every size derived
// from them, with the limits as static_asserts. A .cc fragment on purpose: aiehlc splices quoted .cc includes into
// the source text before it reads the port shapes and options, so these macros must be text, not a header.
//   GP_M / GP_N / GP_K  C[M x N] = A[M x K] . B[N x K]^T                                  default 7680 x 512 x 2560
//   GP_DTYPE  1 = int8 (int32 accumulate, low byte out), 2 = bf16 (fp32 accumulate, bf16 out),
//             3 = fp16 (fp32 accumulate, fp16 out), 4 = bf32 (bf16 in, fp32 accumulate and out),
//             5 = fp32 (fp32 in / out, the core's fp32 mmul)                                      default 1
//   GP_LAUNCHES  persistent launches; the steady figure is the median of launches 2 .. N           default 8
//   GP_RING   A's MemTile FIFO ring depth (buffers of 2 chunks)   default: deepest <= 10 dividing the stream
//   GP_KEEP   B held in the MemTiles across launches (weight-resident)   default: when B's slice fits a MemTile
//   GP_PARTS  each chunk in 2 row parts in different core memory banks (or 1 part)    default 2
// Every count (tiles per core, K chunks, strips) is derived from the shape.
#ifndef GP_M
#define GP_M 7680
#endif
#ifndef GP_N
#define GP_N 512
#endif
#ifndef GP_K
#define GP_K 2560
#endif
#ifndef GP_DTYPE
#define GP_DTYPE 1
#endif
#ifndef GP_LAUNCHES
#define GP_LAUNCHES 8
#endif
#ifndef GP_DEPTH
#define GP_DEPTH 2 /* A / B {.depth}: chunk slots per core S2MM channel */
#endif
#ifndef GP_B_RING
#define GP_B_RING 0 /* 0: B held in the MemTiles (the plan streams it when it does not fit); N: force a ring */
#endif
// The mesh (an including file may set the width first: gemm_plan_4x2.cc).
#ifndef GP_HW_ROWS
#define GP_HW_ROWS 4
#endif
#ifndef GP_HW_COLS
#define GP_HW_COLS 4
#endif
#ifndef GP_PART_START
#define GP_PART_START 2 /* the partition's first column: the control-packet column, the mesh right of it */
#endif
// The layout over the mesh (any GP_HW_ROWS x GP_HW_COLS):
//   1 = shared operands, 2 x 8 logical grid (A strips = row pairs, B strips = row parities; the two cores of a
//       pair read one hosted chunk from each other's memory): exactly 4 mesh rows, >= 2 columns,
//       N = 2 x columns x 64. Each stream feeds two cores, which is what reaches ~85 %.
//   2 = row / column broadcast: core (pm, pn) computes rows pm * M / R .. of the columns pn * 64 .. + 64; A is one
//       multicast stream per mesh row, B one per mesh column (held in a MemTile when its strip fits). Any
//       R x C with R <= C (every square N x N), N = columns x 64. Each core takes both operands on its own two
//       S2MM channels, so a 64 x 64 tile is stream-bound near 50 %.
#ifndef GP_LAYOUT /* plain arithmetic (aiehlc reads macros from the text): 1 when rows == 4 and columns >= 2 */
#define GP_LAYOUT (2 - (GP_HW_ROWS / 4) * (1 - 1 / GP_HW_COLS))
#endif
#ifndef GP_PARTS
#if GP_LAYOUT == 1
#define GP_PARTS 2
#else
#define GP_PARTS 1 /* one reader per copy: nobody to split the banks against */
#endif
#endif
#include <stddef.h> /* size_t of the runtime declarations; the host headers come with gemm_plan_host.h */

// Element bytes of the inputs (GP_ES) and of C (GP_OES). Ports and chunks are in BYTES: a chunk is KA_TM rows
// x KA_KC bytes for every dtype (int8: 128 elements of K, bf16 / fp16: 64, fp32: 32), so the dataflow plan
// moves the same blocks; only the microkernel and the host see element types.
// Plain arithmetic, not #if chains: aiehlc reads the port shapes from the source text (D = GP_DTYPE, 1 .. 5;
// (D + 3) / 5 = [D >= 2], (D + 1) / 5 = [D >= 4], D / 5 = [D == 5]).
#define GP_ES (1 + (GP_DTYPE + 3) / 5 + 2 * (GP_DTYPE / 5))        /* 1 2 2 2 4 */
#define GP_OES (1 + (GP_DTYPE + 3) / 5 + 2 * ((GP_DTYPE + 1) / 5)) /* 1 2 2 4 4 */
#ifndef GP_TM
#define GP_TM 64 /* A and B chunks have the same rows (one chunk size in the dataflow plan) */
#endif
#define KA_TM GP_TM
#define KA_TN 64
// K chunk in bytes: 128, or 64 when C is 4-byte (the 64 x 64 fp32 output tile is 16 KB, ping-pong 32 KB: the A / B
// chunks halve so that the port buffers fit the core's buffer region)
// (and the broadcast layout's float dtypes: its 3 ping-pong windows + the fp32 accumulator must fit a core)
#define GP_KC_HALF                                                                                                     \
    (((GP_DTYPE + 1) / 5) + ((GP_LAYOUT - 1) * ((GP_DTYPE + 3) / 5)) -                                                 \
     ((GP_DTYPE + 1) / 5) * ((GP_LAYOUT - 1) * ((GP_DTYPE + 3) / 5)))
#define KA_KC (128 - 64 * GP_KC_HALF)
#define K4_KC 128
#define GP_KCE (KA_KC / GP_ES)
#define KA_K (GP_K * GP_ES)
#define KA_R (GP_M / (GP_HW_ROWS * KA_TM))
#define KA_NT (GP_N / (GP_HW_COLS * KA_TN))
#define KA_M (GP_HW_ROWS * KA_TM * KA_R)
#define KA_N (GP_HW_COLS * KA_TN * KA_NT)
#define SH_R2 (KA_M / 2 / KA_TM)
#define SH_NT2 (KA_N / (2 * GP_HW_COLS * KA_TN))
#define SH_NK (KA_K / KA_KC)
#if GP_LAYOUT == 1
#define SH_TILES (SH_R2 * SH_NT2)
#else
#define SH_TILES (KA_M / GP_HW_ROWS / KA_TM) /* a core's row tiles (one 64-column tile per core) */
#endif
// A's ring: the deepest ring of up to 10 buffers (2 chunks each) that divides the chunk stream of a
// column, tiles x K chunks (the dataflow plan's rule, plandma.cpp: (rounds x chunks) % (2 x ring) == 0).
#define GP_RING_CHUNKS (SH_TILES * SH_NK)
#ifndef GP_RING
#if GP_RING_CHUNKS % 20 == 0
#define GP_RING 10
#elif GP_RING_CHUNKS % 18 == 0
#define GP_RING 9
#elif GP_RING_CHUNKS % 16 == 0
#define GP_RING 8
#elif GP_RING_CHUNKS % 14 == 0
#define GP_RING 7
#elif GP_RING_CHUNKS % 12 == 0
#define GP_RING 6
#elif GP_RING_CHUNKS % 10 == 0
#define GP_RING 5
#elif GP_RING_CHUNKS % 8 == 0
#define GP_RING 4
#elif GP_RING_CHUNKS % 6 == 0
#define GP_RING 3
#else
#define GP_RING 2
#endif
#endif
// MemTile capacity (AIE-ML v2: 512 KB). The dataflow plan stages B whole in one MemTile per mesh column
// (its strips, KA_N / columns rows x KA_K bytes) and A's ring in the MemTile row above; B is kept across
// launches when its slice fits. When it does not, the plan streams B through a MemTile FIFO ring as well,
// re-read from DDR for every output tile ("[DataflowPlan] stream 1: ... streamed as memtile_ring").
#define GP_MT_BYTES (512 * 1024)
#define GP_A_RING_BYTES (GP_RING * 2 * KA_TM * KA_KC)
#if GP_LAYOUT == 1
#define GP_B_SLICE_BYTES (KA_N / GP_HW_COLS * KA_K)
#else
#define GP_B_SLICE_BYTES (KA_TN * KA_K) /* a mesh column's B strip */
#endif
#ifndef GP_KEEP
#if GP_B_SLICE_BYTES <= GP_MT_BYTES
#define GP_KEEP true
#else
#define GP_KEEP false
#endif
#endif

#if GP_DTYPE < 1 || GP_DTYPE > 5
#error "GP_DTYPE: 1 = int8, 2 = bf16, 3 = fp16, 4 = bf32, 5 = fp32"
#endif
#if GP_DTYPE == 1
static_assert(KA_TM == 64, "the int8 microkernel (gemm_plan_tile.h) is written for 64-row tiles");
#endif
static_assert(GP_M % (GP_HW_ROWS * KA_TM) == 0, "GP_M: whole 64-row tiles on every mesh row");
static_assert(KA_M == GP_M && KA_N == GP_N, "shape must split into the mesh's tiles exactly");
static_assert(GP_HW_ROWS * GP_HW_COLS >= 2, "a 1 x 1 mesh is not supported: with one core the kernel analysis fits no "
                                            "mesh axis, so no GEMM tiling / output gather is derived (hangs)");
#if GP_LAYOUT == 1
static_assert(GP_HW_ROWS == 4 && GP_HW_COLS >= 2, "layout 1 (shared 2 x 8) needs 4 mesh rows and >= 2 columns");
static_assert(SH_NT2 == 1, "2 x 8 layout: N = 2 x mesh columns x 64 (one B tile per core)");
#else
static_assert(GP_LAYOUT == 2, "GP_LAYOUT: 1 = shared 2 x 8, 2 = row / column broadcast");
static_assert(GP_HW_ROWS <= GP_HW_COLS, "layout 2: A's row streams are staged in column r -- rows <= columns");
static_assert(KA_NT == 1, "layout 2: N = mesh columns x 64 (one B tile per core)");
#endif
static_assert(GP_K % GP_KCE == 0 && KA_K % KA_KC == 0, "K % KC == 0 (whole chunks)");
static_assert(GP_RING_CHUNKS % (2 * GP_RING) == 0, "A ring must divide the chunk stream (tiles x K chunks)");
static_assert(SH_NK >= 2, "the chunk pipeline needs at least 2 K chunks");
static_assert(SH_TILES >= 1 && SH_TILES <= 64, "tiles / core <= 64 (6-bit OOO iteration counter)");
static_assert(GP_A_RING_BYTES <= GP_MT_BYTES, "A's ring must fit its MemTile");
static_assert(GP_LAUNCHES >= 2, "GP_LAUNCHES >= 2 (launch 1 loads the kernel)");
