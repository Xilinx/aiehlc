// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// test_requant.cc -- bit-exact x86 test of src/aiednn/micro/requant.h against a
// plain scalar reference of the same arithmetic (int64 math, explicit rounding
// rule, then saturation). Runs on the x86 AIE API emulation; no AIE toolchain.
//
// Reference rule (per lane, acc int32, mv int16, S/S1 the site's shifts):
//   t1 = clamp16( floor((acc + 2^(S1-1)) / 2^S1) )      round half toward +inf
//   p  = t1 * mv                                        exact (fits int32)
//   q  = clamp8( floor((p + 2^(d-1)) / 2^d) ), d = S - S1
// floor() is written as an explicit floor division, not as an arithmetic shift.
//
// Build and run: test_requant.sh (prints counts and PASS / FAIL; exit 1 on FAIL).
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

#include "aie_api_x86emu.h"
#include "requant.h"

using aiednn::micro::requant_s8_32;
using aiednn::micro::requant_s8_64;

namespace {

// floor(x / 2^s) for any sign, s in 1..31, written as an explicit division.
int64_t floor_div_pow2(int64_t x, int s) {
    const int64_t d = int64_t(1) << s;
    int64_t q = x / d;
    if ((x % d != 0) && (x < 0))
        --q;
    return q;
}

int64_t clamp_i64(int64_t v, int64_t lo, int64_t hi) { return v < lo ? lo : (v > hi ? hi : v); }

struct Ref {
    int8_t q;
    bool s1_tie;   // the S1 stage is an exact half (rounding decided by the tie rule)
    bool p_tie;    // the product stage is an exact half
    bool t1_sat;   // int16 saturation happened
    bool q_sat;    // int8 saturation happened
};

Ref ref_requant(int32_t acc, int16_t mv, int S, int S1) {
    const int d = S - S1;
    const int64_t a = acc;
    const int64_t r1 = a + (int64_t(1) << (S1 - 1));
    const int64_t t1_raw = floor_div_pow2(r1, S1);
    const int64_t t1 = clamp_i64(t1_raw, -32768, 32767);
    const int64_t p = t1 * (int64_t)mv;
    const int64_t r2 = p + (int64_t(1) << (d - 1));
    const int64_t q_raw = floor_div_pow2(r2, d);
    const int64_t q = clamp_i64(q_raw, -128, 127);
    Ref out;
    out.q = (int8_t)q;
    out.s1_tie = (((a % (int64_t(1) << S1)) + (int64_t(1) << S1)) % (int64_t(1) << S1)) == (int64_t(1) << (S1 - 1));
    const int64_t pm = ((p % (int64_t(1) << d)) + (int64_t(1) << d)) % (int64_t(1) << d);
    out.p_tie = pm == (int64_t(1) << (d - 1));
    out.t1_sat = t1 != t1_raw;
    out.q_sat = q != q_raw;
    return out;
}

struct Stats {
    long lanes64 = 0, lanes32 = 0, mismatches = 0;
    long s1_ties = 0, p_ties = 0, t1_sats = 0, q_sats = 0, q_zero = 0;
};

// Feeds a set of (acc, mv) lanes through the 64-lane and the 32-lane entry points
// and compares every lane with the reference.
template <int S, int S1>
void check_lanes(const std::vector<int32_t> &acc, const std::vector<int16_t> &mv, Stats &st, const char *what) {
    static_assert(S1 >= 1 && S - S1 >= 1, "shift domain");
    const size_t n = acc.size() / 64 * 64;
    alignas(64) int32_t a[64];
    alignas(64) int16_t m[64];
    alignas(64) int8_t o[64];
    for (size_t base = 0; base + 64 <= n; base += 64) {
        for (int i = 0; i < 64; i++) {
            a[i] = acc[base + i];
            m[i] = mv[base + i];
        }
        const aie::accum<acc32, 64> A = [&] {
            aie::accum<acc32, 64> r;
            r.from_vector(aie::load_v<64>(a), 0);
            return r;
        }();
        const aie::vector<int16_t, 64> M = aie::load_v<64>(m);
        aie::store_v(o, requant_s8_64<S, S1>(A, M));
        for (int i = 0; i < 64; i++) {
            const Ref r = ref_requant(a[i], m[i], S, S1);
            st.lanes64++;
            st.s1_ties += r.s1_tie;
            st.p_ties += r.p_tie;
            st.t1_sats += r.t1_sat;
            st.q_sats += r.q_sat;
            st.q_zero += (r.q == 0);
            if (o[i] != r.q) {
                if (st.mismatches < 20)
                    std::printf("MISMATCH 64 S=%d S1=%d %s acc=%d mv=%d got=%d want=%d\n", S, S1, what, a[i], m[i],
                                o[i], r.q);
                st.mismatches++;
            }
        }
    }
    for (size_t base = 0; base + 32 <= acc.size(); base += 32) {
        alignas(64) int32_t a32[32];
        alignas(64) int16_t m32[32];
        alignas(64) int8_t o32[32];
        for (int i = 0; i < 32; i++) {
            a32[i] = acc[base + i];
            m32[i] = mv[base + i];
        }
        aie::accum<acc32, 32> A;
        A.from_vector(aie::load_v<32>(a32), 0);
        aie::store_v(o32, requant_s8_32<S, S1>(A, aie::load_v<32>(m32)));
        for (int i = 0; i < 32; i++) {
            const Ref r = ref_requant(a32[i], m32[i], S, S1);
            st.lanes32++;
            if (o32[i] != r.q) {
                if (st.mismatches < 20)
                    std::printf("MISMATCH 32 S=%d S1=%d %s acc=%d mv=%d got=%d want=%d\n", S, S1, what, a32[i],
                                m32[i], o32[i], r.q);
                st.mismatches++;
            }
        }
    }
}

// Random lanes: accumulators of a random magnitude class (so the int16 and int8
// saturation and the mid-range both occur), multipliers over the whole int16 range.
void gen_random(std::mt19937 &g, size_t n, std::vector<int32_t> &acc, std::vector<int16_t> &mv) {
    std::uniform_int_distribution<int> bits(0, 31), sgn(0, 1);
    std::uniform_int_distribution<int32_t> any32(INT32_MIN, INT32_MAX);
    std::uniform_int_distribution<int> m16(-32768, 32767);
    std::uniform_int_distribution<int> mbits(0, 15);
    acc.resize(n);
    mv.resize(n);
    for (size_t i = 0; i < n; i++) {
        if (g() % 4 == 0) {
            acc[i] = any32(g);
        } else {
            const int b = bits(g);
            const int64_t mag = (int64_t)(g() % (uint64_t(1) << b));
            acc[i] = (int32_t)(sgn(g) ? -mag : mag);
        }
        if (g() % 2) {
            mv[i] = (int16_t)m16(g);
        } else {
            const int mb = mbits(g);
            const int64_t mag = (int64_t)(g() % (uint64_t(1) << mb));
            mv[i] = (int16_t)(sgn(g) ? -mag : mag);
        }
    }
}

// Edge accumulators: the int32 extremes, the int16 and int8 saturation thresholds
// for shift S1 and the rounding ties at S1, each +-1.
void gen_edges(int S1, std::vector<int32_t> &acc, std::vector<int16_t> &mv) {
    const int64_t half = int64_t(1) << (S1 - 1);
    std::vector<int64_t> base = {0, 1, -1, INT32_MAX, INT32_MIN, INT32_MAX - 1, INT32_MIN + 1};
    for (int64_t k : {32767LL, 32768LL, -32768LL, -32769LL, 32766LL, -32767LL, 127LL, -128LL, 0LL}) {
        for (int64_t t : {k - 1, k, k + 1})
            base.push_back(t * (int64_t(1) << S1));
        base.push_back(k * (int64_t(1) << S1) + half);
        base.push_back(k * (int64_t(1) << S1) - half);
    }
    for (int64_t k = -4; k <= 4; k++) {
        base.push_back(k * (int64_t(1) << S1) + half - 1);
        base.push_back(k * (int64_t(1) << S1) + half);
    }
    const int16_t mvs[] = {-32768, -32767, -1, 0, 1, 2, 127, 32767};
    for (int64_t b : base) {
        if (b < INT32_MIN || b > INT32_MAX)
            continue;
        for (int16_t m : mvs) {
            acc.push_back((int32_t)b);
            mv.push_back(m);
        }
    }
}

// Lanes whose S1 stage is an exact half (acc = t1 * 2^S1 + 2^(S1-1)), t1 random int16.
void gen_s1_ties(std::mt19937 &g, int S1, size_t n, std::vector<int32_t> &acc, std::vector<int16_t> &mv) {
    std::uniform_int_distribution<int> t(-32768, 32767), m16(-32768, 32767);
    for (size_t i = 0; i < n; i++) {
        // t1 * 2^S1 + half and t1 * 2^S1 - half are both exact ties (round toward +inf)
        const int64_t t1 = t(g);
        const int64_t half = int64_t(1) << (S1 - 1);
        const int64_t a = t1 * (int64_t(1) << S1) + ((g() & 1) ? half : -half);
        if (a < INT32_MIN || a > INT32_MAX)
            continue;
        acc.push_back((int32_t)a);
        mv.push_back((int16_t)m16(g));
    }
}

// Lanes whose product stage is an exact half: acc = t1 * 2^S1 (so t1 is exact),
// mv chosen so that t1 * mv = k * 2^d + 2^(d-1). Found by search over int16 mv.
void gen_product_ties(std::mt19937 &g, int S, int S1, size_t n, std::vector<int32_t> &acc,
                      std::vector<int16_t> &mv) {
    const int d = S - S1;
    const int64_t mod = int64_t(1) << d, half = int64_t(1) << (d - 1);
    std::uniform_int_distribution<int> t(-32768, 32767);
    size_t made = 0;
    for (int tries = 0; made < n && tries < 4000; tries++) {
        const int64_t t1 = t(g);
        if (t1 == 0)
            continue;
        for (int64_t m = -32768; m <= 32767 && made < n; m++) {
            const int64_t p = t1 * m;
            if (((p % mod) + mod) % mod == half) {
                acc.push_back((int32_t)(t1 * (int64_t(1) << S1)));
                mv.push_back((int16_t)m);
                made++;
            }
        }
    }
}

// Lanes near the int8 saturation thresholds: t1 random, mv ~ target / t1 with
// target in [-130, 130] * 2^d, so the product sits at and around +-127.5 * 2^d.
void gen_near_sat8(std::mt19937 &g, int S, int S1, size_t n, std::vector<int32_t> &acc, std::vector<int16_t> &mv) {
    const int d = S - S1;
    std::uniform_int_distribution<int> t(1, 32767), tgt(-130 * 256, 130 * 256);
    for (size_t i = 0; i < n; i++) {
        const int64_t t1 = (g() & 1) ? t(g) : -t(g);
        const int64_t target = (int64_t)tgt(g) * (int64_t(1) << d) / 256;
        int64_t m = target / t1;
        m = clamp_i64(m, -32768, 32767);
        acc.push_back((int32_t)(t1 * (int64_t(1) << S1)));
        mv.push_back((int16_t)m);
    }
}

template <int S, int S1>
void run_pair(std::mt19937 &g, Stats &st) {
    std::vector<int32_t> acc;
    std::vector<int16_t> mv;
    gen_random(g, 200000, acc, mv);
    check_lanes<S, S1>(acc, mv, st, "random");

    acc.clear();
    mv.clear();
    gen_edges(S1, acc, mv);
    check_lanes<S, S1>(acc, mv, st, "edges");

    acc.clear();
    mv.clear();
    gen_s1_ties(g, S1, 20000, acc, mv);
    check_lanes<S, S1>(acc, mv, st, "s1-ties");

    acc.clear();
    mv.clear();
    gen_product_ties(g, S, S1, 20000, acc, mv);
    check_lanes<S, S1>(acc, mv, st, "product-ties");

    acc.clear();
    mv.clear();
    gen_near_sat8(g, S, S1, 20000, acc, mv);
    check_lanes<S, S1>(acc, mv, st, "near-sat8");
}

} // namespace

