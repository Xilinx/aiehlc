/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The NEON forms of the YOLO26 application pre- and post-processing. yolo_e2e.h stays the reference: every function
 * here computes the same bytes / the same detections, and the callers check that (input tensor hash per photo,
 * detection bit patterns).
 *
 * ye2e_preprocess_fast   rgb [h][w][3] -> P8 pixel words written straight into their destination rows (the DDR image
 *                        plane, or a staging array): no intermediate [H][W] array, re-entrant (the work arrays are
 *                        the caller's ye2e_pre_ws_t, one per core).
 *   resize, horizontal:  out = p0 a0 + p1 a1 is only used as out >> 4 (the vertical pass), and with a0 + a1 = 2048
 *                        out >> 4 = 128 p0 + ((p1 - p0) a1 >> 4) = (p0 << 7) + sqdmulh((p1 - p0) << 7, a1 << 4)
 *                        exactly, in 16 bits (a1 <= 2047; a pair (0, 2048) is the pair (2048, 0) one source pixel
 *                        further). The coefficient pairs are checked per image; an image with another pair is left
 *                        to the reference. Two output pixels per step: two 8-byte loads, one table lookup.
 *   resize, vertical:    (b S) >> 16 = sqdmulh(S, b) >> 1 for S, b >= 0; the sum's (v + 2) >> 2 and the clamp are one
 *                        sqrshrun.
 *   quantize:            in_lut is v ^ 0x80 for the usual scale 1 / 255, zero point -128 (one eor); any other table
 *                        goes through four 64-entry table lookups.
 * ye2e_postprocess_fast  the class maximum of every anchor with NEON (the planes of a class head one after the other
 *                        into a running maximum, then eight lanes -> one), the rest is the reference code. Reads the
 *                        heads where they are (P8 views of any pitch), so no copy is needed.
 * Build: aarch64 uses <arm_neon.h>; -DYE2E_NEON_EMU runs the same statements on x86 (ye2e_neon_x86.h); without
 * either (or with -DYE2E_NO_NEON) the fast entry points call the reference.
 ******************************************************************************/
#ifndef YOLO_E2E_FAST_H
#define YOLO_E2E_FAST_H
#include "yolo_e2e.h"

#if defined(YE2E_NEON_EMU)
#include "ye2e_neon_x86.h"
#define YE2E_HAVE_NEON 1
#elif defined(__aarch64__) && !defined(YE2E_NO_NEON)
#include <arm_neon.h>
#define YE2E_HAVE_NEON 1
#else
#define YE2E_HAVE_NEON 0
#endif
#if defined(__GNUC__) && !defined(__clang__)
#define YE2E_HOT __attribute__((optimize("O3")))
#else
#define YE2E_HOT
#endif

/* work arrays of one pre-processing (one per core that runs it) */
typedef struct {
    int xofs[YE2E_MAX_SIDE], yofs[YE2E_MAX_SIDE];
    short xc[2 * YE2E_MAX_SIDE], yc[2 * YE2E_MAX_SIDE];
    int xoff[YE2E_MAX_SIDE];              /* byte offset of the first source pixel of an output pixel */
    int16_t ca[4 * YE2E_MAX_SIDE + 16];   /* per output lane: a1 << 4 (lane 3: 0) */
    int16_t rows[2][4 * YE2E_MAX_SIDE + 8]; /* two horizontally resized source rows, >> 4, 4 lanes per pixel */
    uint8_t lut[256];
    int lut_xor; /* the table is v ^ 0x80 */
} ye2e_pre_ws_t;

/* work arrays of one post-processing */
typedef struct {
    int8_t acc[YE2E_MAX_ANCHORS * 8 + 16];
    int8_t best[YE2E_MAX_ANCHORS + 16];
    ye2e_cand_t an[YE2E_MAX_ANCHORS], pr[YE2E_MAX_DET * YE2E_MAX_NC];
} ye2e_post_ws_t;

#if YE2E_HAVE_NEON
typedef struct {
    int xr;
    uint8x16x4_t t[4];
} ye2e_lutv_t;

static inline void ye2e_lutv_init(const ye2e_pre_ws_t *ws, ye2e_lutv_t *lv) {
    lv->xr = ws->lut_xor;
    for (int k = 0; k < 4; k++)
        for (int j = 0; j < 4; j++)
            lv->t[k].val[j] = vld1q_u8(ws->lut + 64 * k + 16 * j);
}

/* the quantize table on 16 bytes */
static inline uint8x16_t ye2e_lutv(const ye2e_lutv_t *lv, uint8x16_t v) {
    if (lv->xr)
        return veorq_u8(v, vdupq_n_u8(0x80));
    uint8x16_t r = vqtbl4q_u8(lv->t[0], v);
    r = vorrq_u8(r, vqtbl4q_u8(lv->t[1], vsubq_u8(v, vdupq_n_u8(64))));
    r = vorrq_u8(r, vqtbl4q_u8(lv->t[2], vsubq_u8(v, vdupq_n_u8(128))));
    return vorrq_u8(r, vqtbl4q_u8(lv->t[3], vsubq_u8(v, vdupq_n_u8(192))));
}

/* four pixels [r g b 0] x 4 -> four P8 words */
static inline void ye2e_store4(uint8_t *o, uint8x16_t px) {
    const uint32x4_t q = vreinterpretq_u32_u8(px), z = vdupq_n_u32(0);
    vst1q_u8(o, vreinterpretq_u8_u32(vzip1q_u32(q, z)));
    vst1q_u8(o + 16, vreinterpretq_u8_u32(vzip2q_u32(q, z)));
}

/* n words of one value */
YE2E_HOT static inline void ye2e_fill_words(uint8_t *o, long n, uint64_t w) {
    const uint8x16_t v = vreinterpretq_u8_u64(vdupq_n_u64(w));
    long x = 0;
    for (; x + 2 <= n; x += 2)
        vst1q_u8(o + 8 * x, v);
    if (x < n)
        memcpy(o + 8 * x, &w, 8);
}

/* n source pixels of a row that needs no resize -> n words */
YE2E_HOT static inline void ye2e_row_same(const ye2e_pre_ws_t *ws, const ye2e_lutv_t *lv, const uint8_t *s, int n,
                                          uint8_t *o) {
    const uint8x16_t z = vdupq_n_u8(0);
    int x = 0;
    for (; x + 16 <= n; x += 16) {
        const uint8x16x3_t p = vld3q_u8(s + 3 * x);
        const uint8x16_t r = ye2e_lutv(lv, p.val[0]), g = ye2e_lutv(lv, p.val[1]), b = ye2e_lutv(lv, p.val[2]);
        const uint16x8_t rg0 = vreinterpretq_u16_u8(vzip1q_u8(r, g)), rg1 = vreinterpretq_u16_u8(vzip2q_u8(r, g));
        const uint16x8_t bz0 = vreinterpretq_u16_u8(vzip1q_u8(b, z)), bz1 = vreinterpretq_u16_u8(vzip2q_u8(b, z));
        ye2e_store4(o + 8 * x, vreinterpretq_u8_u16(vzip1q_u16(rg0, bz0)));
        ye2e_store4(o + 8 * x + 32, vreinterpretq_u8_u16(vzip2q_u16(rg0, bz0)));
        ye2e_store4(o + 8 * x + 64, vreinterpretq_u8_u16(vzip1q_u16(rg1, bz1)));
        ye2e_store4(o + 8 * x + 96, vreinterpretq_u8_u16(vzip2q_u16(rg1, bz1)));
    }
    for (; x < n; x++) {
        const uint64_t wd = (uint64_t)ws->lut[s[3 * x]] | (uint64_t)ws->lut[s[3 * x + 1]] << 8 |
                            (uint64_t)ws->lut[s[3 * x + 2]] << 16;
        memcpy(o + 8 * x, &wd, 8);
    }
}

/* one source row resized horizontally: out[4 * new_w] = (p0 a0 + p1 a1) >> 4 per channel, lane 3 = 0 */
YE2E_HOT static inline void ye2e_hrow_fast(const ye2e_pre_ws_t *ws, const uint8_t *row, int src_w, int new_w,
                                           int16_t *out) {
    /* two pixels' loads -> [first source pixel of each | second source pixel of each], 4 lanes per pixel */
    static const uint8_t idx[16] = {0, 1, 2, 255, 8, 9, 10, 255, 3, 4, 5, 255, 11, 12, 13, 255};
    const uint8x16_t t = vld1q_u8(idx);
    const int *xoff = ws->xoff;
    int nv = new_w; /* the pixels whose 8-byte load stays inside the row */
    while (nv > 0 && xoff[nv - 1] + 8 > 3 * src_w)
        nv--;
    nv &= ~1;
    int x = 0;
    for (; x < nv; x += 2) {
        const uint8x16_t p = vqtbl1q_u8(vcombine_u8(vld1_u8(row + xoff[x]), vld1_u8(row + xoff[x + 1])), t);
        const uint8x8_t p0 = vget_low_u8(p), p1 = vget_high_u8(p);
        const int16x8_t d = vshlq_n_s16(vreinterpretq_s16_u16(vsubl_u8(p1, p0)), 7);
        const int16x8_t base = vreinterpretq_s16_u16(vshll_n_u8(p0, 7));
        vst1q_s16(out + 4 * x, vaddq_s16(base, vqdmulhq_s16(d, vld1q_s16(ws->ca + 4 * x))));
    }
    for (; x < new_w; x++) {
        const int s0 = 3 * ws->xofs[x], s1 = ws->xofs[x] + 1 < src_w ? s0 + 3 : s0;
        const int a0 = ws->xc[2 * x], a1 = ws->xc[2 * x + 1];
        for (int c = 0; c < 3; c++)
            out[4 * x + c] = (int16_t)((row[s0 + c] * a0 + row[s1 + c] * a1) >> 4);
        out[4 * x + 3] = 0;
    }
}

/* two resized rows blended vertically, quantized, stored as n words */
YE2E_HOT static inline void ye2e_vrow_fast(const ye2e_pre_ws_t *ws, const ye2e_lutv_t *lv, const int16_t *r0,
                                           const int16_t *r1, int b0, int b1, int n, uint8_t *o) {
    const int16x8_t vb0 = vdupq_n_s16((int16_t)b0), vb1 = vdupq_n_s16((int16_t)b1);
    const uint8x16_t mask = vreinterpretq_u8_u32(vdupq_n_u32(0x00FFFFFFu));
    int x = 0;
    for (; x + 4 <= n; x += 4) {
        const int16x8_t lo = vaddq_s16(vshrq_n_s16(vqdmulhq_s16(vld1q_s16(r0 + 4 * x), vb0), 1),
                                       vshrq_n_s16(vqdmulhq_s16(vld1q_s16(r1 + 4 * x), vb1), 1));
        const int16x8_t hi = vaddq_s16(vshrq_n_s16(vqdmulhq_s16(vld1q_s16(r0 + 4 * x + 8), vb0), 1),
                                       vshrq_n_s16(vqdmulhq_s16(vld1q_s16(r1 + 4 * x + 8), vb1), 1));
        const uint8x16_t px = vcombine_u8(vqrshrun_n_s16(lo, 2), vqrshrun_n_s16(hi, 2));
        ye2e_store4(o + 8 * x, vandq_u8(ye2e_lutv(lv, px), mask));
    }
    for (; x < n; x++) {
        uint64_t wd = 0;
        for (int c = 0; c < 3; c++) {
            int v = (((b0 * r0[4 * x + c]) >> 16) + ((b1 * r1[4 * x + c]) >> 16) + 2) >> 2;
            v = v < 0 ? 0 : v > 255 ? 255 : v;
            wd |= (uint64_t)ws->lut[v] << (8 * c);
        }
        memcpy(o + 8 * x, &wd, 8);
    }
}

/* the resize tables of one image; 1 when a coefficient pair does not allow the 16-bit form */
static inline int ye2e_pre_tables(ye2e_pre_ws_t *ws, int h, int w, int nh, int nw) {
    ye2e_axis(w, nw, 1, ws->xofs, ws->xc);
    ye2e_axis(h, nh, 0, ws->yofs, ws->yc);
    for (int x = 0; x < nw; x++) {
        const int one = 1 << YE2E_COEF_BITS;
        int a1 = ws->xc[2 * x + 1], off = 3 * ws->xofs[x];
        if (a1 < 0 || ws->xc[2 * x] + a1 != one || ws->xofs[x] < 0 || ws->xofs[x] >= w)
            return 1;
        if (a1 == one) { /* all of the second pixel: the first pixel of the pair one further, weight (one, 0) */
            if (ws->xofs[x] + 1 >= w)
                return 1;
            a1 = 0, off += 3;
        }
        ws->xoff[x] = off;
        for (int c = 0; c < 4; c++)
            ws->ca[4 * x + c] = (int16_t)(c < 3 ? a1 << 4 : 0);
    }
    for (int y = 0; y < nh; y++)
        if (ws->yc[2 * y] < 0 || ws->yc[2 * y + 1] < 0 || ws->yc[2 * y] + ws->yc[2 * y + 1] > (1 << YE2E_COEF_BITS))
            return 1;
    return 0;
}
#endif /* YE2E_HAVE_NEON */

/* rgb [h][w][3] -> the image's P8 words, row y at dst + y * stride (in_w words). lb receives the letterbox.
 * Returns 0; -1 when the network input is larger than the work arrays; 1 when this image has to go through the
 * reference (ye2e_preprocess) -- nothing was written then. */
YE2E_HOT static inline int ye2e_preprocess_fast(const ye2e_model_t *m, const uint8_t *rgb, int h, int w, uint8_t *dst,
                                                long stride, ye2e_lb_t *lb, ye2e_pre_ws_t *ws) {
    const int H = m->in_h, W = m->in_w;
    ye2e_letterbox_plan(m, h, w, lb);
    if (H > YE2E_MAX_SIDE || W > YE2E_MAX_SIDE)
        return -1;
#if YE2E_HAVE_NEON
    ws->lut_xor = 1;
    for (int v = 0; v < 256; v++) {
        ws->lut[v] = (uint8_t)m->in_lut[v];
        ws->lut_xor &= ws->lut[v] == (uint8_t)(v ^ 0x80);
    }
#ifdef YE2E_FORCE_LUT_TBL
    ws->lut_xor = 0;
#endif
    const int nh = lb->new_h, nw = lb->new_w, same = nh == h && nw == w;
    if (!same && ye2e_pre_tables(ws, h, w, nh, nw))
        return 1;
    ye2e_lutv_t lv;
    ye2e_lutv_init(ws, &lv);
    const uint64_t pb = ws->lut[m->pad_value];
    const uint64_t padw = pb | pb << 8 | pb << 16;
    int have[2] = {-1, -1}; /* the source row each cached horizontal row holds */
    for (int y = 0; y < H; y++) {
        uint8_t *o = dst + (long)y * stride;
        const int dy = y - lb->top;
        if (dy < 0 || dy >= nh) {
            ye2e_fill_words(o, W, padw);
            continue;
        }
        ye2e_fill_words(o, lb->left, padw);
        ye2e_fill_words(o + 8L * (lb->left + nw), W - lb->left - nw, padw);
        o += 8L * lb->left;
        if (same) {
            ye2e_row_same(ws, &lv, rgb + (long)dy * w * 3, nw, o);
            continue;
        }
        const int yo = ws->yofs[dy];
        const int sy0 = yo < 0 ? 0 : yo < h ? yo : h - 1;
        const int sy1 = yo + 1 < 0 ? 0 : yo + 1 < h ? yo + 1 : h - 1;
        int k0 = have[0] == sy0 ? 0 : have[1] == sy0 ? 1 : -1;
        if (k0 < 0) {
            k0 = have[0] == sy1 ? 1 : 0; /* keep a row the second tap needs */
            ye2e_hrow_fast(ws, rgb + (long)sy0 * w * 3, w, nw, ws->rows[k0]);
            have[k0] = sy0;
        }
        int k1 = have[0] == sy1 ? 0 : have[1] == sy1 ? 1 : -1;
        if (k1 < 0) {
            k1 = 1 - k0;
            ye2e_hrow_fast(ws, rgb + (long)sy1 * w * 3, w, nw, ws->rows[k1]);
            have[k1] = sy1;
        }
        ye2e_vrow_fast(ws, &lv, ws->rows[k0], ws->rows[k1], ws->yc[2 * dy], ws->yc[2 * dy + 1], nw, o);
    }
    return 0;
#else
    (void)rgb, (void)dst, (void)stride, (void)ws;
    return 1;
#endif
}

#if YE2E_HAVE_NEON
/* best[gh * gw] = the largest class value of every anchor of one level (nc a multiple of 8) */
YE2E_HOT static inline void ye2e_level_best(const ye2e_model_t *m, const ye2e_p8_t *cls, int lv, int8_t *acc,
                                            int8_t *best) {
    const int planes = m->nc / 8, gh = m->gh[lv], gw = m->gw[lv];
    const long rowb = (long)gw * 8;
    for (int q = 0; q < planes; q++)
        for (int y = 0; y < gh; y++) {
            const int8_t *src = cls->p + q * cls->plane + (long)(1 + y) * cls->pitch + 8;
            int8_t *a = acc + y * rowb;
            long x = 0;
            if (q == 0) {
                for (; x + 16 <= rowb; x += 16)
                    vst1q_s8(a + x, vld1q_s8(src + x));
                for (; x < rowb; x++)
                    a[x] = src[x];
            } else {
                for (; x + 16 <= rowb; x += 16)
                    vst1q_s8(a + x, vmaxq_s8(vld1q_s8(a + x), vld1q_s8(src + x)));
                for (; x < rowb; x++)
                    a[x] = src[x] > a[x] ? src[x] : a[x];
            }
        }
    const int n = gh * gw;
    int i = 0;
    for (; i + 2 <= n; i += 2) {
        int8x16_t v = vld1q_s8(acc + 8L * i);
        v = vpmaxq_s8(v, v);
        v = vpmaxq_s8(v, v);
        v = vpmaxq_s8(v, v);
        best[i] = vgetq_lane_s8(v, 0), best[i + 1] = vgetq_lane_s8(v, 1);
    }
    for (; i < n; i++) {
        int b = -128;
        for (int k = 0; k < 8; k++)
            b = acc[8L * i + k] > b ? acc[8L * i + k] : b;
        best[i] = (int8_t)b;
    }
}

/* ye2e_anchors with the class maximum in NEON */
static inline int ye2e_anchors_fast(const ye2e_model_t *m, const ye2e_p8_t *heads, const int *qthr,
                                    ye2e_post_ws_t *ws) {
    ye2e_cand_t *an = ws->an;
    int n = 0, base = 0;
    for (int lv = 0; lv < YE2E_LEVELS; lv++) {
        const int gh = m->gh[lv], gw = m->gw[lv];
        ye2e_level_best(m, &heads[2 * lv + 1], lv, ws->acc, ws->best);
        for (int i = 0; i < gh * gw; i++) {
            const int best = ws->best[i];
            if (best < qthr[lv] || n >= YE2E_MAX_ANCHORS)
                continue;
            an[n].score = m->score_tab[lv][best + 128];
            an[n].idx = base + i;
            an[n].level = lv, an[n].gy = i / gw, an[n].gx = i % gw, an[n].q = best;
            n++;
        }
        base += gh * gw;
    }
    qsort(an, (size_t)n, sizeof(an[0]), ye2e_cand_cmp);
    return n < m->max_det ? n : m->max_det;
}
#endif /* YE2E_HAVE_NEON */

/* ye2e_postprocess with the caller's work arrays and, where NEON is present, the vector anchor scan */
static inline int ye2e_postprocess_fast(const ye2e_model_t *m, const ye2e_p8_t *heads, const ye2e_lb_t *lb,
                                        ye2e_det_t *det, ye2e_post_ws_t *ws) {
    int qthr[YE2E_LEVELS];
    if (m->nc > YE2E_MAX_NC || m->max_det > YE2E_MAX_DET || m->gh[0] * m->gw[0] > YE2E_MAX_ANCHORS)
        return -1;
    ye2e_qthr(m, qthr);
#if YE2E_HAVE_NEON
    const int na = (m->nc & 7) ? ye2e_anchors(m, heads, qthr, ws->an) : ye2e_anchors_fast(m, heads, qthr, ws);
#else
    const int na = ye2e_anchors(m, heads, qthr, ws->an);
#endif
    return ye2e_post_from_anchors(m, heads, lb, det, ws->an, na, qthr, ws->pr);
}

#endif /* YOLO_E2E_FAST_H */
