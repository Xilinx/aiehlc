/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* See qwen_attn_aie.h. */
#include "qwen_attn_aie.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

void qw_dcache_invalidate(intptr_t adr, intptr_t len);
void qw_dcache_flush(intptr_t adr, intptr_t len);

#define UNIT 64
#define NUNIT (QT_LAUNCH_BYTES / UNIT)
#define CORE_CHUNKS 32 /* chunks per core per launch (4 x 8 mesh: 8 row blocks x 4) */

int qt_init(qt_ctx *t, qa_ctx *a, void *mem, int layers, int ctx, void (*arrange)(int, const void *, void *)) {
    memset(t, 0, sizeof *t);
    t->a = a, t->kv = (int8_t *)mem, t->layers = layers, t->max_launch = (ctx + QT_SPAN - 1) / QT_SPAN;
    t->map = (uint32_t *)malloc(NUNIT * sizeof(uint32_t));
    t->synced = (int *)calloc((size_t)layers, sizeof(int));
    uint32_t *src = (uint32_t *)aligned_alloc(64, QT_LAUNCH_BYTES),
             *dst = (uint32_t *)aligned_alloc(64, QT_LAUNCH_BYTES);
    if (!t->map || !t->synced || !src || !dst)
        return -1;
    for (size_t i = 0; i < QT_LAUNCH_BYTES / 4; i++)
        src[i] = (uint32_t)(i / (UNIT / 4));
    memset(dst, 0xff, QT_LAUNCH_BYTES);
    arrange(0, src, dst);
    memset(t->map, 0xff, NUNIT * sizeof(uint32_t));
    int bad = 0;
    for (size_t u = 0; u < NUNIT && !bad; u++) {
        const uint32_t id = dst[u * (UNIT / 4)];
        for (int k = 1; k < UNIT / 4; k++)
            bad |= dst[u * (UNIT / 4) + k] != id;
        if (bad || id >= NUNIT || t->map[id] != 0xffffffffu)
            bad = 1;
        else
            t->map[id] = (uint32_t)u;
    }
    free(src), free(dst);
    memset(t->kv, 0, (size_t)layers * t->max_launch * QT_LAUNCH_BYTES);
    qw_dcache_flush((intptr_t)t->kv, (intptr_t)((size_t)layers * t->max_launch * QT_LAUNCH_BYTES));
    return bad ? -1 : 0;
}

/* the address of byte `off` (inside one 64-byte unit) of core c's chunk ci in a launch buffer */
static inline int8_t *at(const qt_ctx *t, int8_t *launch, int c, int ci, int off) {
    const size_t nat = ((size_t)c * CORE_CHUNKS + ci) * QW_CHUNK_BYTES + off;
    return launch + (size_t)t->map[nat / UNIT] * UNIT + nat % UNIT;
}

/* x as int8 x mult x 2^e with the smallest e that holds it; returns e << 23 (what the kernel adds to a float's
 * exponent field) */
static int32_t quant8(const float *x, int8_t *q, float mult) {
    float a = 0;
    for (int i = 0; i < QT_D; i++) {
        const float v = fabsf(x[i]);
        a = v > a ? v : a;
    }
    if (!(a > 0)) {
        memset(q, 0, QT_D);
        return -100 * (1 << 23);
    }
    int e;
    const float mant = frexpf(a / (127.0f * mult), &e); /* a / (127 mult) = mant x 2^e, mant in [0.5, 1) */
    if (mant == 0.5f)
        e--;
    const float inv = 1.0f / ldexpf(mult, e);
    for (int i = 0; i < QT_D; i++) {
        const float v = x[i] * inv;
        q[i] = (int8_t)(v >= 0 ? (int)(v + 0.5f) : -(int)(-v + 0.5f));
    }
    return e * (1 << 23);
}

/* write one cache line back to DDR (the launches read the cache through the DMA) */
static inline void clean(const void *p) {
#ifdef __aarch64__
    __asm__ volatile("dc cvac, %0" : : "r"(p) : "memory");
#else
    (void)p;
#endif
}

