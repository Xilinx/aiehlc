// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// bf16_mmul_tile.h -- bf16 core MAC tile (AIE2PS): C[BM*8 x BN*8] = A[BM*8 x K] . B[K x BN*8], fp32 accumulate,
// bf16 out, with aie::mmul<8, 8, 8, bfloat16, bfloat16, accfloat> (= 2 x mac_4x8_8x8, 256 MAC / cycle / core).
// Pure compute, like gemm_plan_tile.h: the operands come from aie::load_buffer in the kernel.
//
// Operand layout ("k-interleaved"): A = [KT][BM][64], B = [KT][BN][64]; one 64-element block is an 8 x 8 mmul
// operand (A: row r, k -> r * 8 + k; B: k, column n -> k * 8 + n). The BM (BN) blocks of one k step are adjacent,
// so each operand is read by ONE pointer walking one linear range.
//
// Blocking: 2 x 2 is the one to use: 4 accumulators (each 64 fp32 = one 2048-bit cm register), 8 VMAC.f
// (mac_4x8_8x8) per 8 bundles from 8 x 64 B loads, 1 VMAC per cycle in the K loop. 2 x 4 / 4 x 2 need all 8 cm
// registers and chess spills accumulators to the stack (VST bmll / VLDA bmll in the loop): 16 x 32 x 256 2 x 4
// measured 35.09 % (palmyra213, 2026-12-13); kept for completeness, not for speed. The first k step is a mul (no
// zeroing), KT (= K / 8) is compile time; fill / drain + 4 stores cost ~20 cycles per call (core counters: 436
// active cycles for a 416-cycle 2 x 2 x 416 call), so K per call decides the efficiency (K = 416: 95.3 %).
//
// Store: tile (t, u) of the block goes to pc + (t * ldc + u) * 64 (ldc = row stride in 64-element tiles), each
// tile row-major 8 x 8 bf16, rounded in the core's current rounding mode (the default is floor: set
// aie::set_rounding(aie::rounding_mode::conv_even) in the kernel for round to nearest even).
#ifndef AIEDNN_BF16_MMUL_TILE_H
#define AIEDNN_BF16_MMUL_TILE_H
#if defined(__chess__) || defined(AIE_API_X86EMU_H)
namespace aiednn {
namespace bf16tile {
typedef aie::mmul<8, 8, 8, bfloat16, bfloat16, accfloat> MM;

// BF16T_ONE_BANK=1 (default): every operand load is bound to ONE chess memory resource, so chess never issues an A
// and a B load in the same cycle. A 64 B vector load occupies a 16 KB bank pair (chess DM_bankA..D); the port
// buffers are placed by aiehlc, and when A and B share a pair every paired VLDA / VLDB stalls one cycle (core
// counters: 27 MEMORY_STALL per 416-cycle 2 x 2 group, all in banks 4 + 5). 2 x 2 needs only 1 load per cycle.
#ifndef BF16T_ONE_BANK
#define BF16T_ONE_BANK 1
#endif
#if BF16T_ONE_BANK && defined(__chess__)
#define BF16T_LD(p, i) aie::load_v<64, aie_dm_resource::a>((p) + (i) * 64)
#else
#define BF16T_LD(p, i) aie::load_v<64>((p) + (i) * 64)
#endif
#define BF16T_ST(c, t, u) aie::store_v(pc + ((t) * ldc + (u)) * 64, (c).template to_vector<bfloat16>())

// 2 x 2: 4 accumulators (8 cml halves), 4 x 128 B loads per k step
template <int kKT>
static inline void tile2x2(const bfloat16 *__restrict pa, const bfloat16 *__restrict pb, bfloat16 *__restrict pc,
                           int ldc) {
    static_assert(kKT >= 2, "K >= 16");
    MM c00, c01, c10, c11;
    {
        const aie::vector<bfloat16, 64> a0 = BF16T_LD(pa, 0), a1 = BF16T_LD(pa, 1);
        const aie::vector<bfloat16, 64> b0 = BF16T_LD(pb, 0), b1 = BF16T_LD(pb, 1);
        c00.mul(a0, b0);
        c01.mul(a0, b1);
        c10.mul(a1, b0);
        c11.mul(a1, b1);
    }
    pa += 2 * 64;
    pb += 2 * 64;
    for (int ki = 1; ki < kKT; ki++)
        chess_prepare_for_pipelining chess_loop_range(kKT - 1, kKT - 1) {
            const aie::vector<bfloat16, 64> a0 = BF16T_LD(pa, 0), a1 = BF16T_LD(pa, 1);
            const aie::vector<bfloat16, 64> b0 = BF16T_LD(pb, 0), b1 = BF16T_LD(pb, 1);
            pa += 2 * 64;
            pb += 2 * 64;
            c00.mac(a0, b0);
            c01.mac(a0, b1);
            c10.mac(a1, b0);
            c11.mac(a1, b1);
        }
    BF16T_ST(c00, 0, 0);
    BF16T_ST(c01, 0, 1);
    BF16T_ST(c10, 1, 0);
    BF16T_ST(c11, 1, 1);
}

// 2 x 4: 8 accumulators (all cm registers), 6 x 128 B loads per k step
template <int kKT>
static inline void tile2x4(const bfloat16 *__restrict pa, const bfloat16 *__restrict pb, bfloat16 *__restrict pc,
                           int ldc) {
    static_assert(kKT >= 2, "K >= 16");
    MM c00, c01, c02, c03, c10, c11, c12, c13;
    {
        const aie::vector<bfloat16, 64> a0 = BF16T_LD(pa, 0), a1 = BF16T_LD(pa, 1);
        const aie::vector<bfloat16, 64> b0 = BF16T_LD(pb, 0), b1 = BF16T_LD(pb, 1);
        const aie::vector<bfloat16, 64> b2 = BF16T_LD(pb, 2), b3 = BF16T_LD(pb, 3);
        c00.mul(a0, b0);
        c01.mul(a0, b1);
        c02.mul(a0, b2);
        c03.mul(a0, b3);
        c10.mul(a1, b0);
        c11.mul(a1, b1);
        c12.mul(a1, b2);
        c13.mul(a1, b3);
    }
    pa += 2 * 64;
    pb += 4 * 64;
    for (int ki = 1; ki < kKT; ki++)
        chess_prepare_for_pipelining chess_loop_range(kKT - 1, kKT - 1) {
            const aie::vector<bfloat16, 64> a0 = BF16T_LD(pa, 0), a1 = BF16T_LD(pa, 1);
            const aie::vector<bfloat16, 64> b0 = BF16T_LD(pb, 0), b1 = BF16T_LD(pb, 1);
            const aie::vector<bfloat16, 64> b2 = BF16T_LD(pb, 2), b3 = BF16T_LD(pb, 3);
            pa += 2 * 64;
            pb += 4 * 64;
            c00.mac(a0, b0);
            c01.mac(a0, b1);
            c02.mac(a0, b2);
            c03.mac(a0, b3);
            c10.mac(a1, b0);
            c11.mac(a1, b1);
            c12.mac(a1, b2);
            c13.mac(a1, b3);
        }
    BF16T_ST(c00, 0, 0);
    BF16T_ST(c01, 0, 1);
    BF16T_ST(c02, 0, 2);
    BF16T_ST(c03, 0, 3);
    BF16T_ST(c10, 1, 0);
    BF16T_ST(c11, 1, 1);
    BF16T_ST(c12, 1, 2);
    BF16T_ST(c13, 1, 3);
}

// 4 x 2: 8 accumulators, 6 x 128 B loads per k step
template <int kKT>
static inline void tile4x2(const bfloat16 *__restrict pa, const bfloat16 *__restrict pb, bfloat16 *__restrict pc,
                           int ldc) {
    static_assert(kKT >= 2, "K >= 16");
    MM c00, c01, c10, c11, c20, c21, c30, c31;
    {
        const aie::vector<bfloat16, 64> a0 = BF16T_LD(pa, 0), a1 = BF16T_LD(pa, 1);
        const aie::vector<bfloat16, 64> a2 = BF16T_LD(pa, 2), a3 = BF16T_LD(pa, 3);
        const aie::vector<bfloat16, 64> b0 = BF16T_LD(pb, 0), b1 = BF16T_LD(pb, 1);
        c00.mul(a0, b0);
        c01.mul(a0, b1);
        c10.mul(a1, b0);
        c11.mul(a1, b1);
        c20.mul(a2, b0);
        c21.mul(a2, b1);
        c30.mul(a3, b0);
        c31.mul(a3, b1);
    }
    pa += 4 * 64;
    pb += 2 * 64;
    for (int ki = 1; ki < kKT; ki++)
        chess_prepare_for_pipelining chess_loop_range(kKT - 1, kKT - 1) {
            const aie::vector<bfloat16, 64> a0 = BF16T_LD(pa, 0), a1 = BF16T_LD(pa, 1);
            const aie::vector<bfloat16, 64> a2 = BF16T_LD(pa, 2), a3 = BF16T_LD(pa, 3);
            const aie::vector<bfloat16, 64> b0 = BF16T_LD(pb, 0), b1 = BF16T_LD(pb, 1);
            pa += 4 * 64;
            pb += 2 * 64;
            c00.mac(a0, b0);
            c01.mac(a0, b1);
            c10.mac(a1, b0);
            c11.mac(a1, b1);
            c20.mac(a2, b0);
            c21.mac(a2, b1);
            c30.mac(a3, b0);
            c31.mac(a3, b1);
        }
    BF16T_ST(c00, 0, 0);
    BF16T_ST(c01, 0, 1);
    BF16T_ST(c10, 1, 0);
    BF16T_ST(c11, 1, 1);
    BF16T_ST(c20, 2, 0);
    BF16T_ST(c21, 2, 1);
    BF16T_ST(c30, 3, 0);
    BF16T_ST(c31, 3, 1);
}

// dispatch on the blocking
template <int kBM, int kBN, int kKT>
static inline void tile(const bfloat16 *__restrict pa, const bfloat16 *__restrict pb, bfloat16 *__restrict pc,
                        int ldc) {
    static_assert((kBM == 2 && kBN == 2) || (kBM == 2 && kBN == 4) || (kBM == 4 && kBN == 2),
                  "blocking 2x2 / 2x4 / 4x2");
    if constexpr (kBM == 2 && kBN == 2)
        tile2x2<kKT>(pa, pb, pc, ldc);
    else if constexpr (kBM == 2)
        tile2x4<kKT>(pa, pb, pc, ldc);
    else
        tile4x2<kKT>(pa, pb, pc, ldc);
}
#undef BF16T_LD
#undef BF16T_ST
} // namespace bf16tile
} // namespace aiednn
#endif
#endif
