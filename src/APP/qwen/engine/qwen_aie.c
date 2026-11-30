/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* See qwen_aie.h. The x quantization is qw_matmul_cpu's (per 64, absmax / 127, round half away from 0), so the
 * AIE path computes the same int32 group sums as the CPU reference. */
#include "qwen_aie.h"

#include <math.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif
#include <string.h>

/* the board app defines it (Xil_DCacheInvalidateRange); a weak no-op elsewhere */
__attribute__((weak)) void qw_dcache_invalidate(intptr_t adr, intptr_t len) { (void)adr, (void)len; }
/* the board app defines it (Xil_DCacheFlushRange); a weak no-op elsewhere */
__attribute__((weak)) void qw_dcache_flush(intptr_t adr, intptr_t len) { (void)adr, (void)len; }

/* the kernel's x: two halves of 32 K groups, each [32][4][QA_M][16] int8 then [32][QA_M] fp32 scales, repeated
 * `copies` times (one per mesh column). Only tokens m < n are written: the kernel computes all QA_M token
 * slots, but the glue reads back only the first n, so the other slots may hold anything. */
static void prep_groups(const float *x, int K, int n, int s, int8_t *xbuf, int copies, int g0, int g1);
void qa_prep_x(const float *x, int K, int n, int s, int8_t *xbuf, int copies) {
    prep_groups(x, K, n, s, xbuf, copies, 0, QA_K / 64);
}

/* K groups g0 .. g1 - 1 of qa_prep_x (groups are independent) */
static void prep_groups(const float *x, int K, int n, int s, int8_t *xbuf, int copies, int g0, int g1) {
    for (int m = 0; m < n; m++) {
        const float *xm = x + (size_t)m * K + (size_t)s * QA_K;
        for (int g = g0; g < g1; g++) {
            float a = 0;
#ifdef __aarch64__
            float32x4_t mx = vdupq_n_f32(0.0f);
            for (int k = 0; k < 64; k += 4)
                mx = vmaxq_f32(mx, vabsq_f32(vld1q_f32(xm + g * 64 + k)));
            a = vmaxvq_f32(mx);
#else
            for (int k = 0; k < 64; k++) {
                const float v = fabsf(xm[g * 64 + k]);
                a = v > a ? v : a;
            }
#endif
            const float inv = a > 0 ? 127.0f / a : 0.0f, sc = a / 127.0f;
            int8_t q[64] __attribute__((aligned(16)));
#ifdef __aarch64__ /* vcvtaq: round to nearest, ties away from zero -- the scalar rule below */
            for (int t = 0; t < 4; t++) {
                const float *p = xm + g * 64 + 16 * t;
                const int32x4_t i0 = vcvtaq_s32_f32(vmulq_n_f32(vld1q_f32(p), inv));
                const int32x4_t i1 = vcvtaq_s32_f32(vmulq_n_f32(vld1q_f32(p + 4), inv));
                const int32x4_t i2 = vcvtaq_s32_f32(vmulq_n_f32(vld1q_f32(p + 8), inv));
                const int32x4_t i3 = vcvtaq_s32_f32(vmulq_n_f32(vld1q_f32(p + 12), inv));
                const int16x8_t h0 = vcombine_s16(vqmovn_s32(i0), vqmovn_s32(i1));
                const int16x8_t h1 = vcombine_s16(vqmovn_s32(i2), vqmovn_s32(i3));
                vst1q_s8(q + 16 * t, vcombine_s8(vqmovn_s16(h0), vqmovn_s16(h1)));
            }
#else
            for (int k = 0; k < 64; k++) {
                const float v = xm[g * 64 + k] * inv;
                q[k] = (int8_t)(v >= 0 ? (int)(v + 0.5f) : -(int)(-v + 0.5f));
            }
#endif
            for (int c = 0; c < copies; c++) {
                int8_t *half = xbuf + (size_t)c * QA_XB + (g / 32) * QA_XHALF, *xt = half + (g % 32) * 4 * QA_M * 16;
                ((float *)(half + 32 * 4 * QA_M * 16))[(g % 32) * QA_M + m] = sc;
                for (int t = 0; t < 4; t++) /* tile t holds K 16 t .. 16 t + 15 of the group */
#ifdef __aarch64__
                    vst1q_s8(xt + (t * QA_M + m) * 16, vld1q_s8(q + 16 * t));
#else
                    memcpy(xt + (t * QA_M + m) * 16, q + 16 * t, 16);
#endif
            }
        }
    }
}

