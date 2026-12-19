/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * One output-channel part of a 1x1 conv (stride 1 or 2) or a 3x3 stride-1 conv (R50C_K 3) of int8 ResNet-50 (family
 * r50_c1: r50_c1_kernel.cc) on P8 batch
 * buffers, in place. The counterpart of r18_c3x_test.cc:
 *   P  [n images][R50C_CB planes of R50C_PLANE bytes]    the layer's input: the tensor's P8 image
 *   Q  [n images][R50C_CO planes of R50C_ZPLANE bytes]   the part's output planes
 *   RS [n images][R50C_CO planes of R50C_APLANE bytes]   the part's addend planes (R50C_ADD)
 *   images are R50C_GAP bytes apart.
 * The layer runs as R50C_NR x R50C_IPX / 8 cells on a tensor of R50C_VR x R50C_VW; the cells of the run outside the
 * tensor are border cells of the image and get the border value. The test poisons EVERY cell the run writes before
 * each launch and checks every byte of P, Q and the addend against the expected images. Data: r50_c1_gen_data.py.
 ******************************************************************************/
#include "unistd.h"
#include "xil_cache.h"
#include "xiltimer.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel

#include "inst_data.h"   /* inst_w, inst_xs, inst_refs, inst_as */
#include "inst_params.h" /* INST_ZP_OUT, R50C_D_*, inst_p */
#include "r50_c1_kernel.cc"

#if R50C_CB != R50C_D_CB || R50C_CO != R50C_D_CO || R50C_NR != R50C_D_NR || R50C_IPX != R50C_D_IPX
#error "the --define geometry differs from the layer data (regenerate with r50_c1_gen_data.py)"
#endif
#if R50C_VR != R50C_D_VR || R50C_VW != R50C_D_VW || R50C_VR > R50C_NR || 8 * R50C_VW > R50C_IPX
#error "the valid region differs from the layer data"
#endif
#if (R50C_S == 1 && R50C_PLANE < (R50C_NR + 2) * R50C_PITCH) || R50C_ZPLANE < (R50C_NR + 2) * R50C_PITCH || \
    R50C_BASE != R50C_PITCH + 8 || R50C_XBASE != (R50C_K == 3 ? 0 : R50C_XPITCH + 8)
#error "the planes must hold the run's rows and the two border rows; the origin is row 1, px 1"
#endif
#if R50C_S == 2 && (2 * R50C_NR + 1) * R50C_XPITCH > R50C_PLANE + R50C_GAP
#error "stride 2: the rows read past the last input plane must lie in the gap between two images"
#endif
#ifndef R50C_APLANE
#define R50C_APLANE R50C_ZPLANE
#endif

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define R50C_IMG (R50C_CB * R50C_PLANE)
#define R50C_SP (R50C_IMG + R50C_GAP)
#define R50C_OIMG (R50C_CO * R50C_ZPLANE)
#define R50C_OSP (R50C_OIMG + R50C_GAP)
#define R50C_AIMG (R50C_CO * R50C_APLANE)
#define R50C_ASP (R50C_AIMG + R50C_GAP)

static int8_t *g_w;

static void r50c_run(int8_t *x, int8_t *z, int8_t *res) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({R50C_COL0, R50C_COL0 + R50C_MESH - 1, 0, 6}, R50C_MESH, R50C_MESH);
#if R50C_ADD && R50C_WSTAT /* the weights are a table of the kernel: no weight port */
    layer_r50c1<<<mesh>>>(x, res, z);
#elif R50C_ADD
    layer_r50c1<<<mesh>>>(x, g_w, res, z);
#elif R50C_WSTAT
    (void)res;
    layer_r50c1<<<mesh>>>(x, z);
#else
    (void)res;
    layer_r50c1<<<mesh>>>(x, g_w, z);
#endif
}

/* every cell the run writes (rows 0 .. NR - 1, IPX bytes from px 1: the tensor's px and the masked border cells) := v */
static void r50c_poison(int8_t *img, int v) {
    for (long q = 0; q < R50C_CO; q++)
        for (long r = 0; r < R50C_NR; r++)
            memset(img + q * R50C_ZPLANE + (1 + r) * R50C_PITCH + 8, v, R50C_IPX);
}

/* differing bytes of n images (stride s, planes of `plane` bytes) against the expected images */
static long r50c_cmp(const int8_t *got, const int8_t *want, long s, long n) {
    long bad = 0;
    for (long b = 0; b < n * s; b++)
        bad += got[b] != want[b];
    return bad;
}

static int8_t *r50c_images(const int8_t *src, long img, long sp, int8_t **expect) {
    int8_t *m = (int8_t *)__Runtime_alloc_uncached((size_t)R50C_N * sp);
    int8_t *e = (int8_t *)malloc((size_t)R50C_N * sp);
    if (!m || !e)
        return NULL;
    memset(e, 0x5A, (size_t)R50C_N * sp);
    for (int i = 0; i < R50C_N; i++)
        memcpy(e + (long)i * sp, src + (long)i * img, img);
    memcpy(m, e, (size_t)R50C_N * sp);
    *expect = e;
    return m;
}

