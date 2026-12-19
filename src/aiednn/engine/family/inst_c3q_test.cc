/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * One YOLO engine 3x3 stride-1 conv layer (inst_c3_kernel.cc) on the engine's P8 batch buffers, for any layer of its
 * kind. The layer's data come from inst_data.h / inst_params.h (inst_c3_gen_data.py <layer>); the geometry and test
 * knobs come from --define (instc3/defs.py <layer> prints them). Nothing layer-specific is written here.
 *   P  [n images][INST3_CB planes][P8 rows][P8 px][8]  the layer's input, images INST3_PLANE*CB + INST3_GAP apart
 *   Q  [n images][INST3_CO planes]                     the layer's output (CO == CB here)
 * Image i is inst_xs[i] (the layer's input with its interior rows rotated by ROT_STEP * i), Q of image i is inst_refs[i].
 * Every pass checks every byte of P and Q (interior against the expected output, borders / pitch / gap unchanged).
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

#include "inst_data.h"   /* inst_w, inst_xs, inst_refs */
#include "inst_params.h" /* INST_S, INST_S1, INST_ZP_IN, INST_ZP_OUT, inst_p */
#include "inst_c3q_kernel.cc"

/* row parts: the image runs as INST3_RH launches of INST3_NR rows each, in place (the buffer pointers of part k are
   k * NR rows down); INST3_PLANE stays the image's plane stride */
#ifndef INST3_RH
#define INST3_RH 1
#endif
/* the image's interior rows: the buffers and the checks */
#if INST3_RH > 1
#define INST3_TNR (INST3_NR * INST3_RH)
#else
#define INST3_TNR INST3_NR
#endif
#if INST3_CB != INST3_D_CB || INST3_CO != INST3_D_CO || INST3_TNR != INST3_D_NR || INST3_W != INST3_D_W || INST3_ACT != INST3_D_ACT
#error "the --define geometry differs from the layer data (regenerate with inst_c3_gen_data.py / defs.py)"
#endif
#if INST3_PITCH != 8 * (((INST3_W + 2 + 7) / 8) * 8) || INST3_PLANE != (INST3_TNR + 2) * INST3_PITCH
#error "the P8 pitch / plane defines differ from the window arithmetic"
#endif
#if INST3_IPX != 8 * INST3_W || INST3_IPX2 != 8 * (INST3_W + 2) || INST3_BASE != INST3_PITCH + 8
#error "the row / origin defines differ from the window arithmetic"
#endif
#if INST3_NROW * INST3_MESH != INST3_NR || INST3_OPC * INST3_MESH != INST3_CO
#error "rows and planes must split over the mesh"
#endif
#if (INST3_NROW % INST3_ROWB) != 0
#error "the output block rows must divide the core's rows (INST3_ROWB)"
#endif

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define INST3_IMG (INST3_CB * INST3_PLANE)
#define INST3_SP (INST3_IMG + INST3_GAP)
/* output and addend images have CO planes (CO != CB: a layer with more or fewer output planes) */
#define INST3_OIMG (INST3_CO * INST3_PLANE)
#define INST3_OSP (INST3_OIMG + INST3_GAP)

static int8_t *g_w;

static void inst3_run(int8_t *x, int8_t *z, int8_t *res) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({INST3_COL0, INST3_COL0 + INST3_MESH - 1, INST3_ROW0, INST3_ROW1}, INST3_MESH,
                                    INST3_MESH);
#if INST3_ADD && INST3_RBC /* the weights are kernel constants (no w argument) */
    layer_inst3<<<mesh>>>(x, res, z);
#elif INST3_ADD
    layer_inst3<<<mesh>>>(x, g_w, res, z);
#else
    (void)res;
    layer_inst3<<<mesh>>>(x, g_w, z);
#endif
}

/* interiors (rows 1..NR, px 1..W) of planes [0, planes) := v (poison) */
static void inst3_poison(int8_t *img, long planes, int v) {
    for (long q = 0; q < planes; q++)
        for (long r = 0; r < INST3_TNR; r++)
            memset(img + q * INST3_PLANE + (1 + r) * INST3_PITCH + 8, v, INST3_IPX);
}

