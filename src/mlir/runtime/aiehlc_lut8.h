/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * int8 -> int8 table lookup for kernel-only kernels (an activation such as
 * SiLU after a requantize): d[i] = table[d[i] + 128], in place.
 *
 * On the core it is the AIE API's aie::parallel_lookup, arranged the way that
 * measured fastest in the YOLO engine (src/aietensorop/yoloengine/eng/kernel.cc
 * post_block): four independent lookups per iteration, every load before any
 * store, ~0.47-0.52 cycle per byte in steady state. The API's int8 lookup is
 * emulated on AIE2PS (unpack, shift, 4 x 16 lookups, shuffles), so that is the
 * floor; this header only saves a kernel author its three traps:
 *   1. the lookup object must be built in the function that uses it (built in
 *      one function and fetched in another, non-inlined one, the table bias is
 *      applied twice and it reads garbage) -- aiehlc_lut8_apply does both;
 *   2. the table layout: 16-entry groups stored twice in each of two arrays;
 *   3. the two arrays are read in the same cycle: in one 16 KB memory bank the
 *      lookup costs ~0.77 instead of ~0.52 cycle per byte. aiehlc_lut8 holds
 *      both (simple); aiehlc_lut8_apply_at takes the arrays separately so a
 *      kernel can put them in different banks.
 *   4. the piece count: the fast loop takes FOUR 32-byte pieces per iteration. A count that is not a multiple of 4
 *      used to run up to 96 B past the data, in place (the next port buffer or a static: wrong output from the second
 *      image of a launch group on, or only in some links). aiehlc_lut8_apply / aiehlc_lut8_apply_at are now right
 *      for ANY count: a constant count that is a multiple of 4 compiles to exactly the code it always did; any
 *      other count runs its whole steps of four in the fast loop and its last 1-3 pieces one at a time.
 * On x86 (the kernel analysis traces the kernel there; aie_api_x86emu.h has no
 * parallel_lookup) it is the plain table, so the trace computes the same bytes.
 ******************************************************************************/
#ifndef AIEHLC_LUT8_H
#define AIEHLC_LUT8_H

#include <stdint.h>

