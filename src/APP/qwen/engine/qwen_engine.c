/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* Qwen3.5 text decoder: see qwen_engine.h. Follows transformers' modeling_qwen3_5.py (text part):
 *   RMSNorm x * rsqrt(mean x^2 + eps) * (1 + w); the DeltaNet's gated norm uses w (no 1 +)
 *   linear attention: conv1d (k 4) + SiLU on qkv, l2norm(q, k), q / sqrt(dk), g = -exp(A_log) softplus(a + dt_bias),
 *     beta = sigmoid(b), S = S e^g; S += k (beta (v - S^T k))^T; o = S^T q; o = norm(o) silu(z)
 *   full attention: q / gate interleaved per head, q_norm / k_norm, partial RoPE (first rope_frac of the head,
 *     rotate-half), GQA, softmax(q k^T / sqrt(d)) v, times sigmoid(gate)
 *   MLP: down(silu(gate) * up) */
#include "qwen_engine.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

float qw_bf16(uint16_t h) {
    uint32_t u = (uint32_t)h << 16;
    float r;
    memcpy(&r, &u, 4);
    return r;
}

float qw_f16(uint16_t h) {
    uint32_t s = (uint32_t)(h & 0x8000) << 16, e = (h >> 10) & 0x1F, f = h & 0x3FF, u;
    if (e == 0) {
        if (!f)
            u = s;
        else { /* subnormal */
            e = 127 - 15 + 1;
            while (!(f & 0x400))
                f <<= 1, e--;
            u = s | (e << 23) | ((f & 0x3FF) << 13);
        }
    } else if (e == 31)
        u = s | 0x7F800000 | (f << 13);
    else
        u = s | ((e + 127 - 15) << 23) | (f << 13);
    float r;
    memcpy(&r, &u, 4);
    return r;
}

/* A launch's chunk order: natural chunk (row block x 4 + k chunk) -> its position, as the qwen_gemv plan arranged
 * it (the blob's q4g64.order, from the compiler's aiehlc_plan_arrange). Set by qw_open_seg. */
static const int32_t *g_q4_order;
static int g_q4_group = 1; /* the blob's launch group */

#define PROF_T0(m) double pt0_ = (m)->now ? (m)->now() : 0
#define PROF_RE(m) pt0_ = (m)->now ? (m)->now() : 0
#define PROF_ADD(m, k)                                                                                                 \
    do {                                                                                                               \
        if ((m)->now)                                                                                                  \
            (m)->prof[k] += (m)->now() - pt0_;                                                                         \
    } while (0)

/* ---- the blob ---- */
static const qw_model *g_bind; /* the model being bound: its segment table */

static int find(const void *blob, size_t size, const char *name, qw_mat *out) {
    (void)size;
    const qw_model *m = g_bind;
    const struct qw_header *h = (const struct qw_header *)blob;
    const struct qw_tensor_ent *e = (const struct qw_tensor_ent *)((const uint8_t *)blob + h->table_off);
    for (uint32_t i = 0; i < h->n_tensors; i++)
        if (!strncmp(e[i].name, name, sizeof(e[i].name))) {
            const size_t sg = (size_t)(e[i].offset / m->seg_bytes), in = (size_t)(e[i].offset % m->seg_bytes);
            if (sg >= (size_t)m->nseg || in + e[i].bytes > m->seg_bytes)
                return -1;
            out->name = e[i].name, out->type = (int)e[i].type, out->rows = (int)e[i].rows, out->cols = (int)e[i].cols;
            out->prow = e[i].reserved ? (int)e[i].reserved : out->rows;
            out->srow = out->prow;
            out->data = m->seg[sg] + in;
            return 0;
        }
    return -1;
}

#define NEED(nm, dst)                                                                                                  \
    do {                                                                                                               \
        if (find(blob, size, (nm), (dst))) {                                                                           \
            snprintf(err, errn, "tensor %s missing", (nm));                                                            \
            return -1;                                                                                                 \
        }                                                                                                              \
    } while (0)

static int bind_layers(qw_model *m, const void *blob, size_t size, uint64_t full_mask, char *err, size_t errn) {
    char nm[64];
    m->n_full = m->n_la = 0;
    for (int i = 0; i < m->layers; i++) {
        qw_layer *L = &m->layer[i];
        L->full = (int)((full_mask >> i) & 1);
        m->slot[i] = L->full ? m->n_full++ : m->n_la++;
#define LN(sfx, dst) (snprintf(nm, sizeof nm, "l%d." sfx, i), find(blob, size, nm, (dst)))
        if (LN("in_norm", &L->in_norm) || LN("post_norm", &L->post_norm) || LN("mlp.gu", &L->mlp_gu) ||
            LN("mlp.down", &L->mlp_down))
            goto missing;
        if (L->full) {
            if (LN("fa.qkv", &L->qkv) || LN("fa.q_norm", &L->q_norm) || LN("fa.k_norm", &L->k_norm) ||
                LN("fa.o", &L->o))
                goto missing;
        } else if (LN("la.qkvz", &L->qkvz) || LN("la.ab", &L->ab) || LN("la.conv", &L->conv) ||
                   LN("la.A_log", &L->A_log) || LN("la.dt_bias", &L->dt_bias) || LN("la.norm", &L->la_norm) ||
                   LN("la.out", &L->la_out))
            goto missing;
#undef LN
    }
    return 0;
missing:
    snprintf(err, errn, "layer tensor %s missing", nm);
    return -1;
}

int qw_open(qw_model *m, const void *blob, size_t size, int max_ctx, int max_batch, char *err, size_t errn) {
    const struct qw_header *h = (const struct qw_header *)blob;
    if (size < sizeof *h || h->magic != QW_MAGIC) {
        snprintf(err, errn, "not a qwen blob");
        return -1;
    }
    const size_t sb = (size_t)h->ints[QWC_SEG_MB] << 20;
    const void *seg[QW_MAX_SEG];
    int n = 0;
    for (size_t o = 0; o < size && n < QW_MAX_SEG; o += sb)
        seg[n++] = (const uint8_t *)blob + o;
    return qw_open_seg(m, seg, n, max_ctx, max_batch, err, errn);
}

