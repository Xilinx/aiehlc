/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Host (A78) side of magika_conv.cc. The AIE now runs the whole prefix and the conv;
 * the host only extracts the byte ids and runs the tail.
 *
 *   mk_pack_ids    one file's 2048 tokens (bytes, 256 = padding) as the block the cores read:
 *                  uint16 Tq row offsets (token x 64) for 2048 + 32 padding tokens
 *   mk_pack_slabs  int8 conv weights in mmul B order, 32 slabs of 16 output channels:
 *                  [slab][nb 2][cb 32][tap 5][k 8][n 8]
 *   mk_pack_table  the cores' resident table: Tq[257][64] int8 | G, Bh, Bl [520] int16 | E |
 *                  rsqrt knots[193] uint32
 *   mk_fx_prefix   REFERENCE of the cores' integer prefix (bit-exact): bytes -> Tq rows ->
 *                  LayerNorm_0 statistics -> integer rsqrt -> affine -> int8 x_q (magika_ref.py
 *                  prefix_fixed_q is the same math in numpy)
 *   mk_ref_maxmin  int8 reference of the conv + max/min (bit-exact check of the AIE output)
 *   mk_tail        z = acc * sx * sw[o] + b[o]; h[o] = max(GELU(z(max)), GELU(z(min)))
 *                  (= max-pool of GELU, GELU is quasi-convex); LayerNorm; Dense 512->214;
 *                  softmax; argmax
 ******************************************************************************/
#ifndef MAGIKA_HOST_H
#define MAGIKA_HOST_H

#include "unistd.h"
#include "xil_cache.h"
#include "xiltimer.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "magika_data.h"

// runtime PMU counters (aie_runtime.c; non-zero only in a `--profiling` build): A78 cycles spent in
// kernel load, BD config, core enable, start_io and wait_io, summed over all launches
void __Runtime_phase_cycles(unsigned long long *cyc, unsigned int *calls);
void __Runtime_wait_io_cycles(unsigned long long *cycles, unsigned int *calls);
void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_ctrl_high_throughput_enable(int on);
void __Runtime_ctrl_pmap_enable(int on);
typedef int (*Runtime_wait_hook_fn)(void *arg);
void __Runtime_set_wait_hook(Runtime_wait_hook_fn fn, void *arg);
void __Runtime_kload_split_cycles(unsigned long long *elf_cyc, unsigned int *elf_n, unsigned long long *rst_cyc,
                                  unsigned int *rst_n);
void __Runtime_kload_fill_cycles(unsigned long long *fill_cyc, unsigned int *fill_n, int *aot);
void __Runtime_launch_words(unsigned long long *mmio_w, unsigned long long *cp_w, unsigned long long *ph_w,
                            unsigned int *bd_n, unsigned int *rst_n, unsigned long long *miss);
void __Runtime_setup_split_cycles(unsigned long long *plan_cyc, unsigned int *plan_n, unsigned long long *sync_cyc,
                                  unsigned int *sync_n);
// launch-cost diagnostics of a --profiling build (A78 PMU cycles / words since boot)
static void mk_print_launch_diag(int launches) {
    unsigned long long elf = 0, rst = 0, fill = 0, mmio = 0, cp = 0, ph[4] = {0, 0, 0, 0}, miss = 0, plan = 0, sync = 0;
    unsigned int elf_n = 0, rst_n = 0, fill_n = 0, bd_n = 0, rn = 0, plan_n = 0, sync_n = 0;
    int aot = 0;
    __Runtime_kload_split_cycles(&elf, &elf_n, &rst, &rst_n);
    __Runtime_kload_fill_cycles(&fill, &fill_n, &aot);
    __Runtime_launch_words(&mmio, &cp, ph, &bd_n, &rn, &miss);
    __Runtime_setup_split_cycles(&plan, &plan_n, &sync, &sync_n);
    printf(
        "[magika] DIAG per launch (%d launches): kload elf %.0f cyc (%u calls) rst %.0f fill %.0f aot=%d | words mmio "
        "%.0f ctrlpkt %.0f (kload %.0f bdcfg %.0f coreen %.0f startio %.0f) | plan %.0f cyc, sync_for_dev %.0f cyc "
        "(%u calls)\n",
        launches, (double)elf / launches, elf_n, (double)rst / launches, (double)fill / launches, aot,
        (double)mmio / launches, (double)cp / launches, (double)ph[0] / launches, (double)ph[1] / launches,
        (double)ph[2] / launches, (double)ph[3] / launches, (double)plan / launches, (double)sync / launches, sync_n);
}

#define MKH_NPOS 512
#define MKH_NCH 256
#define MKH_NOUT 512
#define MKH_K 1280
#define MKH_NVALID 508

