/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Host side of the test programs of the aiednn conv3x3 stride-2 template of any geometry
// (conv2d/conv3x3_s2_any_kernel.cc; example/aiednn/gen_conv3x3.py and the single-member generator
// family/aiednn_s2_gen_data.py copy this file next to a generated program). conv3x3_s2_test.h with the fused add:
// one s2a_layer per instance: its P8 batch buffers (the kernel reads and writes them in place), the weight stream,
// the expected images. Input and output have different geometries; image i of a launch group is data variant i % nv.
//   P  [n images][cb planes][hi rows][pitchi]        inputs, images cb * planei + S2A_GAP apart
//   Q  [n images][co planes][nr + 2 rows][pitcho]    outputs
//   R  as Q                                          the addends (a layer with the fused add)
// Every pass checks every byte of P, Q and R (output interiors against the golden; inputs, addends, borders, pitch
// padding and the gaps between images unchanged).
#ifndef AIEDNN_CONV3X3_S2A_TEST_H
#define AIEDNN_CONV3X3_S2A_TEST_H

#include "xiltimer.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);

#define S2A_GAP 4096L
#define S2A_WGUARD 64L

typedef void (*s2a_launch_fn)(int which, int8_t *x, int8_t *w, int8_t *res, int8_t *z);
typedef void (*s2a_arrange_fn)(int arg, const void *src, void *dst);

struct s2a_layer {
    const char *name;
    int cb, co, hi, pitchi, nr, w, pitcho, n, nv, add; /* planes in / out, input rows per plane and pitch, output rows,
                                                          px, pitch, images per group, data variants, fused add */
    long wbytes;                                       /* the weight stream in the plan's DDR order */
    const int8_t *w_src, *xs, *refs, *as;
    s2a_arrange_fn arrange;
    int8_t *gw, *P, *Q, *R, *eP, *eQ, *eR;
    long fail;
    double us;
};

static long s2a_img(const s2a_layer *l) { return (long)l->cb * l->hi * l->pitchi; }
static long s2a_oplane(const s2a_layer *l) { return (long)(l->nr + 2) * l->pitcho; }
static long s2a_oimg(const s2a_layer *l) { return l->co * s2a_oplane(l); }
static long s2a_sp(const s2a_layer *l) { return s2a_img(l) + S2A_GAP; }
static long s2a_osp(const s2a_layer *l) { return s2a_oimg(l) + S2A_GAP; }

/* interiors (rows 1 .. nr, px 1 .. w) of the co planes of n output images := v */
static void s2a_poison(const s2a_layer *l, int n, int v) {
    for (int i = 0; i < n; i++)
        for (long q = 0; q < l->co; q++)
            for (long r = 0; r < l->nr; r++)
                memset(l->Q + i * s2a_osp(l) + q * s2a_oplane(l) + (1 + r) * l->pitcho + 8, v, 8 * l->w);
}

/* differing bytes of n images (stride s) against the expected images */
static long s2a_cmp(const int8_t *got, const int8_t *want, long s, long n) {
    long bad = 0;
    for (long b = 0; b < n * s; b++)
        bad += got[b] != want[b];
    return bad;
}

/* n images (image i = variant i % nv of img bytes) -> an uncached batch buffer (stride s, gaps 0x5A) and its expected
 * copy */
static int s2a_batch(const int8_t *src, long img, long s, int n, int nv, int8_t **dev, int8_t **want) {
    *dev = (int8_t *)__Runtime_alloc_uncached((size_t)n * s);
    *want = (int8_t *)malloc((size_t)n * s);
    if (!*dev || !*want)
        return 1;
    memset(*want, 0x5A, (size_t)n * s);
    for (int i = 0; i < n; i++)
        memcpy(*want + (long)i * s, src + (long)(i % nv) * img, img);
    memcpy(*dev, *want, (size_t)n * s);
    return 0;
}