int qw_open_seg(qw_model *m, const void *const *segs, int nseg, int max_ctx, int max_batch, char *err, size_t errn) {
    const struct qw_header *h = (const struct qw_header *)segs[0];
    const void *blob = segs[0];
    memset(m, 0, sizeof *m);
    if (h->magic != QW_MAGIC || h->version != QW_VERSION || nseg < 1 || nseg > QW_MAX_SEG) {
        snprintf(err, errn, "not a qwen blob v%d (magic %08x version %u)", QW_VERSION, h->magic, h->version);
        return -1;
    }
    const unsigned slice_k = h->slice_k & 0xFFFFu; /* (the upper half: the launch group) */
    if ((int)(slice_k ? slice_k : 4096) != QW_SLICE_K) {
        snprintf(err, errn,
                 "the blob's K slices are %u wide, this build's are %d (QW_SLICE_K = the model's hidden size)",
                 slice_k ? slice_k : 4096, QW_SLICE_K);
        return -1;
    }
    m->launch_group = (int)(h->slice_k >> 16) > 1 ? (int)(h->slice_k >> 16) : 1;
    g_q4_group = m->launch_group;
    m->nseg = nseg, m->seg_bytes = (size_t)h->ints[QWC_SEG_MB] << 20;
    for (int i = 0; i < nseg; i++)
        m->seg[i] = (const uint8_t *)segs[i];
    g_bind = m;
    const size_t size = 0; /* find() checks segment bounds */
    int32_t c[16];
    memcpy(c, (const uint8_t *)blob + offsetof(struct qw_header, ints), sizeof c);
    m->layers = c[QWC_LAYERS], m->hidden = c[QWC_HIDDEN], m->ffn = c[QWC_FFN], m->heads = c[QWC_HEADS];
    m->kv_heads = c[QWC_KV_HEADS], m->head_dim = c[QWC_HEAD_DIM], m->vocab = c[QWC_VOCAB];
    m->la_kh = c[QWC_LA_K_HEADS], m->la_vh = c[QWC_LA_V_HEADS], m->la_kd = c[QWC_LA_K_DIM], m->la_vd = c[QWC_LA_V_DIM];
    m->conv_k = c[QWC_CONV_K], m->mtp = c[QWC_MTP];
    m->eps = h->flts[QWF_EPS], m->theta = h->flts[QWF_THETA], m->rope_frac = h->flts[QWF_ROPE_FRAC];
    uint64_t full_mask = (uint32_t)c[QWC_FULL_MASK_LO] | ((uint64_t)(uint32_t)c[QWC_FULL_MASK_HI] << 32);
    NEED("embed", &m->embed);
    NEED("final_norm", &m->final_norm);
    NEED("lm_head", &m->lm_head);
    {
        qw_mat pm;
        m->lm_perm = find(blob, size, "lm_perm", &pm) ? NULL : (const int32_t *)pm.data;
        qw_mat om;
        if (find(blob, size, "q4g64.order", &om) || om.rows != QW_LAUNCH_CHUNKS) {
            snprintf(err, errn, "the blob has no q4g64.order (%d entries): rebuild it with qwen_convert.py",
                     QW_LAUNCH_CHUNKS);
            return -1;
        }
        g_q4_order = (const int32_t *)om.data;
    }
    if (m->mtp) {
        qw_layer *L = &m->mtp_layer;
        L->full = 1;
        NEED("mtp.fc", &m->mtp_fc);
        NEED("mtp.pre_fc_norm_embedding", &m->mtp_norm_e);
        NEED("mtp.pre_fc_norm_hidden", &m->mtp_norm_h);
        NEED("mtp.norm", &m->mtp_norm);
        NEED("mtp.in_norm", &L->in_norm);
        NEED("mtp.post_norm", &L->post_norm);
        NEED("mtp.fa.qkv", &L->qkv);
        NEED("mtp.fa.q_norm", &L->q_norm);
        NEED("mtp.fa.k_norm", &L->k_norm);
        NEED("mtp.fa.o", &L->o);
        NEED("mtp.mlp.gu", &L->mlp_gu);
        NEED("mtp.mlp.down", &L->mlp_down);
    }
    m->layer = (qw_layer *)calloc((size_t)m->layers, sizeof(qw_layer));
    m->slot = (int *)calloc((size_t)m->layers, sizeof(int));
    if (!m->layer || !m->slot || bind_layers(m, blob, size, full_mask, err, errn))
        return -1;
    m->max_ctx = max_ctx, m->max_batch = max_batch;
    const size_t kvd = (size_t)m->kv_heads * m->head_dim,
                 convc = (size_t)2 * m->la_kh * m->la_kd + (size_t)m->la_vh * m->la_vd;
    m->kcache = (float *)calloc((size_t)m->n_full * max_ctx * kvd, sizeof(float));
    m->vcache = (float *)calloc((size_t)m->n_full * max_ctx * kvd, sizeof(float));
    m->la_state = (qw_state_t *)calloc((size_t)2 * m->n_la * m->la_vh * m->la_kd * m->la_vd, sizeof(qw_state_t));
    m->la_cur = (unsigned char *)calloc((size_t)m->n_la + 1, 1);
    m->la_sigma = (float *)malloc(sizeof(float) * 2 * (size_t)m->n_la * m->la_vh + 4);
    for (size_t i = 0; i < 2 * (size_t)m->n_la * m->la_vh; i++)
        m->la_sigma[i] = 1.0f;
    m->conv_state = (float *)calloc((size_t)m->n_la * convc * (m->conv_k - 1), sizeof(float));
    /* widest activation: the fused MLP gate + up (2 x ffn) or the linear attention qkvz */
    size_t wide = (size_t)2 * m->ffn;
    size_t qkvz = convc + (size_t)m->la_vh * m->la_vd, qkv = (size_t)m->heads * m->head_dim * 2 + 2 * kvd;
    if (qkvz > wide)
        wide = qkvz;
    if (qkv > wide)
        wide = qkv;
    m->x = (float *)calloc((size_t)max_batch * m->hidden, sizeof(float));
    m->xn = (float *)calloc((size_t)max_batch * m->hidden, sizeof(float));
    m->buf0 = (float *)calloc((size_t)max_batch * wide, sizeof(float));
    m->buf1 = (float *)calloc((size_t)max_batch * wide, sizeof(float));
    m->buf2 = (float *)calloc((size_t)max_batch * m->hidden, sizeof(float));
    m->logits = (float *)calloc((size_t)QW_MAX_LOG * m->vocab, sizeof(float));
    m->hid = (float *)calloc((size_t)max_batch * m->hidden, sizeof(float));
    m->hid_pre = (float *)calloc((size_t)max_batch * m->hidden, sizeof(float));
    m->conv_ckpt = (float *)calloc((size_t)m->n_la * convc * (m->conv_k - 1), sizeof(float));
    m->ckpt_t = -1, m->branch_t = -1;
    {
        const size_t rs = (size_t)m->n_la * QW_MAX_SPEC, keyd = (size_t)m->la_kh * m->la_kd;
        m->rec_k = (float *)calloc(rs * keyd, sizeof(float));
        m->rec_kv = (float *)calloc(rs * m->la_vh * m->la_vd, sizeof(float));
        m->rec_sig = (float *)calloc(rs * m->la_vh, sizeof(float));
        m->rec_keep = (float *)calloc(rs * m->la_vh, sizeof(float));
        m->rec_in = (float *)calloc(rs * convc, sizeof(float));
        m->spec_k = 1;
        m->dn_conv = (float *)calloc((size_t)max_batch * convc, sizeof(float));
        m->dn_q = (float *)calloc((size_t)max_batch * keyd, sizeof(float));
        m->dn_k = (float *)calloc((size_t)max_batch * keyd, sizeof(float));
        if (!m->dn_conv || !m->dn_q || !m->dn_k) {
            snprintf(err, errn, "out of memory for the DeltaNet scratch");
            return -1;
        }
        if (!m->rec_k || !m->rec_kv || !m->rec_sig || !m->rec_keep || !m->rec_in) {
            snprintf(err, errn, "out of memory for the speculative-step records");
            return -1;
        }
    }
    if (m->mtp) {
        m->mtp_k = (float *)calloc((size_t)max_ctx * kvd, sizeof(float));
        m->mtp_v = (float *)calloc((size_t)max_ctx * kvd, sizeof(float));
        m->mlogits = (float *)calloc((size_t)m->vocab, sizeof(float));
        if (!m->mtp_k || !m->mtp_v || !m->mlogits)
            m->mtp = 0;
    }
    if (!m->kcache || !m->vcache || !m->la_state || !m->conv_state || !m->x || !m->xn || !m->buf0 || !m->buf1 ||
        !m->buf2 || !m->logits || !m->hid || !m->hid_pre || !m->la_cur || !m->conv_ckpt) {
        snprintf(err, errn, "out of memory for the model state");
        return -1;
    }
    m->matmul = qw_matmul_cpu;
    return 0;
}

void qw_close(qw_model *m) {
    free(m->layer), free(m->slot), free(m->kcache), free(m->vcache), free(m->la_state), free(m->conv_state);
    free(m->x), free(m->xn), free(m->buf0), free(m->buf1), free(m->buf2), free(m->logits);
    free(m->hid), free(m->hid_pre), free(m->la_cur), free(m->la_sigma), free(m->conv_ckpt), free(m->mtp_k),
        free(m->mtp_v), free(m->mlogits);
    free(m->rec_k), free(m->rec_kv), free(m->rec_sig), free(m->rec_keep), free(m->rec_in);
    free(m->dn_conv), free(m->dn_q), free(m->dn_k);
    memset(m, 0, sizeof *m);
}

void qw_reset(qw_model *m) {
    const size_t convc = (size_t)2 * m->la_kh * m->la_kd + (size_t)m->la_vh * m->la_vd;
    memset(m->la_state, 0, (size_t)2 * m->n_la * m->la_vh * m->la_kd * m->la_vd * sizeof(qw_state_t));
    memset(m->la_cur, 0, (size_t)m->n_la);
    for (size_t i = 0; i < 2 * (size_t)m->n_la * m->la_vh; i++)
        m->la_sigma[i] = 1.0f;
    memset(m->conv_state, 0, (size_t)m->n_la * convc * (m->conv_k - 1) * sizeof(float));
}

/* ---- CPU W4A8 matmul ---- */
static void quant_act(const float *x, int K, int8_t *q, float *s) {
    for (int g = 0; g < K / QW_G; g++) {
        float a = 0;
        for (int k = 0; k < QW_G; k++) {
            float v = fabsf(x[g * QW_G + k]);
            a = v > a ? v : a;
        }
        float sc = a / 127.0f, inv = a > 0 ? 127.0f / a : 0;
        s[g] = sc;
        for (int k = 0; k < QW_G; k++) {
            float v = x[g * QW_G + k] * inv;
            q[g * QW_G + k] = (int8_t)(v >= 0 ? (int)(v + 0.5f) : -(int)(-v + 0.5f));
        }
    }
}

/* the chunk holding group g of row block rb in a Q4G64 matrix: K slices slice-major, each slice's 4096-row
 * launches contiguous, a launch's 1024 chunks in the plan's order (g_q4_order) */
static const uint8_t *q4_chunk(const qw_mat *w, int rb, int g) {
    const int gs = QW_SLICE_K / QW_G, L = w->prow / 4096, s = g / gs, kc = (g % gs) / QW_CHUNK_G;
    const int l = rb / 256, rbl = rb % 256;
    if (g_q4_group > 1) { /* launches laid out in groups: a launch's chunks are spread over its group */
        fprintf(stderr, "qwen: this blob's Q4G64 launches are grouped (launch group %d): only the AIE reads them\n",
                g_q4_group);
        abort();
    }
    if (g_q4_order[0] < 0) { /* a blob arranged with DDR zones: its chunks are not contiguous */
        fprintf(stderr, "qwen: this blob's Q4G64 launches are page-interleaved (DDR zones): only the AIE reads them\n");
        abort();
    }
    return w->data + (((size_t)s * L + l) * QW_LAUNCH_CHUNKS + g_q4_order[rbl * QW_SLICE_CH + kc]) * QW_CHUNK_BYTES;
}

/* for matmul implementations outside this file (a78/qwen_gemv_a78.c) */
const uint8_t *qw_q4_chunk(const qw_mat *w, int rb, int g) { return q4_chunk(w, rb, g); }
void qw_quant_act(const float *x, int K, int8_t *q, float *s) { quant_act(x, K, q, s); }