// stage timing of the host prefix / tail (core 0, bench only): ticks per stage, enabled by g_mkh_prof
static int g_mkh_prof;
static unsigned long long g_mkh_t[8];
static XTime g_mkh_last;
#define MKH_PROF(i)                                                                                                    \
    do {                                                                                                               \
        if (g_mkh_prof) {                                                                                              \
            XTime _n;                                                                                                  \
            XTime_GetTime(&_n);                                                                                        \
            if ((i) > 0)                                                                                               \
                g_mkh_t[i] += _n - g_mkh_last;                                                                         \
            g_mkh_last = _n;                                                                                           \
        }                                                                                                              \
    } while (0)
static inline float mk_gelu(float x) { return 0.5f * x * (1.0f + tanhf(0.7978846f * (x + 0.044715f * x * x * x))); }

// b - a in ms; a negative difference (two reads of the generic timer reordered by the core) counts as 0
static double mk_ms(XTime a, XTime b) { return b > a ? 1.0 * (b - a) / COUNTS_PER_SECOND * 1000.0 : 0.0; }

// ---- fixed-point prefix: the same integer math as the kernel (and magika_ref.py prefix_fixed_q) ----
#define MKH_QZ 10
#define MKH_QG 10
#define MKH_IB 4160 // ids block: uint16 Tq row offsets x 2080
#define MKH_TB                                                                                                         \
    28096 // table block (20416 B; the rest is the cores' scratch): Tq | G | Bh | Bl (int16 x 520 positions, 512..519 =
          // 0) | E | rstab
#define MKH_TB_G (257 * 64)
#define MKH_TB_BH (MKH_TB_G + 520 * 2)
#define MKH_TB_BL (MKH_TB_BH + 520 * 2)
#define MKH_TB_E (MKH_TB_BL + 520 * 2)
#define MKH_TB_RS (MKH_TB_E + 64)

static inline int mk_tok(const uint16_t *feat, int i) { return feat[i]; }

// ~2^28 / sqrt(w), 15812 <= w < 2^32: the core's vectorised integer steps (magika_ref.py rsqrt_fixed)
static inline int64_t mk_rnd(int64_t v, int n) { return (v + (1LL << (n - 1))) >> n; }
static int32_t mk_rsqrt_fixed(uint32_t w) {
    int64_t W = ((int64_t)w + 1) >> 1;
    int s = 0;
    const int sh[4] = {16, 8, 4, 2};
    const int64_t bd[4] = {1LL << 15, 1LL << 23, 1LL << 27, 1LL << 29};
    for (int i = 0; i < 4; i++)
        if (W < bd[i]) {
            W <<= sh[i];
            s += sh[i] / 2;
        }
    const int64_t x = W >> 15;
    int64_t Y = x < 32768 ? 65536 - mk_rnd((x - 16384) * 19195, 14) : 46341 - mk_rnd((x - 32768) * 13573, 15);
    for (int it = 0; it < 2; it++) {
        const int64_t t = mk_rnd(x * Y, 16);
        const int64_t u = mk_rnd(t * Y, 14);
        Y = mk_rnd(Y * (196608 - u), 17);
    }
    return (int32_t)mk_rnd(Y << s, 3);
}
static inline int32_t mk_sat(int64_t v, int64_t lo, int64_t hi) { return (int32_t)(v < lo ? lo : v > hi ? hi : v); }

// bytes (2048 tokens, 256 = padding) -> x_q[512][256] int8, integer only
static void mk_fx_prefix(const uint16_t *feat, int8_t *xq) {
    static int32_t S1[MKH_NCH], S2[MKH_NCH], M[MKH_NCH], R[MKH_NCH];
    for (int c = 0; c < MKH_NCH; c++)
        S1[c] = S2[c] = 0;
    for (int p = 0; p < MKH_NPOS; p++)
        for (int j = 0; j < 4; j++) {
            const int8_t *t = mkd_tq + mk_tok(feat, 4 * p + j) * 64;
            for (int d = 0; d < 64; d++) {
                S1[j * 64 + d] += t[d];
                S2[j * 64 + d] += t[d] * t[d];
            }
        }
    int32_t Rmax = 0;
    for (int c = 0; c < MKH_NCH; c++) {
        M[c] = (S1[c] + 2) >> 2; // 128 x mean
        const uint32_t a = (uint32_t)S1[c] < 0x80000000u ? (uint32_t)S1[c] : (uint32_t)(-S1[c]);
        const uint32_t V = 512u * (uint32_t)S2[c] - a * a;
        R[c] = mk_rsqrt_fixed(V + (uint32_t)MKD_E);
        Rmax = R[c] > Rmax ? R[c] : Rmax;
    }
    int k = 0; // per-file shift: int16 multipliers R16 = round(R / 2^k)
    while (((Rmax + ((1 << k) >> 1)) >> k) > 32767)
        k++;
    for (int c = 0; c < MKH_NCH; c++) {
        R[c] = (R[c] + ((1 << k) >> 1)) >> k; // R16
        M[c] = (M[c] * R[c] + 64) >> 7;       // MRp = round(M R16 / 128)
    }
    const int sh = 16 - k;
    for (int p = 0; p < MKH_NPOS; p++)
        for (int j = 0; j < 4; j++) {
            const int8_t *t = mkd_tq + mk_tok(feat, 4 * p + j) * 64;
            for (int d = 0; d < 64; d++) {
                const int c = j * 64 + d;
                const int32_t z = mk_sat(((int64_t)t[d] * R[c] - M[c] + (1 << (sh - 8))) >> (sh - 7), -32768, 32767);
                const int64_t x =
                    ((int64_t)z * mkd_G[p] + mkd_B[p] + (1 << (MKH_QZ + MKH_QG - 1))) >> (MKH_QZ + MKH_QG);
                xq[p * MKH_NCH + c] = (int8_t)mk_sat(x, -128, 127);
            }
        }
}

