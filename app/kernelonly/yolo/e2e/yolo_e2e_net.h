/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The end-to-end phase of the generated whole-network program (net_e2e_gen.py puts it into net_gen4's net_test.cc):
 * photo -> A78 pre-processing -> the network on the AIE -> A78 post-processing -> detections, checked on the board
 * against the x86 reference (e2e_ref.py: e2e_data.h) and timed in parts.
 *
 * The including file defines, before this header:
 *   NET_B                        images per pass (a constant). Image i is photo i % E2E_NIMG of e2e_data.h: a
 *                                batch larger than the photo set repeats the photos
 *   E2E_IMG(i)                   int8_t *: the P8 input plane of image i (the program's image buffer)
 *   E2E_IMG_PITCH                bytes of one row of that plane
 *   E2E_HAVE_HEADS               1 when the program computes the six head tensors, then also
 *   E2E_HEAD(k, i)               const int8_t *: head k (box0, cls0, box1, cls1, box2, cls2) of image i, P8
 *   E2E_HEAD_PLANE(k), E2E_HEAD_PITCH(k)   bytes of one plane / one row of head k
 *   E2E_NOW()                    a time stamp in seconds (double)
 *   E2E_BOARD                    (board only) 1: the baremetal A78 -- worker cores and the cached head window exist
 *   E2E_NC_ALLOC(bytes)          (optional) an uncached allocation, as the program's buffers; default malloc
 * Build switches (defaults = the fastest proven form; every form computes the same bytes, and the phase checks it):
 *   E2E_PRE_MODE   0 reference (scalar C into a cached staging array, then a copy into the image buffer)
 *                  1 NEON into the staging array, then the copy
 *                  2 NEON straight into the (uncached) image buffer            [default]
 *   E2E_POST_MODE  0 reference (copy the heads out of DDR, scalar decode)
 *                  1 copy, NEON anchor scan
 *                  2 NEON anchor scan on the uncached head buffers, no copy
 *                  3 the head buffers' pages mapped cacheable for the read (invalidated first), NEON scan, no copy
 *                    [default; falls back to 2 where the window cannot be opened]
 *   E2E_WORKERS    worker A78 cores for the batch jobs (0 .. 6, default 6; yolo_e2e_smp.h)
 *   E2E_BENCH      1 (default): every mode is also timed and checked once more (E2E BENCH lines); 0: off
 * Console lines (parsed by e2e_ref.py report): E2E INPUT, E2E PRE, E2E HEADS, E2E DET, E2E TIME, E2E POSTSELF,
 * E2E BENCH, E2E PIPE.
 ******************************************************************************/
#ifndef YOLO_E2E_NET_H
#define YOLO_E2E_NET_H
#include "e2e_data.h"
#include "yolo_e2e_fast.h"
#include "yolo_e2e_smp.h"
#include <stdio.h>

#define E2E_PHOTO(i) ((i) % E2E_NIMG) /* the photo of image i (the batch repeats the photo set) */
#ifndef E2E_PRE_MODE
#define E2E_PRE_MODE 2
#endif
#ifndef E2E_POST_MODE
#define E2E_POST_MODE 3
#endif
#ifndef E2E_WORKERS
#define E2E_WORKERS 6
#endif
#ifndef E2E_BENCH
#define E2E_BENCH 1
#endif
#ifndef E2E_NC_ALLOC
#define E2E_NC_ALLOC(bytes) malloc(bytes)
#endif
#define E2E_CORES (E2E_SMP_MAX + 1)

/* six head tensors of one image where they are (P8, any pitch) and the photo whose detections they give */
typedef struct {
    const int8_t *p[6];
    long plane[6], pitch[6];
    int photo;
} e2e_hsrc_t;

static uint64_t *e2e_stage;  /* one pre-processed image, cached: [in_h][in_w] pixel words */
static int8_t *e2e_hcopy[6]; /* the head tensors of one image, cached: [planes][H][W][8] */
static ye2e_lb_t e2e_lb[NET_B];
static ye2e_det_t e2e_det[YE2E_MAX_DET];
static ye2e_pre_ws_t e2e_pws[E2E_CORES];
static ye2e_post_ws_t *e2e_qws[E2E_CORES];
static ye2e_det_t *e2e_wdet[E2E_CORES];
static double e2e_us_pre, e2e_us_store; /* per image, of the last e2e_pre_all */
static int8_t *e2e_alt;                 /* a second image buffer (the "next batch" of the pipeline test) */
static long e2e_alt_stride;
static e2e_hsrc_t e2e_syn[NET_B];       /* synthetic head buffers (uncached) holding the header's reference heads */
static int e2e_have_syn;

static int e2e_head_planes(int k) { return (k & 1) ? (ye2e_model.nc + 7) / 8 : 1; }

/* ---- the cached window: 2 MB blocks of uncached buffers mapped cacheable while the launching core reads them ---- */
#if defined(E2E_BOARD) && defined(__aarch64__) && !defined(E2E_NO_WINDOW)
#include "xil_cache.h"
#include "xil_mmu.h"
#ifdef __cplusplus
extern "C" INTPTR MMUTableL2; /* the BSP's level-2 table: 2 MB blocks of the low 4 GB */
extern "C" INTPTR MMUTableL1; /* its level-1 table: 1 GB blocks above 4 GB (the batch buffers of a DDR zone) */
#else
extern INTPTR MMUTableL2;
extern INTPTR MMUTableL1;
#endif
#define E2E_WIN_MAX 96
static struct {
    uint64_t *entry, old;
} e2e_win[E2E_WIN_MAX];
static int e2e_win_n;

static void e2e_win_sync(void) {
    uint64_t el;
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
    __asm__ volatile("dsb ish");
    if (((el >> 2) & 3) == 3)
        __asm__ volatile("tlbi alle3");
    else
        __asm__ volatile("tlbi vmalle1");
    __asm__ volatile("dsb ish\n\tisb");
}

/* the blocks of [p, p + bytes) join the window (still uncached until e2e_win_on). -1: not a block this can remap.
 * Below 4 GB the runtime's uncached buffers are 2 MB blocks (level 2); a buffer of a DDR zone above 4 GB lies in
 * 1 GB blocks (level 1) that hold only such buffers: the whole block is cacheable while the window is open, read
 * only by this core and only in the ranges it invalidated first. */
static int e2e_win_add(const void *p, long bytes) {
    const uint64_t a = (uint64_t)(uintptr_t)p, hi = a + (uint64_t)bytes;
    const int l1 = a >= 0x100000000ULL;
    const uint64_t blk = l1 ? 0x40000000ULL : 0x200000ULL;
    if (!l1 && hi > 0x100000000ULL)
        return -1;
    for (uint64_t b = a & ~(blk - 1); b < hi; b += blk) {
        uint64_t *e = l1 ? (uint64_t *)&MMUTableL1 + (b >> 30) : (uint64_t *)&MMUTableL2 + (b >> 21);
        int k = 0;
        while (k < e2e_win_n && e2e_win[k].entry != e)
            k++;
        if (k < e2e_win_n)
            continue;
        if (e2e_win_n == E2E_WIN_MAX || (*e & 0xFFFULL) != NORM_NONCACHE) /* only the runtime's uncached blocks */
            return -1;
        e2e_win[e2e_win_n].entry = e, e2e_win[e2e_win_n].old = *e;
        e2e_win_n++;
    }
    return 0;
}
static void e2e_win_on(void) {
    for (int k = 0; k < e2e_win_n; k++)
        *e2e_win[k].entry = (e2e_win[k].old & ~0xFFFULL) | NORM_WB_CACHE;
    e2e_win_sync();
}
static void e2e_win_off(void) {
    for (int k = 0; k < e2e_win_n; k++)
        *e2e_win[k].entry = e2e_win[k].old;
    e2e_win_sync();
    e2e_win_n = 0;
}
static void e2e_win_invalidate(const void *p, long bytes) { Xil_DCacheInvalidateRange((INTPTR)p, (INTPTR)bytes); }
#else
static int e2e_win_add(const void *p, long bytes) {
    (void)p, (void)bytes;
    return -1;
}
static void e2e_win_on(void) {}
static void e2e_win_off(void) {}
static void e2e_win_invalidate(const void *p, long bytes) { (void)p, (void)bytes; }
#endif

static double e2e_now_fn(void) { return E2E_NOW(); }

/* the synthetic head buffers: the program's layout (border, pitch, two pad planes), uncached, NET_B copies */
static int e2e_syn_init(void) {
#ifdef E2E_REF_HEADS_IMG
    const ye2e_model_t *m = &ye2e_model;
    for (int k = 0; k < 6; k++) {
        const int H = m->gh[k / 2], W = m->gw[k / 2], planes = e2e_head_planes(k);
        const long pitch = (((long)W + 2 + 7) / 8) * 64, plane = (long)(H + 2) * pitch;
        const long stride = (planes + 2) * plane + 4096;
        int8_t *b = (int8_t *)E2E_NC_ALLOC((size_t)NET_B * stride);
        if (!b)
            return -1;
        memset(b, 0x33, (size_t)NET_B * stride);
        for (int i = 0; i < NET_B; i++) {
            for (int q = 0; q < planes; q++)
                for (int y = 0; y < H; y++)
                    memcpy(b + i * stride + q * plane + (long)(1 + y) * pitch + 8,
                           e2e_ref_head[k] + ((long)q * H + y) * W * 8, (size_t)W * 8);
            e2e_syn[i].p[k] = b + i * stride, e2e_syn[i].plane[k] = plane, e2e_syn[i].pitch[k] = pitch;
            e2e_syn[i].photo = E2E_REF_HEADS_IMG;
        }
    }
    e2e_have_syn = 1;
#endif
    return 0;
}

static int e2e_init(void) {
    const ye2e_model_t *m = &ye2e_model;
    e2e_stage = (uint64_t *)malloc((size_t)m->in_h * m->in_w * 8);
    if (!e2e_stage)
        return -1;
    for (int k = 0; k < 6; k++) {
        e2e_hcopy[k] = (int8_t *)malloc((size_t)e2e_head_planes(k) * m->gh[k / 2] * m->gw[k / 2] * 8);
        if (!e2e_hcopy[k])
            return -1;
    }
    const int nw = e2e_smp_init(E2E_WORKERS, e2e_now_fn);
    for (int c = 0; c <= nw; c++) {
        e2e_qws[c] = (ye2e_post_ws_t *)malloc(sizeof(ye2e_post_ws_t));
        e2e_wdet[c] = (ye2e_det_t *)malloc(sizeof(ye2e_det_t) * YE2E_MAX_DET);
        if (!e2e_qws[c] || !e2e_wdet[c])
            return -1;
    }
    e2e_alt_stride = (long)(m->in_h + 2) * E2E_IMG_PITCH + 4096;
    e2e_alt = (int8_t *)E2E_NC_ALLOC((size_t)NET_B * e2e_alt_stride);
    if (!e2e_alt)
        return -1;
    memset(e2e_alt, 0x80, (size_t)NET_B * e2e_alt_stride);
    printf("[e2e] host side: pre mode %d, post mode %d, %d worker core(s) of %d asked, NEON %d; batch %d from %d "
           "photo(s)%s\n", E2E_PRE_MODE, E2E_POST_MODE, nw, E2E_WORKERS, YE2E_HAVE_NEON, NET_B, E2E_NIMG,
           NET_B > E2E_NIMG ? " (image i is photo i modulo the photo count)" : "");
    return e2e_syn_init();
}

/* 1 when the image plane does not hold the x86 pre-processing's tensor of image i's photo */
static int e2e_pre_check(int i, const int8_t *plane) {
    const ye2e_model_t *m = &ye2e_model;
    const e2e_photo_t *p = &e2e_photo[E2E_PHOTO(i)];
    const uint64_t h = ye2e_hash_p8(plane, 1, 0, E2E_IMG_PITCH, m->in_h, m->in_w);
    if (h != p->in_hash)
        printf("[e2e] image %d (%s): input hash %016llx, the x86 pre-processing has %016llx\n", i, p->name,
               (unsigned long long)h, (unsigned long long)p->in_hash);
    return h != p->in_hash;
}

/* the photo of image i -> plane, on the launching core, in the given mode; us[0] / us[1]: compute, copy into the buffer */
static void e2e_pre_image(int i, int mode, int8_t *plane, ye2e_lb_t *lb, double *us) {
    const ye2e_model_t *m = &ye2e_model;
    const e2e_photo_t *p = &e2e_photo[E2E_PHOTO(i)];
    int rc = 1, staged = 1;
    const double t0 = E2E_NOW();
    if (mode == 2) {
        rc = ye2e_preprocess_fast(m, p->rgb, p->h, p->w, (uint8_t *)plane + E2E_IMG_PITCH + 8, E2E_IMG_PITCH, lb,
                                  &e2e_pws[0]);
        staged = rc != 0;
    } else if (mode == 1) {
        rc = ye2e_preprocess_fast(m, p->rgb, p->h, p->w, (uint8_t *)e2e_stage, (long)m->in_w * 8, lb, &e2e_pws[0]);
    }
    if (rc != 0) /* the reference, or an image the fast form leaves to it */
        ye2e_preprocess(m, p->rgb, p->h, p->w, e2e_stage, lb);
    const double t1 = E2E_NOW();
    if (staged)
        ye2e_store_p8(e2e_stage, m->in_h, m->in_w, plane, E2E_IMG_PITCH);
    const double t2 = E2E_NOW();
    us[0] = 1e6 * (t1 - t0), us[1] = 1e6 * (t2 - t1);
}

/* image i from its photo into the program's image buffer; returns 1 when the stored tensor is not the x86 one */
static int e2e_pre_one(int i, int mode, double *us) {
    e2e_pre_image(i, mode, E2E_IMG(i), &e2e_lb[i], us);
    return e2e_pre_check(i, E2E_IMG(i));
}

/* Images i0..NET_B-1 of the program's input := their photos, pre-processed here (the program start: the hash
 * passes then run on real photos). Returns the images whose tensor is not the x86 one. */
static long e2e_fill(int i0) {
    long bad = 0;
    double us[2];
    for (int i = i0; i < NET_B; i++)
        bad += e2e_pre_one(i, E2E_PRE_MODE, us);
    printf("E2E INPUT %s: images %d..%d pre-processed on the A78 from their RGB photos; %ld input tensor(s) differ "
           "from the x86 pre-processing (FNV-1a 64 of the tensor)\n", bad ? "FAIL" : "PASS", i0, NET_B - 1, bad);
    return bad;
}

static void e2e_img_poison(int8_t *base, long stride) {
    const ye2e_model_t *m = &ye2e_model;
    for (int i = 0; i < NET_B; i++)
        for (int y = 0; y < m->in_h; y++)
            memset(base + i * stride + (long)(1 + y) * E2E_IMG_PITCH + 8, 0x55, (size_t)m->in_w * 8);
}

/* The end-to-end pass, before the network: every image's interior is overwritten (0x55), then pre-processed and
 * stored again, timed. Returns the images with a wrong input tensor. */
static long e2e_pre_all(void) {
    long bad = 0;
    double sum[2] = {0, 0};
    e2e_img_poison(E2E_IMG(0), (long)(E2E_IMG(1) - E2E_IMG(0)));
    for (int i = 0; i < NET_B; i++) {
        double us[2];
        bad += e2e_pre_one(i, E2E_PRE_MODE, us);
        sum[0] += us[0], sum[1] += us[1];
        const e2e_photo_t *ph = &e2e_photo[E2E_PHOTO(i)];
        printf("E2E PRE img %d %s %dx%d -> %dx%d at (%d, %d): resize + letterbox + quantize %.1f us, store %.1f us\n", i,
               ph->name, ph->h, ph->w, e2e_lb[i].new_h, e2e_lb[i].new_w, e2e_lb[i].top, e2e_lb[i].left, us[0], us[1]);
    }
    e2e_us_pre = sum[0] / NET_B, e2e_us_store = sum[1] / NET_B;
    printf("E2E INPUT %s: end-to-end pass, %d images from RGB (pre mode %d); %ld input tensor(s) differ from the x86 "
           "pre-processing\n", bad ? "FAIL" : "PASS", NET_B, E2E_PRE_MODE, bad);
    return bad;
}

/* nd detections of image i against the x86 run of its photo (bit patterns of the doubles); returns the differing
 * ones */
static long e2e_det_cmp(int i, const ye2e_det_t *det, int nd, int verbose) {
    const e2e_photo_t *p = &e2e_photo[E2E_PHOTO(i)];
    long bad = nd != p->ndet;
    for (int k = 0; k < nd; k++) {
        const ye2e_det_t *d = &det[k];
        if (verbose)
            printf("E2E DET img %d %d: cls %d score %.6f box %.3f %.3f %.3f %.3f at %d %d %d q %d\n", i, k, d->cls,
                   d->score, d->x1, d->y1, d->x2, d->y2, d->level, d->gy, d->gx, d->q_score);
        if (k >= p->ndet)
            continue;
        const e2e_exp_t *e = &e2e_exp[E2E_PHOTO(i)][k];
        const double v[5] = {d->x1, d->y1, d->x2, d->y2, d->score};
        uint64_t b[5];
        memcpy(b, v, sizeof(b));
        const int same = b[0] == e->box[0] && b[1] == e->box[1] && b[2] == e->box[2] && b[3] == e->box[3] &&
                         b[4] == e->score && d->cls == e->cls && d->level == e->level && d->gy == e->gy &&
                         d->gx == e->gx && d->q_score == e->q_score;
        if (!same) {
            bad++;
            if (verbose)
                printf("[e2e] image %d detection %d differs from the x86 run (class %d, cell %d %d %d, q %d)\n", i, k,
                       e->cls, e->level, e->gy, e->gx, e->q_score);
        }
    }
    if (verbose && nd != p->ndet)
        printf("[e2e] image %d: %d detections, the x86 run has %d\n", i, nd, p->ndet);
    return bad;
}

/* the six heads of one image -> detections (e2e_det) on the launching core, in the given mode. us[0]: getting at
 * the heads (copy, or opening the cached window), us[1]: decode. Returns the number of detections. */
static int e2e_post_image(const e2e_hsrc_t *hs, const ye2e_lb_t *lb, int mode, double *us) {
    const ye2e_model_t *m = &ye2e_model;
    ye2e_p8_t v[6];
    int nd, win = 0;
    const double t0 = E2E_NOW();
    if (mode == 3) {
        win = 1;
        for (int k = 0; k < 6 && win; k++)
            win = e2e_win_add(hs->p[k], e2e_head_planes(k) * hs->plane[k]) == 0;
        if (win) {
            e2e_win_on();
            for (int k = 0; k < 6; k++) /* nothing the cache holds of these bytes may be older than the launch */
                e2e_win_invalidate(hs->p[k], e2e_head_planes(k) * hs->plane[k]);
        } else {
            e2e_win_off(); /* drops a partly collected list; the blocks were not changed */
        }
    }
    for (int k = 0; k < 6; k++) {
        if (mode <= 1) {
            ye2e_fetch_p8(hs->p[k], hs->plane[k], hs->pitch[k], e2e_head_planes(k), m->gh[k / 2], m->gw[k / 2],
                          e2e_hcopy[k]);
            v[k].pitch = (long)m->gw[k / 2] * 8;
            v[k].plane = (long)m->gh[k / 2] * v[k].pitch;
            v[k].p = e2e_hcopy[k] - v[k].pitch - 8;
        } else {
            v[k].pitch = hs->pitch[k], v[k].plane = hs->plane[k], v[k].p = hs->p[k];
        }
    }
    const double t1 = E2E_NOW();
    if (mode == 0)
        nd = ye2e_postprocess(m, v, lb, e2e_det);
    else
        nd = ye2e_postprocess_fast(m, v, lb, e2e_det, e2e_qws[0]);
    const double t2 = E2E_NOW();
    if (win)
        e2e_win_off();
    const double t3 = E2E_NOW();
    us[0] = 1e6 * ((t1 - t0) + (t3 - t2)), us[1] = 1e6 * (t2 - t1);
    return nd;
}

/* ---- batch jobs on the worker cores ---- */
typedef struct {
    int next;              /* the next image to take (atomic) */
    int n;
    int8_t *img;           /* pre-process photo i into img + i * stride (NULL: no pre-processing) */
    long stride;
    const e2e_hsrc_t *hs;  /* post-process hs[i] (NULL: no post-processing); uncached reads, no window */
    ye2e_lb_t lb[NET_B];
    int rc[NET_B], core[NET_B], nd[NET_B];
    long dbad[NET_B];
    uint64_t tk_pre[NET_B], tk_post[NET_B];
    volatile uint64_t t_end[E2E_CORES]; /* the system counter when a core ran out of images */
} e2e_job_t;

static void e2e_job_run(void *c, int core) {
    e2e_job_t *j = (e2e_job_t *)c;
    const ye2e_model_t *m = &ye2e_model;
    for (;;) {
        const int i = __atomic_fetch_add(&j->next, 1, __ATOMIC_SEQ_CST);
        if (i >= j->n)
            break;
        const uint64_t t0 = e2e_smp_ticks();
        if (j->img) {
            const e2e_photo_t *p = &e2e_photo[E2E_PHOTO(i)];
            j->rc[i] = ye2e_preprocess_fast(m, p->rgb, p->h, p->w, (uint8_t *)j->img + i * j->stride + E2E_IMG_PITCH + 8,
                                            E2E_IMG_PITCH, &j->lb[i], &e2e_pws[core]);
        }
        const uint64_t t1 = e2e_smp_ticks();
        if (j->hs) {
            const e2e_hsrc_t *hs = &j->hs[i];
            ye2e_p8_t v[6];
            ye2e_lb_t lb;
            ye2e_letterbox_plan(m, e2e_photo[hs->photo].h, e2e_photo[hs->photo].w, &lb);
            for (int k = 0; k < 6; k++)
                v[k].pitch = hs->pitch[k], v[k].plane = hs->plane[k], v[k].p = hs->p[k];
            j->nd[i] = ye2e_postprocess_fast(m, v, &lb, e2e_wdet[core], e2e_qws[core]);
            j->dbad[i] = e2e_det_cmp(hs->photo, e2e_wdet[core], j->nd[i], 0);
        }
        const uint64_t t2 = e2e_smp_ticks();
        j->core[i] = core, j->tk_pre[i] = t1 - t0, j->tk_post[i] = t2 - t1;
    }
    j->t_end[core] = e2e_smp_ticks();
}

static void e2e_job_setup(e2e_job_t *j, int8_t *img, long stride, const e2e_hsrc_t *hs) {
    memset(j, 0, sizeof(*j));
    j->n = NET_B, j->img = img, j->stride = stride, j->hs = hs;
}

/* after the join: images the fast form left to the reference are done here; hash and detection checks; the sums of
 * the per-image times (us). Returns the bad images + detections. */
static long e2e_job_finish(e2e_job_t *j, double *us_pre, double *us_post) {
    long bad = 0;
    *us_pre = *us_post = 0;
    for (int i = 0; i < j->n; i++) {
        if (j->img) {
            if (j->rc[i] != 0) {
                double us[2];
                e2e_pre_image(i, 0, j->img + i * j->stride, &j->lb[i], us);
            }
            bad += e2e_pre_check(i, j->img + i * j->stride);
        }
        if (j->hs) {
            bad += j->dbad[i];
            if (j->dbad[i])
                printf("[e2e] job image %d (core %d): %ld detection(s) differ from the x86 run\n", i, j->core[i],
                       j->dbad[i]);
        }
        *us_pre += 1e6 * e2e_smp_tick_s * (double)j->tk_pre[i];
        *us_post += 1e6 * e2e_smp_tick_s * (double)j->tk_post[i];
    }
    return bad;
}

/* ---- E2E BENCH: every mode once more, timed and checked ---- */
static long e2e_bench_pre(void) {
    long bad = 0;
    for (int mode = 0; mode <= 2; mode++)
        for (int rep = 0; rep < 2; rep++) {
            double s[2] = {0, 0}, same = 0, rsz = 0;
            int nsame = 0;
            long b = 0;
            e2e_img_poison(e2e_alt, e2e_alt_stride);
            for (int i = 0; i < NET_B; i++) {
                double us[2];
                ye2e_lb_t lb;
                e2e_pre_image(i, mode, e2e_alt + i * e2e_alt_stride, &lb, us);
                b += e2e_pre_check(i, e2e_alt + i * e2e_alt_stride);
                s[0] += us[0], s[1] += us[1];
                if (lb.new_h == e2e_photo[E2E_PHOTO(i)].h && lb.new_w == e2e_photo[E2E_PHOTO(i)].w)
                    same += us[0] + us[1], nsame++;
                else
                    rsz += us[0] + us[1];
            }
            printf("E2E BENCH pre mode %d rep %d: %.1f us per image (compute %.1f, copy to DDR %.1f); %d image(s) "
                   "without a resize %.1f us, %d with one %.1f us; %ld bad\n", mode, rep, (s[0] + s[1]) / NET_B,
                   s[0] / NET_B, s[1] / NET_B, nsame, nsame ? same / nsame : 0.0, NET_B - nsame,
                   NET_B - nsame ? rsz / (NET_B - nsame) : 0.0, b);
            bad += b;
        }
    for (int nw = 1; nw <= e2e_smp_n; nw++) /* the batch on nw workers + this core, and on the workers alone */
        for (int self = 1; self >= 0; self--) {
            if (nw != 1 && nw != 2 && nw != 3 && nw != e2e_smp_n)
                continue;
            static e2e_job_t j;
            double up, uq;
            e2e_img_poison(e2e_alt, e2e_alt_stride);
            e2e_job_setup(&j, e2e_alt, e2e_alt_stride, NULL);
            const double t0 = E2E_NOW();
            e2e_smp_start(e2e_job_run, &j, nw);
            if (self)
                e2e_job_run(&j, 0);
            e2e_smp_join();
            const double t1 = E2E_NOW();
            const long b = e2e_job_finish(&j, &up, &uq);
            printf("E2E BENCH pre workers %d%s: batch of %d in %.1f us wall = %.1f us per image; work %.1f us per "
                   "image (sum over cores); %ld bad\n", nw, self ? " + the launching core" : " alone", NET_B,
                   1e6 * (t1 - t0), 1e6 * (t1 - t0) / NET_B, up / NET_B, b);
            bad += b;
        }
    return bad;
}

/* post modes on a head source (hs[NET_B]); verbose: print the detections of the default mode's first pass */
static long e2e_bench_post(const e2e_hsrc_t *hs, const char *what) {
    const ye2e_model_t *m = &ye2e_model;
    long bad = 0;
    for (int mode = 0; mode <= 3; mode++)
        for (int rep = 0; rep < 2; rep++) {
            double s[2] = {0, 0};
            long b = 0;
            for (int i = 0; i < NET_B; i++) {
                double us[2];
                ye2e_lb_t lb;
                ye2e_letterbox_plan(m, e2e_photo[hs[i].photo].h, e2e_photo[hs[i].photo].w, &lb);
                const int nd = e2e_post_image(&hs[i], &lb, mode, us);
                b += e2e_det_cmp(hs[i].photo, e2e_det, nd, 0);
                s[0] += us[0], s[1] += us[1];
            }
            printf("E2E BENCH post mode %d rep %d (%s): %.1f us per image (heads %.1f, decode %.1f); %ld detection(s) "
                   "differ\n", mode, rep, what, (s[0] + s[1]) / NET_B, s[0] / NET_B, s[1] / NET_B, b);
            bad += b;
        }
    for (int nw = 1; nw <= e2e_smp_n; nw++) {
        if (nw != 1 && nw != 3 && nw != e2e_smp_n)
            continue;
        static e2e_job_t j;
        double up, uq;
        e2e_job_setup(&j, NULL, 0, hs);
        const double t0 = E2E_NOW();
        e2e_smp_start(e2e_job_run, &j, nw);
        e2e_smp_join();
        const double t1 = E2E_NOW();
        const long b = e2e_job_finish(&j, &up, &uq);
        printf("E2E BENCH post workers %d alone (%s, uncached reads): batch of %d in %.1f us wall = %.1f us per image; "
               "work %.1f us per image; %ld bad\n", nw, what, NET_B, 1e6 * (t1 - t0), 1e6 * (t1 - t0) / NET_B,
               uq / NET_B, b);
        bad += b;
    }
    return bad;
}

/* the cached window must not show bytes older than the last write to DDR: fill the cache with the buffers' old
 * contents through a window, change the bytes in DDR, read through a new window. Returns 1 on stale data. */
static long e2e_window_selftest(void) {
    long bad = 0;
    if (!e2e_have_syn)
        return 0;
    const e2e_hsrc_t *hs = &e2e_syn[0];
    const int k = 1; /* the largest head */
    const long bytes = e2e_head_planes(k) * hs->plane[k];
    int8_t *p = (int8_t *)(uintptr_t)hs->p[k];
    int8_t *keep = (int8_t *)malloc((size_t)bytes);
    if (!keep || e2e_win_add(p, bytes) != 0) {
        e2e_win_off();
        printf("E2E BENCH window: not available here (post mode 3 runs as mode 2)\n");
        free(keep);
        return 0;
    }
    memcpy(keep, p, (size_t)bytes);
    e2e_win_on();
    e2e_win_invalidate(p, bytes);
    volatile long sum = 0;
    for (long x = 0; x < bytes; x += 64) /* the cache now holds the buffer */
        sum += p[x];
    e2e_win_off();
    for (long x = 0; x < bytes; x++) /* uncached stores: DDR changes, the cache does not */
        p[x] = (int8_t)(keep[x] ^ 0x5a);
    e2e_win_add(p, bytes);
    e2e_win_on();
    e2e_win_invalidate(p, bytes);
    for (long x = 0; x < bytes; x++)
        bad += p[x] != (int8_t)(keep[x] ^ 0x5a);
    e2e_win_off();
    memcpy(p, keep, (size_t)bytes);
    free(keep);
    printf("E2E BENCH window %s: %ld of %ld bytes read through the cached window were older than DDR (buffer at "
           "%p: %s blocks)\n", bad ? "FAIL" : "PASS", bad, bytes, (void *)p,
           (uint64_t)(uintptr_t)p >= 0x100000000ULL ? "1 GB" : "2 MB");
    return bad != 0;
}

/* the program start: all modes timed and checked (pre-processing into the second image buffer; post-processing
 * from the header's reference heads in uncached buffers of the program's layout, when the header has them) */
static long e2e_host_bench(void) {
    long bad = 0;
#if E2E_BENCH
    bad += e2e_bench_pre();
    if (e2e_have_syn) {
        bad += e2e_window_selftest();
        bad += e2e_bench_post(e2e_syn, "reference heads in uncached buffers");
    }
    bad += e2e_smp_lost;
    printf("E2E BENCH %s: %ld bad\n", bad ? "FAIL" : "PASS", bad);
#endif
    return bad;
}

/* ---- E2E PIPE: the host work of a batch on the worker cores while the array runs ---- */
static e2e_job_t e2e_pipe_job;
static double e2e_pipe_t0;
static uint64_t e2e_pipe_c0;
static int e2e_pipe_on;

/* before the network pass: the "next batch" is pre-processed into the second image buffer (and, with reference
 * heads, a batch is post-processed) by the workers while this core launches the network */
static void e2e_pipe_begin(void) {
    e2e_pipe_on = 0;
    if (e2e_smp_n == 0)
        return;
    e2e_img_poison(e2e_alt, e2e_alt_stride);
    e2e_job_setup(&e2e_pipe_job, e2e_alt, e2e_alt_stride, e2e_have_syn ? e2e_syn : NULL);
    e2e_pipe_t0 = E2E_NOW(), e2e_pipe_c0 = e2e_smp_ticks();
    e2e_smp_start(e2e_job_run, &e2e_pipe_job, e2e_smp_n);
    e2e_pipe_on = 1;
}

/* after the network pass. net_us: this pass per image; ref_us: the passes without host work beside them */
static long e2e_pipe_end(double net_us, double ref_us) {
    if (!e2e_pipe_on) {
        printf("E2E PIPE: no worker cores, the host work of a batch is not overlapped with the array\n");
        return 0;
    }
    const double t1 = E2E_NOW();
    e2e_smp_join();
    const double t2 = E2E_NOW();
    double up, uq;
    uint64_t last = e2e_pipe_c0;
    for (int c = 1; c <= e2e_smp_n; c++)
        last = e2e_pipe_job.t_end[c] > last ? e2e_pipe_job.t_end[c] : last;
    const long bad = e2e_job_finish(&e2e_pipe_job, &up, &uq) + e2e_smp_lost;
    printf("E2E PIPE %s: %d worker cores pre-processed the next batch (%d photos%s) while the array ran this one: "
           "job done %.1f us after its start (network pass %.1f us), join waited %.1f us; work per image pre %.1f us, "
           "post %.1f us; network %.1f us per image with the job beside it, %.1f without; %ld bad\n",
           bad ? "FAIL" : "PASS", e2e_smp_n, NET_B, e2e_pipe_job.hs ? " + post-processed a batch of reference heads" : "",
           1e6 * e2e_smp_tick_s * (double)(last - e2e_pipe_c0), 1e6 * (t1 - e2e_pipe_t0), 1e6 * (t2 - t1), up / NET_B,
           uq / NET_B, net_us, ref_us, bad);
    e2e_pipe_on = 0;
    return bad;
}

#ifdef E2E_REF_HEADS_IMG
/* The post-processing alone on the A78, from the integer model's head tensors carried by e2e_data.h (a program
 * without the heads can still prove the decode): detections against the x86 run. Returns the differing ones. */
static long e2e_post_selftest(void) {
    const ye2e_model_t *m = &ye2e_model;
    const int i = E2E_REF_HEADS_IMG;
    ye2e_lb_t lb;
    double us[2];
    ye2e_letterbox_plan(m, e2e_photo[i].h, e2e_photo[i].w, &lb);
    const int nd = e2e_post_image(&e2e_syn[0], &lb, E2E_POST_MODE, us);
    const long bad = e2e_det_cmp(i, e2e_det, nd, 1);
    printf("E2E POSTSELF %s: image %d (%s), the integer model's head tensors from the data header decoded on the "
           "A78 (post mode %d): %d detections, %ld differ from the x86 run; heads %.1f us, decode %.1f us\n",
           bad ? "FAIL" : "PASS", i, e2e_photo[i].name, E2E_POST_MODE, nd, bad, us[0], us[1]);
    return bad;
}
#endif

#if E2E_HAVE_HEADS
/* The end-to-end pass, after the network: per image the six head tensors against the integer model (hash), then
 * the post-processing (timed) and the detections against the x86 run. net_us: the network's time per image in this
 * pass. Returns head tensors + detections that differ. */
static long e2e_post_all(double net_us) {
    const ye2e_model_t *m = &ye2e_model;
    static e2e_hsrc_t hs[NET_B];
    long bad_h = 0, bad_d = 0, ndet = 0;
    double us_fetch = 0, us_dec = 0;
    for (int i = 0; i < NET_B; i++) {
        hs[i].photo = E2E_PHOTO(i);
        for (int k = 0; k < 6; k++) { /* level (a): the head tensor in DDR against run_int's (untimed) */
            hs[i].p[k] = E2E_HEAD(k, i), hs[i].plane[k] = E2E_HEAD_PLANE(k), hs[i].pitch[k] = E2E_HEAD_PITCH(k);
            const uint64_t h = ye2e_hash_p8(hs[i].p[k], e2e_head_planes(k), hs[i].plane[k], hs[i].pitch[k], m->gh[k / 2],
                                            m->gw[k / 2]);
            if (h != e2e_photo[E2E_PHOTO(i)].head_hash[k]) {
                bad_h++;
                printf("[e2e] image %d head %d: hash %016llx, the integer model has %016llx\n", i, k,
                       (unsigned long long)h, (unsigned long long)e2e_photo[E2E_PHOTO(i)].head_hash[k]);
            }
        }
        double us[2];
        const int nd = e2e_post_image(&hs[i], &e2e_lb[i], E2E_POST_MODE, us);
        us_fetch += us[0], us_dec += us[1];
        ndet += nd;
        bad_d += e2e_det_cmp(i, e2e_det, nd, 1);
    }
    us_fetch /= NET_B, us_dec /= NET_B;
    printf("E2E HEADS %s: 6 head tensors x %d images against the integer model (yolo_quant.run_int on x86), %ld differ\n",
           bad_h ? "FAIL" : "PASS", NET_B, bad_h);
    printf("E2E DET %s: %ld detections over %d images against the x86 post-processing of the integer model's heads "
           "(bit patterns), %ld differ\n", bad_d ? "FAIL" : "PASS", ndet, NET_B, bad_d);
    printf("E2E TIME per image (batch %d): pre %.1f us (resize + letterbox + quantize %.1f, store to DDR %.1f), "
           "network %.1f us, post %.1f us (fetch heads %.1f, decode %.1f), total %.1f us\n", NET_B,
           e2e_us_pre + e2e_us_store, e2e_us_pre, e2e_us_store, net_us, us_fetch + us_dec, us_fetch, us_dec,
           e2e_us_pre + e2e_us_store + net_us + us_fetch + us_dec);
#if E2E_BENCH
    bad_d += e2e_bench_post(hs, "the network's heads");
#endif
    return bad_h + bad_d;
}
#endif

#endif /* YOLO_E2E_NET_H */