static void matmul_rows(const qw_mat *w, const int8_t *xq, const float *xs, int n, float *y, int rb0, int rb1) {
    const int K = w->cols, G = K / QW_G, R = w->rows;
    for (int rb = rb0; rb < rb1; rb++) {
        float acc[16 * 64];
        memset(acc, 0, sizeof(float) * 16 * (size_t)n);
        for (int g = 0; g < G; g++) {
            const uint8_t *ch = q4_chunk(w, rb, g), *blk = ch + (g % QW_CHUNK_G) * QW_GROUP_TILES;
            const uint8_t *sp = ch + QW_CHUNK_G * QW_GROUP_TILES + (g % QW_CHUNK_G) * QW_GROUP_SCALES;
            float ws[16];
            for (int r = 0; r < 16; r++)
                ws[r] = qw_bf16((uint16_t)(sp[2 * r] | sp[2 * r + 1] << 8));
            int8_t wt[64][16]; /* [k][n] */
            for (int t = 0; t < 4; t++)
                for (int e = 0; e < 256; e++) {
                    int b = blk[t * 128 + e / 2], v = (e & 1) ? (b >> 4) : (b & 15);
                    wt[t * 16 + e / 16][e % 16] = (int8_t)(v >= 8 ? v - 16 : v);
                }
            for (int i = 0; i < n; i++) {
                const int8_t *xi = xq + (size_t)i * K + g * QW_G;
                int32_t d[16] = {0};
                for (int k = 0; k < 64; k++)
                    for (int r = 0; r < 16; r++)
                        d[r] += wt[k][r] * xi[k];
                const float sx = xs[(size_t)i * G + g];
                for (int r = 0; r < 16; r++)
                    acc[i * 16 + r] += (float)d[r] * (ws[r] * sx);
            }
        }
        const int nr = R - rb * 16 < 16 ? R - rb * 16 : 16; /* the last real block may be part padding */
        for (int i = 0; i < n; i++)
            memcpy(y + (size_t)i * R + rb * 16, acc + i * 16, (size_t)nr * sizeof(float));
    }
}

/* rows r0 .. r1 - 1 of y = W x for a small f32 matrix */
static void f32_rows(const qw_mat *w, const float *x, int n, float *y, int r0, int r1) {
    const int K = w->cols;
    const float *W = (const float *)w->data;
    for (int i = 0; i < n; i++)
        for (int r = r0; r < r1; r++) {
            const float *wr = W + (size_t)r * K, *xi = x + (size_t)i * K;
            float a[8] = {0, 0, 0, 0, 0, 0, 0, 0};
            int k = 0;
            for (; k + 8 <= K; k += 8)
                for (int j = 0; j < 8; j++)
                    a[j] += wr[k + j] * xi[k + j];
            for (; k < K; k++)
                a[0] += wr[k] * xi[k];
            y[(size_t)i * w->rows + r] = ((a[0] + a[1]) + (a[2] + a[3])) + ((a[4] + a[5]) + (a[6] + a[7]));
        }
}

/* run fn's parts on the worker cores (m->par), or serially */
static void par_run(const qw_model *m, void (*fn)(void *, int, int), void *ctx) {
    if (m->par)
        m->par(fn, ctx);
    else
        fn(ctx, 0, 1);
}

struct f32_job {
    const qw_mat *w;
    const float *x;
    int n;
    float *y;
};
static void f32_part(void *c, int part, int nparts) {
    const struct f32_job *j = (const struct f32_job *)c;
    f32_rows(j->w, j->x, j->n, j->y, j->w->rows * part / nparts, j->w->rows * (part + 1) / nparts);
}

static void silu_vec(float *y, const float *x, const float *m, int n);
struct silu_job {
    float *y;
    const float *x, *m;
    int n;
};
static void silu_part(void *c, int part, int nparts) { /* multiples of 4: the same lanes as one serial call */
    const struct silu_job *j = (const struct silu_job *)c;
    const int q = j->n / 4, a = q * part / nparts * 4, b = part + 1 == nparts ? j->n : q * (part + 1) / nparts * 4;
    silu_vec(j->y + a, j->x + a, j->m ? j->m + a : NULL, b - a);
}

void qw_matmul_cpu(void *ctx, const qw_mat *w, const float *x, int n, float *y) {
    (void)ctx;
    const int K = w->cols, G = K / QW_G;
    if (w->type == QW_F32) { /* small f32 matrices (the DeltaNet a / b) */
        f32_rows(w, x, n, y, 0, w->rows);
        return;
    }
    int8_t *xq = (int8_t *)malloc((size_t)n * K);
    float *xs = (float *)malloc(sizeof(float) * (size_t)n * G);
    for (int i = 0; i < n; i++)
        quant_act(x + (size_t)i * K, K, xq + (size_t)i * K, xs + (size_t)i * G);
    const int nrb = (w->rows + 15) / 16; /* padding blocks past the real rows are skipped */
    for (int i0 = 0; i0 < n; i0 += 64) { /* acc holds 64 tokens */
        const int ni = n - i0 < 64 ? n - i0 : 64;
#ifdef _OPENMP
#pragma omp parallel for schedule(static)
#endif
        for (int rb = 0; rb < nrb; rb++)
            matmul_rows(w, xq + (size_t)i0 * K, xs + (size_t)i0 * G, ni, y + (size_t)i0 * w->rows, rb, rb + 1);
    }
    free(xq), free(xs);
}

/* ---- pieces ---- */
static float dot(const float *a, const float *b, int n);
static void rmsnorm(float *o, const float *x, const float *w, int n, float eps, int one_plus) {
    const float r = 1.0f / sqrtf(dot(x, x, n) / n + eps);
    for (int i = 0; i < n; i++)
        o[i] = x[i] * r * (one_plus ? 1.0f + w[i] : w[i]);
}
static float silu(float v) { return v / (1.0f + expf(-v)); }
static float sigm(float v) { return 1.0f / (1.0f + expf(-v)); }

/* ---- vector helpers: NEON on the A78 (the compiler does not vectorize libm calls or fp reductions), scalar elsewhere
 */
#ifdef __aarch64__
#include <arm_neon.h>
/* exp(x), 4 lanes: x = n ln2 + r, |r| <= ln2 / 2, degree-6 polynomial, 2^n through the exponent field */
static inline float32x4_t exp4(float32x4_t x) {
    x = vminq_f32(vmaxq_f32(x, vdupq_n_f32(-87.0f)), vdupq_n_f32(88.0f));
    const int32x4_t ni = vcvtnq_s32_f32(vmulq_n_f32(x, 1.44269504f));
    const float32x4_t n = vcvtq_f32_s32(ni);
    float32x4_t r = vfmsq_f32(x, n, vdupq_n_f32(0.693145752f));
    r = vfmsq_f32(r, n, vdupq_n_f32(1.42860677e-6f));
    float32x4_t p = vdupq_n_f32(0.00138888892f);
    p = vfmaq_f32(vdupq_n_f32(0.00833330024f), p, r);
    p = vfmaq_f32(vdupq_n_f32(0.0416666679f), p, r);
    p = vfmaq_f32(vdupq_n_f32(0.166666672f), p, r);
    p = vfmaq_f32(vdupq_n_f32(0.5f), p, r);
    p = vfmaq_f32(vdupq_n_f32(1.0f), p, r);
    p = vfmaq_f32(vdupq_n_f32(1.0f), p, r);
    return vmulq_f32(p, vreinterpretq_f32_s32(vshlq_n_s32(vaddq_s32(ni, vdupq_n_s32(127)), 23)));
}
static inline float32x4_t silu4(float32x4_t x) {
    return vdivq_f32(x, vaddq_f32(vdupq_n_f32(1.0f), exp4(vnegq_f32(x))));
}
#endif
/* y[i] = silu(x[i]) * (m ? m[i] : 1) */
static void silu_vec(float *y, const float *x, const float *m, int n) {
    int i = 0;
#ifdef __aarch64__
    for (; i + 4 <= n; i += 4) {
        float32x4_t s = silu4(vld1q_f32(x + i));
        vst1q_f32(y + i, m ? vmulq_f32(s, vld1q_f32(m + i)) : s);
    }
#endif
    for (; i < n; i++)
        y[i] = silu(x[i]) * (m ? m[i] : 1.0f);
}
static float dot(const float *a, const float *b, int n) {
    int i = 0;
    float s = 0;
#ifdef __aarch64__
    float32x4_t s0 = vdupq_n_f32(0), s1 = vdupq_n_f32(0);
    for (; i + 8 <= n; i += 8) {
        s0 = vfmaq_f32(s0, vld1q_f32(a + i), vld1q_f32(b + i));
        s1 = vfmaq_f32(s1, vld1q_f32(a + i + 4), vld1q_f32(b + i + 4));
    }
    s = vaddvq_f32(vaddq_f32(s0, s1));
#endif
    for (; i < n; i++)
        s += a[i] * b[i];
    return s;
}
static float softplus(float v) { return v > 20.0f ? v : log1pf(expf(v)); }

static void embed_row(const qw_model *m, int tok, float *o) {
    const int G = m->hidden / QW_G;
    const uint8_t *row = m->embed.data + (size_t)tok * G * QW_RGROUP_BYTES;
    for (int g = 0; g < G; g++) {
        const uint8_t *p = row + g * QW_RGROUP_BYTES;
        const float s = qw_bf16((uint16_t)(p[32] | p[33] << 8));
        for (int j = 0; j < 64; j++) {
            int v = (j & 1) ? (p[j / 2] >> 4) : (p[j / 2] & 15);
            o[g * 64 + j] = (float)(v >= 8 ? v - 16 : v) * s;
        }
    }
}

