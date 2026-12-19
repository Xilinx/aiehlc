/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The NEON intrinsics yolo_e2e_fast.h uses, as plain C for a machine without NEON (build with -DYE2E_NEON_EMU):
 * the x86 test of the vector pre- and post-processing (e2e_emu.c, e2e_x86.c) then runs the same statements as the
 * A78, lane by lane, with the semantics of the Arm intrinsics reference (wrap-around integer arithmetic, the
 * saturating / rounding forms spelled out). Only what yolo_e2e_fast.h needs; never used on the board.
 ******************************************************************************/
#ifndef YE2E_NEON_X86_H
#define YE2E_NEON_X86_H
#include <stdint.h>
#include <string.h>

typedef struct { uint8_t v[8]; } uint8x8_t;
typedef struct { uint8_t v[16]; } uint8x16_t;
typedef struct { int8_t v[16]; } int8x16_t;
typedef struct { uint16_t v[8]; } uint16x8_t;
typedef struct { int16_t v[8]; } int16x8_t;
typedef struct { uint32_t v[4]; } uint32x4_t;
typedef struct { uint64_t v[2]; } uint64x2_t;
typedef struct { uint8x16_t val[3]; } uint8x16x3_t;
typedef struct { uint8x16_t val[4]; } uint8x16x4_t;

#define YN_FN static inline __attribute__((unused))
#define YN_LOAD(name, T, E) YN_FN T name(const E *p) { T r; memcpy(r.v, p, sizeof(r.v)); return r; }
#define YN_STORE(name, T, E) YN_FN void name(E *p, T a) { memcpy(p, a.v, sizeof(a.v)); }
#define YN_DUP(name, T, E, N) YN_FN T name(E x) { T r; for (int i = 0; i < N; i++) r.v[i] = x; return r; }
#define YN_CAST(name, T, F) YN_FN T name(F a) { T r; memcpy(r.v, a.v, sizeof(r.v)); return r; }
#define YN_BIN(name, T, N, EXPR) YN_FN T name(T a, T b) { T r; for (int i = 0; i < N; i++) r.v[i] = (EXPR); return r; }
#define YN_ZIP(n1, n2, T, N)                                                                                       \
    YN_FN T n1(T a, T b) { T r; for (int i = 0; i < N / 2; i++) r.v[2 * i] = a.v[i], r.v[2 * i + 1] = b.v[i]; return r; } \
    YN_FN T n2(T a, T b) { T r; for (int i = 0; i < N / 2; i++) r.v[2 * i] = a.v[N / 2 + i], r.v[2 * i + 1] = b.v[N / 2 + i]; return r; }

YN_LOAD(vld1_u8, uint8x8_t, uint8_t)
YN_LOAD(vld1q_u8, uint8x16_t, uint8_t)
YN_LOAD(vld1q_s8, int8x16_t, int8_t)
YN_LOAD(vld1q_s16, int16x8_t, int16_t)
YN_STORE(vst1q_u8, uint8x16_t, uint8_t)
YN_STORE(vst1q_s8, int8x16_t, int8_t)
YN_STORE(vst1q_s16, int16x8_t, int16_t)
YN_DUP(vdupq_n_u8, uint8x16_t, uint8_t, 16)
YN_DUP(vdupq_n_s8, int8x16_t, int8_t, 16)
YN_DUP(vdupq_n_s16, int16x8_t, int16_t, 8)
YN_DUP(vdupq_n_u32, uint32x4_t, uint32_t, 4)
YN_DUP(vdupq_n_u64, uint64x2_t, uint64_t, 2)
YN_CAST(vreinterpretq_s16_u16, int16x8_t, uint16x8_t)
YN_CAST(vreinterpretq_u16_u8, uint16x8_t, uint8x16_t)
YN_CAST(vreinterpretq_u8_u16, uint8x16_t, uint16x8_t)
YN_CAST(vreinterpretq_u32_u16, uint32x4_t, uint16x8_t)
YN_CAST(vreinterpretq_u32_u8, uint32x4_t, uint8x16_t)
YN_CAST(vreinterpretq_u8_u32, uint8x16_t, uint32x4_t)
YN_CAST(vreinterpretq_u8_u64, uint8x16_t, uint64x2_t)
YN_BIN(veorq_u8, uint8x16_t, 16, a.v[i] ^ b.v[i])
YN_BIN(vandq_u8, uint8x16_t, 16, a.v[i] & b.v[i])
YN_BIN(vorrq_u8, uint8x16_t, 16, a.v[i] | b.v[i])
YN_BIN(vsubq_u8, uint8x16_t, 16, (uint8_t)(a.v[i] - b.v[i]))
YN_BIN(vaddq_s16, int16x8_t, 8, (int16_t)(a.v[i] + b.v[i]))
YN_BIN(vmaxq_s8, int8x16_t, 16, a.v[i] > b.v[i] ? a.v[i] : b.v[i])
YN_ZIP(vzip1q_u8, vzip2q_u8, uint8x16_t, 16)
YN_ZIP(vzip1q_u16, vzip2q_u16, uint16x8_t, 8)
YN_ZIP(vzip1q_u32, vzip2q_u32, uint32x4_t, 4)