/* differing bytes of n images (stride s) against the expected images; interior vs everything else */
static void inst3_cmp(const int8_t *got, const int8_t *want, long s, long n, long planes, long *bad_in, long *bad_out) {
    for (long b = 0; b < n * s; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % s, rr = o % INST3_PLANE / INST3_PITCH, px = o % INST3_PITCH / 8;
        const int interior = o < planes * INST3_PLANE && rr >= 1 && rr <= INST3_TNR && px >= 1 && px <= INST3_W;
        ++*(interior ? bad_in : bad_out);
    }
}

/* c3q diagnostic: the first mismatches of image 0 (plane, row, px, ch) and the bad bytes per output row */
static void inst3_first_bad(const int8_t *got, const int8_t *want, long planes) {
    long per_row[INST3_TNR];
    int shown = 0;
    memset(per_row, 0, sizeof per_row);
    for (long o = 0; o < planes * INST3_PLANE; o++) {
        if (got[o] == want[o])
            continue;
        const long q = o / INST3_PLANE, rr = o % INST3_PLANE / INST3_PITCH, px = o % INST3_PITCH / 8, ch = o % 8;
        if (rr < 1 || rr > INST3_TNR || px < 1 || px > INST3_W)
            continue;
        per_row[rr - 1]++;
        if (shown < 8) {
            printf("[inst3] bad: plane %ld row %ld px %ld ch %ld got %d want %d\n", q, rr - 1, px - 1, ch, got[o], want[o]);
            shown++;
        }
    }
    printf("[inst3] bad bytes per output row (image 0):");
    for (int r = 0; r < INST3_TNR; r++)
        printf(" %ld", per_row[r]);
    printf("\n");
}

int main() {
#if INST3_ADD && INST3_RBC
#if !defined(INST3_D_RBC)
#error "INST3_RBC needs the data of inst_c3q_gen_data.py with INST3_RBC set (inst_wc in inst_params.h)"
#endif
    g_w = NULL;
#else
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)INST3_MESH * INST3_WCOL);
    aiehlc_plan_arrange(1, inst_w, g_w);
#endif
    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)INST3_N * INST3_SP);
    int8_t *Q = (int8_t *)__Runtime_alloc_uncached((size_t)INST3_N * INST3_OSP);
    int8_t *eP = (int8_t *)malloc((size_t)INST3_N * INST3_SP), *eQ = (int8_t *)malloc((size_t)INST3_N * INST3_OSP);
#if INST3_ADD /* the addend images: a third input, same geometry as P (read in place) */
    int8_t *RS = (int8_t *)__Runtime_alloc_uncached((size_t)INST3_N * INST3_OSP);
    int8_t *eRS = (int8_t *)malloc((size_t)INST3_N * INST3_OSP);
    if (!RS || !eRS) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    memset(eRS, 0x5A, (size_t)INST3_N * INST3_OSP);
    for (int i = 0; i < INST3_N; i++)
        memcpy(eRS + (long)i * INST3_OSP, inst_as + (long)i * INST3_OIMG, INST3_OIMG);
    memcpy(RS, eRS, (size_t)INST3_N * INST3_OSP);
#else
    int8_t *RS = NULL;
    int8_t *eRS = NULL;