/* the DeltaNet rank-1 update of one head, rows `kd` x `vd`: So = keep Si + (k / sig) kv^T. One function for the forward
 * pass and qw_commit_partial's replay (noinline: the same instructions, so a replay is bit-exact) */
__attribute__((noinline)) static void dn_update(qw_state_t *So, const qw_state_t *Si, const float *k, const float *kv,
                                                float sig, float keep, int kd, int vd) {
    for (int i = 0; i < kd; i++) {
        const float ci = k[i] / sig;
        const qw_state_t *row = Si + (size_t)i * vd;
        qw_state_t *orow = So + (size_t)i * vd;
        if (keep == 1.0f)
            for (int j = 0; j < vd; j++)
                orow[j] = row[j] + ci * kv[j];
        else
            for (int j = 0; j < vd; j++)
                orow[j] = keep * row[j] + ci * kv[j];
    }
}

struct dnc_job {
    qw_model *m;
    int li, n;
    const float *qkvz;
};

/* DeltaNet phase 1 for a range of conv channels (a multiple of 4, so the SiLU lanes are a serial pass's): the
 * causal conv1d over [state, x] for every token, the state shifted, the checkpoint taken after token ckpt_t */
static void dn_conv_part(void *c, int part, int nparts) {
    const struct dnc_job *J = (const struct dnc_job *)c;
    qw_model *m = J->m;
    const qw_layer *L = &m->layer[J->li];
    const int kd = m->la_kd, vd = m->la_vd, kh = m->la_kh, vh = m->la_vh, K = m->conv_k;
    const int convc = 2 * kh * kd + vh * vd, wq = convc + vh * vd;
    const int q4 = convc / 4, c0 = q4 * part / nparts * 4,
              c1 = part + 1 == nparts ? convc : q4 * (part + 1) / nparts * 4;
    float *cs = m->conv_state + (size_t)m->slot[J->li] * convc * (K - 1);
    const float *cw = (const float *)L->conv.data;
    for (int t = 0; t < J->n; t++) {
        const float *in = J->qkvz + (size_t)t * wq;
        float *conv = m->dn_conv + (size_t)t * convc;
        /* a branch token (qw_forward_ex: an alternative to the token after ckpt_t) continues from the
         * checkpoint, not from the tokens before it in the pass, and leaves the state alone */
        const int br = t == m->branch_t;
        float *base = br ? m->conv_ckpt + (size_t)m->slot[J->li] * convc * (K - 1) : cs;
        for (int ch = c0; ch < c1; ch++) {
            float *st = base + (size_t)ch * (K - 1), acc = cw[ch * K + K - 1] * in[ch];
            for (int j = 0; j < K - 1; j++)
                acc += cw[ch * K + j] * st[j];
            if (!br) {
                for (int j = 0; j < K - 2; j++)
                    st[j] = st[j + 1];
                st[K - 2] = in[ch];
            }
            conv[ch] = acc;
        }
        silu_vec(conv + c0, conv + c0, NULL, c1 - c0);
        if (t == m->ckpt_t) /* speculative decoding: the conv state after the last token known to be kept */
            memcpy(m->conv_ckpt + ((size_t)m->slot[J->li] * convc + c0) * (K - 1), cs + (size_t)c0 * (K - 1),
                   sizeof(float) * (size_t)(c1 - c0) * (K - 1));
    }
}

struct dn_job {
    qw_model *m;
    int li, n;
    const float *qkvz, *ab;
    float *o;
    qw_state_t *Slive, *Sspec;
    float *Glive, *Gspec;
};

/* DeltaNet phase 2 for a range of value heads (heads are independent: own state, sigma, records, output slice) */
static void dn_heads_part(void *c, int part, int nparts) {
    const struct dn_job *J = (const struct dn_job *)c;
    qw_model *m = J->m;
    const qw_layer *L = &m->layer[J->li];
    const int li = J->li, n = J->n;
    const int kd = m->la_kd, vd = m->la_vd, kh = m->la_kh, vh = m->la_vh;
    const int keyd = kh * kd, vald = vh * vd, convc = 2 * keyd + vald, wq = convc + vald;
    const float *qkvz = J->qkvz, *ab = J->ab;
    float *o = J->o;
    qw_state_t *Slive = J->Slive, *Sspec = J->Sspec;
    float *Glive = J->Glive, *Gspec = J->Gspec;
    const float *Alog = (const float *)L->A_log.data, *dtb = (const float *)L->dt_bias.data;
    const float *nw = (const float *)L->la_norm.data;
    for (int h = vh * part / nparts; h < vh * (part + 1) / nparts; h++) {
        const int hk = h / (vh / kh);
        const qw_state_t *Slh = Slive + (size_t)h * kd * vd;
        qw_state_t *Sph = Sspec + (size_t)h * kd * vd;
        for (int t = 0; t < n; t++) {
            const float *z = qkvz + (size_t)t * wq + convc, *a = ab + (size_t)t * 2 * vh, *b = a + vh;
            const float *conv = m->dn_conv + (size_t)t * convc;
            const float *q = m->dn_q + (size_t)t * keyd + hk * kd, *k = m->dn_k + (size_t)t * keyd + hk * kd;
            const float *v = conv + 2 * keyd + h * vd;
            /* tokens after the checkpoint read the live bank (first one) and write the speculative bank */
            const int spec = m->ckpt_t >= 0 && t > m->ckpt_t;
            const int br = t == m->branch_t; /* reads the state after ckpt_t (the live bank), writes none */
            const qw_state_t *Si = spec && t > m->ckpt_t + 1 && !br ? Sph : Slh;
            qw_state_t *So = spec ? Sph : (qw_state_t *)Slh;
            float *G_in = spec && t > m->ckpt_t + 1 && !br ? Gspec : Glive, *G_out = spec ? Gspec : Glive;
            const int rs = spec ? t - m->ckpt_t - 1 : -1;
            const int rec = rs >= 0 && rs < QW_MAX_SPEC;
            const size_t rbase = (size_t)m->slot[li] * QW_MAX_SPEC + (rec ? rs : 0);
            const float beta = sigm(b[h]), decay = expf(-expf(Alog[h]) * softplus(a[h] + dtb[h]));
            float kv[256], *out = o + (size_t)t * vald + h * vd;
            /* lazy decay: the state is sigma x Sm. With sigma' = decay sigma:
             *   kv  = (v - sigma' Sm^T k) beta,   out = sigma' Sm^T q + kv (k . q)   (S'^T q, S' = decay S + k kv^T)
             *   Sm' = Sm + (k / sigma') kv^T      (one FMA per element; the decay multiply is on sigma only) */
            float qq[256], kq = 0;
            for (int j = 0; j < vd; j++)
                kv[j] = 0, qq[j] = 0;
            for (int i = 0; i < kd; i++) { /* pass 1 (read): Sm^T k and Sm^T q together */
                const float ki = k[i], qi = q[i];
                const qw_state_t *row = Si + (size_t)i * vd;
                kq += ki * qi;
                for (int j = 0; j < vd; j++)
                    kv[j] += row[j] * ki, qq[j] += row[j] * qi;
            }
            float sig = G_in[h] * decay, keep = 1.0f;
            if (sig < 1e-20f) /* renormalize: fold sigma into the matrix (also covers a decay of ~0) */
                keep = sig, sig = 1.0f;
            for (int j = 0; j < vd; j++) {
                kv[j] = (v[j] - (keep * sig) * kv[j]) * beta;
                out[j] = (keep * sig) * qq[j] + kv[j] * kq;
            }
            if (!br) {
                dn_update(So, Si, k, kv, sig, keep, kd, vd); /* pass 2 (read + write): the rank-1 update */
                G_out[h] = sig;
            }
            if (rec) { /* a speculative token: what a replay needs (qw_commit_partial) */
                memcpy(m->rec_kv + rbase * vald + (size_t)h * vd, kv, sizeof(float) * vd);
                m->rec_sig[rbase * vh + h] = sig, m->rec_keep[rbase * vh + h] = keep;
            }
            rmsnorm(out, out, nw, vd, m->eps, 0);
            float zg[256];
            silu_vec(zg, z + h * vd, out, vd); /* silu(z) * out */
            memcpy(out, zg, sizeof(float) * vd);
        }
    }
}