YN_FN uint8x16_t vcombine_u8(uint8x8_t lo, uint8x8_t hi) {
    uint8x16_t r;
    memcpy(r.v, lo.v, 8), memcpy(r.v + 8, hi.v, 8);
    return r;
}
YN_FN uint8x16_t vqtbl4q_u8(uint8x16x4_t t, uint8x16_t idx) {
    uint8x16_t r;
    for (int i = 0; i < 16; i++)
        r.v[i] = idx.v[i] < 64 ? t.val[idx.v[i] >> 4].v[idx.v[i] & 15] : 0;
    return r;
}
YN_FN uint8x16_t vqtbl1q_u8(uint8x16_t t, uint8x16_t idx) {
    uint8x16_t r;
    for (int i = 0; i < 16; i++)
        r.v[i] = idx.v[i] < 16 ? t.v[idx.v[i]] : 0;
    return r;
}
YN_FN uint8x8_t vget_low_u8(uint8x16_t a) {
    uint8x8_t r;
    memcpy(r.v, a.v, 8);
    return r;
}
YN_FN uint8x8_t vget_high_u8(uint8x16_t a) {
    uint8x8_t r;
    memcpy(r.v, a.v + 8, 8);
    return r;
}
/* widening subtract, modulo 2^16 */
YN_FN uint16x8_t vsubl_u8(uint8x8_t a, uint8x8_t b) {
    uint16x8_t r;
    for (int i = 0; i < 8; i++)
        r.v[i] = (uint16_t)(a.v[i] - b.v[i]);
    return r;
}
/* widening shift left */
YN_FN uint16x8_t vshll_n_u8(uint8x8_t a, int n) {
    uint16x8_t r;
    for (int i = 0; i < 8; i++)
        r.v[i] = (uint16_t)(a.v[i] << n);
    return r;
}
/* shift left, modulo 2^16 */
YN_FN int16x8_t vshlq_n_s16(int16x8_t a, int n) {
    int16x8_t r;
    for (int i = 0; i < 8; i++)
        r.v[i] = (int16_t)((uint16_t)a.v[i] << n);
    return r;
}
/* saturating doubling multiply, high half: sat((2 a b) >> 16) */
YN_FN int16x8_t vqdmulhq_s16(int16x8_t a, int16x8_t b) {
    int16x8_t r;
    for (int i = 0; i < 8; i++) {
        const int64_t p = (2 * (int64_t)a.v[i] * b.v[i]) >> 16;
        r.v[i] = (int16_t)(p > 32767 ? 32767 : p);
    }
    return r;
}
YN_FN int16x8_t vshrq_n_s16(int16x8_t a, int n) {
    int16x8_t r;
    for (int i = 0; i < 8; i++)
        r.v[i] = (int16_t)(a.v[i] >> n); /* arithmetic */
    return r;
}
/* rounding shift right, narrowed with unsigned saturation: sat_u8((a + (1 << (n - 1))) >> n) */
YN_FN uint8x8_t vqrshrun_n_s16(int16x8_t a, int n) {
    uint8x8_t r;
    for (int i = 0; i < 8; i++) {
        const int32_t t = ((int32_t)a.v[i] + (1 << (n - 1))) >> n;
        r.v[i] = (uint8_t)(t < 0 ? 0 : t > 255 ? 255 : t);
    }
    return r;
}
/* three interleaved byte streams */
YN_FN uint8x16x3_t vld3q_u8(const uint8_t *p) {
    uint8x16x3_t r;
    for (int i = 0; i < 16; i++)
        for (int c = 0; c < 3; c++)
            r.val[c].v[i] = p[3 * i + c];
    return r;
}
/* pairwise maximum: the pairs of a, then the pairs of b */
YN_FN int8x16_t vpmaxq_s8(int8x16_t a, int8x16_t b) {
    int8x16_t r;
    for (int i = 0; i < 8; i++) {
        r.v[i] = a.v[2 * i] > a.v[2 * i + 1] ? a.v[2 * i] : a.v[2 * i + 1];
        r.v[8 + i] = b.v[2 * i] > b.v[2 * i + 1] ? b.v[2 * i] : b.v[2 * i + 1];
    }
    return r;
}
YN_FN int8_t vgetq_lane_s8(int8x16_t a, int lane) { return a.v[lane]; }

#endif /* YE2E_NEON_X86_H */
