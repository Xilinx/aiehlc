/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* See qwen_gemv_a78.h. One row block (16 rows) at a time, its K walked group by group (64 k):
 *   - 4 k = 32 bytes of nibbles, k-major (8 bytes = 16 rows per k). Sign-extended to int8 (shift left 4, arithmetic
 *     shift right 4; the high nibble by one arithmetic shift) and transposed by zips into four vectors of
 *     [row][k0 k1 k2 k3], so that one SDOT with x[k0 .. k3] in every lane gives 4 rows x 4 k;
 *   - 16 such steps give the group's int32 sums d[row]; y += (float)d * (w scale x x scale), in group order.
 * Up to QW_A78_COLS token columns share the unpacked weights (a verify pass has 4; a prefill runs in batches). */
#include "qwen_gemv_a78.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "qwen_blob.h"

#ifdef __aarch64__
#include <arm_neon.h>

/* rows rb * 16 .. + 15 of W times nb (<= QW_A78_COLS) quantized tokens: acc[i][16] */
static inline __attribute__((always_inline)) void block16(const qw_mat *w, int rb, const int8_t *xq, const float *xs,
                                                          int K, int nb, float *acc) {
    const int G = K / QW_G;
    float32x4_t a[QW_A78_COLS][4];
    for (int i = 0; i < nb; i++)
        for (int j = 0; j < 4; j++)
            a[i][j] = vdupq_n_f32(0);
    const uint8_t *ch = NULL;
    for (int g = 0; g < G; g++) {
        if (g % QW_CHUNK_G == 0)
            ch = qw_q4_chunk(w, rb, g);
        const int8_t *blk = (const int8_t *)ch + (g % QW_CHUNK_G) * QW_GROUP_TILES;
        const uint16_t *sp = (const uint16_t *)(ch + QW_CHUNK_G * QW_GROUP_TILES + (g % QW_CHUNK_G) * QW_GROUP_SCALES);
        int32x4_t d[QW_A78_COLS][4];
        for (int i = 0; i < nb; i++)
            for (int j = 0; j < 4; j++)
                d[i][j] = vdupq_n_s32(0);
        for (int q = 0; q < QW_G / 4; q++) {
            const int8x16_t b0 = vld1q_s8(blk + q * 32), b1 = vld1q_s8(blk + q * 32 + 16);
            const int8x16_t l0 = vshrq_n_s8(vshlq_n_s8(b0, 4), 4), h0 = vshrq_n_s8(b0, 4);
            const int8x16_t l1 = vshrq_n_s8(vshlq_n_s8(b1, 4), 4), h1 = vshrq_n_s8(b1, 4);
            const int8x16_t A = vzip1q_s8(l0, h0), B = vzip2q_s8(l0, h0); /* 16 rows of k0, of k1 */
            const int8x16_t C = vzip1q_s8(l1, h1), D = vzip2q_s8(l1, h1);
            const int16x8_t t0 = vreinterpretq_s16_s8(vzip1q_s8(A, B)), t1 = vreinterpretq_s16_s8(vzip2q_s8(A, B));
            const int16x8_t u0 = vreinterpretq_s16_s8(vzip1q_s8(C, D)), u1 = vreinterpretq_s16_s8(vzip2q_s8(C, D));
            const int8x16_t r0 = vreinterpretq_s8_s16(vzip1q_s16(t0, u0)),
                            r1 = vreinterpretq_s8_s16(vzip2q_s16(t0, u0));
            const int8x16_t r2 = vreinterpretq_s8_s16(vzip1q_s16(t1, u1)),
                            r3 = vreinterpretq_s8_s16(vzip2q_s16(t1, u1));
            for (int i = 0; i < nb; i++) {
                int32_t x4;
                memcpy(&x4, xq + (size_t)i * K + g * QW_G + q * 4, 4);
                const int8x16_t xv = vreinterpretq_s8_s32(vdupq_n_s32(x4));
                d[i][0] = vdotq_s32(d[i][0], r0, xv), d[i][1] = vdotq_s32(d[i][1], r1, xv);
                d[i][2] = vdotq_s32(d[i][2], r2, xv), d[i][3] = vdotq_s32(d[i][3], r3, xv);
            }
        }
        float32x4_t ws[4]; /* bf16 -> fp32: the 16 bits are the float's high half */
        for (int j = 0; j < 4; j++)
            ws[j] = vreinterpretq_f32_u32(vshll_n_u16(vld1_u16(sp + j * 4), 16));
        for (int i = 0; i < nb; i++) {
            const float sx = xs[(size_t)i * G + g];
            for (int j = 0; j < 4; j++)
                a[i][j] = vaddq_f32(a[i][j], vmulq_f32(vcvtq_f32_s32(d[i][j]), vmulq_n_f32(ws[j], sx)));
        }
    }
    for (int i = 0; i < nb; i++)
        for (int j = 0; j < 4; j++)
            vst1q_f32(acc + i * 16 + j * 4, a[i][j]);
}
#else /* not an A78: the reference, so the file builds anywhere */
static void block16(const qw_mat *w, int rb, const int8_t *xq, const float *xs, int K, int nb, float *acc) {
    const int G = K / QW_G;
    memset(acc, 0, sizeof(float) * 16 * (size_t)nb);
    for (int g = 0; g < G; g++) {
        const uint8_t *ch = qw_q4_chunk(w, rb, g), *blk = ch + (g % QW_CHUNK_G) * QW_GROUP_TILES;
        const uint8_t *sp = ch + QW_CHUNK_G * QW_GROUP_TILES + (g % QW_CHUNK_G) * QW_GROUP_SCALES;
        for (int i = 0; i < nb; i++) {
            int32_t d[16] = {0};
            for (int k = 0; k < QW_G; k++)
                for (int r = 0; r < 16; r++) {
                    const int b = blk[k * 8 + r / 2], v = (r & 1) ? (b >> 4) : (b & 15);
                    d[r] += (v >= 8 ? v - 16 : v) * xq[(size_t)i * K + g * QW_G + k];
                }
            for (int r = 0; r < 16; r++)
                acc[i * 16 + r] +=
                    (float)d[r] * (qw_bf16((uint16_t)(sp[2 * r] | sp[2 * r + 1] << 8)) * xs[(size_t)i * G + g]);
        }
    }
}
#endif

