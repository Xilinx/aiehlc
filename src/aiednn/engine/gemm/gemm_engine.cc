// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// gemm_engine: int8 GEMM C[M x N] = A[M x K] . B[N x K]^T (int32 accumulate, the low byte of every sum out) as
// one AIE kernel template -- the kernel of app/kernelonly/gemm_plan (step 7, ~85 % of the VEK385 int8 peak)
// with its shape and its dataflow knobs as template arguments:
//
//   gemm_engine<MDIM, NDIM, KDIM, MCOLS, RING, KEEP, PARTS><<<mesh>>>(A, B, C)
//
//     MDIM x NDIM x KDIM  the shape. MDIM a multiple of 128 (2 A strips of 64-row tiles), NDIM = 2 x MCOLS x 64
//                         (one 64-column B tile per core), KDIM a multiple of 128 (K chunks of 128), >= 256
//     MCOLS    mesh columns; the mesh is 4 x MCOLS (MCOLS >= 2)
//     RING     A's MemTile FIFO ring depth in buffers of 2 chunks (<= 10, (MDIM / 128 x KDIM / 128) % (2 RING) == 0)
//     KEEP     1: B held in the MemTiles across launches (weight-resident; its slice NDIM / MCOLS x KDIM must fit
//              512 KB), 0: B loaded every launch
//     PARTS    2: each chunk's two row halves in different core memory banks, the two readers of a chunk walking
//              them in opposite order (fewer bank conflicts); 1: one part
//
// The layout (the 2 x 8 shared-operand grid): A in 2 strips (mesh row pairs), B in 2 x MCOLS strips; core (pm, pn)
// computes A strip pm >> 1 x B strip pn + MCOLS (pm & 1): MDIM / 128 tiles of 64 x 64, each over KDIM / 128 chunks.
// Every A / B chunk stream is hosted in one core and read by its neighbour too ({.share = neighbor}), staged through
// the MemTiles. The compiler builds the whole data movement (dataflow plan: MemTile / core / shim BDs, locks,
// routes) from the load_buffer / store_buffer calls and their options; the host lays A / B out in DDR with the
// generated aiehlc_plan_arrange (A / B in mmul operand order, see app/kernelonly/gemm_plan/common/gemm_plan_host.h).
// C comes out tile-major (#pragma output_tile_major).
//
// Template parameters are substituted on the source text before the preprocessor runs (kernel_template.cpp), so
// `#if KEEP` / `#if PARTS == 2` inside the body pick the options per instance. Usage, measured numbers and a
// complete program: app/kernelonly/gemm_plan/template/ (gemm_template.cc, README.md).
// AIEHLC_KERNEL_PROLOGUE_BEGIN
// The compute macros of the 64 x 64 x 128 int8 chunk (src/aiednn/engine/micro/gemm_plan_tile.h): aie::mmul<8,8,8>
// in a 2 x 2 register block, ping-pong operand registers, chunk boundaries overlapped with the next chunk's loads.
#ifndef KA_TM
#define KA_TM 64 /* rows of an A / B chunk and of an output tile */
#endif
#ifndef KA_TN
#define KA_TN 64
#endif
#ifndef KA_KC
#define KA_KC 128 /* K bytes of a chunk */
#endif
#ifndef K4_KC
#define K4_KC 128
#endif
#include "gemm_plan_tile.h"
// AIEHLC_KERNEL_PROLOGUE_END

