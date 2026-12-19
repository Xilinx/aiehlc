// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
// T10: a faster prefix and a faster pack for the A78 cores. The same int8 values as T5_stages.h, less work:
//   - no 512 x 256 float array: the statistics are summed straight from the table rows, in the same order;
//   - (x - mean) * rstd depends only on the token and the channel, not on the position: it is computed once
//     per token value that occurs (70 per place on average in the test files), then looked up for the 512 positions;
//   - the pack copies 8 bytes at a time.
#ifndef MK_S11_FAST_H
#define MK_S11_FAST_H
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#ifndef MK_HOST_CORES
#define MK_HOST_CORES 7
#endif
static struct mk_fast {
    float z[4][257][64]; // z[j][token][k] = (T[token][k] - mean[64 j + k]) * rstd[64 j + k]
    float sum[MK_NCH], sq[MK_NCH], rstd[MK_NCH];
    uint8_t seen[4][257];
} mk_fast[MK_HOST_CORES];

static void mk_prefix_fast(const uint16_t *feat, int8_t *xq, struct mk_fast *s) {
    memset(s->sum, 0, sizeof(s->sum));
    memset(s->sq, 0, sizeof(s->sq));
    memset(s->seen, 0, sizeof(s->seen));
    for (int p = 0; p < MK_NPOS; p++) // position by position, as T5_stages.h and numpy sum them
        for (int j = 0; j < 4; j++) {
            const float *t = &mkd_t[feat[4 * p + j] * 64];
            float *sum = &s->sum[j * 64], *sq = &s->sq[j * 64];
            for (int k = 0; k < 64; k++) {
                sum[k] += t[k];
                sq[k] += t[k] * t[k];
            }
        }
    for (int c = 0; c < MK_NCH; c++) {
        const float mean = s->sum[c] / MK_NPOS;
        float var = s->sq[c] / MK_NPOS - mean * mean;
        var = var > 0.0f ? var : 0.0f;
        s->sum[c] = mean;
        s->rstd[c] = 1.0f / sqrtf(var + 1e-6f);
    }
    for (int p = 0; p < MK_NPOS; p++) {
        const float g = mkd_ln0_g[p], b = mkd_ln0_b[p];
        for (int j = 0; j < 4; j++) {
            const int tok = feat[4 * p + j];
            float *z = s->z[j][tok];
            if (!s->seen[j][tok]) { // first time this token is at place j of a position
                const float *t = &mkd_t[tok * 64], *mean = &s->sum[j * 64], *rstd = &s->rstd[j * 64];
                for (int k = 0; k < 64; k++)
                    z[k] = (t[k] - mean[k]) * rstd[k];
                s->seen[j][tok] = 1;
            }
            int8_t *o = xq + p * MK_NCH + j * 64;
#if defined(__aarch64__)
            // 16 values per step with NEON: the same three float operations, then one instruction that rounds half
            // to even and converts, and narrowing with saturation (int32 -> int16 -> int8, then -128 -> -127)
            const float32x4_t vg = vdupq_n_f32(g), vb = vdupq_n_f32(b), vi = vdupq_n_f32(MKD_ISX);
            for (int k = 0; k < 64; k += 16) {
                int16x4_t h[4];
                for (int q = 0; q < 4; q++) {
                    const float32x4_t y = vmulq_f32(vaddq_f32(vmulq_f32(vld1q_f32(z + k + 4 * q), vg), vb), vi);
                    h[q] = vqmovn_s32(vcvtnq_s32_f32(y));
                }
                const int8x16_t v =
                    vcombine_s8(vqmovn_s16(vcombine_s16(h[0], h[1])), vqmovn_s16(vcombine_s16(h[2], h[3])));
                vst1q_s8(o + k, vmaxq_s8(v, vdupq_n_s8(-127)));
            }
#else
            for (int k = 0; k < 64; k++) {
                float r = rintf((z[k] * g + b) * MKD_ISX);
                r = r < -127.0f ? -127.0f : r;
                r = r > 127.0f ? 127.0f : r;
                o[k] = (int8_t)r;
            }
#endif
        }
    }
}
// mk_pack_x of T6_host.h, 8 bytes at a time; rows 20..23 of a block are never read for a result and stay as they are
static void mk_pack_fast(const int8_t *xq, int8_t *dst) {
    for (int b = 0; b < 32; b++) {
        const int8_t *x = xq + (16 * b < 492 ? 16 * b : 492) * MK_NCH;
        for (int cb = 0; cb < 32; cb++) {
            int8_t *d = dst + (b * 32 + cb) * 192;
            for (int r = 0; r < 20; r++)
                memcpy(d + r * 8, x + r * MK_NCH + cb * 8, 8);
        }
    }
}
#define MK_PREFIX_MT(feat, xq, core) mk_prefix_fast(feat, xq, &mk_fast[core])
#define MK_PACK(xq, dst) mk_pack_fast(xq, dst)
#endif
