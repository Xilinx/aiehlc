/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* pose_gen_ops.h -- the bodies of the `aieHost` ops of the multicampose pipeline on GENERATED kernels
 * (pose_gen_pipeline.json; the framework source is written from it by src/aiednn/engine/gen/net_pipeline.py
 * `source --chain --app`). Plain C on an A78 core:
 *
 *   det_prep    NV12 frames -> 2x2 average -> letterbox 384x640 -> int8, into the pose network's input tensor
 *   det_post    the top-4 boxes of each camera from the six box / class tensors of the pose network
 *   kp_crop     fixed-point crops of the tick's boxes, into the HRNet input tensor (no box: a blank crop)
 *   kp_post     17 keypoints per ROI from the HRNet heat maps
 *   pose_check  one hash over the keypoints of all ROIs (pose_ops.h), the pipeline's result
 *
 * The arithmetic is the engine pipeline's (pipe_yp.inc preprocess_into / decode, pipe_common.h crop_into,
 * pipe_hr.inc keypoints: bit for bit pipe_ref.py); what differs is where the tensors are. A tensor is a buffer of
 * the generated pipeline, described by a `net_tensor_t` that net_pipeline.py writes into net_pipeline_rt.h from the
 * network descriptions and the parts (net_t_img, net_t_box[3], net_t_cls[3], net_t_rois, net_t_heat): image i at
 * base + i * stride, channel c of pixel (y, x) at off + (c / 8) * plane + (1 + y) * pitch + 8 * (1 + x) + c % 8.
 * The buffers are UNCACHED DDR (the array reads and writes them), so an op never touches them byte by byte: it
 * builds a row in a per-core scratch and copies it out, or copies the rows it needs in and works on the copy.
 * Every op takes the image range [first, first + n) of the tick, so a description can give ranges to several cores.
 * A failed stage check of tick 0 (input hashes, box counts: the expected values of pipe_gen.h) prints one line;
 * -DPG_DIAG (a `header` line of the description) prints the boxes and a hash of every ROI's keypoints of tick 0.
 *
 * Include behind aie_pipeline_rt.h and the tensor table; needs pipe_gen.h of the pipeline's inputs
 * (make_pipeline.py: PIPE_NCAM, PIPE_NROI, the quantisation tables, the expected hashes, the frames). */
#pragma once
/* The float arithmetic below (box decode, crop geometry, keypoints) is bit for bit pipe_ref.py only WITHOUT fused
 * multiply-add: aarch64 gcc contracts `a * b + c` into fmadd by default (-ffp-contract=fast), the engine pipeline
 * is built with -ffp-contract=off. The host of a generated program is built by script/hostcompile.sh with its own
 * flags, so the op bodies carry the option themselves (seen without it: 6 of 60 crops and the keypoints of every
 * ROI with a box differ, boxes and box counts equal). */
#pragma GCC push_options
#pragma GCC optimize("O3", "fp-contract=off") /* (-Os, the host's default: det_prep 4.1 ms per frame) */
#include "xiltimer.h"
#include "pipe_gen.h"
#include "pose_ops.h" /* pipe_common.h (frames, fnv, rgb, crop), pose_check, pose_finish */

#define PG_CORES (AIE_PRT_MAX_DRIVERS + AIE_PRT_MAX_WORKERS)
/* what an op needs beside its tensors, once per core (ops of several cores run at the same time) */
typedef struct {
    int8_t row[YW * 8]; /* one row of an 8-lane tensor on its way to / from the array's memory */
    int16_t rs[YW], gs[YW], bs[YW];
    int8_t ychw[3 * YH * YW];   /* a checked tick: the [3][384][640] image of pipe_ref.preprocess */
    int8_t hwc[HSZ * HSZ * 3];  /* a crop as crop_into writes it */
    int8_t hchw[3 * HSZ * HSZ]; /* a checked tick: the [3][128][128] ROI of pipe_ref.crop */
    int8_t heat[3][HM][HM * 8]; /* the heat maps of one ROI */
} __attribute__((aligned(64))) pg_scratch_t;
static pg_scratch_t pg_scratch[PG_CORES];
static pg_scratch_t *pg_core(void) { return &pg_scratch[__Runtime_core_slot() & (PG_CORES - 1)]; }

/* the first interior byte of row y, 8-lane block blk, image i of tensor T in buffer `base` */
static inline int8_t *pg_row(const net_tensor_t *T, const void *base, int i, int blk, int y) {
    return (int8_t *)base + (long)i * T->stride + T->off + (long)blk * T->plane + (long)(1 + y) * T->pitch + 8;
}
#ifdef PG_DIAG
static unsigned pg_bits(float f) {
    unsigned u;
    memcpy(&u, &f, 4);
    return u;
}
#endif
/* 1: the tensor is not what the op was written for (a wrong description) */
static int pg_shape(const net_tensor_t *T, int C, int H, int W, int zp) {
    if (T->C == C && T->H == H && T->W == W && T->zp == zp)
        return 0;
    printf("PIPE FAIL: tensor C %d H %d W %d zp %d, the op expects C %d H %d W %d zp %d\n", T->C, T->H, T->W, T->zp, C,
           H, W, zp);
    return 1;
}