template <int MDIM, int NDIM, int KDIM, int MCOLS, int RING, int KEEP, int PARTS>
__global__ void gemm_engine(aie::port<input_window_int8 *, aie::IFM, aie::shape<MDIM, KDIM>> a,
                            aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<NDIM, KDIM>> b,
                            aie::port<output_window_int8 *, aie::OFM, aie::shape<MDIM, NDIM>> c) {
    static_assert(MDIM % 128 == 0, "MDIM: 2 A strips of whole 64-row tiles");
    static_assert(NDIM == 2 * MCOLS * 64, "NDIM = 2 x MCOLS x 64: one 64-column B tile per core");
    static_assert(MCOLS >= 2, "the 2 x 8 layout needs >= 2 mesh columns");
    static_assert(KDIM % 128 == 0 && KDIM >= 256, "KDIM: whole 128-wide chunks, at least 2");
    static_assert(MDIM / 128 <= 64, "tiles / core <= 64");
    static_assert(RING >= 2 && RING <= 10 && (MDIM / 128 * (KDIM / 128)) % (2 * RING) == 0,
                  "RING must divide the chunk stream (tiles x K chunks) in pairs");
    static_assert(PARTS == 1 || PARTS == 2, "PARTS: 1 or 2");
// How A and B travel: hosted in one core, read by the neighbour; A through a MemTile FIFO ring of RING buffers,
// B held in a MemTile (across launches when KEEP).
#undef GE_OPTS_A
#undef GE_OPTS_B
#define GE_OPTS_A                                                                                                      \
    {                                                                                                                  \
        .depth = 2, .share = aie::share::neighbor, .stage = aie::stage::memtile_ring, .ring = RING, .parts = PARTS,    \
        .align = 64                                                                                                    \
    }
#if KEEP
#define GE_OPTS_B                                                                                                      \
    {                                                                                                                  \
        .depth = 2, .share = aie::share::neighbor, .stage = aie::stage::memtile, .keep = true, .parts = PARTS,         \
        .align = 64                                                                                                    \
    }
#else
#define GE_OPTS_B                                                                                                      \
    {.depth = 2,                                                                                                       \
     .share = aie::share::neighbor,                                                                                    \
     .stage = aie::stage::memtile,                                                                                     \
     .keep = false,                                                                                                    \
     .parts = PARTS,                                                                                                   \
     .align = 64}
#endif
// A chunk's two row halves in this core's walk order: with PARTS 2 the plan puts them in different banks
#undef GE_PARTS
#if PARTS == 2
#define GE_PARTS(xa, xb, al_, ah_, bl_, bh_)                                                                           \
    al_ = (const int8_t *)(xa).part(pa);                                                                               \
    ah_ = (const int8_t *)(xa).part(pa ^ 1);                                                                           \
    bl_ = (const int8_t *)(xb).part(pb);                                                                               \
    bh_ = (const int8_t *)(xb).part(pb ^ 1);
#else
#define GE_PARTS(xa, xb, al_, ah_, bl_, bh_)                                                                           \
    al_ = (const int8_t *)(xa) + pa * (KA_TM / 2 * KA_KC);                                                             \
    ah_ = (const int8_t *)(xa) + (pa ^ 1) * (KA_TM / 2 * KA_KC);                                                       \
    bl_ = (const int8_t *)(xb) + pb * (KA_TN / 2 * KA_KC);                                                             \
    bh_ = (const int8_t *)(xb) + (pb ^ 1) * (KA_TN / 2 * KA_KC);
#endif
// boundary into chunk k: chunk k is taken before chunk k - 1 is given back (blocks 14 / 15 of chunk k - 1 run
// with chunk k's first operands prefetched)
#undef GE_NEXT_CHUNK
#define GE_NEXT_CHUNK(k)                                                                                               \
    {                                                                                                                  \
        const int8_t *nAl, *nAh, *nBl, *nBh;                                                                           \
        auto xa = aie::load_buffer(a, {arow, (k) * KA_KC}, {KA_TM, KA_KC}, GE_OPTS_A);                                 \
        auto xb = aie::load_buffer(b, {brow, (k) * KA_KC}, {KA_TN, KA_KC}, GE_OPTS_B);                                 \
        GE_PARTS(xa, xb, nAl, nAh, nBl, nBh);                                                                          \
        SH_BOUND1(nAl, nBl);                                                                                           \
        aie::release(a);                                                                                               \
        aie::release(b);                                                                                               \
        SH_BOUND2(nAl, nAh, nBl, nBh);                                                                                 \
    }
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> KaMM4; // one mac_8x8_8x8: 512 int8 MAC / cycle
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    const int brow = (pn + MCOLS * (pm & 1)) * KA_TN; // this core's B strip
    // The two cores reading one block walk its two parts in opposite order (different memory banks).
    const int pa = pm & 1, pb = pm >> 1, swz = (pa << 3) ^ (pb << 1);
    alignas(8192) static int32_t acc[KA_TM * KA_TN];
    int32_t *__restrict ae = acc, *__restrict ao = acc + 2048;
    int arow = 0;
    KaMM4 X0, X1, X2, X3, Y0, Y1, Y2, Y3;
    int32_t *cur, *nxt;
    const int8_t *aY, *aX, *bY, *bYo, *bX, *bXo;
    int dA;
    for (int t = 0; t < MDIM / 128; t++) {
        arow = (pm >> 1) * (MDIM / 2) + t * KA_TM; // tile t of this core's A strip
        int8_t *__restrict y = aie::store_buffer(c, {arow, brow}, {KA_TM, KA_TN}, {.align = 64});
        const int8_t *Al, *Ah, *Bl, *Bh;
        {
            auto xa = aie::load_buffer(a, {arow, 0}, {KA_TM, KA_KC}, GE_OPTS_A);
            auto xb = aie::load_buffer(b, {brow, 0}, {KA_TN, KA_KC}, GE_OPTS_B);
            GE_PARTS(xa, xb, Al, Ah, Bl, Bh);
        }
        aie::vector<int8_t, 64> va0 = aie::load_v<64>(Al), va1 = aie::load_v<64>(Al + K4_H);
        aie::vector<int8_t, 64> vb0 = aie::load_v<64>(Bl), vb1 = aie::load_v<64>(Bl + K4_H);
        aie::vector<int8_t, 64> wa0 = aie::load_v<64>(Al + 64), wa1 = aie::load_v<64>(Al + K4_H + 64);
        aie::vector<int8_t, 64> wb0 = aie::load_v<64>(Bl + 64), wb1 = aie::load_v<64>(Bl + K4_H + 64);
        SH_RESET(Al, Ah, Bl, Bh);
        K4_LDZ(X, ae);
        K4_LDZ(Y, ae + 256);
        K4_BLK(X, Al, Bl, Al, Bl + 2048);
        SH_INNER_W(K4_STI, K4_LDZ); // chunk 0: accumulators start from zero
        GE_NEXT_CHUNK(1);
        for (int j = 1; j < KDIM / 128 - 1; j++) {
            SH_INNER_W(K4_STI, K4_LD);
            GE_NEXT_CHUNK(j + 1);
        }
        SH_INNER_W(K4_OUT, K4_LD); // last chunk: blocks go straight to the int8 output tile
        K4_OUT(cur, X, 14);
        K4_BLK(Y, aY, bY, aY, bY);
        aie::release(a);
        aie::release(b);
        K4_OUT(cur + 256, Y, 15);
        aie::commit(c);
    }
}
