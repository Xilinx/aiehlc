/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * inst_s2: one YOLO engine 3x3 stride-2 layer in place on the engine's P8 batch buffers (inst_s2_kernel.cc), data from
 * inst_data.h / inst_params.h (inst_s2_gen_data.py <layer>). Layer 1 is the first instance (s2ip_test.cc).
 * Input buffer: N images at stride SI, each [8 planes][322][328][8] (zero-point -127 border, interior px 1..320).
 * Output buffer: N images at stride SO, each [16 planes][162][168][8] (zero-point -127, interior px 1..160).
 * Image i uses data variant i % 2: variant 0 = the layer input (inst_in_rows), variant 1 = that input rolled by
 * (3, 12) and offset by -1 (as s2w_s3_test.cc); their goldens are inst_ref_rows image 0 and 1.
 * Every pass: the output interiors are poisoned (0x55), then the N images run as ONE host launch group.
 * Checked every pass: every byte of both buffers of every image; the first 10 output mismatches are printed as
 * (image, channel block, row, px, got, want).
 *   build: AIEHLC_BIN=... build.sh <name> src/aiednn/engine/family/inst_s2_test.cc
 ******************************************************************************/
#include "unistd.h"
#include "xil_cache.h"
#include "xiltimer.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef INST_S2_KLOG
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN | AIE_KERNEL_CONFIG_TRACE)
#else
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#endif
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel
#ifndef INST_S2_COL0
#define INST_S2_COL0 7
#endif
#ifndef INST_S2_N
#define INST_S2_N 20
#endif
#define INST_S2_PASSES 4

#include "inst_params.h" /* INST_* geometry, inst_B, inst_M, inst_lut (generated) */
#include "inst_data.h"   /* inst_in_rows, inst_ref_rows (hex), inst_w */
#include "inst_s2_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define IN_PLANE 844928L              /* 322 padded rows x 328 px x 8 ch */
#define IN_IMG (8 * IN_PLANE)         /* 6759424 */
#define OUT_PLANE 217728L             /* 162 rows x 168 px x 8 ch */
#define OUT_IMG (16 * OUT_PLANE)      /* 3483648 */
#define INST_S2_GUARD 16384L
#define INST_S2_SI ((IN_IMG + 2 * INST_S2_GUARD + 63) & ~63L)   /* 6792192 */
#define INST_S2_SO ((OUT_IMG + 2 * INST_S2_GUARD + 63) & ~63L)  /* 3516416 */
#define INST_S2_ZP (-127)
#define INST_S2_IN_BYTES (64 * 320 * 320)
#define INST_S2_REF_BYTES (128 * 160 * 160)
#define INST_S2_ALLIN ((long)INST_S2_N * INST_S2_SI)
#define INST_S2_ALLOUT ((long)INST_S2_N * INST_S2_SO)

static int8_t *g_w;
static int8_t *g_in0;   /* the layer input, CHW interior */
static int8_t *g_ref;   /* goldens: image 0 then image 1, CHW */

static void inst_s2_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({INST_S2_COL0, INST_S2_COL0 + 3, 0, 6}, 4, 4);
    inst_s2_layer<<<mesh>>>(x, g_w, z);
}

static void inst_s2_decode(const char *const *rows, int nrows, int8_t *dst) {
    for (int r = 0; r < nrows; r++) {
        const char *s = rows[r];
        for (int i = 0; i < 2048; i++) {
            int v = 0;
            for (int h = 0; h < 2; h++) {
                const char c = s[2 * i + h];
                const int d = (c >= '0' && c <= '9') ? c - '0' : (c - 'a' + 10);
                v = v * 16 + d;
            }
            dst[(long)r * 2048 + i] = (int8_t)(uint8_t)v;
        }
    }
}

/* input value of variant v at channel c, row h, column w (CHW interior) */
static inline int in_at(int v, int c, int h, int w) {
    if (v == 0)
        return g_in0[((long)c * 320 + h) * 320 + w];
    const int hs = (h - 3 + 320) % 320, ws = (w - 12 + 320) % 320;
    int x = g_in0[((long)c * 320 + hs) * 320 + ws] - 1;
    return x < -128 ? -128 : (x > 127 ? 127 : x);
}

