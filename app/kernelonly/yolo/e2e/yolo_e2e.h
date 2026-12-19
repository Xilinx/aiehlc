/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * YOLO26 application pre- and post-processing, shared by the x86 reference (e2e_x86.c, through e2e_ref.py) and the
 * board (yolo_e2e_net.h inside the generated whole-network program). Plain C, no libm, no allocation.
 *
 * Pre-processing (ye2e_preprocess): decoded RGB uint8 [h][w][3] -> the network's int8 input as P8 pixel words.
 *   letterbox: r = min(H / h, W / w), new size round(h r) x round(w r) (round half to even, as Python), bilinear
 *   resize in the fixed-point form of OpenCV's INTER_LINEAR for 8-bit images (11-bit coefficients), centred, pad
 *   value 114 (yolo_graph.letterbox); quantize: in_lut[pixel] (yolo_quant.quant_input, one table for the model);
 *   one output pixel = one 64-bit word: lane 0 R, lane 1 G, lane 2 B, lanes 3..7 zero (the engine's image buffer).
 *   ye2e_store_p8 copies the [H][W] words into the interior of a P8 plane [H + 2][pitch][8].
 * Post-processing (ye2e_postprocess): the six head tensors (box / class per stride 8, 16, 32; P8, int8) -> the
 *   detections of yolo_eval.decode followed by the score threshold and the letterbox inverse (web/aie_serve.py):
 *   YOLO26 is NMS free (one2one head): the max_det anchors with the best class score, then the max_det
 *   (anchor, class) pairs with the best score, ties by index; box = (anchor centre -+ distances) * stride.
 *   Dequantization and the sigmoid are tables indexed by the int8 value (box_tab, score_tab: generated on x86 by
 *   e2e_ref.py), so the board computes no exp and its detections are bit-identical to the x86 run.
 * Floating point: only table values, +, -, * by the stride and one division per coordinate; no a * b + c form, so a
 * fused multiply-add cannot change a result between x86 and the A78.
 ******************************************************************************/
#ifndef YOLO_E2E_H
#define YOLO_E2E_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define YE2E_MAX_SIDE 640  /* largest network input side the work arrays hold */
#define YE2E_LEVELS 3
#define YE2E_MAX_DET 300
#define YE2E_MAX_NC 80
#define YE2E_MAX_ANCHORS 8400 /* 80 x 80 + 40 x 40 + 20 x 20 */
#define YE2E_COEF_BITS 11     /* OpenCV INTER_RESIZE_COEF_BITS */

/* the model's application constants (generated: e2e_data.h ye2e_model) */
typedef struct {
    int in_h, in_w;                     /* network input */
    int pad_value;                      /* letterbox pad (114) */
    int8_t in_lut[256];                 /* uint8 pixel -> int8 input */
    int nc;                             /* classes */
    int stride[YE2E_LEVELS];
    int gh[YE2E_LEVELS], gw[YE2E_LEVELS];
    double box_tab[YE2E_LEVELS][256];   /* [int8 + 128] -> (q - zero point) * scale of the level's box head */
    double score_tab[YE2E_LEVELS][256]; /* [int8 + 128] -> sigmoid((q - zero point) * scale) of the class head */
    double conf;                        /* score threshold */
    int max_det;
} ye2e_model_t;

/* the letterbox of one image (the post-processing inverts it) */
typedef struct {
    int src_h, src_w, new_h, new_w, top, left;
    double r;
} ye2e_lb_t;

/* a P8 tensor: planes of [H + 2][pitch / 8 px][8 lanes] int8; channel c is lane c % 8 of plane c / 8 */
typedef struct {
    const int8_t *p;
    long plane, pitch; /* bytes of one plane, of one row */
} ye2e_p8_t;

typedef struct {
    double x1, y1, x2, y2, score; /* box in source image pixels */
    int cls, level, gy, gx;       /* class, head level, anchor cell */
    int q_score;                  /* the class head's int8 value */
} ye2e_det_t;

/* round half to even of v >= 0 (Python round, OpenCV cvRound) */
static inline long ye2e_round_even(double v) {
    const long f = (long)v;
    const double d = v - (double)f;
    if (d > 0.5)
        return f + 1;
    if (d < 0.5)
        return f;
    return (f & 1) ? f + 1 : f;
}

static inline void ye2e_letterbox_plan(const ye2e_model_t *m, int h, int w, ye2e_lb_t *lb) {
    const double rh = (double)m->in_h / (double)h, rw = (double)m->in_w / (double)w;
    lb->r = rh < rw ? rh : rw;
    lb->src_h = h, lb->src_w = w;
    lb->new_h = (int)ye2e_round_even((double)h * lb->r);
    lb->new_w = (int)ye2e_round_even((double)w * lb->r);
    lb->top = (m->in_h - lb->new_h) / 2;
    lb->left = (m->in_w - lb->new_w) / 2;
}

/* OpenCV's linear-resize tables of one axis: source index and the two 11-bit coefficients per output position.
 * OpenCV clamps the x axis in the table (index and fraction); on the y axis it keeps the fraction and clips the
 * two source rows when it reads them (so a row above / below the image blends the edge row with itself, which
 * rounds differently from a weight of 1): clamp = 0, and the caller clips ofs and ofs + 1. */
static inline void ye2e_axis(int src, int dst, int clamp, int *ofs, short *coef) {
    const double inv = (double)dst / (double)src, scale = 1.0 / inv;
    for (int d = 0; d < dst; d++) {
        volatile double t = ((double)d + 0.5) * scale; /* volatile: the product is rounded before the subtraction */
        float f = (float)(t - 0.5);
        int s = (int)f;
        if (f < (float)s)
            s--; /* floor */
        f -= (float)s;
        if (clamp && s < 0)
            f = 0.f, s = 0;
        if (clamp && s >= src - 1)
            f = 0.f, s = src - 1;
        const float c0 = 1.f - f;
        ofs[d] = s;
        coef[2 * d] = (short)ye2e_round_even((double)(c0 * (float)(1 << YE2E_COEF_BITS)));
        coef[2 * d + 1] = (short)ye2e_round_even((double)(f * (float)(1 << YE2E_COEF_BITS)));
    }
}

/* one source row resized horizontally: out[3 * new_w] in 11-bit fixed point */
static inline void ye2e_hrow(const uint8_t *row, int src_w, int new_w, const int *xofs, const short *xc, int *out) {
    for (int x = 0; x < new_w; x++) {
        const int s0 = 3 * xofs[x], s1 = xofs[x] + 1 < src_w ? s0 + 3 : s0;
        const int a0 = xc[2 * x], a1 = xc[2 * x + 1];
        out[3 * x] = row[s0] * a0 + row[s1] * a1;
        out[3 * x + 1] = row[s0 + 1] * a0 + row[s1 + 1] * a1;
        out[3 * x + 2] = row[s0 + 2] * a0 + row[s1 + 2] * a1;
    }
}

/* rgb [h][w][3] -> out [in_h][in_w] P8 pixel words; lb receives the letterbox. Returns 0, or -1 when the network
 * input is larger than the work arrays. */
static inline int ye2e_preprocess(const ye2e_model_t *m, const uint8_t *rgb, int h, int w, uint64_t *out,
                                  ye2e_lb_t *lb) {
    static int xofs[YE2E_MAX_SIDE], yofs[YE2E_MAX_SIDE];
    static short xc[2 * YE2E_MAX_SIDE], yc[2 * YE2E_MAX_SIDE];
    static int rows[2][3 * YE2E_MAX_SIDE];
    static uint64_t lw[3][256];
    const int H = m->in_h, W = m->in_w;
    ye2e_letterbox_plan(m, h, w, lb);
    if (H > YE2E_MAX_SIDE || W > YE2E_MAX_SIDE)
        return -1;
    for (int c = 0; c < 3; c++)
        for (int v = 0; v < 256; v++)
            lw[c][v] = (uint64_t)(uint8_t)m->in_lut[v] << (8 * c);
    const uint64_t padw = lw[0][m->pad_value] | lw[1][m->pad_value] | lw[2][m->pad_value];
    const int nh = lb->new_h, nw = lb->new_w, same = nh == h && nw == w;
    if (!same) {
        ye2e_axis(w, nw, 1, xofs, xc);
        ye2e_axis(h, nh, 0, yofs, yc);
    }
    int have[2] = {-1, -1}; /* the source row each cached horizontal row holds */
    for (int y = 0; y < H; y++) {
        uint64_t *o = out + (long)y * W;
        const int dy = y - lb->top;
        if (dy < 0 || dy >= nh) {
            for (int x = 0; x < W; x++)
                o[x] = padw;
            continue;
        }
        for (int x = 0; x < lb->left; x++)
            o[x] = padw;
        for (int x = lb->left + nw; x < W; x++)
            o[x] = padw;
        o += lb->left;
        if (same) {
            const uint8_t *s = rgb + (long)dy * w * 3;
            for (int x = 0; x < nw; x++)
                o[x] = lw[0][s[3 * x]] | lw[1][s[3 * x + 1]] | lw[2][s[3 * x + 2]];
            continue;
        }
        const int sy0 = yofs[dy] < 0 ? 0 : yofs[dy] < h ? yofs[dy] : h - 1;
        const int sy1 = yofs[dy] + 1 < 0 ? 0 : yofs[dy] + 1 < h ? yofs[dy] + 1 : h - 1;
        int k0 = have[0] == sy0 ? 0 : have[1] == sy0 ? 1 : -1;
        if (k0 < 0) {
            k0 = have[0] == sy1 ? 1 : 0; /* keep a row the second tap needs */
            ye2e_hrow(rgb + (long)sy0 * w * 3, w, nw, xofs, xc, rows[k0]);
            have[k0] = sy0;
        }
        int k1 = have[0] == sy1 ? 0 : have[1] == sy1 ? 1 : -1;
        if (k1 < 0) {
            k1 = 1 - k0;
            ye2e_hrow(rgb + (long)sy1 * w * 3, w, nw, xofs, xc, rows[k1]);
            have[k1] = sy1;
        }
        const int b0 = yc[2 * dy], b1 = yc[2 * dy + 1];
        const int *r0 = rows[k0], *r1 = rows[k1];
        for (int x = 0; x < nw; x++) {
            int v[3];
            for (int c = 0; c < 3; c++) {
                v[c] = (((b0 * (r0[3 * x + c] >> 4)) >> 16) + ((b1 * (r1[3 * x + c] >> 4)) >> 16) + 2) >> 2;
                v[c] = v[c] < 0 ? 0 : v[c] > 255 ? 255 : v[c];
            }
            o[x] = lw[0][v[0]] | lw[1][v[1]] | lw[2][v[2]];
        }
    }
    return 0;
}

/* the [H][W] pixel words -> the interior of a P8 plane (rows 1..H, px 1..W; the border is not written) */
static inline void ye2e_store_p8(const uint64_t *img, int H, int W, int8_t *plane, long pitch) {
    for (int y = 0; y < H; y++)
        memcpy(plane + (long)(1 + y) * pitch + 8, img + (long)y * W, (size_t)W * 8);
}

/* the interior of `planes` P8 planes -> a compact copy [planes][H][W][8] (a head tensor out of the DDR buffer) */
static inline void ye2e_fetch_p8(const int8_t *p, long plane, long pitch, int planes, int H, int W, int8_t *dst) {
    for (int q = 0; q < planes; q++)
        for (int y = 0; y < H; y++)
            memcpy(dst + ((long)q * H + y) * W * 8, p + q * plane + (long)(1 + y) * pitch + 8, (size_t)W * 8);
}

/* FNV-1a 64 over the interior pixels (rows 1..nr, px 1..w) of `planes` P8 planes, one pixel = one little-endian
 * 64-bit word: the whole-network program's hash of a member output (net_gen4.py, net4_hash_image) */
static inline uint64_t ye2e_hash_p8(const int8_t *img, long planes, long plane, long pitch, long nr, long w) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (long q = 0; q < planes; q++)
        for (long r = 0; r < nr; r++) {
            const int8_t *p = img + q * plane + (1 + r) * pitch + 8;
            for (long px = 0; px < w; px++) {
                uint64_t v;
                memcpy(&v, p + 8 * px, 8);
                h = (h ^ v) * 0x100000001b3ULL;
            }
        }
    return h;
}

