/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * P1 -- SiLU-LUT throughput probe (fused-engine M3): the engine's int8 -> int8
 * aie::parallel_lookup over 16 KB in place, with 1 / 2 / 4 / 8 independent
 * 32-lane fetches per pipelined trip (the engine uses 4: 0.46 cycles/byte).
 * Every result is checked on the core against a scalar reference.
 ******************************************************************************/
#include <stdint.h>
#include <adf.h>
#include <aie_api/aie.hpp>
#include "p1_desc.h"
#include "p1_qsilu.h"

alignas(64) int32_t p1_res[64];
alignas(64) int16_t p1_lut_ab[512];
alignas(64) int16_t p1_lut_cd[512];
alignas(64) int8_t p1_buf[P1_BYTES];
alignas(64) int32_t p1_acc[P1_NACC];

typedef aie::lut<4, int8_t, int8_t> Lut;
typedef aie::parallel_lookup<int8_t, Lut, aie::lut_oor_policy::truncate> Lookup;

static inline int8_t lut_val(int k) { return (int8_t)((k * 29 + 7) ^ (k >> 3)); }
static inline int8_t key(int i) { return (int8_t)(i * 37 + (i >> 5)); }

static void fill() {
    for (int i = 0; i < P1_BYTES; i++)
        p1_buf[i] = key(i);
}
static int check() {
    int bad = 0;
    for (int i = 0; i < P1_BYTES; i++)
        bad += p1_buf[i] != lut_val(key(i));
    return bad;
}

// U independent fetches per trip, every load before any store (as the engine's post_block)
template <int U> __attribute__((noinline)) static void run(int8_t *__restrict d, int n32) {
    const Lut lut(256, (const int8_t *)p1_lut_ab, (const int8_t *)p1_lut_cd);
    Lookup lk(lut, 0, 128);
    for (int i = 0; i < n32; i += U)
        chess_prepare_for_pipelining chess_loop_range(1, ) {
            aie::vector<int8_t, 32> v[U];
            for (int u = 0; u < U; u++)
                chess_unroll_loop() v[u] = lk.fetch(aie::load_v<32>(d + (i + u) * 32));
            for (int u = 0; u < U; u++)
                chess_unroll_loop() aie::store_v(d + (i + u) * 32, v[u]);
        }
}

// qsilu on the core (yolo_quant.qsilu3_core, step for step), 32 lanes, every lane int16
static inline aie::vector<int8_t, 32> qsilu32(aie::vector<int8_t, 32> p8) {
    const aie::vector<int16_t, 32> t = aie::sub(aie::unpack(p8), (int16_t)Q_ZP);
    const aie::vector<int16_t, 32> tc = aie::min(aie::max(t, (int16_t)-Q_C4), (int16_t)Q_C4);
    const aie::vector<int16_t, 32> q = aie::mul(tc, aie::abs(tc)).template to_vector<int16_t>(2);
    aie::accum<acc32, 32> na;
    na.from_vector(aie::broadcast<int32_t, 32>(Q_BASE), 0);
    na = aie::mac(na, tc, (int16_t)Q_A);
    na = aie::mac(na, q, (int16_t)-Q_B);
    const aie::vector<int16_t, 32> n = aie::min(aie::max(na.template to_vector<int16_t>(Q_SH), (int16_t)0), (int16_t)Q_K);
    aie::accum<acc32, 32> va;
    va.from_vector(aie::broadcast<int32_t, 32>((int32_t)Q_ZV << Q_S3), 0);
    va = aie::mac(va, t, n);
    return va.template to_vector<int8_t>(Q_S3);
}

template <int U> __attribute__((noinline)) static void run_q(int8_t *__restrict d, int n32) {
    for (int i = 0; i < n32; i += U)
        chess_prepare_for_pipelining chess_loop_range(1, ) {
            aie::vector<int8_t, 32> v[U];
            for (int u = 0; u < U; u++)
                chess_unroll_loop() v[u] = qsilu32(aie::load_v<32>(d + (i + u) * 32));
            for (int u = 0; u < U; u++)
                chess_unroll_loop() aie::store_v(d + (i + u) * 32, v[u]);
        }
}

static inline unsigned long long now() { return aie::tile::current().cycles(); }