// The ids block of one file: its 2048 tokens (256 = padding) as uint16 Tq row offsets (token x 64), plus 32 padding
// tokens for positions 512..519 (the last round's unused rows): 4160 bytes.
static void mk_pack_ids(const uint16_t *feat, int8_t *dst) {
    uint16_t *o = (uint16_t *)dst;
    for (int i = 0; i < 2048; i++)
        o[i] = (uint16_t)(feat[i] << 6);
    for (int i = 2048; i < 2080; i++)
        o[i] = 256 << 6;
}

static void mk_pack_table(int8_t *dst) {
    memset(dst, 0, MKH_TB);
    memcpy(dst, mkd_tq, 257 * 64);
    memcpy(dst + MKH_TB_G, mkd_G, 512 * 2);
    for (int p = 0; p < 512; p++) { // B = 16384 Bh + Bl exactly (Bl in [0, 16384))
        const int16_t bh = (int16_t)(mkd_B[p] >> 14), bl = (int16_t)(mkd_B[p] & 16383);
        memcpy(dst + MKH_TB_BH + 2 * p, &bh, 2);
        memcpy(dst + MKH_TB_BL + 2 * p, &bl, 2);
    }
    const int32_t e = MKD_E;
    memcpy(dst + MKH_TB_E, &e, 4);
    memcpy(dst + MKH_TB_RS, mkd_rstab, 193 * 4);
}

// The 32 weight slabs: slab S holds output channels 16 S .. 16 S + 15, B tiles [nb 2][cb 32][t 5][k 8][n 8]:
// tile (nb, cb, t) row k = input channel 8 cb + k at tap t, column n = output channel 16 S + 8 nb + n.
static void mk_pack_slab16(const int8_t *wq, int S, int8_t *dst) {
    for (int nb = 0; nb < 2; nb++)
        for (int cb = 0; cb < 32; cb++)
            for (int t = 0; t < 5; t++)
                for (int k = 0; k < 8; k++)
                    for (int n = 0; n < 8; n++)
                        dst[(((nb * 32 + cb) * 5 + t) * 8 + k) * 8 + n] =
                            wq[(S * 16 + nb * 8 + n) * MKH_K + t * MKH_NCH + cb * 8 + k];
}

static inline int32_t mk_dot1280(const int8_t *a, const int8_t *b) {
#if defined(__aarch64__)
    int32x4_t acc = vdupq_n_s32(0);
    for (int k = 0; k < MKH_K; k += 16) {
        const int8x16_t va = vld1q_s8(a + k), vb = vld1q_s8(b + k);
        acc = vpadalq_s16(acc, vmull_s8(vget_low_s8(va), vget_low_s8(vb)));
        acc = vpadalq_s16(acc, vmull_high_s8(va, vb));
    }
    return vaddvq_s32(acc);
#else
    int32_t s = 0;
    for (int k = 0; k < MKH_K; k++)
        s += (int32_t)a[k] * (int32_t)b[k];
    return s;
#endif
}

// mm[0..511] = max over positions, mm[512..1023] = min (window of position p = xq[p*256 .. p*256+1279])
static void mk_ref_maxmin(const int8_t *xq, const int8_t *wq, int32_t *mm) {
    for (int o = 0; o < MKH_NOUT; o++) {
        int32_t mx = INT32_MIN, mn = INT32_MAX;
        for (int p = 0; p < MKH_NVALID; p++) {
            const int32_t v = mk_dot1280(xq + p * MKH_NCH, wq + o * MKH_K);
            mx = v > mx ? v : mx;
            mn = v < mn ? v : mn;
        }
        mm[o] = mx;
        mm[MKH_NOUT + o] = mn;
    }
}

// max / min accumulators -> label index; *score = its softmax probability.
static int mk_tail(const int32_t *mm, float sx, float *score) {
    static float h[MKH_NOUT], logit[214];
    float mean = 0.0f, sq = 0.0f;
    for (int o = 0; o < MKH_NOUT; o++) {
        const float s = sx * mkd_sw[o];
        const float a = mk_gelu((float)mm[o] * s + mkd_conv_b[o]);
        const float b = mk_gelu((float)mm[MKH_NOUT + o] * s + mkd_conv_b[o]);
        h[o] = a > b ? a : b;
        mean += h[o];
        sq += h[o] * h[o];
    }
    mean *= 1.0f / MKH_NOUT;
    float var = sq * (1.0f / MKH_NOUT) - mean * mean;
    var = var > 0.0f ? var : 0.0f;
    const float rstd = 1.0f / sqrtf(var + 1e-6f);
    for (int o = 0; o < MKH_NOUT; o++)
        h[o] = (h[o] - mean) * rstd * mkd_ln1_g[o] + mkd_ln1_b[o];
    for (int j = 0; j < 214; j++)
        logit[j] = mkd_dense_b[j];
    for (int o = 0; o < MKH_NOUT; o++)
        for (int j = 0; j < 214; j++)
            logit[j] += h[o] * mkd_dense_w[o * 214 + j];
    int best = 0;
    for (int j = 1; j < 214; j++)
        best = logit[j] > logit[best] ? j : best;
    float z = 0.0f;
    for (int j = 0; j < 214; j++)
        z += expf(logit[j] - logit[best]);
    *score = 1.0f / z;
    return best;
}