typedef struct {
    double score;
    int idx; /* anchor: its index over the levels (level, row, px); pair: rank * nc + class */
    int level, gy, gx, q;
} ye2e_cand_t;

static int ye2e_cand_cmp(const void *a, const void *b) {
    const ye2e_cand_t *x = (const ye2e_cand_t *)a, *y = (const ye2e_cand_t *)b;
    if (x->score != y->score)
        return x->score > y->score ? -1 : 1;
    return x->idx < y->idx ? -1 : x->idx > y->idx;
}

static inline int8_t ye2e_at(const ye2e_p8_t *t, int c, int y, int x) {
    return t->p[(long)(c >> 3) * t->plane + (long)(1 + y) * t->pitch + (long)(1 + x) * 8 + (c & 7)];
}

/* anchors whose best class reaches the threshold, best first, at most max_det (yolo_eval.decode's first top-k) */
static inline int ye2e_anchors(const ye2e_model_t *m, const ye2e_p8_t *heads, const int *qthr, ye2e_cand_t *an) {
    int n = 0, base = 0;
    for (int lv = 0; lv < YE2E_LEVELS; lv++) {
        const ye2e_p8_t *cls = &heads[2 * lv + 1];
        const int planes = (m->nc + 7) / 8;
        for (int y = 0; y < m->gh[lv]; y++)
            for (int x = 0; x < m->gw[lv]; x++) {
                int best = -128;
                for (int q = 0; q < planes; q++) {
                    const int8_t *px = cls->p + q * cls->plane + (long)(1 + y) * cls->pitch + (long)(1 + x) * 8;
                    const int lanes = m->nc - 8 * q < 8 ? m->nc - 8 * q : 8;
                    for (int k = 0; k < lanes; k++)
                        best = px[k] > best ? px[k] : best;
                }
                if (best < qthr[lv] || n >= YE2E_MAX_ANCHORS)
                    continue;
                an[n].score = m->score_tab[lv][best + 128];
                an[n].idx = base + y * m->gw[lv] + x;
                an[n].level = lv, an[n].gy = y, an[n].gx = x, an[n].q = best;
                n++;
            }
        base += m->gh[lv] * m->gw[lv];
    }
    qsort(an, (size_t)n, sizeof(an[0]), ye2e_cand_cmp);
    return n < m->max_det ? n : m->max_det;
}