void qt_put(qt_ctx *t, int layer, int s0, int s1, const float *kc, const float *vc) {
    const double t0 = t->a->now ? t->a->now() : 0;
    for (int s = s0; s < s1; s++) {
        int8_t *launch = t->kv + ((size_t)layer * t->max_launch + s / QT_SPAN) * QT_LAUNCH_BYTES;
        const int ci = s % QT_SPAN / QT_TOK, tk = s % QT_TOK, kg = (tk >> 3) * 2048;
        for (int j = 0; j < QT_KV; j++) {
            int8_t kq[QT_D], vq[QT_D];
            const int32_t ks = quant8(kc + ((size_t)s * QT_KV + j) * QT_D, kq, 1.0f);
            const int32_t vs = quant8(vc + ((size_t)s * QT_KV + j) * QT_D, vq, 1.0f);
            for (int c = j * 8; c < j * 8 + 8; c++) { /* the 4 query heads of K / V head j, two cores each */
                /* K: [group of 8 slots][16 blocks of 16 dims][dim][slot]; V: [32 blocks of 8 dims][slot][dim] */
                for (int u = 0; u < 2048 / UNIT; u++) { /* a unit holds 8 dims x 8 slots of K */
                    int8_t *ku = at(t, launch, c, ci, kg + u * UNIT);
                    for (int d = 0; d < 8; d++)
                        ku[d * 8 + (tk & 7)] = kq[u * 8 + d];
                }
                for (int db = 0; db < QT_D / 8; db++)
                    memcpy(at(t, launch, c, ci, 4096 + db * 128 + tk * 8), vq + db * 8, 8);
                ((int32_t *)at(t, launch, c, ci, 8192))[tk] = ks;
                ((int32_t *)at(t, launch, c, ci, 8192 + 64))[tk] = vs;
            }
        }
        /* the last slot of a group of 8 (or of this call): what the group's slots wrote goes back to DDR once --
         * the K units of the group, the V units of its half of every block, the exponents */
        if ((s & 7) == 7 || s == s1 - 1)
            for (int c = 0; c < 2 * QT_H; c++) {
                for (int u = 0; u < 2048 / UNIT; u++) {
                    clean(at(t, launch, c, ci, kg + u * UNIT));
                    clean(at(t, launch, c, ci, 4096 + u * 128 + (tk >> 3) * UNIT));
                }
                clean(at(t, launch, c, ci, 8192)), clean(at(t, launch, c, ci, 8192 + 64));
            }
    }
#ifdef __aarch64__
    __asm__ volatile("dsb sy" : : : "memory");
#endif
    if (t->a->now)
        t->put_s += t->a->now() - t0;
}

