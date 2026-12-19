/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * P2 -- fused-engine M3 probe: a 1x1 conv tile loop (16 px x 16 co per tile, CQ
 * input blocks, mmul<8,8,8> as the engine's k1_pair) with its full epilogue
 * (requantize -> int8 -> SiLU LUT), run sequentially (as the engine) and
 * software-pipelined (tile j's MACs + requantize alongside tile j-1's LUT).
 * Outputs are checked on the core against a scalar reference.
 ******************************************************************************/
#include <stdint.h>
#include <adf.h>
#include <aie_api/aie.hpp>
#include "p2_desc.h"

alignas(64) int32_t p2_res[128];
alignas(64) int16_t p2_lut_ab[512];
alignas(64) int16_t p2_lut_cd[512];
alignas(64) int8_t p2_a[P2_NA * P2_CQ * 128];
alignas(64) int8_t p2_b[P2_CQ * 128];
alignas(64) int8_t p2_out[P2_NPAIR * 256];
alignas(64) int8_t p2_stage[2 * 256];
alignas(64) int32_t p2_accst[2 * 256];
#define P2_FB 4                        /* MODE 8: tiles per fission batch */
alignas(64) int32_t p2_big[P2_FB * 256]; // a batch's int32 accumulators [tile][co blk][16 px][8] // MODE 7: a tile's accumulators handed to the next iteration's requantize

typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM;
typedef aie::lut<4, int8_t, int8_t> Lut;
typedef aie::parallel_lookup<int8_t, Lut, aie::lut_oor_policy::truncate> Lookup;

static inline int8_t lut_val(int k) { return (int8_t)((k * 29 + 7) ^ (k >> 3)); }
static inline int16_t m_co(int co) { return (int16_t)(9000 + 611 * co); }
static inline int32_t bias_co(int co) { return 1000 * co - 5000; }

// MACs of tile j (A tile j % NA) into 4 accumulators (px 0-7 / 8-15 x co 0-7 / 8-15)
__attribute__((always_inline)) static inline void macs(int j, MM &c00, MM &c01, MM &c10, MM &c11, const aie::accum<acc32, 64> &b0,
                        const aie::accum<acc32, 64> &b1) {
    c00 = MM(b0);
    c01 = MM(b1);
    c10 = MM(b0);
    c11 = MM(b1);
    const int8_t *a = p2_a + (j % P2_NA) * P2_CQ * 128;
    for (int kc = 0; kc < P2_CQ; kc++)
        chess_unroll_loop() {
            const aie::vector<int8_t, 64> a0 = aie::load_v<64>(a + kc * 128), a1 = aie::load_v<64>(a + kc * 128 + 64),
                                          w0 = aie::load_v<64>(p2_b + kc * 128), w1 = aie::load_v<64>(p2_b + kc * 128 + 64);
            c00.mac(a0, w0);
            c01.mac(a0, w1);
            c10.mac(a1, w0);
            c11.mac(a1, w1);
        }
}
// requantize the 4 accumulators to int8 [co block][16 px][8] (256 B) at d
__attribute__((always_inline)) static inline void req(const MM &c00, const MM &c01, const MM &c10, const MM &c11, const aie::vector<int16_t, 32> &m0,
                       const aie::vector<int16_t, 32> &m1, int8_t *d) {
    const MM *cs[4] = {&c00, &c10, &c01, &c11}; // co block 0: px 0-7, 8-15; co block 1: px 0-7, 8-15
    for (int t = 0; t < 4; t++)
        chess_unroll_loop() {
            const aie::accum<acc32, 64> acc = cs[t]->to_accum();
            for (int h = 0; h < 2; h++)
                chess_unroll_loop() {
                    const aie::vector<int32_t, 32> x = acc.template extract<32>(h).template to_vector<int32_t>(0);
                    aie::store_v(d + t * 64 + h * 32, aie::mul(x, t < 2 ? m0 : m1).template to_vector<int8_t>(P2_S));
                }
        }
}
__attribute__((always_inline)) static inline void lut256(Lookup &lk, int8_t *src, int8_t *dst) {
    aie::vector<int8_t, 32> v[8];
    for (int u = 0; u < 8; u++)
        chess_unroll_loop() v[u] = lk.fetch(aie::load_v<32>(src + u * 32));
    for (int u = 0; u < 8; u++)
        chess_unroll_loop() aie::store_v(dst + u * 32, v[u]);
}

template <int MODE> __attribute__((noinline)) static int run(void) { // 0 seq, 1 interleaved, 2 MAC+req, 3 LUT
    const Lut lut(256, (const int8_t *)p2_lut_ab, (const int8_t *)p2_lut_cd);
    Lookup lk(lut, 0, 128);
    aie::vector<int16_t, 32> m0, m1;
    aie::vector<int32_t, 64> bv0, bv1;
    for (int i = 0; i < 32; i++) {
        m0[i] = m_co(i & 7);
        m1[i] = m_co(8 + (i & 7));
    }
    for (int i = 0; i < 64; i++) {
        bv0[i] = bias_co(i & 7);
        bv1[i] = bias_co(8 + (i & 7));
    }
    aie::accum<acc32, 64> b0, b1;
    b0.from_vector(bv0, 0);
    b1.from_vector(bv1, 0);
    MM c00, c01, c10, c11;
    const unsigned long long t0 = aie::tile::current().cycles();
    if (MODE == 0) {
        for (int j = 0; j < P2_NPAIR; j++)
            chess_prepare_for_pipelining chess_loop_range(4, ) {
                macs(j, c00, c01, c10, c11, b0, b1);
                req(c00, c01, c10, c11, m0, m1, p2_stage);
                lut256(lk, p2_stage, p2_out + j * 256);
            }
    } else if (MODE == 1) {
        macs(0, c00, c01, c10, c11, b0, b1);
        req(c00, c01, c10, c11, m0, m1, p2_stage);
        for (int j = 1; j < P2_NPAIR; j++)
            chess_prepare_for_pipelining chess_loop_range(4, ) {
                macs(j, c00, c01, c10, c11, b0, b1); // independent of the LUT below
                lut256(lk, p2_stage + ((j - 1) & 1) * 256, p2_out + (j - 1) * 256);
                req(c00, c01, c10, c11, m0, m1, p2_stage + (j & 1) * 256);
            }
        lut256(lk, p2_stage + ((P2_NPAIR - 1) & 1) * 256, p2_out + (P2_NPAIR - 1) * 256);
    } else if (MODE == 4) { // hand-interleaved: per input block, its 4 MACs + 2 of the previous tile's LUT fetches
        macs(0, c00, c01, c10, c11, b0, b1);
        req(c00, c01, c10, c11, m0, m1, p2_stage);
        for (int j = 1; j < P2_NPAIR; j++) {
            c00 = MM(b0);
            c01 = MM(b1);
            c10 = MM(b0);
            c11 = MM(b1);
            const int8_t *a = p2_a + (j % P2_NA) * P2_CQ * 128;
            int8_t *src = p2_stage + ((j - 1) & 1) * 256, *dst = p2_out + (j - 1) * 256;
            for (int kc = 0; kc < P2_CQ; kc++)
                chess_prepare_for_pipelining chess_loop_range(P2_CQ, P2_CQ) {
                    const aie::vector<int8_t, 32> v0 = lk.fetch(aie::load_v<32>(src + kc * 64)),
                                                  v1 = lk.fetch(aie::load_v<32>(src + kc * 64 + 32));
                    const aie::vector<int8_t, 64> a0 = aie::load_v<64>(a + kc * 128), a1 = aie::load_v<64>(a + kc * 128 + 64),
                                                  w0 = aie::load_v<64>(p2_b + kc * 128),
                                                  w1 = aie::load_v<64>(p2_b + kc * 128 + 64);
                    c00.mac(a0, w0);
                    c01.mac(a0, w1);
                    c10.mac(a1, w0);
                    c11.mac(a1, w1);
                    aie::store_v(dst + kc * 64, v0);
                    aie::store_v(dst + kc * 64 + 32, v1);
                }
            req(c00, c01, c10, c11, m0, m1, p2_stage + (j & 1) * 256);
        }
        lut256(lk, p2_stage + ((P2_NPAIR - 1) & 1) * 256, p2_out + (P2_NPAIR - 1) * 256);
    } else if (MODE == 5) { // MACs only (accumulators kept live through the sink below)
        for (int j = 0; j < P2_NPAIR; j++)
            chess_prepare_for_pipelining chess_loop_range(4, ) {
                macs(j, c00, c01, c10, c11, b0, b1);
                int32_t *o = (int32_t *)(p2_out + (j & 7) * 1024 + 512 * 0); // every accumulator stored: no DCE
                aie::store_v(o, c00.to_accum().template to_vector<int32_t>(0));
                aie::store_v(o + 64, c01.to_accum().template to_vector<int32_t>(0));
                aie::store_v(o + 128, c10.to_accum().template to_vector<int32_t>(0));
                aie::store_v(o + 192, c11.to_accum().template to_vector<int32_t>(0));
            }
    } else if (MODE == 6) { // requantize only, from fixed accumulators
        macs(0, c00, c01, c10, c11, b0, b1);
        for (int j = 0; j < P2_NPAIR; j++)
            chess_prepare_for_pipelining chess_loop_range(4, ) {
                const aie::accum<acc32, 64> dj = aie::from_vector<acc32>(aie::broadcast<int32_t, 64>(j)); // not loop-invariant
                const MM d00(aie::add(c00.to_accum(), dj)), d01(aie::add(c01.to_accum(), dj)),
                    d10(aie::add(c10.to_accum(), dj)), d11(aie::add(c11.to_accum(), dj));
                req(d00, d01, d10, d11, m0, m1, p2_out + j * 256);
            }
    } else if (MODE == 7) { // MACs of tile j || requantize of tile j - 1 (accumulators through memory)
        for (int j = 0; j <= P2_NPAIR; j++)
            chess_prepare_for_pipelining chess_loop_range(4, ) {
                if (j < P2_NPAIR) {
                    macs(j, c00, c01, c10, c11, b0, b1);
                    int32_t *o = p2_accst + (j & 1) * 256; // [co blk][16 px][8] as req's output order
                    aie::store_v(o, c00.to_accum().template to_vector<int32_t>(0));
                    aie::store_v(o + 64, c10.to_accum().template to_vector<int32_t>(0));
                    aie::store_v(o + 128, c01.to_accum().template to_vector<int32_t>(0));
                    aie::store_v(o + 192, c11.to_accum().template to_vector<int32_t>(0));
                }
                if (j > 0) {
                    const int32_t *x = p2_accst + ((j - 1) & 1) * 256;
                    int8_t *d = p2_out + (j - 1) * 256;
                    for (int h = 0; h < 8; h++)
                        chess_unroll_loop() aie::store_v(d + h * 32, aie::mul(aie::load_v<32>(x + h * 32), h < 4 ? m0 : m1)
                                                                       .template to_vector<int8_t>(P2_S));
                }
            }
    } else if (MODE == 8) { // loop fission: MACs of a batch -> int32 in memory; then requantize + LUT fused
        for (int j0 = 0; j0 < P2_NPAIR; j0 += P2_FB) {
            for (int jj = 0; jj < P2_FB; jj++)
                chess_prepare_for_pipelining chess_loop_range(P2_FB, P2_FB) {
                    macs(j0 + jj, c00, c01, c10, c11, b0, b1);
                    int32_t *o = p2_big + jj * 256;
                    aie::store_v(o, c00.to_accum().template to_vector<int32_t>(0));
                    aie::store_v(o + 64, c10.to_accum().template to_vector<int32_t>(0));
                    aie::store_v(o + 128, c01.to_accum().template to_vector<int32_t>(0));
                    aie::store_v(o + 192, c11.to_accum().template to_vector<int32_t>(0));
                }
            int8_t *d = p2_out + j0 * 256;
            for (int i = 0; i < P2_FB * 8; i += 4) // 32 outputs per step: requantize (VMUL / SRS) then LUT (loads / shuffles)
                chess_prepare_for_pipelining chess_loop_range(8, ) {
                    aie::vector<int8_t, 32> v[4];
                    for (int u = 0; u < 4; u++)
                        chess_unroll_loop() {
                            const int k = i + u;
                            v[u] = lk.fetch(aie::mul(aie::load_v<32>(p2_big + k * 32), (k & 7) < 4 ? m0 : m1)
                                                .template to_vector<int8_t>(P2_S));
                        }
                    for (int u = 0; u < 4; u++)
                        chess_unroll_loop() aie::store_v(d + (i + u) * 32, v[u]);
                }
        }
    } else if (MODE == 2) {
        for (int j = 0; j < P2_NPAIR; j++)
            chess_prepare_for_pipelining chess_loop_range(4, ) {
                macs(j, c00, c01, c10, c11, b0, b1);
                req(c00, c01, c10, c11, m0, m1, p2_out + j * 256);
            }
    } else {
        for (int j = 0; j < P2_NPAIR; j++)
            chess_prepare_for_pipelining chess_loop_range(4, ) lut256(lk, p2_out + j * 256, p2_out + j * 256);
    }
    return (int)(aie::tile::current().cycles() - t0);
}

static inline int64_t rsr(int64_t t, int s) { return (t + ((int64_t)1 << (s - 1))) >> s; }
static int check(void) { // scalar reference of tile j: out[co blk][px][co]
    int bad = 0;
    for (int j = 0; j < P2_NPAIR; j++)
        for (int cb = 0; cb < 2; cb++)
            for (int px = 0; px < 16; px++)
                for (int c = 0; c < 8; c++) {
                    const int co = cb * 8 + c;
                    int64_t acc = bias_co(co);
                    const int8_t *a = p2_a + (j % P2_NA) * P2_CQ * 128;
                    for (int kc = 0; kc < P2_CQ; kc++)
                        for (int k = 0; k < 8; k++)
                            acc += (int64_t)a[kc * 128 + (px >> 3) * 64 + (px & 7) * 8 + k] *
                                   p2_b[kc * 128 + cb * 64 + k * 8 + c];
                    int64_t p = rsr(acc * m_co(co), P2_S);
                    p = p < -128 ? -128 : p > 127 ? 127 : p;
                    bad += p2_out[j * 256 + cb * 128 + px * 8 + c] != lut_val((int)p);
                }
    return bad;
}

// kernel_decl p2
int main() {
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    p2_res[P2_R_MAGIC] = 0;
    for (int j = 0; j < 16; j++)
        for (int r = 0; r < 2; r++)
            for (int i = 0; i < 16; i++) {
                p2_lut_ab[(j * 2 + r) * 16 + i] = (int16_t)lut_val(16 * j + i - 128);
                p2_lut_cd[(j * 2 + r) * 16 + i] = (int16_t)lut_val(16 * j + i - 128);
            }
    for (int i = 0; i < P2_NA * P2_CQ * 128; i++)
        p2_a[i] = (int8_t)((i * 37 + (i >> 7)) % 23 - 11);
    for (int i = 0; i < P2_CQ * 128; i++)
        p2_b[i] = (int8_t)((i * 53 + 5) % 19 - 9);
    p2_res[P2_R_CYC + 0] = run<0>();
    p2_res[P2_R_BAD + 0] = check();
    for (int i = 0; i < 64; i++) // tile 0 as computed, for the host's own reference
        p2_res[64 + i] = ((const int32_t *)p2_out)[i];
    for (int i = 0; i < P2_NPAIR * 256; i++)
        p2_out[i] = 0;
    p2_res[P2_R_CYC + 1] = run<1>();
    p2_res[P2_R_BAD + 1] = check();
    // MODES 4-7 measured in earlier runs (logs p2b..p2e); not instantiated: program memory is 16 KB
    for (int i = 0; i < P2_NPAIR * 256; i++)
        p2_out[i] = 0;
    p2_res[32] = run<8>();
    p2_res[33] = check();
    p2_res[P2_R_CYC + 2] = run<2>();
    p2_res[P2_R_CYC + 3] = run<3>();
    p2_res[P2_R_MAGIC] = P2_MAGIC;
    for (;;) {
    }
    return 0;
}