// ---- epilogue from int32 accumulators (as conv_row's req64), 4096 outputs ----
static inline int16_t m_lane(int i) { return (int16_t)(16000 + 997 * (i & 7)); } // per output channel
static inline int64_t rsr64(int64_t t, int sh) { return (t + ((int64_t)1 << (sh - 1))) >> sh; }
static inline int sat(int64_t v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : (int)v; }
static int ref_q(int64_t t) { // yolo_quant.qsilu3_core on t (scalar)
    const int64_t tc = t < -Q_C4 ? -Q_C4 : t > Q_C4 ? Q_C4 : t;
    const int64_t q = rsr64(tc * (tc < 0 ? -tc : tc), 2);
    const int64_t n = sat(sat(rsr64((int64_t)Q_BASE + (int64_t)Q_A * tc - (int64_t)Q_B * q, Q_SH), -32768, 32767), 0, Q_K);
    return sat(rsr64(t * n + ((int64_t)Q_ZV << Q_S3), Q_S3), -128, 127);
}
static void fill_acc() {
    for (int i = 0; i < P1_NACC; i++)
        p1_acc[i] = (int32_t)(((uint32_t)i * 2654435761u) >> 11) - (1 << 20);
}
// (a) requantize alone: p = sat8(rsr(acc M, S)) -> int8 (as req64)
__attribute__((noinline)) static void run_req(const int32_t *__restrict a, int8_t *__restrict d, int n32) {
    aie::vector<int16_t, 32> m;
    for (int i = 0; i < 32; i++)
        m[i] = m_lane(i);
    for (int i = 0; i < n32; i += 2)
        chess_prepare_for_pipelining chess_loop_range(1, ) {
            const aie::vector<int8_t, 32> v0 = aie::mul(aie::load_v<32>(a + i * 32), m).template to_vector<int8_t>(P1_REQ_S);
            const aie::vector<int8_t, 32> v1 =
                aie::mul(aie::load_v<32>(a + i * 32 + 32), m).template to_vector<int8_t>(P1_REQ_S);
            aie::store_v(d + i * 32, v0);
            aie::store_v(d + i * 32 + 32, v1);
        }
}
// (b) requantize + qsilu3 fused: t = rsr(acc M, S) - zp straight to int16 (no int8 round trip)
static inline aie::vector<int8_t, 32> fused32(const int32_t *a, const aie::vector<int16_t, 32> &m) {
    const aie::vector<int16_t, 32> t = aie::sub(aie::mul(aie::load_v<32>(a), m).template to_vector<int16_t>(P1_REQ_S),
                                                (int16_t)Q_ZP);
    const aie::vector<int16_t, 32> tc = aie::min(aie::max(t, (int16_t)-Q_C4), (int16_t)Q_C4);
    const aie::vector<int16_t, 32> q = aie::mul(tc, aie::abs(tc)).template to_vector<int16_t>(2);
    aie::accum<acc32, 32> na;
    na.from_vector(aie::broadcast<int32_t, 32>(Q_BASE), 0);
    na = aie::mac(na, tc, (int16_t)Q_A);
    na = aie::mac(na, q, (int16_t)-Q_B);
    const aie::vector<int16_t, 32> n = aie::min(aie::max(na.template to_vector<int16_t>(Q_SH), (int16_t)0), (int16_t)Q_K);
    aie::accum<acc32, 32> va;
    va.from_vector(aie::broadcast<int32_t, 32>((int32_t)Q_ZV << Q_S3), 0);
    va = aie::mac(va, t, n);
    return va.template to_vector<int8_t>(Q_S3);
}
__attribute__((noinline)) static void run_fused(const int32_t *__restrict a, int8_t *__restrict d, int n32) {
    aie::vector<int16_t, 32> m;
    for (int i = 0; i < 32; i++)
        m[i] = m_lane(i);
    for (int i = 0; i < n32; i += 2)
        chess_prepare_for_pipelining chess_loop_range(1, ) {
            const aie::vector<int8_t, 32> v0 = fused32(a + i * 32, m), v1 = fused32(a + i * 32 + 32, m);
            aie::store_v(d + i * 32, v0);
            aie::store_v(d + i * 32 + 32, v1);
        }
}
// ---- can the LUT epilogue issue alongside the conv MACs? (VLIW co-issue) ----
typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM;
#define P1_CO_N 256
alignas(64) int32_t p1_sink[256];
template <int MAC, int LUT> __attribute__((noinline)) static int run_co(const int8_t *__restrict w, int8_t *__restrict d) {
    const Lut lut(256, (const int8_t *)p1_lut_ab, (const int8_t *)p1_lut_cd);
    Lookup lk(lut, 0, 128);
    MM c00, c01, c10, c11;
    c00 = MM(aie::zeros<acc32, 64>());
    c01 = c00;
    c10 = c00;
    c11 = c00;
    const unsigned long long c0 = aie::tile::current().cycles();
    for (int i = 0; i < P1_CO_N; i++)
        chess_prepare_for_pipelining chess_loop_range(4, ) {
            if (MAC) { // one k1_pair step: 4 x mmul 8x8x8 on 2 A and 2 B tiles
                const int8_t *a = w + (i & 15) * 256;
                const aie::vector<int8_t, 64> a0 = aie::load_v<64>(a), a1 = aie::load_v<64>(a + 64),
                                              b0 = aie::load_v<64>(a + 128), b1 = aie::load_v<64>(a + 192);
                c00.mac(a0, b0);
                c01.mac(a0, b1);
                c10.mac(a1, b0);
                c11.mac(a1, b1);
            }
            if (LUT) { // one 32-byte LUT fetch of an epilogue (another tile's output)
                aie::vector<int8_t, 32> v = lk.fetch(aie::load_v<32>(d + (i & 255) * 32));
                aie::store_v(d + (i & 255) * 32, v);
            }
        }
    const unsigned long long c1 = aie::tile::current().cycles();
    aie::store_v(p1_sink, c00.to_accum().template to_vector<int32_t>(0));
    aie::store_v(p1_sink + 64, c11.to_accum().template to_vector<int32_t>(0));
    return (int)(c1 - c0);
}