// ---- the tail, NEON (what the E2E pipeline runs): same math as mk_tail, vectorised ----
// GELU(x) = 0.5 x (1 + tanh(u)) = x / (1 + exp(-2u)), u = 0.7978846 (x + 0.044715 x^3); exp by Cody-Waite + Cephes
// polynomial (relative error ~1e-7). The dense weights are copied once into a 216-column padded array.
#define MKH_NL 214
#define MKH_NLP 216
static float mkh_scale[MKH_NOUT];
static float mkh_dw[MKH_NOUT * MKH_NLP] __attribute__((aligned(64)));
static float mkh_db[MKH_NLP] __attribute__((aligned(64)));
// int8 dense weights for sdot: [column block 54][o4 128][4 columns][4 rows] (columns 214, 215 zero), scales per column
static int8_t mkh_dw8[(MKH_NLP / 4) * 128 * 16] __attribute__((aligned(64)));
static float mkh_dws[MKH_NLP] __attribute__((aligned(64)));
static void mk_tail_init(float sx) {
    for (int o = 0; o < MKH_NOUT; o++) {
        mkh_scale[o] = sx * mkd_sw[o];
        for (int j = 0; j < MKH_NLP; j++)
            mkh_dw[o * MKH_NLP + j] = j < MKH_NL ? mkd_dense_w[o * MKH_NL + j] : 0.0f;
    }
    for (int j = 0; j < MKH_NLP; j++)
        mkh_db[j] = j < MKH_NL ? mkd_dense_b[j] : -1e30f;
    for (int j = 0; j < MKH_NLP; j++) {
        mkh_dws[j] = j < MKH_NL ? mkd_dws[j] : 0.0f;
        for (int o = 0; o < MKH_NOUT; o++)
            mkh_dw8[(((size_t)(j / 4) * 128 + o / 4) * 4 + j % 4) * 4 + o % 4] =
                j < MKH_NL ? mkd_dw8[o * MKH_NL + j] : 0;
    }
}
#if defined(__aarch64__)
static inline float32x4_t mk_exp4(float32x4_t x) {
    x = vminq_f32(vmaxq_f32(x, vdupq_n_f32(-87.0f)), vdupq_n_f32(88.0f));
    const float32x4_t n = vrndnq_f32(vmulq_n_f32(x, 1.44269504088896341f));
    float32x4_t r = vfmsq_f32(x, n, vdupq_n_f32(0.693359375f));
    r = vfmsq_f32(r, n, vdupq_n_f32(-2.12194440e-4f));
    float32x4_t p = vdupq_n_f32(1.9875691500e-4f);
    p = vfmaq_f32(vdupq_n_f32(1.3981999507e-3f), p, r);
    p = vfmaq_f32(vdupq_n_f32(8.3334519073e-3f), p, r);
    p = vfmaq_f32(vdupq_n_f32(4.1665795894e-2f), p, r);
    p = vfmaq_f32(vdupq_n_f32(1.6666665459e-1f), p, r);
    p = vfmaq_f32(vdupq_n_f32(5.0000001201e-1f), p, r);
    const float32x4_t y = vaddq_f32(vfmaq_f32(r, vmulq_f32(p, r), r), vdupq_n_f32(1.0f));
    const int32x4_t e = vshlq_n_s32(vaddq_s32(vcvtq_s32_f32(n), vdupq_n_s32(127)), 23);
    return vmulq_f32(y, vreinterpretq_f32_s32(e));
}
static inline float32x4_t mk_gelu4(float32x4_t x) {
    const float32x4_t x3 = vmulq_f32(vmulq_f32(x, x), x);
    const float32x4_t u = vmulq_n_f32(vfmaq_n_f32(x, x3, 0.044715f), 0.7978846f);
    return vdivq_f32(x, vaddq_f32(vdupq_n_f32(1.0f), mk_exp4(vmulq_n_f32(u, -2.0f))));
}
static inline float mk_hsum4(float32x4_t v) { return vaddvq_f32(v); }
#endif
// mm[0..511] = max, mm[512..1023] = min of the conv accumulators -> label index (*score = its probability)
static int mk_tail_fast_sc(const int32_t *mm, float *score, float *h, float *lg);
static int mk_tail_fast(const int32_t *mm, float *score) {
    static float h[MKH_NOUT] __attribute__((aligned(64))), lg[MKH_NLP] __attribute__((aligned(64)));
    return mk_tail_fast_sc(mm, score, h, lg);
}
static int mk_tail_fast_sc(const int32_t *mm, float *score, float *h, float *lg) {
#if defined(__aarch64__)
    float32x4_t s1 = vdupq_n_f32(0.0f), s2 = vdupq_n_f32(0.0f);
    for (int o = 0; o < MKH_NOUT; o += 4) {
        const float32x4_t sc = vld1q_f32(mkh_scale + o), b = vld1q_f32(mkd_conv_b + o);
        const float32x4_t za = vfmaq_f32(b, vcvtq_f32_s32(vld1q_s32(mm + o)), sc);
        const float32x4_t zb = vfmaq_f32(b, vcvtq_f32_s32(vld1q_s32(mm + MKH_NOUT + o)), sc);
        const float32x4_t ga = mk_gelu4(za);
        // GELU(z) < 0 only for z < 0, and it increases for z >= 0: when every max is >= 0, max(GELU) = GELU(max)
        const float32x4_t hv = vminvq_f32(za) >= 0.0f ? ga : vmaxq_f32(ga, mk_gelu4(zb));
        vst1q_f32(h + o, hv);
        s1 = vaddq_f32(s1, hv);
        s2 = vfmaq_f32(s2, hv, hv);
    }
    const float mean = mk_hsum4(s1) * (1.0f / MKH_NOUT);
    float var = mk_hsum4(s2) * (1.0f / MKH_NOUT) - mean * mean;
    var = var > 0.0f ? var : 0.0f;
    const float rstd = 1.0f / sqrtf(var + 1e-6f);
    for (int o = 0; o < MKH_NOUT; o += 4) {
        const float32x4_t v = vmulq_n_f32(vsubq_f32(vld1q_f32(h + o), vdupq_n_f32(mean)), rstd);
        vst1q_f32(h + o, vfmaq_f32(vld1q_f32(mkd_ln1_b + o), v, vld1q_f32(mkd_ln1_g + o)));
    }
    MKH_PROF(6);
#if defined(__ARM_FEATURE_DOTPROD)
    // Dense 512 -> 214 in int8 (magika_ref.py: same top-1 on test 286/286 and calib 423/426): y_q = rint(y / sy),
    // sy = max|y| / 127, logits = sy sWd[j] sum_o y_q[o] Wd8[o][j] + b[j]; sdot, 4 output columns x 4 rows per lane.
    {
        float m = 0.0f;
        for (int o = 0; o < MKH_NOUT; o++)
            m = fabsf(h[o]) > m ? fabsf(h[o]) : m;
        const float sy = m > 0.0f ? m / 127.0f : 1.0f, inv = 1.0f / sy;
        int8_t yq[MKH_NOUT] __attribute__((aligned(16)));
        for (int o = 0; o < MKH_NOUT; o += 4) {
            const int32x4_t v = vcvtnq_s32_f32(vmulq_n_f32(vld1q_f32(h + o), inv));
            const int16x4_t v16 = vqmovn_s32(v);
            const int8x8_t v8 = vqmovn_s16(vcombine_s16(v16, v16));
            vst1_lane_s32((int32_t *)(yq + o), vreinterpret_s32_s8(v8), 0);
        }
        for (int jb = 0; jb < MKH_NLP / 4; jb += 6) { // 6 column blocks of 4 at a time
            const int nb = MKH_NLP / 4 - jb < 6 ? MKH_NLP / 4 - jb : 6;
            int32x4_t acc[6];
            for (int q = 0; q < 6; q++)
                acc[q] = vdupq_n_s32(0);
            const int8_t *w = mkh_dw8 + (size_t)jb * 128 * 16;
            for (int o16 = 0; o16 < MKH_NOUT; o16 += 16) {
                const int8x16_t yv = vld1q_s8(yq + o16);
                const int o4 = o16 / 4;
                for (int q = 0; q < nb; q++) {
                    const int8_t *wq = w + ((size_t)q * 128 + o4) * 16;
                    acc[q] = vdotq_laneq_s32(acc[q], vld1q_s8(wq), yv, 0);
                    acc[q] = vdotq_laneq_s32(acc[q], vld1q_s8(wq + 16), yv, 1);
                    acc[q] = vdotq_laneq_s32(acc[q], vld1q_s8(wq + 32), yv, 2);
                    acc[q] = vdotq_laneq_s32(acc[q], vld1q_s8(wq + 48), yv, 3);
                }
            }
            for (int q = 0; q < nb; q++) {
                const int j0 = (jb + q) * 4;
                vst1q_f32(lg + j0, vfmaq_f32(vld1q_f32(mkh_db + j0), vcvtq_f32_s32(acc[q]),
                                             vmulq_n_f32(vld1q_f32(mkh_dws + j0), sy)));
            }
        }
    }
#else
    for (int q0 = 0; q0 < MKH_NLP; q0 += 24) { // 6 accumulators x 4 columns per pass over the 512 rows
        const int nq = (MKH_NLP - q0) < 24 ? (MKH_NLP - q0) / 4 : 6;
        float32x4_t a0 = vld1q_f32(mkh_db + q0), a1 = a0, a2 = a0, a3 = a0, a4 = a0, a5 = a0;
        if (nq > 1)
            a1 = vld1q_f32(mkh_db + q0 + 4);
        if (nq > 2)
            a2 = vld1q_f32(mkh_db + q0 + 8);
        if (nq > 3)
            a3 = vld1q_f32(mkh_db + q0 + 12);
        if (nq > 4)
            a4 = vld1q_f32(mkh_db + q0 + 16);
        if (nq > 5)
            a5 = vld1q_f32(mkh_db + q0 + 20);
        const float *w = mkh_dw + q0;
        if (nq == 6) {
            for (int o = 0; o < MKH_NOUT; o++, w += MKH_NLP) {
                const float hv = h[o];
                a0 = vfmaq_n_f32(a0, vld1q_f32(w), hv);
                a1 = vfmaq_n_f32(a1, vld1q_f32(w + 4), hv);
                a2 = vfmaq_n_f32(a2, vld1q_f32(w + 8), hv);
                a3 = vfmaq_n_f32(a3, vld1q_f32(w + 12), hv);
                a4 = vfmaq_n_f32(a4, vld1q_f32(w + 16), hv);
                a5 = vfmaq_n_f32(a5, vld1q_f32(w + 20), hv);
            }
        } else {
            for (int o = 0; o < MKH_NOUT; o++, w += MKH_NLP) {
                const float hv = h[o];
                a0 = vfmaq_n_f32(a0, vld1q_f32(w), hv);
                if (nq > 1)
                    a1 = vfmaq_n_f32(a1, vld1q_f32(w + 4), hv);
                if (nq > 2)
                    a2 = vfmaq_n_f32(a2, vld1q_f32(w + 8), hv);
                if (nq > 3)
                    a3 = vfmaq_n_f32(a3, vld1q_f32(w + 12), hv);
                if (nq > 4)
                    a4 = vfmaq_n_f32(a4, vld1q_f32(w + 16), hv);
            }
        }
        vst1q_f32(lg + q0, a0);
        if (nq > 1)
            vst1q_f32(lg + q0 + 4, a1);
        if (nq > 2)
            vst1q_f32(lg + q0 + 8, a2);
        if (nq > 3)
            vst1q_f32(lg + q0 + 12, a3);
        if (nq > 4)
            vst1q_f32(lg + q0 + 16, a4);
        if (nq > 5)
            vst1q_f32(lg + q0 + 20, a5);
    }
#endif
    int best = 0;
    for (int j = 1; j < MKH_NL; j++)
        best = lg[j] > lg[best] ? j : best;
    float32x4_t se = vdupq_n_f32(0.0f);
    for (int j = 0; j < MKH_NLP; j += 4)
        se = vaddq_f32(se, mk_exp4(vsubq_f32(vld1q_f32(lg + j), vdupq_n_f32(lg[best]))));
    *score = 1.0f / mk_hsum4(se); // padded columns are -1e30: exp -> 0
    MKH_PROF(7);
    return best;
#else
    return mk_tail(mm, MKD_SX, score);
#endif
}

