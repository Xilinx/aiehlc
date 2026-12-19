/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* YOLO-engine glue (preprocess into the engine's image buffers, top-4 decode, the layer loop);
 * included INSIDE a YOLO engine's namespace (yp, and yq for -DPIPE_YP2), after pipe_common.h. */
static int8_t g_chw_sink[3 * YW]; // where the [3][H][W] copy goes when the tick is not checked
/* one output row's 2x2-block r / g / b sums (0 .. 1020): a loop gcc -O3 vectorizes (ld2 + smin/smax on
 * int32 lanes); bit-identical to the scalar form (checked on 12.8 M random pixels) */
static void pp_sums(const uint8_t *__restrict y0, const uint8_t *__restrict y1, const uint8_t *__restrict uv,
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
/* NV12 -> letterbox int8 into the image buffer at `dst` (one image's P8 buffer: this engine's own or
 * the ping-pong set); row offsets as bp() gives them, without touching the engine's current image */
static uint64_t preprocess_into(yp::Engine *e, int8_t *dst, const uint8_t *Y, const uint8_t *UV, int8_t *chw) {
    const int8_t padq = pipe_ylut[114];
    for (int y = 0; y < YH; y++) {
        if (!(y & 15))
            PIPE_CPU_YIELD();
        int8_t *row = dst + (yp::bp(e, yp::img_buf, 0, y + 1, 1) - e->buf[yp::img_buf]);
        int8_t *c0 = chw ? chw + (size_t)y * YW : g_chw_sink, *c1 = chw ? c0 + (size_t)YH * YW : g_chw_sink + YW,
               *c2 = chw ? c1 + (size_t)YH * YW : g_chw_sink + 2 * YW;
        const int sy = y - PAD_TOP;
        if (sy < 0 || sy >= FH / 2) {
            for (int x = 0; x < YW; x++)
                row[x * 8] = row[x * 8 + 1] = row[x * 8 + 2] = c0[x] = c1[x] = c2[x] = padq;
            continue;
        }
        const uint8_t *y0 = Y + (size_t)(2 * sy) * FW, *y1 = y0 + FW, *uv = UV + (size_t)sy * FW;
        static int16_t rs[YW], gs[YW], bs[YW];
        pp_sums(y0, y1, uv, rs, gs, bs, YW); // vectorized (NEON), same integers as rgb_at
        for (int x = 0; x < YW; x++) {
            const int8_t qr = pipe_ylut[(rs[x] + 2) >> 2], qg = pipe_ylut[(gs[x] + 2) >> 2], qb = pipe_ylut[(bs[x] + 2) >> 2];
            row[x * 8] = qr;
            row[x * 8 + 1] = qg;
            row[x * 8 + 2] = qb;
            if (chw) // the stage hash (checked ticks only)
                c0[x] = qr, c1[x] = qg, c2[x] = qb;
        }
    }
    __Runtime_sync_for_dev(e->dev, dst, yp::ye_bufs[yp::img_buf].bytes);
    return chw ? fnv(chw, (size_t)3 * YH * YW) : 0;
}
static uint64_t preprocess(yp::Engine *e, int img, const uint8_t *Y, const uint8_t *UV, int8_t *chw) {
    return preprocess_into(e, e->bufs[img][yp::img_buf], Y, UV, chw);
}

static int decode(yp::Engine *e, int img, box_t *out) {
    static const float strides[3] = {8.f, 16.f, 32.f};
    int best_v[PIPE_NROI], best_lv[PIPE_NROI], best_y[PIPE_NROI], best_x[PIPE_NROI], n = 0;
    yp::use_image(e, img);
    for (int lv = 0; lv < 3; lv++) {
        const int *oc = yp::ye_out[3 * lv + 1];
        __Runtime_sync_for_cpu(e->dev, e->buf[oc[0]], yp::ye_bufs[oc[0]].bytes);
        __Runtime_sync_for_cpu(e->dev, e->buf[yp::ye_out[3 * lv][0]], yp::ye_bufs[yp::ye_out[3 * lv][0]].bytes);
        for (int y = 0; y < oc[3]; y++) {
            const int8_t *row = yp::bp(e, oc[0], oc[1], y + 1, 1);
            for (int x = 0; x < oc[4]; x++) {
                const int v = row[x * 8];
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
    for (int i = 0; i < n; i++) {
        const int lv = best_lv[i];
        const int *ob = yp::ye_out[3 * lv];
        const int8_t *p = yp::bp(e, ob[0], ob[1], best_y[i] + 1, 1) + best_x[i] * 8;
        float d[4];
        for (int k = 0; k < 4; k++)
            d[k] = (float)(p[k] - pipe_box_zp[lv]) * pipe_box_scale[lv];
        const float s = strides[lv], ax = (float)best_x[i] + 0.5f, ay = (float)best_y[i] + 0.5f;
        const float x1 = (ax - d[0]) * s, y1 = (ay - d[1]) * s, x2 = (ax + d[2]) * s, y2 = (ay + d[3]) * s;
        out[i].x1 = x1 * 2.0f;
        out[i].y1 = (y1 - (float)PAD_TOP) * 2.0f;
        out[i].x2 = x2 * 2.0f;
        out[i].y2 = (y2 - (float)PAD_TOP) * 2.0f;
    }
    yp::use_image(e, 0);
    return n;
}

static int g_trace = 0; /* layer progress of the first tick (a hang names its task and layer) */
static void run_net_yp(yp::Engine *e) {
    for (int l = 0; l < yp::nlayers; l++) {
        if (g_trace && (l < 3 || l % 40 == 0))
            printf("PIPE trace yolo layer %d\n", l);
        if (yp::on_aie(&yp::ye_layers[l]))
            l += yp::run_layers(e, l, YE_BATCH) - 1; // (-DYE_UC_CHAIN: a run of layers per uC kick)
        else
            (void)yp::run_cpu(e, l, YE_BATCH);
    }
}

