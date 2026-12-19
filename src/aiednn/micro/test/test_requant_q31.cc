// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// test_requant_q31.cc -- bit-exact x86 test of src/aiednn/micro/requant_q31.h against the scalar definition of
// TVM's requantize and fused residual add (__int128 products, explicit floor division):
//   v   = clamp(floor((acc * mult + 2^(30 + shift)) / 2^(31 + shift)) + c0, 0, 255)          stored v - 128
//   out = clamp(Q(v - szp, sl, sM, ss) + Q(res - rzr, rl, rM, rs), 0, 255)                   stored out - 128
// The record of an 8-channel block is built here by the same rule as r18_c3_gen_data.py decode_q31.
// Build and run: test_requant_q31.sh (prints counts and PASS / FAIL; exit 1 on FAIL).
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>

#include "aie_api_x86emu.h"
#include "requant_q31.h"

namespace {

__int128 floordiv(__int128 x, int s) {
    const __int128 d = (__int128)1 << s;
    __int128 q = x / d;
    if ((x % d) != 0 && x < 0) q -= 1;
    return q;
}
int clampi(long long v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : (int)v; }
int ref_requant(int32_t acc, int32_t mult, int shift, int c0) {
    return clampi((long long)floordiv((__int128)acc * mult + ((__int128)1 << (30 + shift)), 31 + shift) + c0, 0, 255) - 128;
}
long long ref_q(long long y, int l, int32_t M, int s) {
    return (long long)floordiv((__int128)(y * (1LL << l)) * M + ((__int128)1 << (s - 1)), s);
}

// decode_q31 of r18_c3_gen_data.py for one 8-channel block
void make_record(const int32_t *mult, const int32_t *shift, int c0, int8_t *rec) {
    int S[8], smin = 1 << 30, B1 = 1, B2 = 0;
    for (int n = 0; n < 8; n++) {
        S[n] = shift[n] + 31 - 16;
        smin = S[n] < smin ? S[n] : smin;
    }
    const int a = smin - 1;
    for (int n = 0; n < 8; n++) {
        const int b = S[n] - a, b1 = b < 14 ? b : 14;
        B1 = b1 > B1 ? b1 : B1;
        B2 = b - b1 > B2 ? b - b1 : B2;
    }
    int32_t *w = (int32_t *)rec;
    int16_t *h = (int16_t *)(rec + 64);
    for (int n = 0; n < 8; n++) {
        const int b = S[n] - a, b1 = b < 14 ? b : 14, b2 = b - b1;
        const int32_t ml = (int32_t)(int16_t)(uint16_t)((uint32_t)mult[n] & 0xFFFFu), mh = (mult[n] - ml) >> 16;
        w[n] = b2 >= 1 ? 0 : (int32_t)1 << (B1 - 1);
        w[8 + n] = (b2 >= 1 ? (int32_t)1 << (B2 - 1) : 0) + (int32_t)((c0 - 128) * (1 << B2));
        h[n] = (int16_t)ml;
        h[8 + n] = (int16_t)mh;
        h[16 + n] = (int16_t)(1 << (B1 - b1));
        h[24 + n] = (int16_t)(1 << (B2 - b2));
    }
    int32_t *s = (int32_t *)(rec + 128);
    s[0] = a;
    s[1] = B1;
    s[2] = B2;
    s[3] = 0;
}

} // namespace

int main() {
    aie::set_rounding(aie::rounding_mode::floor);
    aie::set_saturation(aie::saturation_mode::saturate);
    std::mt19937_64 rng(7);
    long checked = 0, bad = 0;
    for (int it = 0; it < 4000; it++) {
        int32_t mult[8], shift[8];
        const int lo = 6 + (int)(rng() % 6), span = (int)(rng() % 22); // shifts 6 .. 32, spread up to 21 in a block
        for (int n = 0; n < 8; n++) {
            mult[n] = (int32_t)((1u << 30) + (uint32_t)(rng() % (1u << 30)));
            shift[n] = lo + (span ? (int)(rng() % (span + 1)) : 0);
        }
        const int c0 = (int)(rng() % 256);
        alignas(64) int8_t rec[AIEDNN_Q31_REC];
        make_record(mult, shift, c0, rec);
        const aiednn::micro::q31_regs k = aiednn::micro::q31_load(rec);
        alignas(64) int32_t a[32];
        const int bits = 8 + (int)(rng() % 24);
        for (int i = 0; i < 32; i++) a[i] = (int32_t)((int64_t)(rng() % (1ull << bits)) - (1ll << (bits - 1)));
        if (it % 50 == 0) { a[0] = INT32_MAX; a[1] = INT32_MIN; a[2] = 0; a[3] = -1; }
        aie::accum<acc32, 32> acc;
        acc.from_vector(aie::load_v<32>(a), 0);
        alignas(64) int8_t got[32];
        aie::store_v(got, aiednn::micro::requant_q31_s8_32(acc, k));
        for (int i = 0; i < 32; i++, checked++)
            if (got[i] != ref_requant(a[i], mult[i & 7], shift[i & 7], c0) && bad++ < 8)
                printf("requant: acc %d mult %d shift %d c0 %d: got %d want %d\n", a[i], mult[i & 7], shift[i & 7], c0,
                       got[i], ref_requant(a[i], mult[i & 7], shift[i & 7], c0));
        // fused add: the scalars of gen_engine's comb (sl, rl in 0..2, ss / rs in 31..33)
        const aiednn::micro::q31_add c = {(int32_t)(rng() % 256), (int32_t)(rng() % 3), (int32_t)((1u << 30) + rng() % (1u << 30)),
                                          31 + (int32_t)(rng() % 3), (int32_t)(rng() % 256), (int32_t)(rng() % 3),
                                          (int32_t)((1u << 30) + rng() % (1u << 30)), 31 + (int32_t)(rng() % 3)};
        alignas(64) int8_t v8[32], r8[32], out[32];
        for (int i = 0; i < 32; i++) { v8[i] = (int8_t)(rng() % 256); r8[i] = (int8_t)(rng() % 256); }
        aie::store_v(out, aiednn::micro::add_q31_s8_32(aie::load_v<32>(v8), aie::load_v<32>(r8), c));
        for (int i = 0; i < 32; i++, checked++) {
            const long long t = ref_q(v8[i] + 128 - c.szp, c.sl, c.sM, c.ss) + ref_q(r8[i] + 128 - c.rzr, c.rl, c.rM, c.rs);
            if (out[i] != clampi(t, 0, 255) - 128 && bad++ < 8)
                printf("add: v %d res %d: got %d want %d\n", v8[i], r8[i], out[i], clampi(t, 0, 255) - 128);
        }
    }
    printf("requant_q31: %ld lanes checked, %ld differ: %s\n", checked, bad, bad ? "FAIL" : "PASS");
    return bad ? 1 : 0;
}