/* one output row's 2x2-block r / g / b sums (0 .. 1020), the integers of rgb_at (pipe_yp.inc pp_sums) */
static void pg_sums(const uint8_t *__restrict y0, const uint8_t *__restrict y1, const uint8_t *__restrict uv,
                    int16_t *__restrict rs, int16_t *__restrict gs, int16_t *__restrict bs, int n) {
    for (int x = 0; x < n; x++) {
        const int d = uv[2 * x] - 128, ee = uv[2 * x + 1] - 128;
        const int rt = 409 * ee + 128, gt = -100 * d - 208 * ee + 128, bt = 516 * d + 128;
        const int l0 = 298 * (y0[2 * x] - 16), l1 = 298 * (y1[2 * x] - 16), l2 = 298 * (y0[2 * x + 1] - 16),
                  l3 = 298 * (y1[2 * x + 1] - 16);
        rs[x] = (int16_t)(clamp255((l0 + rt) >> 8) + clamp255((l1 + rt) >> 8) + clamp255((l2 + rt) >> 8) +
                          clamp255((l3 + rt) >> 8));
        gs[x] = (int16_t)(clamp255((l0 + gt) >> 8) + clamp255((l1 + gt) >> 8) + clamp255((l2 + gt) >> 8) +
                          clamp255((l3 + gt) >> 8));
        bs[x] = (int16_t)(clamp255((l0 + bt) >> 8) + clamp255((l1 + bt) >> 8) + clamp255((l2 + bt) >> 8) +
                          clamp255((l3 + bt) >> 8));
    }
}

/* NV12 -> letterbox int8 into image i of the input tensor (channels in lanes 0..2, the other lanes keep the
 * buffer's fill); chw (a checked tick) receives pipe_ref.preprocess's [3][384][640]: its hash is returned */
static uint64_t pg_preprocess(pg_scratch_t *s, const net_tensor_t *T, void *img, int i, const uint8_t *Y,
                              const uint8_t *UV, int8_t *chw) {
    const int8_t padq = pipe_ylut[114];
    memset(s->row, T->fill, sizeof s->row);
    for (int y = 0; y < YH; y++) {
        int8_t *c0 = chw ? chw + (size_t)y * YW : 0, *c1 = chw ? c0 + (size_t)YH * YW : 0,
               *c2 = chw ? c1 + (size_t)YH * YW : 0;
        const int sy = y - PAD_TOP;
        if (sy < 0 || sy >= FH / 2) {
            for (int x = 0; x < YW; x++)
                s->row[x * 8] = s->row[x * 8 + 1] = s->row[x * 8 + 2] = padq;
            if (chw)
                memset(c0, padq, YW), memset(c1, padq, YW), memset(c2, padq, YW);
        } else {
            const uint8_t *y0 = Y + (size_t)(2 * sy) * FW, *y1 = y0 + FW, *uv = UV + (size_t)sy * FW;
            pg_sums(y0, y1, uv, s->rs, s->gs, s->bs, YW);
            for (int x = 0; x < YW; x++) {
                const int8_t qr = pipe_ylut[(s->rs[x] + 2) >> 2], qg = pipe_ylut[(s->gs[x] + 2) >> 2],
                             qb = pipe_ylut[(s->bs[x] + 2) >> 2];
                s->row[x * 8] = qr;
                s->row[x * 8 + 1] = qg;
                s->row[x * 8 + 2] = qb;
                if (chw)
                    c0[x] = qr, c1[x] = qg, c2[x] = qb;
            }
        }
        memcpy(pg_row(T, img, i, 0, y), s->row, (size_t)YW * 8);
    }
    return chw ? fnv(chw, (size_t)3 * YH * YW) : 0;
}

/* aieHost det_prep: cameras [first, first + n) of the tick's frames into the pose input images */
static int det_prep(const uint8_t *frames, void *img, int t, int first, int n) {
    pg_scratch_t *s = pg_core();
    const int chk = t == 0;
    int bad = chk ? pg_shape(&net_t_img, 3, YH, YW, net_t_img.zp) : 0;
    for (int c = first; c < first + n; c++) {
        const uint8_t *Y = frames + (size_t)c * (FW * FH * 3 / 2), *UV = Y + FW * FH;
        const uint64_t h = pg_preprocess(s, &net_t_img, img, c, Y, UV, chk ? s->ychw : 0);
        if (chk && h != pipe_expect_yin[c]) {
            printf("PIPE det_prep tick 0: camera %d input hash %016llx, expected %016llx\n", c, (unsigned long long)h,
                   (unsigned long long)pipe_expect_yin[c]);
            bad++;
        }
    }
    return bad;
}