static void ref_core(const qt_ctx *t, int layer, int c, int L, const int8_t *qv, const int32_t *qe, const int *lim,
                     const int *extra, float *out) {
    float acc[2][QT_D], mrun[2] = {-1e30f, -1e30f}, srun[2][QT_TOK];
    int rref[2] = {-(1 << 20), -(1 << 20)};
    memset(acc, 0, sizeof acc), memset(srun, 0, sizeof srun);
    for (int l = 0; l < L; l++) {
        int8_t *launch = t->kv + ((size_t)layer * t->max_launch + l) * QT_LAUNCH_BYTES;
        for (int ci = 0; ci < CORE_CHUNKS; ci++) {
            const int32_t *ke = (const int32_t *)at(t, launch, c, ci, 8192),
                          *ve = (const int32_t *)at(t, launch, c, ci, 8192 + 64);
            const int slot0 = l * QT_SPAN + ci * QT_TOK;
            float f[2], back[2];
            int8_t wi[2][QT_TOK];
            for (int qi = 0; qi < 2; qi++) {
                float y[QT_TOK], mx = mrun[qi];
                for (int k = 0; k < QT_TOK; k++) {
                    y[k] = -1e30f;
                    if (!(slot0 + k < lim[qi] || slot0 + k == extra[qi]))
                        continue;
                    int32_t d = 0;
                    for (int db = 0; db < QT_D / 16; db++) {
                        const int8_t *kt = at(t, launch, c, ci, (k >> 3) * 2048 + db * 128);
                        for (int dd = 0; dd < 16; dd++)
                            d += kt[dd * 8 + (k & 7)] * qv[db * 64 + qi * 16 + dd];
                    }
                    y[k] = ldexpf((float)d, (ke[k] + qe[qi]) / (1 << 23)); /* the base-2 logit */
                    mx = y[k] > mx ? y[k] : mx;
                }
                mrun[qi] = mx;
                const int rn = mx > -1e29f ? (int)rintf(mx) : rref[qi];
                int dl = rn - rref[qi];
                dl = dl > 200 ? 200 : dl;
                rref[qi] = rn, f[qi] = ldexpf(1.0f, -dl);
                float wv[QT_TOK], wmax = 0;
                for (int k = 0; k < QT_TOK; k++) {
                    float tt = y[k] - (float)rn;
                    tt = tt < -100.0f ? -100.0f : tt;
                    const float n = rintf(tt), r = tt - n;
                    const float pr =
                        ldexpf(1.0f + r * (0.693147f + r * (0.240227f + r * (0.0555041f + r * 0.00961813f))), (int)n);
                    srun[qi][k] = srun[qi][k] * f[qi] + pr;
                    wv[k] = ldexpf(pr, ve[k] / (1 << 23));
                    wmax = wv[k] > wmax ? wv[k] : wmax;
                }
                int ex;
                (void)frexpf(wmax, &ex); /* wmax = m x 2^ex, m in [0.5, 1): its power of two is 2^(ex - 1) */
                back[qi] = ldexpf(1.0f, ex - 1 - 6);
                for (int k = 0; k < QT_TOK; k++) {
                    const int v = (int)rintf(ldexpf(wv[k], 6 - (ex - 1)));
                    wi[qi][k] = (int8_t)(v > 127 ? 127 : v);
                }
            }
            for (int qi = 0; qi < 2; qi++)
                for (int d = 0; d < QT_D; d++) {
                    int32_t a = 0;
                    const int8_t *vt = at(t, launch, c, ci, 4096 + (d >> 3) * 128);
                    for (int k = 0; k < QT_TOK; k++)
                        a += wi[qi][k] * vt[k * 8 + (d & 7)];
                    acc[qi][d] = acc[qi][d] * f[qi] + (float)a * back[qi];
                }
        }
    }
    for (int qi = 0; qi < 2; qi++) {
        float sum = 0;
        for (int k = 0; k < QT_TOK; k++)
            sum += srun[qi][k];
        const float inv = sum > 0 ? 1.0f / sum : 0.0f;
        for (int d = 0; d < QT_D; d++)
            out[qi * QT_D + d] = acc[qi][d] * inv;
    }
}

