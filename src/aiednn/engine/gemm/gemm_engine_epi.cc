// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// gemm_engine_epi: gemm_engine with a fused epilogue (GAPS G20) -- C = EPI(A . B^T + bias) without a second
// accumulator copy and without copying the engine:
//
//   gemm_engine_epi<MDIM, NDIM, KDIM, MCOLS, RING, KEEP, PARTS, SHIFT, ACT><<<mesh>>>(A, B, C)
//
//     MDIM .. PARTS  as gemm_engine (same limits, same A / B / C layouts and host helpers)
//     bias           int32 ge_bias[NDIM] in ge_epi_params.h next to the program (compiled in like a layer constant,
//                    the way the kit's engine families take theirs; the plan's two streams stay A and B)
//     SHIFT          t = saturate_int8((acc + bias + 2^(SHIFT-1)) >> SHIFT) -- round half up, arithmetic shift;
//                    SHIFT = 0: saturate only
//     ACT            0: C = t.  1: C = LUT[t + 128] with the 256-entry int8 table `ge_act_lut` (an activation such
//                    as SiLU / GELU / ReLU6 in the quantized domain; generate it with numpy, see the skill)
//     tables         REQUIRED, in the program's own prologue block (below): static const int32_t ge_bias[NDIM] (zeros
//                    for no bias) and static const int8_t ge_act_lut[256] (any table when ACT = 0)
//
// The epilogue runs on the int32 accumulator registers of each 8 x 8 block (bias add, shift-round-saturate:
// aie::accum::to_vector<int8_t>(SHIFT) in rounding mode positive_inf + saturation), then the 64 x 64 int8 tile
// is looked up in place (aiehlc_lut8, ~0.5 cycle / byte) before it is committed. Own epilogues (e.g. a residual
// add for a pointwise conv): define the statement macro GE_EPI_BLOCK(dst, acc, cb) before the include -- store 64
// int8 at dst; acc is the block's aie::accum<acc32, 64> (row-major 8 x 8), cb its column block 0..7 within the
// 64-column tile; ge_bias / brow (this core's first output column) and ge_shift are in scope. Macros only: the prologue
// is also parsed host-side. AIEHLC_KERNEL_PROLOGUE_BEGIN The compute macros of the 64 x 64 x 128 int8 chunk
// (src/aiednn/engine/micro/gemm_plan_tile.h): aie::mmul<8,8,8> in a 2 x 2 register block, ping-pong operand registers,
// chunk boundaries overlapped with the next chunk's loads.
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
#include "aiehlc_lut8.h"
// ACT = 1: the program's 256-entry table, in a header next to the program (layer constants, as at_params.h):
//   ge_epi_params.h:  #define GE_HAVE_BIAS 1   static const int32_t ge_bias[NDIM] = { ... };   (column bias)
//                     #define GE_HAVE_LUT 1    static const int8_t ge_act_lut[256] = { ... };  (entry k + 128 = key k)
// (the program includes its tables in its OWN prologue block, before including this file, by absolute path:
//    // Core data memory (64 KB): port buffers 40 KB + acc 16 KB (8 KB aligned) + LUT object 2 KB + tables leave no
//    room
// for kc.sh's 4 KB fallback stack; the kernel's stack peak is 768 B (G13 proof line), so reserve 1.5 KB:
// kit-env: AIEHLC_DM_MIN_STACK=1536
// AIEHLC_KERNEL_PROLOGUE_BEGIN
//    #include "/work/<dir>/ge_epi_params.h"
//    // AIEHLC_KERNEL_PROLOGUE_END
//  aiehlc copies every prologue block of the source into the kernel and the trace; a relative include or
//  __has_include is not resolved from the generated kernel directory)
// ---- G20 epilogue on the accumulator registers (replaces K4_OUT of gemm_plan_tile.h) ----
// bias add on the int32 lanes (exact: |acc + bias| < 2^31), then shift-round-saturate to int8, stored at dst.
// Macros only (the host-side parse of the prologue has no aie:: types).
#ifndef GE_EPI_BLOCK
// the block's 8 column biases broadcast to its 8 rows in registers (lane = r * 8 + col): no setup loop, no table
#define GE_BIAS64(cb_)                                                                                                 \
    aie::concat(                                                                                                       \
        aie::concat(                                                                                                   \
            aie::concat(aie::load_v<8>(ge_bias + brow + (cb_) * 8), aie::load_v<8>(ge_bias + brow + (cb_) * 8)),       \
            aie::concat(aie::load_v<8>(ge_bias + brow + (cb_) * 8), aie::load_v<8>(ge_bias + brow + (cb_) * 8))),      \
        aie::concat(                                                                                                   \
            aie::concat(aie::load_v<8>(ge_bias + brow + (cb_) * 8), aie::load_v<8>(ge_bias + brow + (cb_) * 8)),       \
            aie::concat(aie::load_v<8>(ge_bias + brow + (cb_) * 8), aie::load_v<8>(ge_bias + brow + (cb_) * 8))))