/* linear attention for n tokens: m->xn (normed) -> m->buf2 (out_proj input -> output via matmul) */
static void linear_attn(qw_model *m, int li, int n) {
    const qw_layer *L = &m->layer[li];
    const int kd = m->la_kd, vd = m->la_vd, kh = m->la_kh, vh = m->la_vh;
    const int keyd = kh * kd, vald = vh * vd, convc = 2 * keyd + vald, wq = convc + vald;
    float *qkvz = m->buf0, *ab = m->buf1;
    {
        PROF_T0(m);
        m->matmul(m->matmul_ctx, &L->qkvz, m->xn, n, qkvz);
        PROF_ADD(m, QW_P_MATMUL);
    }
    {
        PROF_T0(m);
        struct f32_job fj = {&L->ab, m->xn, n, ab}; /* 2 x vh rows: CPU */
        par_run(m, f32_part, &fj);
        PROF_ADD(m, QW_P_AB);
    }
    PROF_T0(m);
    const size_t ssz = (size_t)vh * kd * vd, bank = (size_t)m->n_la * ssz;
    qw_state_t *Slive = m->la_state + m->la_cur[m->slot[li]] * bank + (size_t)m->slot[li] * ssz;
    qw_state_t *Sspec = m->la_state + (1 - m->la_cur[m->slot[li]]) * bank + (size_t)m->slot[li] * ssz;
    const size_t gbank = (size_t)m->n_la * vh;
    float *Glive = m->la_sigma + m->la_cur[m->slot[li]] * gbank + (size_t)m->slot[li] * vh;
    float *Gspec = m->la_sigma + (1 - m->la_cur[m->slot[li]]) * gbank + (size_t)m->slot[li] * vh;
    float *o = m->buf2; /* reused below as the out_proj input, then output */
    /* phase 1: causal conv1d + SiLU per channel range (a channel's state advances token by token), then per
     * token the l2norm of q / k */
    const double tc0 = m->now ? m->now() : 0;
    {
        struct dnc_job cj = {m, li, n, qkvz};
        par_run(m, dn_conv_part, &cj);
    }
    for (int t = 0; t < n; t++) {
        const float *in = qkvz + (size_t)t * wq;
        const float *conv = m->dn_conv + (size_t)t * convc;
        float *qn = m->dn_q + (size_t)t * keyd, *kn = m->dn_k + (size_t)t * keyd;
        const int spec = m->ckpt_t >= 0 && t > m->ckpt_t;
        const int rs = spec ? t - m->ckpt_t - 1 : -1; /* the record slot of a speculative token */
        const size_t rbase = (size_t)m->slot[li] * QW_MAX_SPEC + (rs >= 0 ? rs : 0);
        if (rs >= 0 && rs < QW_MAX_SPEC)
            memcpy(m->rec_in + rbase * convc, in, sizeof(float) * convc);
        for (int h = 0; h < kh; h++) { /* l2norm q, k per head; q / sqrt(kd) */
            double sq = 0, sk = 0;
            for (int i = 0; i < kd; i++)
                sq += (double)conv[h * kd + i] * conv[h * kd + i],
                    sk += (double)conv[keyd + h * kd + i] * conv[keyd + h * kd + i];
            const float rq = 1.0f / sqrtf((float)sq + 1e-6f) / sqrtf((float)kd), rk = 1.0f / sqrtf((float)sk + 1e-6f);
            for (int i = 0; i < kd; i++)
                qn[h * kd + i] = conv[h * kd + i] * rq, kn[h * kd + i] = conv[keyd + h * kd + i] * rk;
        }
        if (rs >= 0 && rs < QW_MAX_SPEC)
            memcpy(m->rec_k + rbase * keyd, kn, sizeof(float) * keyd);
    }
    const double tc1 = m->now ? m->now() : 0;
    if (m->now)
        m->prof[QW_P_DN_CONV] += tc1 - tc0;
    /* phase 2, per head then per token: the head's state (kd x vd) stays in cache across the forward's tokens */
    {
        struct dn_job dj = {m, li, n, qkvz, ab, o, Slive, Sspec, Glive, Gspec};
        par_run(m, dn_heads_part, &dj);
    }
    if (m->now)
        m->prof[QW_P_DN_HEADS] += m->now() - tc1;
    memcpy(m->buf1, o, sizeof(float) * (size_t)n * vald);
    PROF_ADD(m, QW_P_DELTANET);
    PROF_RE(m);
    m->matmul(m->matmul_ctx, &L->la_out, m->buf1, n, m->buf2);
    PROF_ADD(m, QW_P_MATMUL);
}

/* RoPE of one head vector. The angles of a position are the same for every head and layer: kept per position
 * (direct-mapped; the pass's positions are entered by the core that writes the K cache, before the worker cores
 * read them). The same expressions as computing them in place, so the same bits. */
#define ROPE_SLOTS 64
static float rope_cs[ROPE_SLOTS][256], rope_den[128];
static int rope_tag[ROPE_SLOTS], rope_rot;
static void rope(float *v, int pos, int rot, float theta) {
    const int h = rot / 2;
    if (h > 128) { /* (no table for such a head) */
        for (int i = 0; i < h; i++) {
            const float f = (float)pos / powf(theta, (float)(2 * i) / (float)rot);
            const float c = cosf(f), s = sinf(f), a = v[i], b = v[i + h];
            v[i] = a * c - b * s, v[i + h] = b * c + a * s;
        }
        return;
    }
    if (rope_rot != rot) {
        for (int i = 0; i < h; i++)
            rope_den[i] = powf(theta, (float)(2 * i) / (float)rot);
        for (int i = 0; i < ROPE_SLOTS; i++)
            rope_tag[i] = -1;
        rope_rot = rot;
    }
    float *cs = rope_cs[pos & (ROPE_SLOTS - 1)];
    if (rope_tag[pos & (ROPE_SLOTS - 1)] != pos) {
        for (int i = 0; i < h; i++) {
            const float f = (float)pos / rope_den[i];
            cs[i] = cosf(f), cs[128 + i] = sinf(f);
        }
        rope_tag[pos & (ROPE_SLOTS - 1)] = pos;
    }
    for (int i = 0; i < h; i++) {
        /* volatile: the loop is not vectorized, so the products round as in the loop that computed the angles
         * in place (a vectorized loop contracts them differently: other last bits, other tokens) */
        volatile float cv = cs[i];
        const float c = cv, s = cs[128 + i], a = v[i], b = v[i + h];
        v[i] = a * c - b * s, v[i + h] = b * c + a * s;
    }
}

struct fa_job {
    qw_model *m;
    const qw_layer *L;
    const float *qkv, *kc, *vc;
    float *att;
    int n, pos;
};

/* full attention for a range of query heads over the pass's tokens (the K / V cache is already written) */
static void fa_heads_part(void *c, int part, int nparts) {
    const struct fa_job *J = (const struct fa_job *)c;
    qw_model *m = J->m;
    const int H = m->heads, KV = m->kv_heads, D = m->head_dim, qd = H * D * 2, kvd = KV * D;
    const int rot = (int)(D * m->rope_frac), wq = qd + 2 * kvd;
    const float *qnw = (const float *)J->L->q_norm.data, *kc = J->kc, *vc = J->vc;
    float sc[J->pos + J->n], q[256];
    for (int t = 0; t < J->n; t++) {
        /* p: the token's position. A branch token is at the position after ckpt_t and sees the cache up to
         * ckpt_t and itself (its K / V are in slot pos + t): the same terms in the same order as a pass that
         * runs it as an ordinary token there */
        const int br = t == m->branch_t, p = br ? J->pos + m->ckpt_t + 1 : J->pos + t, self = J->pos + t;
        const float *row = J->qkv + (size_t)t * wq;
        float *o = J->att + (size_t)t * H * D;
        for (int h = H * part / nparts; h < H * (part + 1) / nparts; h++) {
            const float *qh = row + h * 2 * D, *gate = qh + D;
            rmsnorm(q, qh, qnw, D, m->eps, 1);
            rope(q, p, rot, m->theta);
            const int j = h / (H / KV);
            float mx = -1e30f, sum = 0;
            for (int s = 0; s <= p; s++) {
                sc[s] = dot(q, kc + (size_t)(s == p ? self : s) * kvd + j * D, D) / sqrtf((float)D);
                mx = sc[s] > mx ? sc[s] : mx;
            }
            for (int s = 0; s <= p; s++)
                sc[s] = expf(sc[s] - mx), sum += sc[s];
            float *oh = o + h * D;
            for (int i = 0; i < D; i++)
                oh[i] = 0;
            for (int s = 0; s <= p; s++) {
                const float w = sc[s] / sum, *vp = vc + (size_t)(s == p ? self : s) * kvd + j * D;
                for (int i = 0; i < D; i++)
                    oh[i] += w * vp[i];
            }
            for (int i = 0; i < D; i++)
                oh[i] *= sigm(gate[i]);
        }
    }
}

/* -D QW_ATTN_CHECK: an accelerated attention (out) against the same sums in fp32 from the fp32 cache, before the
 * gates. Also what parts of an 8-bit (attn_check > 1: that many bits) format would cost on their own: the scores
 * from quantized q and K with exact V (diag 0), exact scores with 8-bit V (diag 1). */
