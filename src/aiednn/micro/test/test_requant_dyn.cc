// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// test_requant_dyn.cc -- x86 test of src/aiednn/micro/requant_dyn.h: the
// requantize with run-time shifts must return, lane for lane, what the
// template form of requant.h returns (that form is tested against a scalar
// reference by test_requant.cc). Inputs: random accumulators over the full
// int32 range and over the narrow range a layer produces, random and extreme
// multipliers, for every (S, S1) pair the generators emit. The shifts reach
// the function through volatile variables, so the compiler cannot fold them.
//
// Build and run: test_requant_dyn.sh (prints counts and PASS / FAIL; exit 1 on FAIL).
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>

#include "aie_api_x86emu.h"
#include "requant.h"
#include "requant_dyn.h"

namespace {

struct Stats {
    long lanes64 = 0, lanes32 = 0, mismatches = 0;
};

void fill(std::mt19937 &g, int round, int32_t *a, int16_t *m, int n) {
    std::uniform_int_distribution<int32_t> wide(INT32_MIN, INT32_MAX), narrow(-(1 << 22), 1 << 22);
    std::uniform_int_distribution<int> mul(-32768, 32767);
    for (int i = 0; i < n; i++) {
        a[i] = (round & 1) ? narrow(g) : wide(g);
        m[i] = (int16_t)((round % 7 == 3) ? ((i & 1) ? 32767 : -32768) : mul(g));
    }
}

template <int S, int S1> void run_pair(std::mt19937 &g, Stats &st) {
    volatile int vs1 = S1, vs2 = S - S1;
    alignas(64) int32_t a[64];
    alignas(64) int16_t m[64];
    alignas(64) int8_t want[64], got[64];
    for (int round = 0; round < 400; round++) {
        fill(g, round, a, m, 64);
        aie::accum<acc32, 64> A;
        A.from_vector(aie::load_v<64>(a), 0);
        const aie::vector<int16_t, 64> M = aie::load_v<64>(m);
        aie::store_v(want, aiednn::micro::requant_s8_64<S, S1>(A, M));
        aie::store_v(got, aiednn::micro::requant_s8_dyn<64>(A, M, vs1, vs2));
        st.lanes64 += 64;
        for (int i = 0; i < 64; i++)
            if (got[i] != want[i] && st.mismatches++ < 20)
                std::printf("MISMATCH 64 S=%d S1=%d acc=%d mv=%d got=%d want=%d\n", S, S1, a[i], m[i], got[i], want[i]);
        aie::accum<acc32, 32> A32;
        A32.from_vector(aie::load_v<32>(a), 0);
        const aie::vector<int16_t, 32> M32 = aie::load_v<32>(m);
        aie::store_v(want, aiednn::micro::requant_s8_32<S, S1>(A32, M32));
        aie::store_v(got, aiednn::micro::requant_s8_dyn<32>(A32, M32, vs1, vs2));
        st.lanes32 += 32;
        for (int i = 0; i < 32; i++)
            if (got[i] != want[i] && st.mismatches++ < 20)
                std::printf("MISMATCH 32 S=%d S1=%d acc=%d mv=%d got=%d want=%d\n", S, S1, a[i], m[i], got[i], want[i]);
    }
}

} // namespace

int main() {
    std::mt19937 g(20261208u);
    Stats st;
    int npairs = 0;
#define RUN_PAIR(S, S1)         \
    do {                        \
        run_pair<S, S1>(g, st); \
        npairs++;               \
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
    RUN_PAIR(24, 7);
    RUN_PAIR(24, 8);
#undef RUN_PAIR
    std::printf("requant_dyn test: %d (S,S1) pairs, %ld lanes of 64, %ld lanes of 32, mismatches %ld\n", npairs,
                st.lanes64, st.lanes32, st.mismatches);
    const bool ok = st.mismatches == 0 && st.lanes64 > 0 && st.lanes32 > 0;
    std::printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