static void measure_epi(int slot, int fused) {
    fill_acc();
    const unsigned long long c0 = now();
    if (fused)
        run_fused(p1_acc, p1_buf, P1_NACC / 32);
    else
        run_req(p1_acc, p1_buf, P1_NACC / 32);
    const unsigned long long c1 = now();
    int bad = 0;
    for (int i = 0; i < P1_NACC; i++) {
        const int64_t r = rsr64((int64_t)p1_acc[i] * m_lane(i), P1_REQ_S);
        const int want = fused ? ref_q(sat(r, -32768, 32767) - Q_ZP) : sat(r, -128, 127);
        bad += p1_buf[i] != want;
    }
    p1_res[P1_R_CYC + slot] = (int32_t)((c1 - c0) * (P1_BYTES / P1_NACC)); // scaled to P1_BYTES outputs
    p1_res[P1_R_BAD + slot] = bad;
}

static void measure_q(int slot) {
    for (int i = 0; i < 256; i++) // exactness: every key once
        p1_buf[i] = (int8_t)(i - 128);
    run_q<1>(p1_buf, 8);
    int bad = 0;
    for (int i = 0; i < 256; i++)
        bad += p1_buf[i] != q_expect[i];
    fill();
    const unsigned long long c0 = now();
    run_q<4>(p1_buf, P1_BYTES / 32);
    const unsigned long long c1 = now();
    p1_res[P1_R_CYC + slot] = (int32_t)(c1 - c0);
    p1_res[P1_R_BAD + slot] = bad;
}

template <int U> static void measure(int slot) {
    fill();
    const unsigned long long c0 = now();
    run<U>(p1_buf, P1_BYTES / 32);
    const unsigned long long c1 = now();
    p1_res[P1_R_CYC + slot] = (int32_t)(c1 - c0);
    p1_res[P1_R_BAD + slot] = check();
}

// kernel_decl p1
int main() {
    p1_res[P1_R_MAGIC] = 0;
    for (int j = 0; j < 16; j++) // AIE2PS: 16-entry groups stored twice (as the engine)
        for (int r = 0; r < 2; r++)
            for (int i = 0; i < 16; i++) {
                p1_lut_ab[(j * 2 + r) * 16 + i] = (int16_t)lut_val(16 * j + i - 128);
                p1_lut_cd[(j * 2 + r) * 16 + i] = (int16_t)lut_val(16 * j + i - 128);
            }
    measure<1>(0);
    measure<2>(1);
    measure<4>(2);
    measure<8>(3);
    aie::set_rounding(aie::rounding_mode::positive_inf); // the engine's modes (rsr = round half up, saturate)
    aie::set_saturation(aie::saturation_mode::saturate);
    measure_q(4);
    measure_epi(5, 0);
    measure_epi(6, 1);
    fill();
    p1_res[40] = run_co<1, 0>((const int8_t *)p1_acc, p1_buf);
    p1_res[41] = run_co<0, 1>((const int8_t *)p1_acc, p1_buf);
    p1_res[42] = run_co<1, 1>((const int8_t *)p1_acc, p1_buf);
    p1_res[P1_R_MAGIC] = P1_MAGIC;
    for (;;) {
    }
    return 0;
}
