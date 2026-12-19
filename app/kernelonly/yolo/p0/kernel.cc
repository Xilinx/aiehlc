/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * P0 -- on-core probe for the YOLO engine (no DMA). The core runs a fixed set
 * of tests out of its own data memory and leaves results + cycle counts at
 * p0_res; the host reads them back over MMIO and checks them in C:
 *   T1  aie::parallel_lookup int8 -> int8, 4 parallel accesses (SiLU LUT)
 *   T2  int32 x int16 -> acc64 -> srs int8, rounding positive_inf, saturate
 *   T3  int16 add epilogue: v*Av + a*Aa + C -> srs int8
 *   T4  cycles of the conv inner loops: 1x1, 3x3 s1 (px pair), 3x3 s2
 ******************************************************************************/
#include <stdint.h>
#include <adf.h>
#include <aie_api/aie.hpp>
#include "p0_desc.h"

alignas(64) int32_t p0_res[P0_RES_WORDS];
alignas(64) int16_t p0_lut_ab[512];
alignas(64) int16_t p0_lut_cd[512];
alignas(64) int8_t p0_a[P0_A_BYTES];
alignas(64) int8_t p0_b[P0_B_BYTES];
alignas(64) int32_t p0_sink[256];

typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM;
#define LD64(p) aie::load_v<64>(p)

static inline int8_t lut_val(int k) { return (int8_t)((k * 29 + 7) ^ (k >> 3)); }
static inline int32_t x_val(int i) { return (int32_t)((uint32_t)i * 2654435761u) >> 6; }
static inline int16_t m_val(int i) { return (int16_t)((i * 977 + 13) & 0x7FFF); }

static void t1_lut() {
    // int8 values, 4 parallel accesses: entry i is a 16-bit slot holding the
    // value as int16 (the API packs 16 -> 8). Two copies in two banks, each
    // 8-entry (128-bit bank width) group stored twice in a row.
    int16_t *ab = (int16_t *)p0_lut_ab, *cd = (int16_t *)p0_lut_cd;
    for (int j = 0; j < 16; j++) // AIE2PS: 256-bit bank width -> 16-entry groups
        for (int r = 0; r < 2; r++)
            for (int i = 0; i < 16; i++) {
                ab[(j * 2 + r) * 16 + i] = (int16_t)lut_val(16 * j + i - 128);
                cd[(j * 2 + r) * 16 + i] = (int16_t)lut_val(16 * j + i - 128);
            }
    aie::lut<4, int8_t, int8_t> lut(256, (const int8_t *)p0_lut_ab, (const int8_t *)p0_lut_cd);
    aie::parallel_lookup<int8_t, aie::lut<4, int8_t, int8_t>, aie::lut_oor_policy::truncate> lk(lut, 0, 128);
    int8_t *out = (int8_t *)(p0_res + P0_R_LUT);
    for (int b = 0; b < 8; b++) {
        aie::vector<int8_t, 32> x;
        for (int i = 0; i < 32; i++)
            x[i] = (int8_t)(b * 32 + i - 128);
        aie::store_v(out + b * 32, lk.fetch(x));
    }
    // realistic epilogue tail: load 32 int8, look up, store (in place over p0_a)
    const unsigned long long c0 = aie::tile::current().cycles();
    for (int i = 0; i < 256; i++)
        chess_prepare_for_pipelining { aie::store_v(p0_a + i * 32, lk.fetch(aie::load_v<32>(p0_a + i * 32))); }
    const unsigned long long c1 = aie::tile::current().cycles();
    p0_res[P0_R_CYC_LUT] = (int32_t)(c1 - c0); // 256 lookups of 32 lanes
}

static void t2_srs() {
    const int shifts[P0_NSHIFT] = P0_SHIFTS;
    for (int si = 0; si < P0_NSHIFT; si++)
        for (int b = 0; b < 2; b++) {
            aie::vector<int32_t, 32> x;
            aie::vector<int16_t, 32> m;
            for (int i = 0; i < 32; i++) {
                x[i] = x_val(b * 32 + i + si * 64);
                m[i] = m_val(b * 32 + i + si * 64);
            }
            const aie::accum<acc64, 32> t = aie::mul(x, m);
            aie::store_v((int8_t *)(p0_res + P0_R_SRS) + (si * 2 + b) * 32, t.to_vector<int8_t>(shifts[si]));
        }
}