// ---- MK_PREFIX_HOST: the prefix on the A78 (NEON), magika_ref.py prefix_host_q ----
// Statistics from per-j token histograms (S1 = sum_v h[v] Tq[v], S2 = sum_v h[v] Tq[v]^2), the same integer rsqrt / R16
// / MRp as the cores, z = sat16((t R16 - MRp) >> (9 - k)) once per used (j, token value), then per position
// x = sat8(rshr1(sat16(vqrdmulh(z, G2[p]) + B2[p]))) and the AIE input layout (rounds of [32 cb][24 rows][8 ch]).
#define MKH_RB 6144
static int16_t mkh_t16[257 * 64] __attribute__((aligned(64)));
// per-core scratch of the host prefix and tail (several A78 cores run them at once)
struct mk_scratch {
    int16_t zt[4][257][64] __attribute__((aligned(64)));
    int8_t xq[512 * 256] __attribute__((aligned(64)));
    uint16_t h[4][257];
    uint16_t h4[4][4][257];
    int32_t S1[256] __attribute__((aligned(64))), S2[256] __attribute__((aligned(64))), R[256], MRp[256];
    int16_t R16[256] __attribute__((aligned(64)));
    float th[512] __attribute__((aligned(64))), lg[216] __attribute__((aligned(64)));
    int32_t mm[1024] __attribute__((aligned(64)));
};
static void mk_hp_init(void) {
    for (int i = 0; i < 257 * 64; i++)
        mkh_t16[i] = mkd_tq[i];
}
static void mk_hp_prefix(const uint16_t *feat, int8_t *xq /* [512][256] */, struct mk_scratch *sc) {
    uint16_t(*h)[257] = sc->h;
    int32_t *S1 = sc->S1, *S2 = sc->S2, *MRp = sc->MRp, *R = sc->R;
    int16_t *R16 = sc->R16;
    int16_t(*mkh_zt)[257][64] = sc->zt;
    MKH_PROF(0);
    memset(h, 0, sizeof(sc->h));
    { // 4 sub-histograms per j (position mod 4): repeated bytes do not chain one counter's store -> load
        uint16_t(*h4)[4][257] = sc->h4;
        memset(h4, 0, sizeof(sc->h4));
        for (int i = 0; i < 2048; i++)
            h4[(i >> 2) & 3][i & 3][feat[i]]++;
        for (int j = 0; j < 4; j++)
            for (int v = 0; v < 257; v++)
                h[j][v] = (uint16_t)(h4[0][j][v] + h4[1][j][v] + h4[2][j][v] + h4[3][j][v]);
    }
#if defined(__aarch64__)
    for (int j = 0; j < 4; j++) {
        uint16_t vl[257];
        int16_t nl[257];
        int nu = 0;
        for (int v = 0; v < 257; v++) { // the token values present in group j, once
            vl[nu] = (uint16_t)v;
            nl[nu] = (int16_t)h[j][v];
            nu += h[j][v] != 0;
        }
        for (int half = 0; half < 2; half++) {
            int32x4_t a[8], b[8];
            for (int q = 0; q < 8; q++)
                a[q] = vdupq_n_s32(0), b[q] = vdupq_n_s32(0);
            for (int u = 0; u < nu; u++) {
                const int16_t n = nl[u];
                const int16_t *t = mkh_t16 + vl[u] * 64 + half * 32, *t2 = mkd_t2 + vl[u] * 64 + half * 32;
                for (int q = 0; q < 4; q++) {
                    const int16x8_t tv = vld1q_s16(t + 8 * q), t2v = vld1q_s16(t2 + 8 * q);
                    a[2 * q] = vmlal_n_s16(a[2 * q], vget_low_s16(tv), n);
                    a[2 * q + 1] = vmlal_high_n_s16(a[2 * q + 1], tv, n);
                    b[2 * q] = vmlal_n_s16(b[2 * q], vget_low_s16(t2v), n);
                    b[2 * q + 1] = vmlal_high_n_s16(b[2 * q + 1], t2v, n);
                }
            }
            for (int q = 0; q < 8; q++) {
                vst1q_s32(S1 + j * 64 + half * 32 + 4 * q, a[q]);
                vst1q_s32(S2 + j * 64 + half * 32 + 4 * q, b[q]);
            }
        }
    }
#else
    for (int c = 0; c < 256; c++) {
        S1[c] = S2[c] = 0;
        for (int v = 0; v < 257; v++) {
            S1[c] += h[c / 64][v] * mkh_t16[v * 64 + c % 64];
            S2[c] += h[c / 64][v] * mkd_t2[v * 64 + c % 64];
        }
    }
#endif
    MKH_PROF(1);
    int32_t Rmax = 0;
    for (int c = 0; c < 256; c++) {
        MRp[c] = (S1[c] + 2) >> 2;
        const uint32_t a = (uint32_t)S1[c] < 0x80000000u ? (uint32_t)S1[c] : (uint32_t)(-S1[c]);
        R[c] = mk_rsqrt_fixed(512u * (uint32_t)S2[c] - a * a + (uint32_t)MKD_E);
        Rmax = R[c] > Rmax ? R[c] : Rmax;
    }
    int k = 0;
    while (((Rmax + ((1 << k) >> 1)) >> k) > 32767)
        k++;
    for (int c = 0; c < 256; c++) {
        R16[c] = (int16_t)((R[c] + ((1 << k) >> 1)) >> k);
        MRp[c] = (MRp[c] * R16[c] + 64) >> 7;
    }
    MKH_PROF(2);
    const int zsh = 9 - k;
#if defined(__aarch64__)
    const int32x4_t nsh = vdupq_n_s32(-zsh);
    for (int j = 0; j < 4; j++)
        for (int v = 0; v < 257; v++) {
            if (!h[j][v])
                continue;
            for (int q = 0; q < 8; q++) {
                const int16x8_t tv = vld1q_s16(mkh_t16 + v * 64 + 8 * q), rv = vld1q_s16(R16 + j * 64 + 8 * q);
                int32x4_t lo =
                    vsubq_s32(vmull_s16(vget_low_s16(tv), vget_low_s16(rv)), vld1q_s32(MRp + j * 64 + 8 * q));
                int32x4_t hi = vsubq_s32(vmull_high_s16(tv, rv), vld1q_s32(MRp + j * 64 + 8 * q + 4));
                lo = vrshlq_s32(lo, nsh), hi = vrshlq_s32(hi, nsh);
                vst1q_s16(mkh_zt[j][v] + 8 * q, vcombine_s16(vqmovn_s32(lo), vqmovn_s32(hi)));
            }
        }
    MKH_PROF(3);
    for (int p = 0; p < 512; p++) {
        const int16x8_t gv = vdupq_n_s16(mkd_G2[p]);
        const int16x8_t bb = vdupq_n_s16(mkd_B2[p]);
        const int16_t *z0 = mkh_zt[0][feat[4 * p]], *z1 = mkh_zt[1][feat[4 * p + 1]];
        const int16_t *z2 = mkh_zt[2][feat[4 * p + 2]], *z3 = mkh_zt[3][feat[4 * p + 3]];
        const int16_t *zr[4] = {z0, z1, z2, z3};
        int8_t *o = xq + p * 256;
        for (int j = 0; j < 4; j++) {
            const int16_t *z = zr[j];
            // sat16(B2 + rdmulh(z, G2)) in one SQRDMLAH: identical to the two-step form (|rdmulh| <= 1186 here)
            const int16x8_t y0 = vqrdmlahq_s16(bb, vld1q_s16(z), gv), y1 = vqrdmlahq_s16(bb, vld1q_s16(z + 8), gv);
            const int16x8_t y2 = vqrdmlahq_s16(bb, vld1q_s16(z + 16), gv),
                            y3 = vqrdmlahq_s16(bb, vld1q_s16(z + 24), gv);
            const int16x8_t y4 = vqrdmlahq_s16(bb, vld1q_s16(z + 32), gv),
                            y5 = vqrdmlahq_s16(bb, vld1q_s16(z + 40), gv);
            const int16x8_t y6 = vqrdmlahq_s16(bb, vld1q_s16(z + 48), gv),
                            y7 = vqrdmlahq_s16(bb, vld1q_s16(z + 56), gv);
            vst1q_s8(o + j * 64, vqrshrn_high_n_s16(vqrshrn_n_s16(y0, 1), y1, 1));
            vst1q_s8(o + j * 64 + 16, vqrshrn_high_n_s16(vqrshrn_n_s16(y2, 1), y3, 1));
            vst1q_s8(o + j * 64 + 32, vqrshrn_high_n_s16(vqrshrn_n_s16(y4, 1), y5, 1));
            vst1q_s8(o + j * 64 + 48, vqrshrn_high_n_s16(vqrshrn_n_s16(y6, 1), y7, 1));
        }
    }
#else
    for (int p = 0; p < 512; p++)
        for (int c = 0; c < 256; c++) {
            const int j = c / 64, d = c % 64;
            const int t = mkh_t16[feat[4 * p + j] * 64 + d];
            int64_t zz = ((int64_t)t * R16[c] - MRp[c] + (1 << (zsh - 1))) >> zsh;
            zz = zz < -32768 ? -32768 : zz > 32767 ? 32767 : zz;
            int64_t y = (2 * zz * mkd_G2[p] + (1 << 15)) >> 16;
            y = y < -32768 ? -32768 : y > 32767 ? 32767 : y;
            y += mkd_B2[p];
            y = y < -32768 ? -32768 : y > 32767 ? 32767 : y;
            y = (y + 1) >> 1;
            xq[p * 256 + c] = (int8_t)(y < -128 ? -128 : y > 127 ? 127 : y);
        }
#endif
    MKH_PROF(4);
}
// One file's 32 AIE input rounds (32 x 6144 B, written in 16-byte pieces straight into the launch buffer): round b =
// input rows s0 .. s0 + 19 (s0 = min(16 b, 492)) as [32 channel blocks][24 rows][8 channels] (rows 20..23 unwritten).
static void mk_hp_pack(const int8_t *xq, int8_t *dst) {
    for (int b = 0; b < 32; b++) {
        const int s0 = 16 * b < 492 ? 16 * b : 492;
        for (int cb = 0; cb < 32; cb++) {
            int8_t *d = dst + (b * 32 + cb) * 192;
            const int8_t *x = xq + s0 * 256 + cb * 8;
#if defined(__aarch64__)
            for (int r = 0; r < 20; r += 2)
                vst1q_s8(d + 8 * r, vcombine_s8(vld1_s8(x + r * 256), vld1_s8(x + (r + 1) * 256)));
                // rows 20..23 only feed the unused shifted rows of the last M block: not written
#else
            for (int r = 0; r < 24; r++)
                for (int i = 0; i < 8; i++)
                    d[r * 8 + i] = r < 20 ? x[r * 256 + i] : 0;
#endif
        }
    }
}
// Weight slab S of `sc` (32 or 16) output channels for the host-prefix kernel: B tiles [nb sc/8][cb 32][t 5][8 k][8 n].
static void mk_pack_slab(const int8_t *wq, int S, int sc, int8_t *dst) {
    for (int nb = 0; nb < sc / 8; nb++)
        for (int cb = 0; cb < 32; cb++)
            for (int t = 0; t < 5; t++)
                for (int k = 0; k < 8; k++)
                    for (int n = 0; n < 8; n++)
                        dst[(((nb * 32 + cb) * 5 + t) * 8 + k) * 8 + n] =
                            wq[(S * sc + nb * 8 + n) * MKH_K + t * MKH_NCH + cb * 8 + k];
}

#endif // MAGIKA_HOST_H