#if defined(__chess__)
struct aiehlc_lut8 {
    alignas(64) int16_t ab[512];
    alignas(64) int16_t cd[512];
};
// table[256]: table[k + 128] is the value for key k (-128 .. 127); 64-byte aligned.
static inline void aiehlc_lut8_set_at(int16_t *ab, int16_t *cd, const int8_t *table) {
    for (int j = 0; j < 16; j++) {
        const aie::vector<int16_t, 16> v = aie::unpack(aie::load_v<16>(table + 16 * j));
        aie::store_v(ab + 32 * j, v);
        aie::store_v(ab + 32 * j + 16, v);
        aie::store_v(cd + 32 * j, v);
        aie::store_v(cd + 32 * j + 16, v);
    }
}
// d: n32 pieces of 32 bytes, 32-byte aligned; looked up in place. THIS function needs n32 to be a multiple of 4 (> 0);
// call it through the macro of the same name below, which sends any other count to aiehlc_lut8_apply_any_at.
__attribute__((noinline)) static void aiehlc_lut8_apply_at(const int16_t *ab, const int16_t *cd, int8_t *__restrict d,
                                                           int n32) {
    typedef aie::lut<4, int8_t, int8_t> Lut;
    typedef aie::parallel_lookup<int8_t, Lut, aie::lut_oor_policy::truncate> Lookup;
    const Lut lut(256, (const int8_t *)ab, (const int8_t *)cd);
    Lookup lk(lut, 0, 128);
    for (int i = 0; i < n32; i += 4)
        chess_prepare_for_pipelining chess_loop_range(1, ) {
            const aie::vector<int8_t, 32> v0 = lk.fetch(aie::load_v<32>(d + i * 32));
            const aie::vector<int8_t, 32> v1 = lk.fetch(aie::load_v<32>(d + i * 32 + 32));
            const aie::vector<int8_t, 32> v2 = lk.fetch(aie::load_v<32>(d + i * 32 + 64));
            const aie::vector<int8_t, 32> v3 = lk.fetch(aie::load_v<32>(d + i * 32 + 96));
            aie::store_v(d + i * 32, v0);
            aie::store_v(d + i * 32 + 32, v1);
            aie::store_v(d + i * 32 + 64, v2);
            aie::store_v(d + i * 32 + 96, v3);
        }
}
// the last 1-3 pieces of a count that is not a multiple of 4: one lookup per iteration, nothing past the data
__attribute__((noinline)) static void aiehlc_lut8_apply_tail_at(const int16_t *ab, const int16_t *cd,
                                                                int8_t *__restrict d, int n32) {
    typedef aie::lut<4, int8_t, int8_t> Lut;
    typedef aie::parallel_lookup<int8_t, Lut, aie::lut_oor_policy::truncate> Lookup;
    const Lut lut(256, (const int8_t *)ab, (const int8_t *)cd);
    Lookup lk(lut, 0, 128);
    for (int i = 0; i < n32; i++)
        chess_loop_range(1, 3) {
            const aie::vector<int8_t, 32> v = lk.fetch(aie::load_v<32>(d + i * 32));
            aie::store_v(d + i * 32, v);
        }
}
// any count (>= 0): whole steps of four in the fast loop, then the tail
static inline void aiehlc_lut8_apply_any_at(const int16_t *ab, const int16_t *cd, int8_t *d, int n32) {
    const int n4 = n32 & ~3;
    if (n4 > 0)
        aiehlc_lut8_apply_at(ab, cd, d, n4);
    if (n32 > n4)
        aiehlc_lut8_apply_tail_at(ab, cd, d + n4 * 32, n32 - n4);
}
static inline void aiehlc_lut8_set(aiehlc_lut8 &l, const int8_t *table) { aiehlc_lut8_set_at(l.ab, l.cd, table); }
static inline void aiehlc_lut8_apply(const aiehlc_lut8 &l, int8_t *d, int n32) {
    aiehlc_lut8_apply_at(l.ab, l.cd, d, n32);
}
static inline void aiehlc_lut8_apply_any(const aiehlc_lut8 &l, int8_t *d, int n32) {
    aiehlc_lut8_apply_any_at(l.ab, l.cd, d, n32);
}
// The guard. A count known at compile time to be a positive multiple of 4 takes the four-piece loop directly (the
// condition folds in the front end: the other arm is not compiled, the kernel is the one it was before the guard);
// every other count -- constant or not -- takes the any-count form. The count is evaluated more than once: no side
// effects in it.
#define AIEHLC_LUT8_STEP4(n32) (__builtin_constant_p(n32) && (n32) > 0 && ((n32) & 3) == 0)
#define aiehlc_lut8_apply_at(ab, cd, d, n32)                                                                           \
    (AIEHLC_LUT8_STEP4(n32) ? (aiehlc_lut8_apply_at)(ab, cd, d, n32) : aiehlc_lut8_apply_any_at(ab, cd, d, n32))
#define aiehlc_lut8_apply(l, d, n32)                                                                                   \
    (AIEHLC_LUT8_STEP4(n32) ? (aiehlc_lut8_apply)(l, d, n32) : aiehlc_lut8_apply_any(l, d, n32))
#else // x86: the kernel analysis trace and emulation
struct aiehlc_lut8 {
    int8_t t[256];
};
static inline void aiehlc_lut8_set(aiehlc_lut8 &l, const int8_t *table) {
    for (int i = 0; i < 256; i++)
        l.t[i] = table[i];
}
static inline void aiehlc_lut8_apply(const aiehlc_lut8 &l, int8_t *d, int n32) {
    for (int i = 0; i < n32 * 32; i++)
        d[i] = l.t[(int)d[i] + 128];
}
#endif

#endif // AIEHLC_LUT8_H