#endif
    if (!P || !Q || !eP || !eQ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    memset(eP, 0x5A, (size_t)INST3_N * INST3_SP), memset(eQ, 0x5A, (size_t)INST3_N * INST3_OSP);
    for (int i = 0; i < INST3_N; i++) {
        memcpy(eP + (long)i * INST3_SP, inst_xs + (long)i * INST3_IMG, INST3_IMG);
        memcpy(eQ + (long)i * INST3_OSP, inst_refs + (long)i * INST3_OIMG, INST3_OIMG);
    }
    memcpy(P, eP, (size_t)INST3_N * INST3_SP), memcpy(Q, eQ, (size_t)INST3_N * INST3_OSP);
    for (int i = 0; i < INST3_N; i++)
        inst3_poison(Q + (long)i * INST3_OSP, INST3_CO, 0x55);

#if INST3_RH > 1 /* the plain launches of image 0, one per row part */
    for (int part = 0; part < INST3_RH; part++) {
        const long off = (long)part * INST3_NR * INST3_PITCH;
        inst3_run(P + off, Q + off, RS ? RS + off : NULL);
    }
#else
    inst3_run(P, Q, RS); // the first launch is a plain one (image 0): it loads the kernel and the plan
#endif
    long b1 = 0, b0 = 0;
    inst3_cmp(Q, eQ, INST3_OSP, 1, INST3_CO, &b1, &b0);
    printf("[inst3] layer %d, plain launch, image 0: %ld bad interior bytes, %ld bad other bytes\n", INST_LAYER, b1, b0);
    inst3_first_bad(Q, eQ, INST3_CO);
    long fail = b1 + b0;

    __Runtime_plan_image_buffer(P, (size_t)INST3_SP);
    __Runtime_plan_image_buffer(Q, (size_t)INST3_OSP);
#if INST3_ADD
    __Runtime_plan_image_buffer(RS, (size_t)INST3_OSP);
#endif
    double us = 0;
    for (int pass = 0; pass < INST3_PASSES; pass++) {
        for (int i = 0; i < INST3_N; i++)
            inst3_poison(Q + (long)i * INST3_OSP, INST3_CO, 0x55);
        XTime t0, t1;
        XTime_GetTime(&t0);
#if INST3_RH > 1 /* one group launch per row part; the registered ranges cover the shifted pointers */
        for (int part = 0; part < INST3_RH; part++) {
            const long off = (long)part * INST3_NR * INST3_PITCH;
            __Runtime_plan_image_group(INST3_N);
            inst3_run(P + off, Q + off, RS ? RS + off : NULL);
        }
#else
        __Runtime_plan_image_group(INST3_N);
        inst3_run(P, Q, RS); // N images of the layer
#endif
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / INST3_N;
        long qi = 0, qo = 0, pi = 0, po = 0;
        inst3_cmp(P, eP, INST3_SP, INST3_N, INST3_CB, &pi, &po);
        inst3_cmp(Q, eQ, INST3_OSP, INST3_N, INST3_CO, &qi, &qo);
        printf("[inst3] layer %d N=%d pass %d: %.1f us/image; bad bytes: Q interior %ld, Q other %ld, P %ld\n",
               INST_LAYER, INST3_N, pass, a, qi, qo, pi + po);
        long ri = 0, ro = 0;
#if INST3_ADD
        inst3_cmp(RS, eRS, INST3_OSP, INST3_N, INST3_CO, &ri, &ro);
#endif
        fail += pi + po + qi + qo + ri + ro;
#ifdef INST3_STAMP /* the kernel's cycle totals of invocation INST3_STAMP (pass 0, image INST3_STAMP - 1), in the first 32 output bytes of every core of the next image */
        if (pass == 0 && INST3_STAMP < INST3_N)
            for (int pm = 0; pm < INST3_MESH; pm++)
                for (int pn = 0; pn < INST3_MESH; pn++) {
                    unsigned v[8];
                    memcpy(v, Q + (long)INST3_STAMP * INST3_OSP + (long)INST3_OPC * pm * INST3_PLANE +
                                  (long)(1 + INST3_NROW * pn) * INST3_PITCH + 8, 32);
                    printf("[stamp] core pm %d pn %d: TOT %u GAP %u RW %u XW %u WW %u MAC %u EP %u ZW %u\n", pm, pn, v[0],
                           v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
                }
#endif
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY inst_c3 layer=%d N=%d: %.1f us per image (mean of passes 1-%d)\n", INST_LAYER, INST3_N,
           us / (INST3_PASSES - 1), INST3_PASSES - 1);
    printf("GOLDEN %s: inst_c3 layer %d N=%d, %d passes, every byte of P / Q checked\n", fail ? "FAIL" : "PASS",
           INST_LAYER, INST3_N, INST3_PASSES);
    return fail ? 1 : 0;
}