static void fa_check(qw_model *m, int nt, const float *qn, const int *lim, const int *extra, const float *out,
                     const float *kc, const float *vc) {
    const int H = m->heads, KV = m->kv_heads, D = m->head_dim, kvd = KV * D;
    const float lv = (float)((1 << ((m->attn_check > 1 ? m->attn_check : 8) - 1)) - 1), isd = 1.0f / sqrtf((float)D);
    for (int i = 0; i < nt; i++)
        for (int h = 0; h < H; h++) {
            const float *q = qn + ((size_t)i * H + h) * D, *oa = out + ((size_t)i * H + h) * D;
            const int j = h / (H / KV), top = extra[i] >= lim[i] ? extra[i] + 1 : lim[i];
            float sc[top], sc1[top], mx = -1e30f, mx1 = -1e30f, sum = 0, s1 = 0, o[D], o1[D], o2[D], qq[D], aq = 0;
            for (int d = 0; d < D; d++)
                aq = fabsf(q[d]) > aq ? fabsf(q[d]) : aq;
            for (int d = 0; d < D; d++)
                qq[d] = rintf(q[d] / aq * lv) * aq / lv, o[d] = 0, o1[d] = 0, o2[d] = 0;
            for (int s = 0; s < top; s++) {
                const float *kp = kc + (size_t)s * kvd + j * D;
                const int vis = s < lim[i] || s == extra[i];
                float ak = 0, acc = 0;
                for (int d = 0; d < D; d++)
                    ak = fabsf(kp[d]) > ak ? fabsf(kp[d]) : ak;
                for (int d = 0; d < D; d++)
                    acc += ak > 0 ? qq[d] * (rintf(kp[d] / ak * lv) * ak / lv) : 0;
                sc[s] = vis ? dot(q, kp, D) * isd : -1e30f, sc1[s] = vis ? acc * isd : -1e30f;
                mx = sc[s] > mx ? sc[s] : mx, mx1 = sc1[s] > mx1 ? sc1[s] : mx1;
                if (vis)
                    m->attn_diag[2] += (double)(sc1[s] - sc[s]) * (sc1[s] - sc[s]), m->attn_diag[3] += 1;
            }
            for (int s = 0; s < top; s++) {
                const float w = expf(sc[s] - mx), w1 = expf(sc1[s] - mx1), *vp = vc + (size_t)s * kvd + j * D;
                float av = 0;
                for (int d = 0; d < D; d++)
                    av = fabsf(vp[d]) > av ? fabsf(vp[d]) : av;
                sum += w, s1 += w1;
                for (int d = 0; d < D; d++) {
                    o[d] += w * vp[d], o1[d] += w1 * vp[d];
                    o2[d] += w * (av > 0 ? rintf(vp[d] / av * 127.0f) * av / 127.0f : 0);
                }
            }
            for (int d = 0; d < D; d++) {
                const double r = o[d] / sum, e = oa[d] - r, e1 = o1[d] / s1 - r, e2 = o2[d] / sum - r;
                m->attn_err2 += e * e, m->attn_ref2 += r * r, m->attn_diag[0] += e1 * e1, m->attn_diag[1] += e2 * e2;
            }
            m->attn_diag[4] = mx > m->attn_diag[4] ? mx : m->attn_diag[4];
        }
}

/* the heads on the accelerator (m->attn_run), four query tokens at a time; the gates stay here */
static void fa_accel(qw_model *m, const qw_layer *L, int slot, const float *qkv, const float *kc, const float *vc,
                     float *att, int n, int pos) {
    const int H = m->heads, KV = m->kv_heads, D = m->head_dim, qd = H * D * 2, kvd = KV * D;
    const int rot = (int)(D * m->rope_frac), wq = qd + 2 * kvd;
    const float *qnw = (const float *)L->q_norm.data;
    float qn[4 * H * D], out[4 * H * D];
    m->attn_sync(m->attn_ctx, slot, kc, vc, pos, n);
    for (int t0 = 0; t0 < n; t0 += 4) {
        const int nt = n - t0 < 4 ? n - t0 : 4;
        int lim[4], extra[4];
        for (int i = 0; i < nt; i++) {
            const int t = t0 + i, br = t == m->branch_t, p = br ? pos + m->ckpt_t + 1 : pos + t;
            lim[i] = br ? p : p + 1, extra[i] = br ? pos + t : -1;
            for (int h = 0; h < H; h++) {
                rmsnorm(qn + ((size_t)i * H + h) * D, qkv + (size_t)t * wq + h * 2 * D, qnw, D, m->eps, 1);
                rope(qn + ((size_t)i * H + h) * D, p, rot, m->theta);
            }
        }
        m->attn_run(m->attn_ctx, slot, nt, qn, lim, extra, out);
        m->attn_calls++;
        if (m->attn_check)
            fa_check(m, nt, qn, lim, extra, out, kc, vc);
        for (int i = 0; i < nt; i++)
            for (int h = 0; h < H; h++) {
                const float *gate = qkv + (size_t)(t0 + i) * wq + h * 2 * D + D, *oh = out + ((size_t)i * H + h) * D;
                float *o = att + (size_t)(t0 + i) * H * D + h * D;
                int d = 0;
#ifdef __aarch64__
                for (; d + 4 <= D; d += 4)
                    vst1q_f32(o + d, vdivq_f32(vld1q_f32(oh + d),
                                               vaddq_f32(vdupq_n_f32(1.0f), exp4(vnegq_f32(vld1q_f32(gate + d))))));
#endif
                for (; d < D; d++)
                    o[d] = oh[d] * sigm(gate[d]);
            }
    }
}

static void full_attn(qw_model *m, const qw_layer *L, int slot, float *kc, float *vc, int n, int pos) {
    const int H = m->heads, KV = m->kv_heads, D = m->head_dim, qd = H * D * 2, kvd = KV * D;
    const int rot = (int)(D * m->rope_frac), wq = qd + 2 * kvd;
    float *qkv = m->buf0, *att = m->buf1;
    {
        PROF_T0(m);
        m->matmul(m->matmul_ctx, &L->qkv, m->xn, n, qkv);
        PROF_ADD(m, QW_P_MATMUL);
    }
    PROF_T0(m);
    const float *knw = (const float *)L->k_norm.data;
    for (int t = 0; t < n; t++) { /* k_norm + RoPE into the cache, v as is */
        /* a branch token sits at the position after ckpt_t; its K / V are kept in the pass's own cache slot
         * (pos + t) until qw_commit_branch moves them */
        const int p = pos + t, pr = t == m->branch_t ? pos + m->ckpt_t + 1 : p;
        const float *row = qkv + (size_t)t * wq;
        for (int j = 0; j < KV; j++) {
            float *kp = kc + (size_t)p * kvd + j * D;
            rmsnorm(kp, row + qd + j * D, knw, D, m->eps, 1);
            rope(kp, pr, rot, m->theta);
            memcpy(vc + (size_t)p * kvd + j * D, row + qd + kvd + j * D, sizeof(float) * D);
        }
    }
    if (m->attn_run && slot >= 0 && pos + n >= m->attn_min)
        fa_accel(m, L, slot, qkv, kc, vc, att, n, pos);
    else {
        struct fa_job fj = {m, L, qkv, kc, vc, att, n, pos};
        par_run(m, fa_heads_part, &fj);
    }
    PROF_ADD(m, QW_P_ATTN);
    PROF_RE(m);
    m->matmul(m->matmul_ctx, &L->o, att, n, m->buf2);
    PROF_ADD(m, QW_P_MATMUL);
}

/* the full-attention heads alone (what an accelerator would take over): n tokens at position pos of the first
 * full layer, on a cache and queries filled with pseudo-random values. Returns the seconds of one run. */
double qw_attn_bench(qw_model *m, int pos, int n, float *out, int accel, int fill) {
    const int H = m->heads, KV = m->kv_heads, D = m->head_dim, kvd = KV * D, wq = H * D * 2 + 2 * kvd;
    const qw_layer *L = 0;
    for (int i = 0; i < m->layers && !L; i++)
        if (m->layer[i].full)
            L = &m->layer[i];
    if (!L || !m->now || pos + n > m->max_ctx || n > m->max_batch)
        return -1;
    uint32_t r = 12345;
    for (size_t i = 0; fill && i < (size_t)(pos + n) * kvd; i++) {
        r = r * 1664525u + 1013904223u, m->kcache[i] = ((int)(r >> 9) % 2001 - 1000) * 0.002f;
        r = r * 1664525u + 1013904223u, m->vcache[i] = ((int)(r >> 9) % 2001 - 1000) * 0.002f;
    }
    for (size_t i = 0; fill && i < (size_t)n * wq; i++)
        r = r * 1664525u + 1013904223u, m->buf0[i] = ((int)(r >> 9) % 2001 - 1000) * 0.002f;
    const int bt = m->branch_t;
    m->branch_t = -1;
    struct fa_job fj = {m, L, m->buf0, m->kcache, m->vcache, out ? out : m->buf1, n, pos};
    double t0 = m->now();
    if (accel)
        fa_accel(m, L, 0, m->buf0, m->kcache, m->vcache, out ? out : m->buf1, n, pos);
    else
        par_run(m, fa_heads_part, &fj);
    const double dt = m->now() - t0;
    m->branch_t = bt;
    return dt;
}

static void mlp(qw_model *m, const qw_layer *L, int n) {
    const int F = m->ffn;
    float *gu = m->buf0, *h = m->buf1;
    {
        PROF_T0(m);
        m->matmul(m->matmul_ctx, &L->mlp_gu, m->xn, n, gu);
        PROF_ADD(m, QW_P_MATMUL);
    }
    {
        PROF_T0(m);
        for (int t = 0; t < n; t++) {
            struct silu_job sj = {h + (size_t)t * F, gu + (size_t)t * 2 * F, gu + (size_t)t * 2 * F + F, F};
            par_run(m, silu_part, &sj);
        }
        PROF_ADD(m, QW_P_MLPACT);
    }
    PROF_T0(m);
    m->matmul(m->matmul_ctx, &L->mlp_down, h, n, m->buf2);
    PROF_ADD(m, QW_P_MATMUL);
}