/* the top-4 anchors of image i by class logit (int8; ties: level, row, column), boxes in frame pixels
 * (pipe_yp.inc decode); box[lv] / cls[lv] = the box and class tensors of level lv (strides 8, 16, 32) */
static int pg_decode(pg_scratch_t *s, const void *const *box, const void *const *cls, int i, box_t *out) {
    static const float strides[3] = {8.f, 16.f, 32.f};
    int best_v[PIPE_NROI], best_lv[PIPE_NROI], best_y[PIPE_NROI], best_x[PIPE_NROI], n = 0;
    for (int lv = 0; lv < 3; lv++) {
        const net_tensor_t *T = &net_t_cls[lv];
        for (int y = 0; y < T->H; y++) {
            memcpy(s->row, pg_row(T, cls[lv], i, 0, y), (size_t)T->W * 8);
            for (int x = 0; x < T->W; x++) {
                const int v = s->row[x * 8];
                if (v < pipe_cls_qthr[lv])
                    continue;
                int pos = n;
                while (pos > 0 && v > best_v[pos - 1])
                    pos--;
                if (pos >= PIPE_NROI)
                    continue;
                for (int k = (n < PIPE_NROI ? n : PIPE_NROI - 1); k > pos; k--) {
                    best_v[k] = best_v[k - 1];
                    best_lv[k] = best_lv[k - 1];
                    best_y[k] = best_y[k - 1];
                    best_x[k] = best_x[k - 1];
                }
                best_v[pos] = v;
                best_lv[pos] = lv;
                best_y[pos] = y;
                best_x[pos] = x;
                if (n < PIPE_NROI)
                    n++;
            }
        }
    }
    for (int k = 0; k < n; k++) {
        const int lv = best_lv[k];
        int8_t p[8];
        memcpy(p, pg_row(&net_t_box[lv], box[lv], i, 0, best_y[k]) + best_x[k] * 8, 8);
        float d[4];
        for (int q = 0; q < 4; q++)
            d[q] = (float)(p[q] - pipe_box_zp[lv]) * pipe_box_scale[lv];
        const float st = strides[lv], ax = (float)best_x[k] + 0.5f, ay = (float)best_y[k] + 0.5f;
        const float x1 = (ax - d[0]) * st, y1 = (ay - d[1]) * st, x2 = (ax + d[2]) * st, y2 = (ay + d[3]) * st;
        out[k].x1 = x1 * 2.0f;
        out[k].y1 = (y1 - (float)PAD_TOP) * 2.0f;
        out[k].x2 = x2 * 2.0f;
        out[k].y2 = (y2 - (float)PAD_TOP) * 2.0f;
    }
    return n;
}

/* aieHost det_post: the boxes of cameras [first, first + n) */
static int det_post(const void *box8, const void *cls8, const void *box16, const void *cls16, const void *box32,
                    const void *cls32, box_t (*boxes)[PIPE_NROI], int *nbox, int t, int first, int n) {
    pg_scratch_t *s = pg_core();
    const void *const box[3] = {box8, box16, box32}, *const cls[3] = {cls8, cls16, cls32};
    int bad = 0;
    for (int lv = 0; t == 0 && lv < 3; lv++)
        bad += pg_shape(&net_t_box[lv], 4, net_t_cls[lv].H, net_t_cls[lv].W, pipe_box_zp[lv]) +
               pg_shape(&net_t_cls[lv], 1, YH >> (3 + lv), YW >> (3 + lv), pipe_cls_zp[lv]);
    for (int c = first; c < first + n; c++) {
        nbox[c] = pg_decode(s, box, cls, c, boxes[c]);
        if (nbox[c] != pipe_expect_nbox[c]) {
            if (t == 0)
                printf("PIPE det_post tick 0: camera %d has %d box(es), expected %d\n", c, nbox[c],
                       pipe_expect_nbox[c]);
            bad++;
        }
#ifdef PG_DIAG /* the boxes of the first tick, to compare with the reference pipeline's (pipe_ref.py) */
        for (int k = 0; t == 0 && k < nbox[c]; k++)
            printf("PIPE diag box %d.%d: %08x %08x %08x %08x\n", c, k, pg_bits(boxes[c][k].x1), pg_bits(boxes[c][k].y1),
                   pg_bits(boxes[c][k].x2), pg_bits(boxes[c][k].y2));
#endif
    }
    return bad;
}

