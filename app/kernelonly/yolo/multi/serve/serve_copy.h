/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* The two copies of the serving variant, one row at a time (multi_serve.h runs them between the DMA polls of a
 * pass). Plain C beside the NEON form: test/test_serve.py runs the scalar form on the build machine. */
#ifndef SERVE_COPY_H
#define SERVE_COPY_H
#include <stdint.h>
#include <string.h>
#if defined(__aarch64__) && !defined(SV_NO_NEON)
#include <arm_neon.h>
#define SV_NEON 1
#else
#define SV_NEON 0
#endif

/* n pixels uint8 RGB -> n words of the engine's image layout P8: lanes R, G, B quantized (scale 1 / 255, zero
 * point -128: q = v - 128 = v ^ 0x80), five zero lanes. The statement of ../../e2e/yolo_e2e_fast.h ye2e_row_same. */
static inline void sv_pack_row(const uint8_t *s, uint8_t *o, int n) {
    int x = 0;
#if SV_NEON
    const uint8x16_t z = vdupq_n_u8(0), m = vdupq_n_u8(0x80);
    const uint32x4_t z32 = vdupq_n_u32(0);
    for (; x + 16 <= n; x += 16) {
        const uint8x16x3_t p = vld3q_u8(s + 3 * x);
        const uint8x16_t r = veorq_u8(p.val[0], m), g = veorq_u8(p.val[1], m), b = veorq_u8(p.val[2], m);
        const uint16x8_t rg0 = vreinterpretq_u16_u8(vzip1q_u8(r, g)), rg1 = vreinterpretq_u16_u8(vzip2q_u8(r, g));
        const uint16x8_t bz0 = vreinterpretq_u16_u8(vzip1q_u8(b, z)), bz1 = vreinterpretq_u16_u8(vzip2q_u8(b, z));
        const uint32x4_t q[4] = {
            vreinterpretq_u32_u16(vzip1q_u16(rg0, bz0)), vreinterpretq_u32_u16(vzip2q_u16(rg0, bz0)),
            vreinterpretq_u32_u16(vzip1q_u16(rg1, bz1)), vreinterpretq_u32_u16(vzip2q_u16(rg1, bz1))};
        for (int j = 0; j < 4; j++) { /* four pixels [r g b 0] -> four words */
            vst1q_u8(o + 8 * x + 32 * j, vreinterpretq_u8_u32(vzip1q_u32(q[j], z32)));
            vst1q_u8(o + 8 * x + 32 * j + 16, vreinterpretq_u8_u32(vzip2q_u32(q[j], z32)));
        }
    }
#endif
    for (; x < n; x++) {
        const uint64_t wd =
            (uint64_t)(s[3 * x] ^ 0x80) | (uint64_t)(s[3 * x + 1] ^ 0x80) << 8 | (uint64_t)(s[3 * x + 2] ^ 0x80) << 16;
        memcpy(o + 8 * x, &wd, 8);
    }
}

/* n bytes to cacheable memory that is written whole: a 64-byte line the copy covers is set to zero in the cache
 * first (DC ZVA), so the core does not read it from DDR before it overwrites it */
static inline void sv_copy_fresh(uint8_t *d, const uint8_t *s, long n) {
#if SV_NEON
    uint64_t dczid;
    __asm__("mrs %0, dczid_el0" : "=r"(dczid));
    if ((dczid & 0x1F) == 4 && ((uintptr_t)d & 63) == 0) /* 64-byte blocks, allowed */
        for (; n >= 64; n -= 64, d += 64, s += 64) {
            const uint8x16_t a = vld1q_u8(s), b = vld1q_u8(s + 16), c = vld1q_u8(s + 32), e = vld1q_u8(s + 48);
            __asm__ volatile("dc zva, %0" : : "r"(d) : "memory");
            vst1q_u8(d, a), vst1q_u8(d + 16, b), vst1q_u8(d + 32, c), vst1q_u8(d + 48, e);
        }
#endif
    memcpy(d, s, (size_t)n);
}

/* rows [row, row + nrows) of the interior of a head tensor, counted over its planes (row = plane * h + r), from the
 * engine's padded buffer (planes of `plane` bytes, rows of `pitch` bytes, one border row and one border word before
 * the interior) to the packed form [planes][h][w][8]; fresh: the destination is cacheable and written whole */
static inline void sv_head_rows(const int8_t *img, long plane, long pitch, long h, long w, long row, long nrows,
                                uint8_t *dst, int fresh) {
    for (long i = row; i < row + nrows; i++) {
        const uint8_t *s = (const uint8_t *)img + (i / h) * plane + (1 + i % h) * pitch + 8;
        if (fresh)
            sv_copy_fresh(dst + i * w * 8, s, w * 8);
        else
            memcpy(dst + i * w * 8, s, (size_t)(w * 8));
    }
}
#endif
