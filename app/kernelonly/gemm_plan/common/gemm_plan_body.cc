// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// The 2 x 8 shared-operand GEMM (tutorial/perfoptmize steps 3-7, step7_ring/gemm_plan.cc): the kernel and its launch.
// The entry file sets the pragmas and, optionally, the knobs; the rest lives in three files next to this one:
//   gemm_plan_config.cc  knob defaults, derived sizes (tiles per core, K chunks, ring depth), static_asserts
//   gemm_plan_host.h     host driver: data, packing, DDR layout, timed launches, AIE clock, golden check
//   gemm_plan_tile.h / gemm_plan_fp.h (src/aiednn/engine/micro)  the int8 / floating-point compute macros
#include "../common/gemm_plan_config.cc"

// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "gemm_plan_tile.h"
#include "gemm_plan_fp.h"
// AIEHLC_KERNEL_PROLOGUE_END

// One body for the core and for the compiler's x86 trace: every operand block comes from
// aie::load_buffer, every output tile goes out through aie::store_buffer -- the compiler serves the
// shared ports from the dataflow plan's hosted slots (locks, slot rotation, bank-split parts).
__global__ void gemm_ka(aie::port<input_window_int8 *, aie::IFM, aie::shape<KA_M, KA_K>> a,
                        aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<KA_N, KA_K>> b,
                        aie::port<output_window_int8 *, aie::OFM, aie::shape<KA_M, KA_N * GP_OES>> c) {
// How A and B travel (the dataflow the compiler builds; see the file header).
#if GP_LAYOUT == 2 /* one multicast stream per mesh row (A) / column (B); the axis follows the blocks */
#define OPTS_A                                                                                                         \
    {                                                                                                                  \
        .depth = GP_DEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = GP_RING,         \
        .parts = GP_PARTS, .align = 64                                                                                 \
    }
#if GP_B_RING > 0 || !GP_KEEP
#define OPTS_B                                                                                                         \
    {                                                                                                                  \
        .depth = GP_DEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 2,               \
        .parts = GP_PARTS, .align = 64                                                                                 \
    }
#else
#define OPTS_B                                                                                                         \
    {                                                                                                                  \
        .depth = GP_DEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true,                 \
        .parts = GP_PARTS, .align = 64                                                                                 \
    }
#endif
#else
#define OPTS_A                                                                                                         \
    {                                                                                                                  \
        .depth = GP_DEPTH, .share = aie::share::neighbor, .stage = aie::stage::memtile_ring, .ring = GP_RING,          \
        .parts = GP_PARTS, .align = 64                                                                                 \
    }
#if GP_B_RING > 0 /* B streamed through a MemTile FIFO ring of GP_B_RING buffers per (strip, parity) */
#define OPTS_B                                                                                                         \
    {                                                                                                                  \
        .depth = GP_DEPTH, .share = aie::share::neighbor, .stage = aie::stage::memtile_ring, .ring = GP_B_RING,        \
        .parts = GP_PARTS, .align = 64                                                                                 \
    }
#else
#define OPTS_B                                                                                                         \
    {                                                                                                                  \
        .depth = GP_DEPTH, .share = aie::share::neighbor, .stage = aie::stage::memtile, .keep = GP_KEEP,               \
        .parts = GP_PARTS, .align = 64                                                                                 \
    }
#endif
#endif /* GP_LAYOUT */
// A core's output tiles: (row of A, row of B) of tile t
#if GP_LAYOUT == 1 /* 2 x 8 logical grid on the 4-row mesh: core (pm, pn) computes A strip sa x B strip sb */
#define GP_AROW(t) ((pm >> 1) * (KA_M / 2) + (t) * KA_TM)
#define GP_BROW (pn + GP_HW_COLS * (pm & 1)) * KA_TN
#else /* core (pm, pn): rows pm * M / R .., columns pn * 64 .. */
#define GP_AROW(t) (pm * (KA_M / GP_HW_ROWS) + (t) * KA_TM)
#define GP_BROW (pn * KA_TN)
#endif
// boundary into chunk k: chunk k is taken before chunk k - 1 is given back (blocks 14 / 15 of chunk
// k - 1 run with chunk k's first operands prefetched)
#define GEMM_NEXT_CHUNK(k)                                                                                             \
    {                                                                                                                  \
        const int8_t *nAl, *nAh, *nBl, *nBh;                                                                           \
        auto xa = aie::load_buffer(a, {arow, (k) * KA_KC}, {KA_TM, KA_KC}, OPTS_A);                                    \
        auto xb = aie::load_buffer(b, {brow, (k) * KA_KC}, {KA_TN, KA_KC}, OPTS_B);                                    \
        SH_PARTS(xa, xb, nAl, nAh, nBl, nBh);                                                                          \
        SH_BOUND1(nAl, nBl);                                                                                           \
        aie::release(a);                                                                                               \
        aie::release(b);                                                                                               \
        SH_BOUND2(nAl, nAh, nBl, nBh);                                                                                 \
    }
#if GP_DTYPE == 1
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> KaMM4; // one mac_8x8_8x8: 512 int8 MAC / cycle
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    const int brow = GP_BROW;
#if GP_LAYOUT == 1
    // The two cores reading one block walk its two parts in opposite order (different memory banks).
    const int pa = pm & 1, pb = pm >> 1, swz = (pa << 3) ^ (pb << 1);
#else
    const int pa = 0, pb = 0, swz = 0; // each core has its own copy
#endif
    alignas(8192) static int32_t acc[KA_TM * KA_TN];
    int32_t *__restrict ae = acc, *__restrict ao = acc + 2048;
    int arow = 0;
    // A: shared with the neighbour core, staged through a MemTile FIFO ring of 10 buffers.
    // B: shared likewise, kept in a MemTile across launches (weight-resident).
    KaMM4 X0, X1, X2, X3, Y0, Y1, Y2, Y3;
    int32_t *cur, *nxt;
    const int8_t *aY, *aX, *bY, *bYo, *bX, *bXo;
    int dA;
    for (int t = 0; t < SH_TILES; t++) {
        arow = GP_AROW(t);
        int8_t *__restrict y = aie::store_buffer(c, {arow, brow}, {KA_TM, KA_TN}, {.align = 64});
        const int8_t *Al, *Ah, *Bl, *Bh;
        {
            auto xa = aie::load_buffer(a, {arow, 0}, {KA_TM, KA_KC}, OPTS_A);
            auto xb = aie::load_buffer(b, {brow, 0}, {KA_TN, KA_KC}, OPTS_B);
            SH_PARTS(xa, xb, Al, Ah, Bl, Bh);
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
        GEMM_NEXT_CHUNK(1);
        for (int j = 1; j < SH_NK - 1; j++) {
            SH_INNER_W(K4_STI, K4_LD);
            GEMM_NEXT_CHUNK(j + 1);
        }
        SH_INNER_W(K4_OUT, K4_LD); // last chunk: blocks go straight to the int8 output tile
        K4_OUT(cur, X, 14);
        K4_BLK(Y, aY, bY, aY, bY);
        aie::release(a);
        aie::release(b);
        K4_OUT(cur + 256, Y, 15);
        aie::commit(c);
    }
#else
    // Floating point (gemm_plan_fp.h): same ports, chunks and dataflow as int8 (KA_KC bytes = GP_KCE elements)
    // fp32 -> bf16 / fp16 rounds by the core's rounding mode, which starts as floor: round to nearest even, as
    // the reference does (gplan_ref.h; floor is one ulp off on half the outputs)
    aie::set_rounding(aie::rounding_mode::conv_even);
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    const int brow = GP_BROW;
#if GP_OES == 4
    // C is fp32: the partial sums live in the output tile itself (held for the whole tile)
#elif defined(AIEHLC_PLAN_ACC)
    // The fp32 partial sums across the K chunks. When they do not fit next to the core's windows the dataflow
    // plan holds them in the memory it owns (AIEHLC_PLAN_ACC, one chunk slot per channel instead of two; build
    // log "[DataflowPlan] core memory: ..."); otherwise -- and in the x86 trace -- a static.
    float *const facc = (float *)AIEHLC_PLAN_ACC;
#else
    alignas(8192) static float facc[KA_TM * KA_TN];
#endif
#if GP_PARTS == 2
#define BF_PART(x, i) ((const GpIn *)(x).part(i))
#else
#define BF_PART(x, i) ((const GpIn *)(x) + (i) * (KA_TM / 2 * GP_KCE))
#endif
    for (int t = 0; t < SH_TILES; t++) {
        const int arow = GP_AROW(t);
        int8_t *__restrict yb =
            (int8_t *)aie::store_buffer(c, {arow, brow * GP_OES}, {KA_TM, KA_TN * GP_OES}, {.align = 64});
#if GP_OES == 4
        float *const F = (float *)yb;
#else
        float *const F = facc;
#endif
        for (int k = 0; k < SH_NK; k++) {
            auto xa = aie::load_buffer(a, {arow, k * KA_KC}, {KA_TM, KA_KC}, OPTS_A);
            auto xb = aie::load_buffer(b, {brow, k * KA_KC}, {KA_TN, KA_KC}, OPTS_B);
            const GpIn *a0p = BF_PART(xa, 0), *a1p = BF_PART(xa, 1);
            const GpIn *b0p = BF_PART(xb, 0), *b1p = BF_PART(xb, 1);
            gp_fp_chunk(F, yb, a0p, a1p, b0p, b1p, k); // gemm_plan_fp.h
            aie::release(a);
            aie::release(b);
        }
        aie::commit(c);
    }
#endif
}

void __Runtime_ctrl_high_throughput_enable(int on);
void __Runtime_ctrl_pmap_enable(int on);
void __Runtime_buffer_device_written(void *ptr, size_t size);
void *__Runtime_alloc_uncached(size_t bytes);

static void gemm_ka_run(int8_t *A, int8_t *B, int8_t *C) {
    __Runtime_ctrl_high_throughput_enable(1);
    __Runtime_ctrl_pmap_enable(0);
    aieSetDevice(0);
    aieArray device;
    // the control-packet column + the mesh's columns
    aieMesh mesh = device.partition({GP_PART_START, GP_PART_START + GP_HW_COLS, 0, 6}, GP_HW_ROWS, GP_HW_COLS);
    gemm_ka<<<mesh>>>(A, B, C);
}

// The host side: everything that runs on the A78 (main()).
#include "../common/gemm_plan_host.h"

int main() { return gemm_plan_main(); }
