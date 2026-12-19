/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * r18_quant: the input step of int8 ResNet-18 on the A78 (TVM call 00): float NCHW [3][224][224] -> the staged
 * image the stem member reads (net_r18_layout.py: [232 rows][232 px][4] int8; the zero-point padded 230 x 230 frame
 * at rows 0 .. 229, px 2 .. 231, channel 3 = 0), value = clamp(roundf(x * scale) + zp, 0, 255) - 128.
 * The arithmetic of the hand-written engine's quantize_rows (app/kernelonly/resnet18/eng/host.cc), which is
 * bit-identical to TVM: vrndaq = round half away from zero = roundf, the multiply and the add are the same IEEE
 * single operations. Include r18_tail_params.h (r18_tail_gen_data.py: R18Q_SCALE, R18Q_ZP, R18Q_PAD) first.
 *   r18_quant_border(img)     once per image buffer: the frame's 3-px border = the padding value
 *   r18_quantize(x, img)      the 224 x 224 interior (pixel (h, w) at row h + 3, px w + 5)
 *   r18_quantize_rows(x, img, h0, h1)   interior rows h0 .. h1 - 1 only (the same bytes)
 ******************************************************************************/
#ifndef R18_QUANT_H
#define R18_QUANT_H
#include <stdint.h>
#include <math.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#define R18Q_PITCH 232 /* px per row of the staged image */
#define R18Q_FRAME 230 /* the padded frame: 224 + 2 x 3 */
#define R18Q_X0 2      /* first px of the frame in a row */
typedef float __attribute__((may_alias)) r18q_f32;

static inline void r18_quant_border(int8_t *img) {
    for (int h = 0; h < R18Q_FRAME; h++)
        for (int w = 0; w < R18Q_FRAME; w++) {
            if (h >= 3 && h < 227 && w >= 3 && w < 227)
                continue;
            int8_t *p = img + (h * R18Q_PITCH + R18Q_X0 + w) * 4;
            p[0] = p[1] = p[2] = (int8_t)R18Q_PAD;
            p[3] = 0;
        }
}

/* rows [h0, h1) of the interior (a slice, so a program can run it in the gaps of its waits) */
__attribute__((optimize("O3"))) static inline void r18_quantize_rows(const r18q_f32 *x, int8_t *img, int h0, int h1) {
    for (int h = h0; h < h1; h++) {
        int8_t *dst = img + ((h + 3) * R18Q_PITCH + R18Q_X0 + 3) * 4;
#if defined(__aarch64__)
        const float32x4_t s = vdupq_n_f32(R18Q_SCALE), zp = vdupq_n_f32(R18Q_ZP);
        const float32x4_t hi = vdupq_n_f32(255.0f), lo = vdupq_n_f32(0.0f);
        const int32x4_t off = vdupq_n_s32(128);
        for (int w = 0; w < 224; w += 16) {
            int8x16x4_t o;
            o.val[3] = vdupq_n_s8(0);
            for (int c = 0; c < 3; c++) {
                const r18q_f32 *src = x + (c * 224 + h) * 224 + w;
                int16x8_t n[2];
                for (int k = 0; k < 2; k++) {
                    int32x4_t q[2];
                    for (int j = 0; j < 2; j++) {
                        float32x4_t v = vaddq_f32(vrndaq_f32(vmulq_f32(vld1q_f32(src + k * 8 + j * 4), s)), zp);
                        v = vmaxq_f32(vminq_f32(v, hi), lo);
                        q[j] = vsubq_s32(vcvtq_s32_f32(v), off);
                    }
                    n[k] = vcombine_s16(vmovn_s32(q[0]), vmovn_s32(q[1]));
                }
                o.val[c] = vcombine_s8(vmovn_s16(n[0]), vmovn_s16(n[1]));
            }
            vst4q_s8(dst + w * 4, o);
        }
#else
        for (int w = 0; w < 224; w++) {
            for (int c = 0; c < 3; c++) {
                float v = roundf(x[(c * 224 + h) * 224 + w] * R18Q_SCALE) + R18Q_ZP;
                v = v < 255.0f ? v : 255.0f;
                dst[w * 4 + c] = (int8_t)((int32_t)(v > 0.0f ? v : 0.0f) - 128);
            }
            dst[w * 4 + 3] = 0;
        }
#endif
    }
}

static inline void r18_quantize(const r18q_f32 *x, int8_t *img) { r18_quantize_rows(x, img, 0, 224); }
#endif