struct prep_job {
    const float *x;
    int K, n, s;
    int8_t *xbuf;
};
static void prep_part(void *c, int part, int nparts) {
    const struct prep_job *j = (const struct prep_job *)c;
    const int G = QA_K / 64;
    prep_groups(j->x, j->K, j->n, j->s, j->xbuf, 1, G * part / nparts, G * (part + 1) / nparts);
}

/* one launch's y into the matmul's output: rows l * QA_ROWS .., tokens t0 .. t0 + nt - 1 (slice 0 stores, the
 * later K slices add) */
struct scat_job {
    qa_ctx *a;
    const float *ybuf;
    float *y;
    int R, l, s, t0, nt;
    int par;  /* with a y ring: which part of the ring the launch wrote (launch number % yring) */
    int done; /* scattered (by the wait hook) */
};
static void scatter(void *c, int part, int nparts) {
    struct scat_job *j = (struct scat_job *)c;
    (void)part, (void)nparts;
    const int ring = j->a->yring > 1 ? j->a->yring : 1, nrb = QA_ROWS / 16;
    const int U = ring > 1 ? nrb / j->a->ycores : nrb; /* row blocks of one core */
    const size_t coreb = (size_t)U * QA_M * 16 * sizeof(float);
    if (j->a->ycached) { /* (an uncached ybuf skips this) */
        if (ring == 1)
            qw_dcache_invalidate((intptr_t)j->ybuf, QA_YB);
        else /* the launch's part of every core's area: the rest is being written by the launch now running */
            for (int c0 = 0; c0 < j->a->ycores; c0++)
                qw_dcache_invalidate((intptr_t)j->ybuf + (intptr_t)((size_t)(c0 * ring + j->par) * coreb),
                                     (intptr_t)coreb);
    }
    for (int rb = 0; rb < nrb; rb++) {
        const int row0 = j->l * QA_ROWS + rb * 16;
        if (row0 >= j->R)
            break;
        const size_t rbx = ring > 1 ? (size_t)((rb / U) * ring + j->par) * U + rb % U : (size_t)rb;
        for (int m = 0; m < j->nt; m++) {
            const float *src = j->ybuf + (rbx * QA_M + m) * 16;
            float *dst = j->y + (size_t)(j->t0 + m) * j->R + row0;
            if (j->s == 0)
                memcpy(dst, src, sizeof(float) * 16);
            else
                for (int i = 0; i < 16; i++)
                    dst[i] += src[i];
        }
    }
    j->done = 1;
}
struct scat_set {
    struct scat_job *job;
    int *n;
};
static void scatter_all(struct scat_set *ps) {
    for (int i = 0; i < *ps->n; i++)
        if (!ps->job[i].done)
            scatter(&ps->job[i], 0, 1);
    *ps->n = 0;
}
/* the runtime's wait hook: the previous call's y, scattered while this call's launches run */
static int scatter_hook(void *c) {
    scatter_all((struct scat_set *)c);
    return 1;
}

