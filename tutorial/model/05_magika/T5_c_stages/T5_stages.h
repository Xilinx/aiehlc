// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
// T5: the three stages in plain C, the same arithmetic as T1_model.py and T2_quant.py.
// MK_CONV_REF renames the conv so a later section can keep it as the reference of its own mk_conv.
#ifndef MK_S06_STAGES_H
#define MK_S06_STAGES_H
#include <math.h>
#include <string.h>
#include "T5_api.h"
// Build without fused multiply-add (gcc -ffp-contract=off): the float results must equal those of numpy.

// ---- prefix: embedding table -> LayerNorm over the 512 positions of each channel -> int8 ----
// mkd_t[token] = GELU(Emb[token] + bias) is one table of 257 x 64 floats, made by the export script.
// Position p holds tokens 4p .. 4p+3: channel c of position p is mkd_t[feat[4p + c / 64]][c % 64].
// The work arrays of one prefix: 0.5 MB, so they are not on the stack. One per A78 core that runs the prefix.
struct mk_scratch {
    float x[MK_NPOS][MK_NCH], sum[MK_NCH], sq[MK_NCH], rstd[MK_NCH];
};
static void mk_prefix_sc(const uint16_t *feat, int8_t *xq, struct mk_scratch *s) {
    for (int p = 0; p < MK_NPOS; p++)
        for (int j = 0; j < 4; j++)
            memcpy(&s->x[p][j * 64], &mkd_t[feat[4 * p + j] * 64], 64 * sizeof(float));
    memset(s->sum, 0, sizeof(s->sum));
    memset(s->sq, 0, sizeof(s->sq));
    for (int p = 0; p < MK_NPOS; p++)
        for (int c = 0; c < MK_NCH; c++) {
            s->sum[c] += s->x[p][c];
            s->sq[c] += s->x[p][c] * s->x[p][c];
        }
    for (int c = 0; c < MK_NCH; c++) {
        const float mean = s->sum[c] / MK_NPOS;
        float var = s->sq[c] / MK_NPOS - mean * mean;
        var = var > 0.0f ? var : 0.0f;
        s->sum[c] = mean;
        s->rstd[c] = 1.0f / sqrtf(var + 1e-6f);
    }
    for (int p = 0; p < MK_NPOS; p++)
        for (int c = 0; c < MK_NCH; c++) {
            // gamma and beta are per position
            const float y = (s->x[p][c] - s->sum[c]) * s->rstd[c] * mkd_ln0_g[p] + mkd_ln0_b[p];
            const float r = rintf(y * MKD_ISX); // times 1 / sx, round half to even: as quant_x in Python
            xq[p * MK_NCH + c] = (int8_t)(r < -127.0f ? -127.0f : r > 127.0f ? 127.0f : r);
        }
}
static void mk_prefix(const uint16_t *feat, int8_t *xq) {
    static struct mk_scratch s;
    mk_prefix_sc(feat, xq, &s);
}

// ---- conv: int8 x int8 -> int32, then only the max and the min over the positions leave ----
// The window of output position p is xq[p * 256 .. p * 256 + 1279] (5 positions x 256 channels), and
// mkd_wq[o] has the same order (tap, then channel).
#ifdef MK_CONV_REF
static void mk_conv_ref(const int8_t *xq, int n, int32_t *mm) {
#else
static void mk_conv(const int8_t *xq, int n, int32_t *mm) {
#endif
    for (int f = 0; f < n; f++, xq += MK_XQ, mm += MK_MM)
        for (int o = 0; o < MK_NOUT; o++) {
            const int8_t *w = mkd_wq + o * MK_K;
            int32_t mx = INT32_MIN, mn = INT32_MAX;
            for (int p = 0; p < MK_NVALID; p++) {
                const int8_t *a = xq + p * MK_NCH;
                int32_t acc = 0;
                for (int k = 0; k < MK_K; k++)
                    acc += (int32_t)a[k] * (int32_t)w[k];
                mx = acc > mx ? acc : mx;
                mn = acc < mn ? acc : mn;
            }
            mm[o] = mx;
            mm[MK_NOUT + o] = mn;
        }
}

// ---- tail: back to float, + bias, GELU, max-pool, LayerNorm, Dense, argmax ----
static inline float mk_gelu(float x) { return 0.5f * x * (1.0f + tanhf(0.7978846f * (x + 0.044715f * x * x * x))); }
// GELU goes down, then up: its max over the positions is at the largest or at the smallest accumulator.
static int mk_tail(const int32_t *mm, float *score) {
    float h[MK_NOUT], logit[MK_NLAB];
    float mean = 0.0f, sq = 0.0f;
    for (int o = 0; o < MK_NOUT; o++) {
        const float s = MKD_SX * mkd_sw[o];
        const float zmax = (float)mm[o] * s + mkd_conv_b[o];
        const float a = mk_gelu(zmax);
        h[o] = a;
        if (zmax < 0.0f) { // from 0 up GELU only rises, and below 0 it is negative: the min matters only here
            const float b = mk_gelu((float)mm[MK_NOUT + o] * s + mkd_conv_b[o]);
            h[o] = a > b ? a : b;
        }
        mean += h[o];
        sq += h[o] * h[o];
    }
    mean /= MK_NOUT;
    float var = sq / MK_NOUT - mean * mean;
    var = var > 0.0f ? var : 0.0f;
    const float rstd = 1.0f / sqrtf(var + 1e-6f);
    for (int j = 0; j < MK_NLAB; j++)
        logit[j] = mkd_dense_b[j];
    for (int o = 0; o < MK_NOUT; o++) {
        const float y = (h[o] - mean) * rstd * mkd_ln1_g[o] + mkd_ln1_b[o];
        for (int j = 0; j < MK_NLAB; j++)
            logit[j] += y * mkd_dense_w[o * MK_NLAB + j];
    }
    int best = 0;
    for (int j = 1; j < MK_NLAB; j++)
        best = logit[j] > logit[best] ? j : best;
    float z = 0.0f;
    for (int j = 0; j < MK_NLAB; j++)
        z += expf(logit[j] - logit[best]);
    *score = 1.0f / z;
    return best;
}
#endif