/* buffers, images and the weight stream in the plan's DDR order; 0 = ok */
static int s2a_setup(s2a_layer *l) {
    l->gw = (int8_t *)__Runtime_alloc_uncached((size_t)l->wbytes + S2A_WGUARD);
    int bad = !l->gw;
    bad |= s2a_batch(l->xs, s2a_img(l), s2a_sp(l), l->n, l->nv, &l->P, &l->eP);
    bad |= s2a_batch(l->refs, s2a_oimg(l), s2a_osp(l), l->n, l->nv, &l->Q, &l->eQ);
    l->R = l->eR = NULL;
    if (l->add)
        bad |= s2a_batch(l->as, s2a_oimg(l), s2a_osp(l), l->n, l->nv, &l->R, &l->eR);
    if (bad) {
        printf("GOLDEN FAIL: conv3x3s2 %s: out of memory\n", l->name);
        return 1;
    }
    /* the guard bytes behind the stream must survive the arrangement (a plan that lays more than wbytes) */
    memset(l->gw + l->wbytes, 0x5A, S2A_WGUARD);
    l->arrange(1, l->w_src, l->gw);
    for (long g = 0; g < S2A_WGUARD; g++)
        if (l->gw[l->wbytes + g] != 0x5A) {
            printf("GOLDEN FAIL: conv3x3s2 %s: the plan's weight arrangement wrote past its %ld B buffer\n", l->name,
                   l->wbytes);
            return 1;
        }
    s2a_poison(l, l->n, 0x55);
    l->fail = 0;
    l->us = 0;
    return 0;
}

/* every byte of the layer's buffers after a launch of n images */
static long s2a_check(const s2a_layer *l, int n, long *qbad, long *other) {
    *qbad = s2a_cmp(l->Q, l->eQ, s2a_osp(l), n);
    *other = s2a_cmp(l->P, l->eP, s2a_sp(l), n) + (l->add ? s2a_cmp(l->R, l->eR, s2a_osp(l), n) : 0);
    return *qbad + *other;
}

/* the first launch is a plain one (image 0): it loads the kernel and the plan */
static void s2a_plain(s2a_layer *l, int which, s2a_launch_fn launch) {
    long qb, ob;
    launch(which, l->P, l->gw, l->R, l->Q);
    l->fail += s2a_check(l, 1, &qb, &ob);
    printf("[conv3x3s2] %s, plain launch, image 0: %ld bad output bytes, %ld bad other bytes\n", l->name, qb, ob);
}

static void s2a_register(const s2a_layer *l) {
    __Runtime_plan_image_buffer(l->P, (size_t)s2a_sp(l));
    __Runtime_plan_image_buffer(l->Q, (size_t)s2a_osp(l));
    if (l->add)
        __Runtime_plan_image_buffer(l->R, (size_t)s2a_osp(l));
}

/* `passes` launch groups of n images, each timed and checked; the mean of passes 1 .. is the layer's time */
static void s2a_passes(s2a_layer *l, int which, s2a_launch_fn launch, int passes) {
    for (int pass = 0; pass < passes; pass++) {
        s2a_poison(l, l->n, 0x55);
        XTime t0, t1;
        XTime_GetTime(&t0);
        __Runtime_plan_image_group(l->n);
        launch(which, l->P, l->gw, l->R, l->Q);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / l->n;
        long qb, ob;
        l->fail += s2a_check(l, l->n, &qb, &ob);
        printf("[conv3x3s2] %s N=%d pass %d: %.1f us/image; bad bytes: Q %ld, other %ld\n", l->name, l->n, pass, a, qb,
               ob);
        if (pass >= 1)
            l->us += a;
    }
    __Runtime_plan_image_group(0);
    printf("PERF SUMMARY conv3x3s2 %s N=%d: %.1f us per image (mean of passes 1-%d)\n", l->name, l->n,
           l->us / (passes - 1), passes - 1);
    printf("GOLDEN %s: conv3x3s2 %s N=%d, %d passes, every byte of the batch buffers checked\n",
           l->fail ? "FAIL" : "PASS", l->name, l->n, passes);
}

#endif // AIEDNN_CONV3X3_S2A_TEST_H