void qw_matmul_aie(void *ctx, const qw_mat *w, const float *x, int n, float *y) {
    qa_ctx *a = (qa_ctx *)ctx;
    if (w->type != QW_Q4G64 || w->cols % QA_K || w->prow % QA_ROWS) {
        qw_matmul_cpu(NULL, w, x, n, y);
        return;
    }
    const int R = w->rows, S = w->cols / QA_K, L = w->prow / QA_ROWS;
    /* the matrix as stored (w may be a view of its first rows): its launches per slice and their groups */
    const int Lf = (w->srow > w->prow ? w->srow : w->prow) / QA_ROWS, nrb = Lf * (QA_ROWS / 16);
    struct scat_job pend[QA_GROUP_MAX]; /* y ring: the last call's launches, not yet scattered */
    int npend = 0;
    struct scat_set ps = {pend, &npend};
    const size_t slice_bytes = (size_t)nrb * QW_SLICE_CH * QW_CHUNK_BYTES, launch_bytes = slice_bytes / Lf;
    for (int t0 = 0; t0 < n; t0 += QA_M) {
        const int nt = n - t0 < QA_M ? n - t0 : QA_M;
        for (int s = 0; s < S; s++) {
            double c0 = a->now ? a->now() : 0;
            int xbytes = QA_XCOPIES * QA_XB;
            if (a->put_x) {
                struct prep_job pj = {x + (size_t)t0 * w->cols, w->cols, nt, s, a->xstage};
                if (a->par)
                    a->par(prep_part, &pj);
                else
                    prep_part(&pj, 0, 1);
                xbytes = a->put_x(a->xstage, a->xbuf);
            } else
                qa_prep_x(x + (size_t)t0 * w->cols, w->cols, nt, s, a->xbuf, QA_XCOPIES);
            if (a->xcached) /* cached stores are fast; one clean of the copies (uncached stores ran ~0.5 GB/s) */
                qw_dcache_flush((intptr_t)a->xbuf, xbytes);
            if (a->now)
                a->cpu_s += a->now() - c0, a->prep_s += a->now() - c0;
            /* launches of a slice in groups of up to a->group (the blob's layout): one host call each */
            const int G = a->group > 1 && a->launch_group && a->yring > 1 && a->set_hook ? a->group : 1;
            for (int l = 0; l < L;) {
                /* (the blob's rule, qwen_convert.py launch_groups: the slice's last launch on its own -- its y
                 * is scattered after the call, a group's while the next call runs) */
                const int ng = G <= 1 || l == Lf - 1 ? 1 : (Lf - 1 - l < G ? Lf - 1 - l : G);
                /* (a view that ends inside a group still runs the whole group: its rows past the view are not
                 * scattered) */
                const double t1 = a->now ? a->now() : 0;
                const int ring = a->yring > 1 && a->set_hook;
                /* y scattered by the core that launched (in parts on the worker cores it is no faster once it
                 * is safe -- doc/plan/qwen_palmyra.md, 2026-11-28). With a y ring the previous call's y is
                 * scattered while this one runs (the wait hook), else right after each launch. */
                if (ring && npend)
                    a->set_hook(scatter_hook, &ps);
                int8_t *wl = (int8_t *)(w->data + s * slice_bytes + l * launch_bytes);
                if (ng > 1)
                    a->launch_group(wl, a->xbuf, (int8_t *)a->ybuf, ng);
                else
                    a->launch(wl, a->xbuf, (int8_t *)a->ybuf);
                const double t2 = a->now ? a->now() : 0;
                if (ring) {
                    a->set_hook(0, 0);
                    scatter_all(&ps); /* (whatever the launch did not get to in the hook) */
                    for (int i = 0; i < ng; i++) {
                        const struct scat_job j = {
                            a, a->ybuf, y, R, l + i, s, t0, nt, (int)((a->launches + i) % a->yring), 0};
                        pend[i] = j;
                    }
                    npend = ng;
                } else {
                    struct scat_job j = {a, a->ybuf, y, R, l, s, t0, nt, 0, 0};
                    scatter(&j, 0, 1);
                }
                a->launches += ng;
                l += ng;
                if (a->now)
                    a->aie_s += t2 - t1, a->cpu_s += a->now() - t2;
            }
        }
    }
    if (npend) { /* the last call's launches */
        const double c0 = a->now ? a->now() : 0;
        scatter_all(&ps);
        if (a->now)
            a->cpu_s += a->now() - c0;
    }
}
