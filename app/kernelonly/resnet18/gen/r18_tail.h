/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * r18_tail: layers 21 + 22 of net_r18.py (global average pool 7x7, fc 512 -> 1000) as a host step of the chain,
 * on the A78 -- the arithmetic of the hand-written engine's tail (app/kernelonly/resnet18/eng/host.cc:
 * tail_pool_row / tail_feat / tail_dense), which is bit-identical to TVM's calls 38 .. 40:
 *   per element   t = Q(u << l, M, s) of the last conv layer's uint8 output u (a 256-entry table, r18t_final_lut)
 *   average       f = clamp(sum of the 49 t / 49, 0, 255) - 128                       (512 features, int8)
 *   dense         v = clamp((((acc + bz[o]) * mult[o] + 2^(sh - 1)) >> sh) + c0, 0, 255),  sh = shift[o] + 31
 *   logit         (float)(v - zp) * scale
 * Input: the P8 image of the last layer, [64 planes][R18T_ROWS rows][16 px][8 ch] int8 (value - 128, -128 border),
 * as the generated 7-px members write it: 10 rows per plane (net_r18_layout.py: the run's 8 rows + 2). Include r18_tail_params.h (r18_tail_gen_data.py) first.
 * The dot product uses NEON SDOT on an A78 build and plain C elsewhere (x86 check); both are exact integers.
 * The image is read 64 bytes per row into a block on the stack (step R6): a chain's buffers are uncached DDR, where
 * the 25,088 single-byte reads of the first version cost 5.9 ms per image on the board; a row of a 7-px plane is
 * px 1 .. 7 = bytes 8 .. 63, so one 64-byte copy from byte 8 (it ends at byte 71 of the 128-byte row) holds it.
 ******************************************************************************/
#ifndef R18_TAIL_H
#define R18_TAIL_H
#include <stdint.h>
#include <string.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#define R18T_PITCH (16 * 8)             /* P8 row bytes of a 7-px plane */
#ifndef R18T_ROWS
#define R18T_ROWS 10                    /* rows per plane of a 7-px tensor in the network layout */
#endif
#define R18T_PLANE (R18T_ROWS * R18T_PITCH)

/* int8 features 8 b0 .. 8 b1 - 1 of the 512 from the P8 image (a slice, so a program can run it in the gaps of its
 * waits) */
__attribute__((optimize("O3"))) static inline void r18_tail_features_range(const int8_t *p8, int8_t *feat, int b0,
                                                                           int b1) {
    for (int b = b0; b < b1; b++) {
        uint8_t loc[7][64] __attribute__((aligned(16))); /* the plane's interior rows as u8 (value + 128) */
        for (int h = 0; h < 7; h++) {
            const int8_t *row = p8 + (long)b * R18T_PLANE + (h + 1) * R18T_PITCH + 8;
#if defined(__aarch64__)
            const uint8x16_t flip = vdupq_n_u8(0x80);
            for (int k = 0; k < 64; k += 16)
                vst1q_u8(loc[h] + k, veorq_u8(vld1q_u8((const uint8_t *)row + k), flip));
#else
            memcpy(loc[h], row, 64);
            for (int k = 0; k < 64; k++)
                loc[h][k] ^= 0x80;
#endif
        }
        int32_t sum[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        for (int h = 0; h < 7; h++)
            for (int w = 0; w < 7; w++)
                for (int i = 0; i < 8; i++)
                    sum[i] += r18t_final_lut[loc[h][w * 8 + i]];
        for (int i = 0; i < 8; i++) {
            int32_t v = sum[i] / 49;
            v = v < 255 ? v : 255;
            feat[b * 8 + i] = (int8_t)((v > 0 ? v : 0) - 128);
        }
    }
}

/* 512 int8 features from the P8 image */
static inline void r18_tail_features(const int8_t *p8, int8_t *feat) {
    r18_tail_features_range(p8, feat, 0, R18T_FEAT / 8);
}

static inline int32_t r18_tail_dot(const int8_t *f, const int8_t *w) {
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
    int32x4_t a = vdupq_n_s32(0);
    for (int k = 0; k < R18T_FEAT; k += 16)
        a = vdotq_s32(a, vld1q_s8(f + k), vld1q_s8(w + k));
    return vaddvq_s32(a);
#else
    int32_t a = 0;
    for (int k = 0; k < R18T_FEAT; k++)
        a += (int32_t)f[k] * (int32_t)w[k];
    return a;
#endif
}

/* logits [o0, o1) from the features (a slice, so a chain can run it in the gaps of its waits) */
__attribute__((optimize("O3"))) static inline void r18_tail_dense(const int8_t *feat, float *logits, int o0, int o1) {
    for (int o = o0; o < o1; o++) {
        const int32_t acc = r18_tail_dot(feat, r18t_dense_w + (long)o * R18T_FEAT);
        const int64_t sh = (int64_t)r18t_dense_shift[o] + 31;
        int32_t v = (int32_t)((((int64_t)(acc + r18t_dense_bz[o])) * (int64_t)r18t_dense_mult[o] + ((int64_t)1 << (sh - 1))) >> sh) +
                    R18T_DENSE_C0;
        v = v < 255 ? v : 255;
        logits[o] = (float)((v > 0 ? v : 0) - R18T_DENSE_ZP) * R18T_DENSE_SCALE;
    }
}

/* the whole tail: P8 image of the last layer -> 1000 logits */
static inline void r18_tail_logits(const int8_t *p8, float *logits) {
    int8_t feat[R18T_FEAT] __attribute__((aligned(16)));
    r18_tail_features(p8, feat);
    r18_tail_dense(feat, logits, 0, R18T_NCLASS);
}
#endif