int main() {
#if !R50C_WSTAT
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)R50C_MESH * R50C_WCOL);
    aiehlc_plan_arrange(1, inst_w, g_w);
#endif
    int8_t *eP = NULL, *eQ = NULL, *eRS = NULL, *RS = NULL;
    int8_t *P = r50c_images(inst_xs, R50C_IMG, R50C_SP, &eP);
    int8_t *Q = r50c_images(inst_refs, R50C_OIMG, R50C_OSP, &eQ);
#if R50C_ADD /* the addend images: a third input, the part's planes (read in place) */
    RS = r50c_images(inst_as, R50C_AIMG, R50C_ASP, &eRS);
    if (!RS) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
#endif
    if (!P || !Q) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    for (int i = 0; i < R50C_N; i++)
        r50c_poison(Q + (long)i * R50C_OSP, 0x55);

    r50c_run(P, Q, RS); // the first launch is a plain one (image 0): it loads the kernel and the plan
    long fail = r50c_cmp(Q, eQ, R50C_OSP, 1);
    printf("[r50c1] layer %d part %d of %d, plain launch, image 0: %ld bad bytes\n", INST_LAYER, R50C_D_PART,
           R50C_D_PARTS, fail);

    __Runtime_plan_image_buffer(P, (size_t)R50C_SP);
    __Runtime_plan_image_buffer(Q, (size_t)R50C_OSP);
#if R50C_ADD
    __Runtime_plan_image_buffer(RS, (size_t)R50C_ASP);
#endif
    double us = 0;
    for (int pass = 0; pass < R50C_PASSES; pass++) {
        for (int i = 0; i < R50C_N; i++)
            r50c_poison(Q + (long)i * R50C_OSP, 0x55);
        XTime t0, t1;
        XTime_GetTime(&t0);
        __Runtime_plan_image_group(R50C_N);
        r50c_run(P, Q, RS); // N images of the part
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / R50C_N;
        const long bq = r50c_cmp(Q, eQ, R50C_OSP, R50C_N), bp = r50c_cmp(P, eP, R50C_SP, R50C_N);
        long br = 0;
#if R50C_ADD
        br = r50c_cmp(RS, eRS, R50C_ASP, R50C_N);
#endif
        printf("[r50c1] layer %d part %d N=%d pass %d: %.1f us/image; bad bytes: Q %ld, P %ld, addend %ld\n", INST_LAYER,
               R50C_D_PART, R50C_N, pass, a, bq, bp, br);
#ifdef R50C_STAMPO /* the kernel's cycle totals of the calls R50C_STAMPO, + 1: first 80 output bytes of every core, call + 2 */
        if (pass == (R50C_STAMPO + 1) / R50C_N)
            for (int pm = 0; pm < R50C_MESH; pm++)
                for (int pn = 0; pn < R50C_MESH; pn++) {
                    unsigned v[20];
                    memcpy(v, Q + (long)((R50C_STAMPO + 1) % R50C_N) * R50C_OSP + R50C_BASE + (long)(R50C_NR / R50C_MESH) * pn * R50C_PITCH +
                                  (long)(R50C_CO / R50C_MESH) * pm * R50C_ZPLANE, 80);
                    for (int c = 0; c < 20; c += 10)
                        printf("[stamp] call %d core pm %d pn %d: TOT %u GAP %u XLD %u WLD %u RES %u MAC %u REQ %u POST %u ZST %u ZCM %u\n",
                               R50C_STAMPO + c / 10, pm, pn, v[c], v[c + 1], v[c + 2], v[c + 3], v[c + 4], v[c + 5], v[c + 6], v[c + 7],
                               v[c + 8], v[c + 9]);
                }
#endif
        fail += bq + bp + br;
        if (pass >= 1)
            us += a;
    }
#ifdef R50C_PROBE /* probe: groups of N, N / 2, R50C_PROBE and 1 images, twice each: us per group = overhead + n x per image (no check) */
    {
        static const int ns[] = {R50C_N, R50C_N / 2, R50C_PROBE, 1};
        for (unsigned k = 0; k < sizeof ns / sizeof ns[0]; k++)
            for (int rep = 0; rep < 2 && ns[k] >= 1 && ns[k] <= R50C_N; rep++) {
                XTime t0, t1;
                XTime_GetTime(&t0);
                __Runtime_plan_image_group(ns[k]);
                r50c_run(P, Q, RS);
                XTime_GetTime(&t1);
                printf("[probe] group of %d: %.1f us (%.1f us per image)\n", ns[k], 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND,
                       1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / ns[k]);
            }
    }
#endif
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY r50_c1 layer=%d part=%d N=%d: %.1f us per image (mean of passes 1-%d)\n", INST_LAYER,
           R50C_D_PART, R50C_N, us / (R50C_PASSES - 1), R50C_PASSES - 1);
    printf("GOLDEN %s: r50_c1 layer %d part %d of %d N=%d, %d passes, every byte of P / Q checked\n",
           fail ? "FAIL" : "PASS", INST_LAYER, R50C_D_PART, R50C_D_PARTS, R50C_N, R50C_PASSES);
    return fail ? 1 : 0;
}