/* one decoder layer on m->x (n tokens): attention (full or linear) and the MLP, each with its residual */
static void decoder_layer(qw_model *m, const qw_layer *L, int li, float *kc, float *vc, int n, int pos) {
    const int Hd = m->hidden;
    for (int t = 0; t < n; t++)
        rmsnorm(m->xn + (size_t)t * Hd, m->x + (size_t)t * Hd, (const float *)L->in_norm.data, Hd, m->eps, 1);
    if (L->full)
        full_attn(m, L, li >= 0 ? m->slot[li] : m->n_full, kc, vc, n, pos); /* (the MTP layer: after the model's) */
    else
        linear_attn(m, li, n);
    for (size_t i = 0; i < (size_t)n * Hd; i++)
        m->x[i] += m->buf2[i];
    for (int t = 0; t < n; t++)
        rmsnorm(m->xn + (size_t)t * Hd, m->x + (size_t)t * Hd, (const float *)L->post_norm.data, Hd, m->eps, 1);
    mlp(m, L, n);
    for (size_t i = 0; i < (size_t)n * Hd; i++)
        m->x[i] += m->buf2[i];
}

int qw_forward_ex(qw_model *m, const int *tok, int n, int pos, int nlog, int ckpt_t) {
    const int Hd = m->hidden;
    const size_t kvd = (size_t)m->kv_heads * m->head_dim;
    if (n > m->max_batch || pos + n > m->max_ctx || nlog < 1 || nlog > QW_MAX_LOG || nlog > n)
        return -1;
    m->ckpt_t = ckpt_t;
    /* m->branch_t (set by the caller for this call, -1 otherwise): the LAST token is an alternative to the
     * token after ckpt_t -- same position, the same history up to ckpt_t; it changes no state (record slot
     * branch_t - ckpt_t - 1, cache slot pos + branch_t: qw_commit_branch) */
    if (m->branch_t >= 0 &&
        (m->branch_t != n - 1 || ckpt_t < 0 || m->branch_t - ckpt_t - 1 >= QW_MAX_SPEC || m->branch_t < ckpt_t + 2))
        m->branch_t = -1;
    for (int t = 0; t < n; t++)
        embed_row(m, tok[t], m->x + (size_t)t * Hd);
    for (int li = 0; li < m->layers; li++) {
        const size_t off = (size_t)m->slot[li] * m->max_ctx * kvd;
        decoder_layer(m, &m->layer[li], li, m->kcache + off, m->vcache + off, n, pos);
    }
    m->ckpt_t = -1;
    m->branch_t = -1;
    memcpy(m->hid_pre, m->x, sizeof(float) * (size_t)n * Hd);
    for (int t = 0; t < n; t++)
        rmsnorm(m->hid + (size_t)t * Hd, m->x + (size_t)t * Hd, (const float *)m->final_norm.data, Hd, m->eps, 1);
    {
        PROF_T0(m);
        /* lm_rows > 0 (NOT exact): the next token is picked among the first lm_rows rows of the frequency-ordered
         * lm_head only (whole launches). A token further down the order cannot be produced: the model then emits
         * its best token of the short list instead. m->lm_n: the rows computed = the stride of m->logits. */
        qw_mat lm = m->lm_head;
        if (m->lm_rows > 0 && m->lm_rows < lm.rows && m->lm_perm) {
            lm.rows = (m->lm_rows + 4095) / 4096 * 4096;
            lm.prow = lm.rows;
        }
        m->lm_n = lm.rows;
        m->matmul(m->matmul_ctx, &lm, m->hid + (size_t)(n - nlog) * Hd, nlog, m->logits);
        PROF_ADD(m, QW_P_LM);
    }
    return 0;
}

int qw_forward(qw_model *m, const int *tok, int n, int pos) { return qw_forward_ex(m, tok, n, pos, 1, -1); }

void qw_commit(qw_model *m) {
    for (int i = 0; i < m->n_la; i++)
        m->la_cur[i] ^= 1;
}

struct rp_job {
    qw_model *m;
    int sl, j, r0; /* record slots r0 .. r0 + j - 1 */
    qw_state_t *Slive, *Sspec;
    float *Gspec;
};

/* qw_commit_partial for a range of value heads: the forward's updates of the j kept tokens, in its order */
static void replay_part(void *c, int part, int nparts) {
    const struct rp_job *J = (const struct rp_job *)c;
    const qw_model *m = J->m;
    const int kd = m->la_kd, vd = m->la_vd, kh = m->la_kh, vh = m->la_vh, keyd = kh * kd, vald = vh * vd;
    for (int h = vh * part / nparts; h < vh * (part + 1) / nparts; h++) {
        const int hk = h / (vh / kh);
        for (int r = J->r0; r < J->r0 + J->j; r++) {
            const size_t rbase = (size_t)J->sl * QW_MAX_SPEC + r;
            const float *rk = m->rec_k + rbase * keyd, *rkv = m->rec_kv + rbase * vald;
            const float *rsig = m->rec_sig + rbase * vh, *rkeep = m->rec_keep + rbase * vh;
            const qw_state_t *Si = (r == J->r0 ? J->Slive : J->Sspec) + (size_t)h * kd * vd;
            dn_update(J->Sspec + (size_t)h * kd * vd, Si, rk + hk * kd, rkv + (size_t)h * vd, rsig[h], rkeep[h], kd,
                      vd);
            J->Gspec[h] = rsig[h];
        }
    }
}

/* the state after the checkpoint token and then the tokens of record slots r0 .. r0 + j - 1 */
static void commit_records(qw_model *m, int r0, int j);

void qw_commit_partial(qw_model *m, int j, int nspec) {
    if (j >= nspec) {
        qw_commit(m);
        return;
    }
    qw_rollback(m); /* the conv state back to the checkpoint, the live bank = the state after it */
    if (j <= 0)
        return;
    commit_records(m, 0, j);
}

/* After a pass with a branch token (qw_forward_ex) that turned out to be the token after the checkpoint: the
 * state after [.., checkpoint token, branch token]. `pos` is the pass's first position, `ckpt_t` / `branch_t`
 * what the pass ran with. */
void qw_commit_branch(qw_model *m, int pos, int ckpt_t, int branch_t) {
    const size_t kvd = (size_t)m->kv_heads * m->head_dim;
    qw_rollback(m);
    commit_records(m, branch_t - ckpt_t - 1, 1);
    for (int li = 0; li < m->layers; li++) { /* its K / V to its position in the full-attention caches */
        if (!m->layer[li].full)
            continue;
        const size_t off = (size_t)m->slot[li] * m->max_ctx * kvd;
        memcpy(m->kcache + off + (size_t)(pos + ckpt_t + 1) * kvd, m->kcache + off + (size_t)(pos + branch_t) * kvd,
               sizeof(float) * kvd);
        memcpy(m->vcache + off + (size_t)(pos + ckpt_t + 1) * kvd, m->vcache + off + (size_t)(pos + branch_t) * kvd,
               sizeof(float) * kvd);
    }
}

static void commit_records(qw_model *m, int r0, int j) {
    const int kd = m->la_kd, vd = m->la_vd, kh = m->la_kh, vh = m->la_vh, K = m->conv_k;
    const int keyd = kh * kd, vald = vh * vd, convc = 2 * keyd + vald;
    const size_t ssz = (size_t)vh * kd * vd, bank = (size_t)m->n_la * ssz, gbank = (size_t)m->n_la * vh;
    for (int li = 0; li < m->layers; li++) {
        if (m->layer[li].full)
            continue;
        const int sl = m->slot[li], cur = m->la_cur[sl];
        qw_state_t *Slive = m->la_state + cur * bank + (size_t)sl * ssz,
                   *Sspec = m->la_state + (1 - cur) * bank + (size_t)sl * ssz;
        float *Gspec = m->la_sigma + (1 - cur) * gbank + (size_t)sl * vh;
        float *cs = m->conv_state + (size_t)sl * convc * (K - 1);
        {
            struct rp_job rj = {m, sl, j, r0, Slive, Sspec, Gspec};
            par_run(m, replay_part, &rj);
        }
        for (int r = r0; r < r0 + j; r++) {
            const size_t rbase = (size_t)sl * QW_MAX_SPEC + r;
            const float *in = m->rec_in + rbase * convc; /* the conv state: shift the token's input in */
            for (int c = 0; c < convc; c++) {
                float *st = cs + (size_t)c * (K - 1);
                for (int q = 0; q < K - 2; q++)
                    st[q] = st[q + 1];
                st[K - 2] = in[c];
            }
        }
    }
    qw_commit(m);
}

void qw_rollback(qw_model *m) { /* the live DeltaNet bank still holds the state after ckpt_t */
    const size_t convc = (size_t)2 * m->la_kh * m->la_kd + (size_t)m->la_vh * m->la_vd;
    memcpy(m->conv_state, m->conv_ckpt, sizeof(float) * (size_t)m->n_la * convc * (m->conv_k - 1));
}

/* MTP (Qwen3-Next style): x = fc([norm_e(embed(next token)), norm_h(hidden)]), one full-attention decoder
 * layer with its own KV cache, the MTP norm, the shared lm_head */