void qt_attend(qt_ctx *t, int layer, int nq, const float *q, const int *lim, const int *extra, float *out, int ref) {
    qa_ctx *a = t->a;
    const double t0 = a->now ? a->now() : 0;
    int8_t *x = a->xstage;
    uint32_t *hd = (uint32_t *)(x + 8192);
    int32_t *qs = (int32_t *)(x + 8192 + 64);
    int lims[QT_Q], extras[QT_Q], top = 0;
    memset(hd, 0, 512);
    for (int i = 0; i < QT_Q; i++) {
        lims[i] = i < nq ? lim[i] : 0, extras[i] = i < nq ? extra[i] : -1;
        top = lims[i] > top ? lims[i] : top;
        top = extras[i] + 1 > top ? extras[i] + 1 : top;
        hd[4 + i] = (uint32_t)lims[i], hd[8 + i] = (uint32_t)extras[i];
    }
    for (int h = 0; h < QT_H; h++) /* the head's queries: [16 blocks of 16 dims][4 queries][16] */
        for (int i = 0; i < QT_Q; i++) {
            int8_t *dst = x + (h < 8 ? h * 1024 : QA_XHALF + (h - 8) * 1024) + i * 16, qq[QT_D];
            if (i <
                nq) /* the step 2^e x sqrt(QT_D) / log2(e): the dot product x 2^(K e + this e) is the base-2 logit */
                qs[h * 4 + i] = quant8(q + ((size_t)i * QT_H + h) * QT_D, qq, 11.090355f);
            else
                memset(qq, 0, QT_D), qs[h * 4 + i] = 0;
            for (int db = 0; db < QT_D / 16; db++)
                memcpy(dst + db * 64, qq + db * 16, 16);
        }
    const int L = top > 0 ? (top + QT_SPAN - 1) / QT_SPAN : 1;
    hd[0] = QT_MAGIC;
    if (ref) {
        for (int c = 0; c < 2 * QT_H; c++) {
            float o[2 * QT_D];
            const int h = c >> 1, q0 = (c & 1) * 2;
            ref_core(t, layer, c, L, x + (h < 8 ? h * 1024 : QA_XHALF + (h - 8) * 1024) + q0 * 16, qs + h * 4 + q0,
                     lims + q0, extras + q0, o);
            for (int qi = 0; qi < 2; qi++)
                if (q0 + qi < nq)
                    memcpy(out + ((size_t)(q0 + qi) * QT_H + h) * QT_D, o + qi * QT_D, sizeof(float) * QT_D);
        }
        return;
    }
    const int ring = a->yring > 1 ? a->yring : 1, U = (QA_ROWS / 16) / a->ycores;
    const size_t coreb = (size_t)U * QA_M * 16 * sizeof(float);
    int par = 0;
    int xbytes = 0, xfast = 0;
    for (int l = 0; l < L; l++) {
        hd[1] = (l == 0 ? 1u : 0u) | (l == L - 1 ? 2u : 0u), hd[2] = (uint32_t)(l * QT_SPAN);
        if (l == 0) {
            xbytes = a->put_x(x, a->xbuf);
            /* the plan's x is whole copies of the block one after another? then a later launch only needs the
             * two header words of every copy */
            xfast = xbytes > 0 && xbytes % QA_XB == 0;
            for (int cp = 0; xfast && cp < xbytes / QA_XB; cp++)
                xfast = memcmp(a->xbuf + (size_t)cp * QA_XB + 8192, hd, 64) == 0;
            if (a->xcached)
                qw_dcache_flush((intptr_t)a->xbuf, xbytes);
        } else if (xfast) {
            for (int cp = 0; cp < xbytes / QA_XB; cp++) {
                uint32_t *h2 = (uint32_t *)(a->xbuf + (size_t)cp * QA_XB + 8192);
                h2[1] = hd[1], h2[2] = hd[2];
                if (a->xcached)
                    clean(h2);
            }
#ifdef __aarch64__
            __asm__ volatile("dsb sy" : : : "memory");
#endif
        } else {
            xbytes = a->put_x(x, a->xbuf);
            if (a->xcached)
                qw_dcache_flush((intptr_t)a->xbuf, xbytes);
        }
        const double t1 = a->now ? a->now() : 0;
        par = (int)(a->launches % ring);
        a->launch(t->kv + ((size_t)layer * t->max_launch + l) * QT_LAUNCH_BYTES, a->xbuf, (int8_t *)a->ybuf);
        a->launches++, t->launches++;
        if (a->now)
            t->aie_s += a->now() - t1;
    }
    for (int c = 0; c < 2 * QT_H; c++) { /* core c: head c / 2, queries (c % 2) x 2 .. */
        const float *y =
            (const float *)((const int8_t *)a->ybuf + (ring > 1 ? (size_t)(c * ring + par) : (size_t)c) * coreb);
        if (a->ycached)
            qw_dcache_invalidate((intptr_t)y, (intptr_t)coreb);
        for (int qi = 0; qi < 2; qi++) /* y: [32 blocks of 8 dims][2 queries][8] */
            if ((c & 1) * 2 + qi < nq)
                for (int db = 0; db < QT_D / 8; db++)
                    memcpy(out + ((size_t)((c & 1) * 2 + qi) * QT_H + (c >> 1)) * QT_D + db * 8, y + db * 16 + qi * 8,
                           sizeof(float) * 8);
    }
    if (a->now)
        t->x_s += a->now() - t0, t->x_s -= 0;
}