/* the expected P8 input image of variant v: interiors from the data, the rest the zero point, then 0x5A */
static void inst_s2_make_in(int8_t *dst, int v) {
    memset(dst, INST_S2_ZP, (size_t)INST_S2_SI);
    for (int cb = 0; cb < 8; cb++)
        for (int r = 0; r < 320; r++)
            for (int x = 0; x < 320; x++)
                for (int ch = 0; ch < 8; ch++)
                    dst[cb * IN_PLANE + (r + 1) * 2624 + (x + 1) * 8 + ch] = (int8_t)in_at(v, 8 * cb + ch, r, x);
    memset(dst + IN_IMG, 0x5A, (size_t)(INST_S2_SI - IN_IMG));
}

/* the expected P8 output image of variant v: golden interiors, the zero point elsewhere, then 0x5A */
static void inst_s2_make_out(int8_t *dst, int v) {
    memset(dst, INST_S2_ZP, (size_t)INST_S2_SO);
    const int8_t *g = g_ref + (long)v * INST_S2_REF_BYTES;
    for (int cb = 0; cb < 16; cb++)
        for (int y = 0; y < 160; y++)
            for (int x = 0; x < 160; x++)
                for (int ch = 0; ch < 8; ch++)
                    dst[cb * OUT_PLANE + (y + 1) * 1344 + (x + 1) * 8 + ch] = g[((long)(8 * cb + ch) * 160 + y) * 160 + x];
    memset(dst + OUT_IMG, 0x5A, (size_t)(INST_S2_SO - OUT_IMG));
}

/* interiors (rows 1..160, px 1..160) of all 16 planes of an output image := v */
static void inst_s2_poison(int8_t *img, int v) {
    for (long q = 0; q < 16; q++)
        for (long r = 0; r < 160; r++)
            memset(img + q * OUT_PLANE + (1 + r) * 1344 + 8, v, 1280);
}

/* compares n images at strides; prints the first 10 mismatches of the output (image, channel block, row, px, got, want)
   and counts bad bytes: interior of the output, other output bytes, input */
static void inst_s2_cmp(const int8_t *got, const int8_t *want, long n, long stride, long img, long *bad_in, long *bad_out,
                     int *printed) {
    for (long i = 0; i < n; i++)
        for (long o = 0; o < stride; o++) {
            const long b = i * stride + o;
            if (got[b] == want[b])
                continue;
            if (o < img) {
                const long cb = o / OUT_PLANE, rr = o % OUT_PLANE / 1344, px = o % 1344 / 8;
                const int interior = img == OUT_IMG && rr >= 1 && rr <= 160 && px >= 1 && px <= 160;
                if (interior) {
                    if (img == OUT_IMG && *printed < 10) {
                        printf("[inst_s2]   mismatch image %ld, channel block %ld, row %ld, px %ld: got %d want %d\n", i, cb,
                               rr - 1, px - 1, got[b], want[b]);
                        (*printed)++;
                    }
                    ++*bad_in;
                    continue;
                }
            }
            ++*bad_out;
        }
}