struct a78_job {
    const qw_mat *w;
    const int8_t *xq;
    const float *xs;
    int n;
    float *y;
};

/* a part: its share of the row blocks, each for all tokens (QW_A78_COLS at a time: the block's weights -- 35 KB at
 * K 4096 -- stay in the core's cache for the next columns) */
static void a78_part(void *c, int part, int nparts) {
    const struct a78_job *j = (const struct a78_job *)c;
    const qw_mat *w = j->w;
    const int K = w->cols, G = K / QW_G, R = w->rows, nrb = (R + 15) / 16;
    const int rb0 = (int)((long)nrb * part / nparts), rb1 = (int)((long)nrb * (part + 1) / nparts);
    float acc[QW_A78_COLS * 16];
    for (int rb = rb0; rb < rb1; rb++) {
        const int nr = R - rb * 16 < 16 ? R - rb * 16 : 16; /* the last block may be part padding */
        for (int i0 = 0; i0 < j->n; i0 += QW_A78_COLS) {
            const int nb = j->n - i0 < QW_A78_COLS ? j->n - i0 : QW_A78_COLS;
            const int8_t *xq = j->xq + (size_t)i0 * K;
            const float *xs = j->xs + (size_t)i0 * G;
            switch (nb) { /* (constant column counts: the sums stay in registers) */
            case 1:
                block16(w, rb, xq, xs, K, 1, acc);
                break;
            case 2:
                block16(w, rb, xq, xs, K, 2, acc);
                break;
            case 3:
                block16(w, rb, xq, xs, K, 3, acc);
                break;
            default:
                block16(w, rb, xq, xs, K, 4, acc);
                break;
            }
            for (int i = 0; i < nb; i++)
                memcpy(j->y + (size_t)(i0 + i) * R + rb * 16, acc + i * 16, (size_t)nr * sizeof(float));
        }
    }
}