int main() {
    // The caller's contract (every generated family sets these in its prologue).
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    std::mt19937 g(20261207u);
    // Every (S, S1) pair of the YOLO generators (collected from the *_params.h files
    // of the generated layers, see the T8 step 1 notes (t8a/NOTES.md, outside the repo)).
    Stats st;
    int npairs = 0;
#define RUN_PAIR(S, S1)            \
    do {                           \
        run_pair<S, S1>(g, st);    \
        npairs++;                  \
    } while (0)
    RUN_PAIR(19, 6);
    RUN_PAIR(20, 5);
    RUN_PAIR(20, 7);
    RUN_PAIR(21, 6);
    RUN_PAIR(21, 8);
    RUN_PAIR(22, 6);
    RUN_PAIR(22, 7);
    RUN_PAIR(22, 8);
    RUN_PAIR(22, 10);
    RUN_PAIR(23, 6);
    RUN_PAIR(23, 7);
    RUN_PAIR(23, 8);
    RUN_PAIR(23, 9);
    RUN_PAIR(24, 8);
#undef RUN_PAIR
    std::printf("requant test: %d (S,S1) pairs\n", npairs);
    std::printf("  64-lane entry: %ld lanes\n", st.lanes64);
    std::printf("  32-lane entry: %ld lanes\n", st.lanes32);
    std::printf("  coverage (64-lane lanes): S1-stage ties %ld, product-stage ties %ld, int16 saturations %ld, "
                "int8 saturations %ld, zero outputs %ld\n",
                st.s1_ties, st.p_ties, st.t1_sats, st.q_sats, st.q_zero);
    std::printf("  mismatches: %ld\n", st.mismatches);
    const bool ok = st.mismatches == 0 && st.lanes64 > 0 && st.lanes32 > 0;
    std::printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