static void t3_add() {
    for (int b = 0; b < 2; b++) {
        aie::vector<int16_t, 32> v, a;
        for (int i = 0; i < 32; i++) {
            v[i] = (int16_t)(int8_t)(i * 37 + b * 11);
            a[i] = (int16_t)(int8_t)(i * 53 - b * 7);
        }
        aie::accum<acc32, 32> r;
        r.from_vector(aie::broadcast<int32_t, 32>(P0_ADD_C), 0);
        r = aie::mac(r, v, aie::broadcast<int16_t, 32>(P0_ADD_AV));
        r = aie::mac(r, a, aie::broadcast<int16_t, 32>(P0_ADD_AA));
        aie::store_v((int8_t *)(p0_res + P0_R_ADD) + b * 32, r.to_vector<int8_t>(P0_ADD_SH));
    }
}

// 1x1 conv inner loop: 2 px blocks x 2 co blocks, K = kb blocks of 8 ci.
// A: [kb][16 px][8], B: [kb][2][8][8]; data shifts per rep, all 4 accumulators kept.
__attribute__((noinline)) static void t4_1x1(int kb, int reps) {
    for (int r = 0; r < reps; r++) {
        const int8_t *pa = p0_a + (r & 7) * 64, *pb = p0_b + (r & 3) * 128;
        MM c00, c01, c10, c11;
        c00.mul(LD64(pa), LD64(pb));
        c01.mul(LD64(pa), LD64(pb + 64));
        c10.mul(LD64(pa + 64), LD64(pb));
        c11.mul(LD64(pa + 64), LD64(pb + 64));
        for (int k = 1; k < kb; k++)
            chess_prepare_for_pipelining chess_loop_range(1, ) {
                const int8_t *a = pa + k * 128, *b = pb + k * 128;
                const aie::vector<int8_t, 64> a0 = LD64(a), a1 = LD64(a + 64), b0 = LD64(b), b1 = LD64(b + 64);
                c00.mac(a0, b0);
                c01.mac(a0, b1);
                c10.mac(a1, b0);
                c11.mac(a1, b1);
            }
        aie::store_v(p0_sink, c00.to_vector<int32_t>());
        aie::store_v(p0_sink + 64, c01.to_vector<int32_t>());
        aie::store_v(p0_sink + 128, c10.to_vector<int32_t>());
        aie::store_v(p0_sink + 192, c11.to_vector<int32_t>());
    }
}

// 3x3 s1 inner loop (resnet s1_pair): rows [3][kb][WST][8], 16 px, 2 co blocks.
__attribute__((noinline)) static void t4_3x3s1(int kb, int wst, int reps) {
    for (int r = 0; r < reps; r++) {
        MM cA0, cA1, cB0, cB1;
        for (int kh = 0; kh < 3; kh++)
            for (int kc = 0; kc < kb; kc++)
                chess_prepare_for_pipelining chess_loop_range(1, ) {
                    const int8_t *seg = p0_a + (kh * kb + kc) * wst * 8 + (r & 3) * 64;
                    const aie::vector<int8_t, 64> v0 = LD64(seg), v1 = LD64(seg + 64), v2 = LD64(seg + 128);
                    const int8_t *bk = p0_b + (kh * 3 * kb + kc) * 128 + (r & 1) * 0;
                    for (int kw = 0; kw < 3; kw++)
                        chess_unroll_loop() {
                            const int8_t *b = bk + kw * kb * 128;
                            const aie::vector<int8_t, 64> b0 = LD64(b), b1 = LD64(b + 64);
                            const aie::vector<int8_t, 64> aA = aie::shuffle_down_fill(v0, v1, kw * 8);
                            const aie::vector<int8_t, 64> aB = aie::shuffle_down_fill(v1, v2, kw * 8);
                            cA0.mac(aA, b0);
                            cA1.mac(aA, b1);
                            cB0.mac(aB, b0);
                            cB1.mac(aB, b1);
                        }
                }
        aie::store_v(p0_sink, cA0.to_vector<int32_t>());
        aie::store_v(p0_sink + 64, cA1.to_vector<int32_t>());
        aie::store_v(p0_sink + 128, cB0.to_vector<int32_t>());
        aie::store_v(p0_sink + 192, cB1.to_vector<int32_t>());
    }
}

