/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * C0 -- cascade probe: the 4 cores of a mesh row form a west -> east chain.
 * Core c adds its own mmul<8,8,8> result to the accumulator it receives from
 * c - 1 and passes it on; core 3 stores the sum. NT tiles flow through; core 3
 * also records the cycles the whole stream took.
 ******************************************************************************/
#include <stdint.h>
#include <adf.h>
#include <aie_api/aie.hpp>
#include "engine_fabric.h"

#define NT 256
alignas(64) int32_t p0_res[512]; /* [0] magic [1] cycles [64..] last tile */
alignas(64) int8_t p0_a[9472];
alignas(64) int8_t p0_b[18432];
alignas(64) int16_t p0_lut_ab[512];
alignas(64) int16_t p0_lut_cd[512];
alignas(64) int32_t p0_sink[256];

typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM;

static inline void put_acc(const aie::accum<acc32, 64> &a) {
    for (int i = 0; i < 4; i++)
        put_mcd(a.template extract<16>(i));
}
static inline aie::accum<acc32, 64> get_acc() {
    aie::accum<acc32, 64> a;
    for (int i = 0; i < 4; i++)
        a.insert(i, aie::accum<acc32, 16>(get_scd_v16acc32()));
    return a;
}

// kernel_decl c0
int main() {
    const unsigned cid = get_coreid();
    const int c = (int)(cid >> 16) - EF_PART_START_COL - EF_FIRST_COL;
    for (int i = 0; i < 64; i++) {
        p0_a[i] = (int8_t)(i * 3 + c);
        p0_b[i] = (int8_t)(i * 5 - c);
    }
    p0_res[0] = 0;
    const unsigned long long t0 = aie::tile::current().cycles();
    aie::accum<acc32, 64> last;
    for (int t = 0; t < NT; t++) {
        MM m;
        m.mul(aie::load_v<64>(p0_a), aie::load_v<64>(p0_b));
        aie::accum<acc32, 64> a = m.to_accum();
        if (c > 0)
            a = aie::add(a, get_acc());
        if (c < 3)
            put_acc(a);
        else
            last = a;
    }
    const unsigned long long t1 = aie::tile::current().cycles();
    if (c == 3) {
        aie::store_v(p0_res + 64, last.template to_vector<int32_t>(0));
        p0_res[1] = (int32_t)(t1 - t0);
    }
    p0_res[0] = 0x43304F4B;
    for (;;) {
    }
    return 0;
}