void qw_matmul_a78(void *ctx, const qw_mat *w, const float *x, int n, float *y) {
    const qw_model *m = (const qw_model *)ctx;
    if (w->type != QW_Q4G64) { /* the small f32 matrices: the reference */
        qw_matmul_cpu(NULL, w, x, n, y);
        return;
    }
    const int K = w->cols, G = K / QW_G;
    int8_t *xq = (int8_t *)malloc((size_t)n * K);
    float *xs = (float *)malloc(sizeof(float) * (size_t)n * G);
    for (int i = 0; i < n; i++)
        qw_quant_act(x + (size_t)i * K, K, xq + (size_t)i * K, xs + (size_t)i * G);
    struct a78_job j = {w, xq, xs, n, y};
    if (m && m->par)
        m->par(a78_part, &j);
    else
        a78_part(&j, 0, 1);
    free(xq), free(xs);
#ifdef QW_A78_VERIFY /* every call against the reference (slow): the calls that differ, by matrix */
    {
        static int calls, bad;
        float *yc = (float *)malloc(sizeof(float) * (size_t)n * w->rows);
        qw_matmul_cpu(NULL, w, x, n, yc);
        double me = 0;
        for (size_t i = 0; i < (size_t)n * w->rows; i++) {
            const double e = fabs((double)y[i] - yc[i]);
            me = e > me ? e : me;
        }
        calls++;
        if (me > 0 && bad++ < 12)
            printf("QW A78 verify: call %d %s %d x %d, %d tokens: max |err| %.3g\r\n", calls, w->name, w->rows, w->cols,
                   n, me);
        if (calls % 500 == 0)
            printf("QW A78 verify: %d calls, %d differ\r\n", calls, bad);
        free(yc);
    }
#endif
}

int qw_a78_check(qw_model *m, const qw_mat *w, double (*now)(void)) {
    const int n = QW_A78_COLS;
    float *x = (float *)malloc(sizeof(float) * (size_t)n * w->cols);
    float *ya = (float *)malloc(sizeof(float) * (size_t)n * w->rows),
          *yc = (float *)malloc(sizeof(float) * (size_t)n * w->rows);
    uint32_t r = 7;
    for (int i = 0; i < n * w->cols; i++)
        r = r * 1664525u + 1013904223u, x[i] = ((int)(r >> 9) % 2001 - 1000) * 0.001f;
    qw_matmul_cpu(NULL, w, x, n, yc);
    double me = 0, mr = 0, t1 = 1e9, tn = 1e9;
    for (int rep = 0; rep < 5; rep++) { /* the best of five: the weights of ONE matrix are in no cache the first time */
        double t0 = now();
        qw_matmul_a78(m, w, x, 1, ya);
        double t = now() - t0;
        t1 = t < t1 ? t : t1;
        t0 = now();
        qw_matmul_a78(m, w, x, n, ya);
        t = now() - t0;
        tn = t < tn ? t : tn;
    }
    for (int i = 0; i < n * w->rows; i++) {
        const double e = fabs((double)ya[i] - yc[i]);
        me = e > me ? e : me, mr = fabs(yc[i]) > mr ? fabs(yc[i]) : mr;
    }
    const double wb = (double)((w->rows + 15) / 16) * (w->cols / QW_G) * (QW_GROUP_TILES + QW_GROUP_SCALES);
    const int ok = me <= 1e-5 * mr + 1e-9;
    printf(
        "QW A78 check %s %d x %d: 1 token %.3f ms (%.1f GB/s of weights), %d tokens %.3f ms (%.1f GB/s, %.1f GMAC/s), "
        "max |err| %.3g of max |y| %.3g -> %s\r\n",
        w->name, w->rows, w->cols, t1 * 1e3, wb / t1 / 1e9, n, tn * 1e3, wb / tn / 1e9,
        (double)w->rows * w->cols * n / tn / 1e9, me, mr, ok ? "PASS" : "FAIL");
    free(x), free(ya), free(yc);
    return ok ? 0 : 1;
}