// 3x3 s2 (resnet s2_single without the down tap): 8 px, 2 co blocks.
__attribute__((noinline)) static void t4_3x3s2(int kb, int wst, int reps) {
    for (int r = 0; r < reps; r++) {
        MM c0, c1;
        for (int kh = 0; kh < 3; kh++)
            for (int kc = 0; kc < kb; kc++)
                chess_prepare_for_pipelining chess_loop_range(1, ) {
                    const int8_t *seg = p0_a + (kh * kb + kc) * wst * 8;
                    const aie::vector<int8_t, 64> v0 = LD64(seg), v1 = LD64(seg + 64), v2 = LD64(seg + 128);
                    const aie::vector<int8_t, 128> w01 = aie::concat(v0, v1);
                    const aie::vector<int8_t, 128> w12 =
                        aie::concat(aie::shuffle_down_fill(v0, v1, 16), aie::shuffle_down_fill(v1, v2, 16));
                    const aie::vector<int8_t, 64> a[3] = {aie::filter_even(w01, 8), aie::filter_odd(w01, 8),
                                                          aie::filter_even(w12, 8)};
                    const int8_t *bk = p0_b + (kh * 3 * kb + kc) * 128;
                    for (int kw = 0; kw < 3; kw++)
                        chess_unroll_loop() {
                            const int8_t *b = bk + kw * kb * 128;
                            c0.mac(a[kw], LD64(b));
                            c1.mac(a[kw], LD64(b + 64));
                        }
                }
        aie::store_v(p0_sink, c0.to_vector<int32_t>());
        aie::store_v(p0_sink + 64, c1.to_vector<int32_t>());
    }
}

volatile int p0_rt_shift = 24;
// T5: the engine's epilogue path: Acc<acc32,64> -> extract<32> -> x int32 * m int16 (memory) -> srs(runtime S)
__attribute__((noinline)) static void t5_epi() {
    aie::vector<int32_t, 64> xv;
    aie::vector<int16_t, 32> m;
    for (int i = 0; i < 64; i++)
        xv[i] = x_val(i + 999) >> 8;
    for (int i = 0; i < 32; i++)
        m[i] = m_val(i + 777);
    aie::accum<acc32, 64> c;
    c.from_vector(xv, 0);
    const int S = p0_rt_shift;
    for (int h = 0; h < 2; h++) {
        const aie::vector<int32_t, 32> x = c.template extract<32>(h).template to_vector<int32_t>(0);
        aie::store_v((int8_t *)(p0_res + P0_R_EPI) + h * 32, aie::mul(x, m).template to_vector<int8_t>(S));
        aie::store_v((int32_t *)(p0_res + P0_R_EPIX) + h * 32, x);
    }
}

// T6: mmul<8,8,8> correctness: C = bias + A0 B0 + A1 B1, to_accum lanes
__attribute__((noinline)) static void t6_mmul() {
    aie::vector<int8_t, 64> a0, a1, b0, b1;
    aie::vector<int32_t, 64> bias;
    for (int i = 0; i < 64; i++) {
        a0[i] = (int8_t)(i * 3 - 70);
        a1[i] = (int8_t)(i * 5 + 9);
        b0[i] = (int8_t)(i * 7 - 33);
        b1[i] = (int8_t)(100 - i * 2);
        bias[i] = i * 1000 - 7;
    }
    aie::accum<acc32, 64> bacc;
    bacc.from_vector(bias, 0);
    MM c(bacc);
    c.mac(a0, b0);
    c.mac(a1, b1);
    aie::store_v((int32_t *)(p0_res + P0_R_MM), c.to_accum().template to_vector<int32_t>(0));
    MM d;
    d.mul(a0, b0);
    aie::store_v(p0_sink, d.to_accum().template to_vector<int32_t>(0));
}

static inline unsigned long long now() { return aie::tile::current().cycles(); }

// kernel_decl p0
int main() {
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    p0_res[P0_R_MAGIC] = 0;
    for (int i = 0; i < P0_A_BYTES; i++)
        p0_a[i] = (int8_t)(i * 7);
    for (int i = 0; i < P0_B_BYTES; i++)
        p0_b[i] = (int8_t)(i * 5 + 1);
    t1_lut();
    t2_srs();
    t3_add();
    t5_epi();
    t6_mmul();
    unsigned long long c0, c1;
    const int kbs[P0_NKB] = P0_KBS;
    for (int i = 0; i < P0_NKB; i++) {
        c0 = now();
        t4_1x1(kbs[i], P0_REPS);
        c1 = now();
        p0_res[P0_R_CYC + i * 3 + 0] = (int32_t)(c1 - c0);
        c0 = now();
        t4_3x3s1(kbs[i], P0_WST, P0_REPS);
        c1 = now();
        p0_res[P0_R_CYC + i * 3 + 1] = (int32_t)(c1 - c0);
        c0 = now();
        t4_3x3s2(kbs[i], P0_WST, P0_REPS);
        c1 = now();
        p0_res[P0_R_CYC + i * 3 + 2] = (int32_t)(c1 - c0);
    }
    p0_res[P0_R_MAGIC] = P0_MAGIC;
    for (;;) {
    }
    return 0;
}