#if defined(__chess__)
// on the core: add in the accumulator domain (an int32 vector -> accum round trip + srs + store fuses into a bundle
// the AIE2PS backend cannot map: "Mist detected bundle(s) with no mappings")
#define GE_EPI_BLOCK(dst_, acc_, cb_)                                                                                  \
    {                                                                                                                  \
        const aie::accum<acc32, 64> t_ = aie::add((acc_), GE_BIAS64(cb_));                                             \
        aie::store_v((dst_), t_.template to_vector<int8_t>(ge_shift));                                                 \
    }
#else
#define GE_EPI_BLOCK(dst_, acc_, cb_)                                                                                  \
    {                                                                                                                  \
        aie::accum<acc32, 64> t_;                                                                                      \
        t_.from_vector(aie::add((acc_).template to_vector<int32_t>(), GE_BIAS64(cb_)));                                \
        aie::store_v((dst_), t_.template to_vector<int8_t>(ge_shift));                                                 \
    }
#endif
#endif
#undef GE_OUT
#define GE_OUT(p, c, bl)                                                                                               \
    {                                                                                                                  \
        const int L_ = (bl) ^ swz;                                                                                     \
        const int cb_ = 2 * (L_ & 3);                                                                                  \
        int8_t *tt_ = y + ((2 * (L_ >> 2)) * 8 + cb_) * 64;                                                            \
        GE_EPI_BLOCK(tt_, (c##0).to_accum(), cb_);                                                                     \
        GE_EPI_BLOCK(tt_ + 64, (c##1).to_accum(), cb_ + 1);                                                            \
        GE_EPI_BLOCK(tt_ + 8 * 64, (c##2).to_accum(), cb_);                                                            \
        GE_EPI_BLOCK(tt_ + 8 * 64 + 64, (c##3).to_accum(), cb_ + 1);                                                   \
    }
// AIEHLC_KERNEL_PROLOGUE_END

template <int MDIM, int NDIM, int KDIM, int MCOLS, int RING, int KEEP, int PARTS, int SHIFT, int ACT>
__global__ void gemm_engine_epi(aie::port<input_window_int8 *, aie::IFM, aie::shape<MDIM, KDIM>> a,
                                aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<NDIM, KDIM>> b,
                                aie::port<output_window_int8 *, aie::OFM, aie::shape<MDIM, NDIM>> c) {
    static_assert(SHIFT >= 0 && SHIFT < 32, "SHIFT 0..31");
    constexpr int ge_shift = SHIFT; // the prologue's macros see template parameters only through body locals
    static_assert(ACT == 0 || ACT == 1, "ACT: 0 none, 1 ge_act_lut");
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
    alignas(64) static aiehlc_lut8 ge_lut; // (no #if on program macros in the body: the template generator
    aiehlc_lut8_set(ge_lut, ge_act_lut);   //  evaluates body #ifs before it sees the program's prologue)
#if defined(__chess__)
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
#endif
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
        SH_INNER_W(GE_OUT, K4_LD); // last chunk: blocks go straight to the int8 output tile
        GE_OUT(cur, X, 14);
        K4_BLK(Y, aY, bY, aY, bY);
        aie::release(a);
        aie::release(b);
        GE_OUT(cur + 256, Y, 15);
        if constexpr (ACT == 1)
            aiehlc_lut8_apply(ge_lut, y, KA_TM * KA_TN / 32);
        aie::commit(c);
    }
}