int qw_mtp(qw_model *m, const int *tok, const float *hid, int n, int pos, int want) {
    const int Hd = m->hidden;
    if (!m->mtp || n > m->max_batch || pos + n > m->max_ctx || pos < 0)
        return -1;
    float *cat = m->buf1; /* [n][2 Hd] */
    for (int t = 0; t < n; t++) {
        embed_row(m, tok[t], m->xn);
        rmsnorm(cat + (size_t)t * 2 * Hd, m->xn, (const float *)m->mtp_norm_e.data, Hd, m->eps, 1);
        rmsnorm(cat + (size_t)t * 2 * Hd + Hd, hid + (size_t)t * Hd, (const float *)m->mtp_norm_h.data, Hd, m->eps, 1);
    }
    m->matmul(m->matmul_ctx, &m->mtp_fc, cat, n, m->x);
    decoder_layer(m, &m->mtp_layer, -1, m->mtp_k, m->mtp_v, n, pos);
    if (!want)
        return 0;
    rmsnorm(m->xn, m->x + (size_t)(n - 1) * Hd, (const float *)m->mtp_norm.data, Hd, m->eps, 1);
    qw_mat lm = m->lm_head; /* a draft vocabulary: the first rows (whole 4096-row launches) of lm_head */
    if (m->mtp_vocab > 0 && m->mtp_vocab < lm.rows) {
        lm.rows = (m->mtp_vocab + 4095) / 4096 * 4096;
        lm.prow = lm.rows;
    }
    m->matmul(m->matmul_ctx, &lm, m->xn, 1, m->mlogits);
    if (m->spec_branch) { /* the draft's second choice: qw_generate's branch token */
        const int a1 = qw_argmax(m->mlogits, lm.rows);
        int a2 = a1 ? 0 : 1;
        for (int i = 0; i < lm.rows; i++)
            if (i != a1 && m->mlogits[i] > m->mlogits[a2])
                a2 = i;
        m->mtp_second = m->lm_perm ? m->lm_perm[a2] : a2;
    }
    return qw_token(m, m->mlogits, lm.rows);
}

int qw_token(const qw_model *m, const float *logits, int rows) {
    const int i = qw_argmax(logits, rows);
    return m->lm_perm ? m->lm_perm[i] : i;
}

int qw_argmax(const float *v, int n) {
    int b = 0;
    for (int i = 1; i < n; i++)
        if (v[i] > v[b])
            b = i;
    return b;
}

static int is_stop(int t, const int *stop, int nstop) {
    for (int i = 0; i < nstop; i++)
        if (t == stop[i])
            return 1;
    return 0;
}

/* Is the draft the model's next token? Exactly: its best token. With m->accept_margin > 0 (NOT greedy-exact) also
 * a draft whose logit is within the margin of the best one -- a near tie the model would also pick at a low
 * sampling temperature; counted in *near. */
static int draft_ok(qw_model *m, const float *lg, int draft, int *near) {
    const int best = qw_argmax(lg, m->lm_n);
    if ((m->lm_perm ? m->lm_perm[best] : best) == draft)
        return 1;
    if (m->accept_margin <= 0)
        return 0;
    if (!m->lm_row && m->lm_perm) { /* token id -> row, built once */
        const int rows = m->lm_head.rows;
        m->lm_row = (int32_t *)malloc(sizeof(int32_t) * (size_t)(m->vocab > rows ? m->vocab : rows));
        for (int i = 0; m->lm_row && i < m->vocab; i++)
            m->lm_row[i] = -1;
        for (int r = 0; m->lm_row && r < rows; r++)
            if (m->lm_perm[r] >= 0 && m->lm_perm[r] < m->vocab)
                m->lm_row[m->lm_perm[r]] = r;
    }
    const int row = m->lm_perm ? (m->lm_row && draft >= 0 && draft < m->vocab ? m->lm_row[draft] : -1) : draft;
    if (row < 0 || row >= m->lm_n || lg[best] - lg[row] > m->accept_margin)
        return 0;
    (*near)++;
    return 1;
}

int qw_generate(qw_model *m, const int *prompt, int n, int ngen, int spec, const int *stop, int nstop, qw_emit_fn emit,
                void *ctx, double (*now)(void), qw_gen_stats *st) {
    const int Hd = m->hidden, B = m->max_batch;
    float *last = (float *)malloc(sizeof(float) * Hd);
    memset(st, 0, sizeof *st);
    spec = spec && m->mtp;
    double t0 = now ? now() : 0;
    int pos = 0;
    for (int i = 0; i < n; i += B) {
        const int nb = n - i < B ? n - i : B;
        if (qw_forward_ex(m, prompt + i, nb, i, 1, -1))
            return -1;
        const int pairs = n - i - 1 < nb ? n - i - 1 : nb; /* MTP cache: (next token, this hidden) */
        if (spec && pairs > 0)
            qw_mtp(m, prompt + i + 1, m->mtp_hid_pre ? m->hid_pre : m->hid, pairs, i + m->mtp_pos_off, 0);
        if (i + nb == n)
            memcpy(last, (m->mtp_hid_pre ? m->hid_pre : m->hid) + (size_t)(nb - 1) * Hd, sizeof(float) * Hd);
    }
    pos = n;
    double t1 = now ? now() : 0;
    st->prefill_s = t1 - t0;
    int t = qw_token(m, m->logits, m->lm_n);
    int streak = 0; /* passes in a row that accepted all their drafts (spec_adapt) */
    emit(ctx, t), st->emitted++;
    while (st->emitted < ngen && !is_stop(t, stop, nstop)) {
        st->steps++;
        if (!spec) {
            if (qw_forward_ex(m, &t, 1, pos++, 1, -1))
                break;
            t = qw_token(m, m->logits, m->lm_n);
            emit(ctx, t), st->emitted++;
            continue;
        }
        /* k drafts: the MTP chained on its own output hidden (pre-norm), then one verify pass over [t, d1..dk] */
        int k = m->spec_k < 1 ? 1 : m->spec_k > QW_MAX_SPEC ? QW_MAX_SPEC : m->spec_k;
        /* adaptive: after spec_adapt passes in a row that accepted every draft the text is easy to predict (a
         * list, code, a count) -- one more draft, in the pass's spare token slot instead of the branch, so such a
         * pass can yield k + 2 tokens. One full pass is not enough: on ordinary text the third draft then mostly
         * fails and the branch is lost (measured: slower). */
        if (m->spec_adapt > 0 && streak >= m->spec_adapt && k < QW_MAX_SPEC)
            k++;
        int toks[QW_MAX_SPEC + 2];
        float *dh = m->hid_pre + (size_t)(B - 1) * Hd; /* scratch row for the chained hidden (B >= 2) */
        toks[0] = t;
        const float *hsrc0 = last;
        int nd = 0, alt = -1;
        for (int i = 0; i < k && pos + 1 + i <= m->max_ctx; i++) {
            toks[1 + i] = qw_mtp(m, &toks[i], hsrc0, 1, pos - 1 + i + m->mtp_pos_off, 1);
            if (i == 0)
                alt = m->mtp_second;
            memcpy(dh, m->x, sizeof(float) * Hd); /* the MTP layer's output: the next draft's hidden */
            hsrc0 = dh;
            nd++;
        }
        st->drafted += nd;
        /* a spare token slot of the pass (the linear layers are per token, so it costs no launch): the first
         * draft's second choice as a BRANCH -- an alternative token at draft 1's position. When draft 1 is wrong
         * and the branch is the true token, the pass still yields that token and the one after it. */
        const int br = m->spec_branch && nd >= 1 && nd < QW_MAX_SPEC && 1 + nd < B && 1 + nd < QW_MAX_LOG &&
                       pos + 2 + nd <= m->max_ctx && alt >= 0 && alt != toks[1];
        if (br)
            toks[1 + nd] = alt, m->branch_t = 1 + nd, st->drafted++;
        if (pos + 1 + nd > m->max_ctx || qw_forward_ex(m, toks, 1 + nd + br, pos, 1 + nd + br, 0))
            break;
        const float *hsrc = m->mtp_hid_pre ? m->hid_pre : m->hid;
        int j = 0, stopped = 0;
        while (j < nd && draft_ok(m, m->logits + (size_t)j * m->lm_n, toks[1 + j], &st->near)) {
            j++;
            st->accepted++;
            emit(ctx, toks[j]), st->emitted++;
            if (is_stop(toks[j], stop, nstop) || st->emitted >= ngen) {
                stopped = 1;
                break;
            }
        }
        if (stopped)
            break;
        if (br && j == 0 && qw_token(m, m->logits, m->lm_n) == alt) { /* draft 1 wrong, the branch right */
            st->accepted++, st->branched++;
            emit(ctx, alt), st->emitted++;
            if (is_stop(alt, stop, nstop) || st->emitted >= ngen)
                break;
            streak = 0;
            qw_commit_branch(m, pos, 0, 1 + nd); /* the state after [t, alt] */
            t = qw_token(m, m->logits + (size_t)(1 + nd) * m->lm_n, m->lm_n);
            memcpy(last, hsrc + (size_t)(1 + nd) * Hd, sizeof(float) * Hd);
            pos += 2;
            emit(ctx, t), st->emitted++;
            continue;
        }
        /* passes in a row whose drafts held: all of them, or -- once the extra draft is on -- at least the
         * spec_k regular ones (the extra one failing does not make the text hard) */
        streak = j == nd || j >= (m->spec_k < 1 ? 1 : m->spec_k) ? streak + 1 : 0;
        qw_commit_partial(m, j, nd); /* the state after token j of the pass */
        t = qw_token(m, m->logits + (size_t)j * m->lm_n, m->lm_n);
        memcpy(last, hsrc + (size_t)j * Hd, sizeof(float) * Hd);
        pos += j + 1;
        emit(ctx, t), st->emitted++;
    }
    st->decode_s = (now ? now() : 0) - t1;
    free(last);
    return 0;
}
