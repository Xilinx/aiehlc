/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * x86 entry points of yolo_e2e.h for e2e_ref.py (ctypes):
 *   gcc -O2 -DYE2E_NEON_EMU -shared -fPIC -o libyolo_e2e.so e2e_x86.c
 * The *_fast entries are the NEON forms (yolo_e2e_fast.h), their statements run lane by lane on x86
 * (ye2e_neon_x86.h): e2e_ref.py holds them to the reference on every photo.
 * The same header runs on the board inside the generated whole-network program (yolo_e2e_net.h).
 ******************************************************************************/
#include "yolo_e2e_fast.h"

int e2e_sizeof_model(void) { return (int)sizeof(ye2e_model_t); }
int e2e_sizeof_det(void) { return (int)sizeof(ye2e_det_t); }

/* rgb [h][w][3] -> out [in_h][in_w] pixel words; lb6 = new_h, new_w, top, left (and *r) */
int e2e_preprocess(const ye2e_model_t *m, const uint8_t *rgb, int h, int w, uint64_t *out, int *lb4, double *r) {
    ye2e_lb_t lb;
    const int rc = ye2e_preprocess(m, rgb, h, w, out, &lb);
    lb4[0] = lb.new_h, lb4[1] = lb.new_w, lb4[2] = lb.top, lb4[3] = lb.left;
    *r = lb.r;
    return rc;
}

/* the NEON form: 0 and the same words as e2e_preprocess, or 1 (the image is left to the reference) */
int e2e_preprocess_fast(const ye2e_model_t *m, const uint8_t *rgb, int h, int w, uint64_t *out) {
    static ye2e_pre_ws_t ws;
    ye2e_lb_t lb;
    return ye2e_preprocess_fast(m, rgb, h, w, (uint8_t *)out, (long)m->in_w * 8, &lb, &ws);
}

/* heads: six compact tensors [planes][H][W][8] (box0, cls0, box1, cls1, box2, cls2), no border */
int e2e_postprocess(const ye2e_model_t *m, const int8_t *const *heads, int h, int w, ye2e_det_t *det) {
    ye2e_p8_t v[2 * YE2E_LEVELS];
    ye2e_lb_t lb;
    ye2e_letterbox_plan(m, h, w, &lb);
    for (int k = 0; k < 2 * YE2E_LEVELS; k++) {
        const int lv = k / 2;
        v[k].pitch = (long)m->gw[lv] * 8;
        v[k].plane = (long)m->gh[lv] * v[k].pitch;
        v[k].p = heads[k] - v[k].pitch - 8; /* the view's interior origin is at +pitch + 8 */
    }
    return ye2e_postprocess(m, v, &lb, det);
}

/* the same with the NEON anchor scan */
int e2e_postprocess_fast(const ye2e_model_t *m, const int8_t *const *heads, int h, int w, ye2e_det_t *det) {
    static ye2e_post_ws_t ws;
    ye2e_p8_t v[2 * YE2E_LEVELS];
    ye2e_lb_t lb;
    ye2e_letterbox_plan(m, h, w, &lb);
    for (int k = 0; k < 2 * YE2E_LEVELS; k++) {
        const int lv = k / 2;
        v[k].pitch = (long)m->gw[lv] * 8;
        v[k].plane = (long)m->gh[lv] * v[k].pitch;
        v[k].p = heads[k] - v[k].pitch - 8;
    }
    return ye2e_postprocess_fast(m, v, &lb, det, &ws);
}

/* the program's hash of a compact tensor [planes][H][W][8] (no border) */
uint64_t e2e_hash(const int8_t *t, int planes, int H, int W) {
    const long pitch = (long)W * 8;
    return ye2e_hash_p8(t - pitch - 8, planes, (long)H * pitch, pitch, H, W);
}