int main() {
    /* the weights are packed [tap][cb][64] per plane by s2w (tap = 3 dy + dx): the kernel reads [dy][cb][dx][64] */
    {
        int8_t *wp = (int8_t *)__Runtime_alloc_uncached((size_t)sizeof(inst_w));
        for (int ob = 0; ob < 16; ob++)
            for (int dy = 0; dy < 3; dy++)
                for (int cb = 0; cb < 8; cb++)
                    for (int dx = 0; dx < 3; dx++)
                        memcpy(wp + (long)ob * 4608 + ((dy * 8 + cb) * 3 + dx) * 64,
                               inst_w + (long)ob * 4608 + ((dy * 3 + dx) * 8 + cb) * 64, 64);
        g_w = (int8_t *)__Runtime_alloc_uncached((size_t)sizeof(inst_w) * 4);
        aiehlc_plan_arrange(1, wp, g_w);
    }
    g_in0 = (int8_t *)malloc(INST_S2_IN_BYTES);
    inst_s2_decode(inst_in_rows, INST_S2_IN_BYTES / 2048, g_in0);
    g_ref = (int8_t *)malloc(2L * INST_S2_REF_BYTES);
    inst_s2_decode(inst_ref_rows, 2 * INST_S2_REF_BYTES / 2048, g_ref);

    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)INST_S2_ALLIN); /* input P8 batch buffer */
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)INST_S2_ALLOUT); /* output P8 batch buffer */
    int8_t *eP = (int8_t *)malloc((size_t)INST_S2_ALLIN);
    int8_t *eZ = (int8_t *)malloc((size_t)INST_S2_ALLOUT);
    if (!P || !Z || !eP || !eZ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    int8_t *vin[2], *vout[2];
    for (int v = 0; v < 2; v++) {
        vin[v] = (int8_t *)malloc(INST_S2_SI);
        vout[v] = (int8_t *)malloc(INST_S2_SO);
        inst_s2_make_in(vin[v], v);
        inst_s2_make_out(vout[v], v);
    }
    for (int i = 0; i < INST_S2_N; i++) {
        memcpy(eP + (long)i * INST_S2_SI, vin[i % 2], INST_S2_SI);
        memcpy(eZ + (long)i * INST_S2_SO, vout[i % 2], INST_S2_SO);
    }
    memcpy(P, eP, (size_t)INST_S2_ALLIN);
    memcpy(Z, eZ, (size_t)INST_S2_ALLOUT);
    for (int i = 0; i < INST_S2_N; i++)
        inst_s2_poison(Z + (long)i * INST_S2_SO, 0x55);

    /* the first launch is a plain one (image 0): it loads the kernel and the plan */
    inst_s2_run(P, Z);
    long bi = 0, bo = 0, pi = 0, po = 0;
    int printed = 0;
    inst_s2_cmp(Z, eZ, 1, INST_S2_SO, OUT_IMG, &bi, &bo, &printed);
    inst_s2_cmp(P, eP, 1, INST_S2_SI, IN_IMG, &pi, &po, &printed);
    printf("[inst_s2] plain launch, image 0: output %ld bad interior bytes, %ld bad other bytes; input %ld / %ld\n", bi, bo,
           pi, po);
    long fail = bi + bo + pi + po;

    __Runtime_plan_image_buffer(P, (size_t)INST_S2_SI);
    __Runtime_plan_image_buffer(Z, (size_t)INST_S2_SO);
    double us = 0;
    for (int pass = 0; pass < INST_S2_PASSES; pass++) {
        for (int i = 0; i < INST_S2_N; i++)
            inst_s2_poison(Z + (long)i * INST_S2_SO, 0x55);
        XTime t0, t1;
        XTime_GetTime(&t0);
        __Runtime_plan_image_group(INST_S2_N);
        inst_s2_run(P, Z); /* layer 1: P -> Z, N images in one launch group */
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / INST_S2_N;
        long oi = 0, oo = 0, ii = 0, io = 0;
        printed = 0;
        inst_s2_cmp(Z, eZ, INST_S2_N, INST_S2_SO, OUT_IMG, &oi, &oo, &printed);
        inst_s2_cmp(P, eP, INST_S2_N, INST_S2_SI, IN_IMG, &ii, &io, &printed);
        printf("[inst_s2] N=%d pass %d: %.1f us/image; bad bytes: output interior %ld, output other %ld, input %ld / %ld\n",
               INST_S2_N, pass, a, oi, oo, ii, io);
        fail += oi + oo + ii + io;
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY inst_s2 layer %d N=%d: %.1f us per image (mean of passes 1-%d)\n", INST_LAYER, INST_S2_N,
           us / (INST_S2_PASSES - 1), INST_S2_PASSES - 1);
    printf("GOLDEN %s: inst_s2 layer %d N=%d, %d passes, every byte of the input and output P8 buffers checked\n",
           fail ? "FAIL" : "PASS", INST_LAYER, INST_S2_N, INST_S2_PASSES);
    return fail ? 1 : 0;
}