/* per level the smallest int8 class value whose score reaches conf */
static inline void ye2e_qthr(const ye2e_model_t *m, int *qthr) {
    for (int lv = 0; lv < YE2E_LEVELS; lv++) {
        int q = -128;
        while (q < 128 && m->score_tab[lv][q + 128] < m->conf)
            q++;
        qthr[lv] = q;
    }
}

/* the second half of the decode: the na best anchors (an, best first) -> the (anchor, class) pairs, the best
 * max_det of them, their boxes. pr: work array [max_det * nc]. Returns the detections. */
static inline int ye2e_post_from_anchors(const ye2e_model_t *m, const ye2e_p8_t *heads, const ye2e_lb_t *lb,
                                         ye2e_det_t *det, const ye2e_cand_t *an, int na, const int *qthr,
                                         ye2e_cand_t *pr) {
    int np = 0;
    for (int a = 0; a < na; a++) {
        const ye2e_p8_t *cls = &heads[2 * an[a].level + 1];
        for (int c = 0; c < m->nc; c++) {
            const int q = ye2e_at(cls, c, an[a].gy, an[a].gx);
            if (q < qthr[an[a].level])
                continue;
            pr[np] = an[a];
            pr[np].score = m->score_tab[an[a].level][q + 128];
            pr[np].idx = a * m->nc + c;
            pr[np].q = q;
            np++;
        }
    }
    qsort(pr, (size_t)np, sizeof(pr[0]), ye2e_cand_cmp);
    const int nd = np < m->max_det ? np : m->max_det;
    for (int i = 0; i < nd; i++) {
        const int lv = pr[i].level;
        const ye2e_p8_t *box = &heads[2 * lv];
        const double *bt = m->box_tab[lv];
        const double st = (double)m->stride[lv];
        const double ax = (double)pr[i].gx + 0.5, ay = (double)pr[i].gy + 0.5;
        const double l = bt[ye2e_at(box, 0, pr[i].gy, pr[i].gx) + 128], t = bt[ye2e_at(box, 1, pr[i].gy, pr[i].gx) + 128];
        const double r = bt[ye2e_at(box, 2, pr[i].gy, pr[i].gx) + 128], b = bt[ye2e_at(box, 3, pr[i].gy, pr[i].gx) + 128];
        const double x1 = (ax - l) * st, y1 = (ay - t) * st, x2 = (ax + r) * st, y2 = (ay + b) * st;
        det[i].x1 = (x1 - (double)lb->left) / lb->r;
        det[i].y1 = (y1 - (double)lb->top) / lb->r;
        det[i].x2 = (x2 - (double)lb->left) / lb->r;
        det[i].y2 = (y2 - (double)lb->top) / lb->r;
        det[i].score = pr[i].score;
        det[i].cls = pr[i].idx % m->nc;
        det[i].level = lv, det[i].gy = pr[i].gy, det[i].gx = pr[i].gx, det[i].q_score = pr[i].q;
    }
    return nd;
}

/* heads: box0, cls0, box1, cls1, box2, cls2 (P8 views, any pitch). det: [max_det]. Returns the detections. */
static inline int ye2e_postprocess(const ye2e_model_t *m, const ye2e_p8_t *heads, const ye2e_lb_t *lb,
                                   ye2e_det_t *det) {
    static ye2e_cand_t an[YE2E_MAX_ANCHORS], pr[YE2E_MAX_DET * YE2E_MAX_NC];
    int qthr[YE2E_LEVELS];
    if (m->nc > YE2E_MAX_NC || m->max_det > YE2E_MAX_DET)
        return -1;
    ye2e_qthr(m, qthr);
    const int na = ye2e_anchors(m, heads, qthr, an);
    return ye2e_post_from_anchors(m, heads, lb, det, an, na, qthr, pr);
}

#endif /* YOLO_E2E_H */