/* aieHost kp_crop: ROIs [first, first + n) of the tick; ROI k = camera k / PIPE_NROI, box k % PIPE_NROI */
static int kp_crop(const uint8_t *frames, const box_t (*boxes)[PIPE_NROI], const int *nbox, void *rois, int t,
                   int first, int n) {
    pg_scratch_t *s = pg_core();
    const net_tensor_t *T = &net_t_rois;
    const int chk = t == 0;
    int bad = chk ? pg_shape(T, 3, HSZ, HSZ, pipe_hm_blank) : 0;
    memset(s->row, T->fill, (size_t)HSZ * 8);
    for (int k = first; k < first + n; k++) {
        const int c = k / PIPE_NROI, r = k % PIPE_NROI;
        const uint8_t *Y = frames + (size_t)c * (FW * FH * 3 / 2), *UV = Y + FW * FH;
        const uint64_t h = crop_stage(s->hwc, Y, UV, r < nbox[c] ? &boxes[c][r] : 0, chk ? s->hchw : 0);
        if (chk && h != pipe_expect_hin[k]) {
            printf("PIPE kp_crop tick 0: ROI %d input hash %016llx, expected %016llx\n", k, (unsigned long long)h,
                   (unsigned long long)pipe_expect_hin[k]);
            bad++;
        }
        for (int v = 0; v < HSZ; v++) {
            const int8_t *src = s->hwc + (size_t)v * HSZ * 3;
            for (int u = 0; u < HSZ; u++) {
                s->row[u * 8] = src[u * 3];
                s->row[u * 8 + 1] = src[u * 3 + 1];
                s->row[u * 8 + 2] = src[u * 3 + 2];
            }
            memcpy(pg_row(T, rois, k, 0, v), s->row, (size_t)HSZ * 8);
        }
    }
    return bad;
}

/* 17 keypoints of ROI image i from its heat maps (pipe_hr.inc keypoints): joint j in lane j % 8 of block j / 8 */
static void pg_keypoints(pg_scratch_t *s, const void *heat, int i, const box_t *b, float kp[17][3]) {
    const net_tensor_t *T = &net_t_heat;
    for (int blk = 0; blk < 3; blk++)
        for (int y = 0; y < HM; y++)
            memcpy(s->heat[blk][y], pg_row(T, heat, i, blk, y), (size_t)HM * 8);
    float cx, cy, side;
    roi_geometry(b, &cx, &cy, &side);
    const float u = side / (float)HM;
    for (int j = 0; j < 17; j++) {
        const int8_t(*h)[HM * 8] = s->heat[j / 8];
        const int lane = j % 8;
        int bv = -129, bx = 0, by = 0;
        for (int y = 0; y < HM; y++)
            for (int x = 0; x < HM; x++)
                if (h[y][x * 8 + lane] > bv) {
                    bv = h[y][x * 8 + lane];
                    bx = x;
                    by = y;
                }
        float px = (float)bx, py = (float)by;
        if (bx > 0 && bx < HM - 1) {
            const int dd = h[by][(bx + 1) * 8 + lane] - h[by][(bx - 1) * 8 + lane];
            px += 0.25f * (float)((dd > 0) - (dd < 0));
        }
        if (by > 0 && by < HM - 1) {
            const int dd = h[by + 1][bx * 8 + lane] - h[by - 1][bx * 8 + lane];
            py += 0.25f * (float)((dd > 0) - (dd < 0));
        }
        kp[j][0] = px * u + cx - side * 0.5f;
        kp[j][1] = py * u + cy - side * 0.5f;
        kp[j][2] = (float)(bv - pipe_hm_zp) * pipe_hm_scale;
    }
}

/* aieHost kp_post: the keypoints of ROIs [first, first + n) (no box: zeros) */
static int kp_post(const void *heat, const box_t (*boxes)[PIPE_NROI], const int *nbox, float (*kps)[17][3], int t,
                   int first, int n) {
    pg_scratch_t *s = pg_core();
    const int bad = t == 0 ? pg_shape(&net_t_heat, 17, HM, HM, pipe_hm_zp) : 0;
    for (int k = first; k < first + n; k++) {
        const int c = k / PIPE_NROI, r = k % PIPE_NROI;
        if (r < nbox[c])
            pg_keypoints(s, heat, k, &boxes[c][r], kps[k]);
        else
            memset(kps[k], 0, sizeof kps[k]);
#ifdef PG_DIAG
        if (t == 0)
            printf("PIPE diag kp %d: %016llx\n", k, (unsigned long long)fnv(kps[k], sizeof kps[k]));
#endif
    }
    pose_rois_done(t, n); /* (pose_ops.h: pose_finish fails a tick that was checked before all ROIs arrived) */
    return bad;
}
#pragma GCC pop_options
