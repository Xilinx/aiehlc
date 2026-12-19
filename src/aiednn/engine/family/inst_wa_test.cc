/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * One YOLO engine WIDE 1x1 conv layer (inst_wa_kernel.cc; INSTW_ADD=1 adds the fused residual add: the addend RS
 * is a third input in the z geometry, read in place, checked unchanged every pass) on the engine's P8 batch buffers, for any layer of its kind.
 * The layer data come from inst_w_data.h / inst_w_params.h (inst_w_gen_data.py <layer>); the geometry and the test
 * knobs come from --define (inst2/defs.py <layer> prints them). Nothing layer-specific is written here.
 *   P  [n images][INSTW_CB planes][P8 rows][P8 px][8]   the layer's input, images INSTW_PLANE*CB + INSTW_GAP apart
 *   Q  [n images][INSTW_CB planes]                      planes 0 .. INSTW_CO-1 = the layer's output, the rest a
 *                                                      concat partner the host writes (here: the input's planes)
 * Each launch of the batch runs the n images in ONE host launch (__Runtime_plan_image_group). Image i is the layer's
 * input with its interior rows rotated by INSTW_ROT_STEP * i (a 1x1 conv maps row to row). Every pass checks every
 * byte of P and Q (interiors against the expected output, borders / pitch / concat partner / gap unchanged).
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

#include "inst_w_data.h"   /* inst_w, inst_x, inst_ref */
#include "inst_w_params.h" /* INSTW_S, INSTW_S1, INSTW_ZP_IN, INSTW_ZP_OUT, inst_p */
#include "inst_wa_kernel.cc"
#if INSTW_QFORM != INSTW_D_QFORM
#error "INSTW_QFORM differs from the weight order of the data (regenerate with INSTW_QFORM=... inst_w_gen_data.py)"
#endif

#if INSTW_CB != INSTW_D_CB || INSTW_CO != INSTW_D_CO || INSTW_NR != INSTW_D_NR || INSTW_W != INSTW_D_W || INSTW_ACT != INSTW_D_ACT
#error "the --define geometry differs from the layer data (regenerate with inst_w_gen_data.py / defs.py)"
#endif
#if INSTW_IPX != INSTW_W * 8 || INSTW_PITCH != ((INSTW_W + 2 + 7) / 8) * 8 * 8 || INSTW_PLANE != (INSTW_NR + 2) * INSTW_PITCH || INSTW_BASE != INSTW_PITCH + 8
#error "the buffer-position defines differ from the arithmetic of inst_w_kernel.cc"
#endif

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

#define INSTW_PLN INSTW_PLANE
/* planes of one Q image: the output needs CO planes (CO > CB: no concat partner, the image is CO planes) */
#define INSTW_QP (INSTW_CO > INSTW_CB ? INSTW_CO : INSTW_CB)
#define INSTW_PIT INSTW_PITCH
#define INSTW_IN_B (INSTW_CB * INSTW_PLN)
#define INSTW_ROW(i, r) (((r) + INSTW_ROT_STEP * (i)) % INSTW_NR)

static int8_t *g_w;

static void inst_run(int8_t *x, int8_t *z, int8_t *rs) {
    (void)rs;
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({INSTW_COL0, INSTW_COL0 + INSTW_MESH - 1, INSTW_ROW0, INSTW_ROW1}, INSTW_MESH, INSTW_MESH);
#if INSTW_ADD
    layer_instw<<<mesh>>>(x, g_w, rs, z);
#else
    layer_instw<<<mesh>>>(x, g_w, z);
#endif
}

/* one P8 image: `planes` planes of value zp, then planes [p0, p1) of src ([planes][rows][pitch] in P8 form),
   interior rows rotated by rot. planes = 0 leaves the planes as they are. */
static void inst_fill(int8_t *img, long planes, int zp, const int8_t *src, long p0, long p1, int rot) {
    memset(img, zp, planes * INSTW_PLN);
    for (long q = p0; q < p1; q++)
        for (long r = 0; r < INSTW_NR; r++)
            memcpy(img + q * INSTW_PLN + (1 + r) * INSTW_PIT + 8, src + q * INSTW_PLN + (1 + INSTW_ROW(rot, r)) * INSTW_PIT + 8,
                   INSTW_IPX);
}

/* interiors of planes [p0, p1) := value v (poison) */
static void inst_poison(int8_t *img, long p0, long p1, int v) {
    for (long q = p0; q < p1; q++)
        for (long r = 0; r < INSTW_NR; r++)
            memset(img + q * INSTW_PLN + (1 + r) * INSTW_PIT + 8, v, INSTW_IPX);
}

/* differing bytes of n images (stride s) against the expected images; interior vs everything else */
static void inst_cmp(const int8_t *got, const int8_t *want, long s, long n, long planes, long *bad_in, long *bad_out) {
    for (long b = 0; b < n * s; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % s, rr = o % INSTW_PLN / INSTW_PIT, px = o % INSTW_PIT / 8;
        const int interior = o < planes * INSTW_PLN && rr >= 1 && rr <= INSTW_NR && px >= 1 && px <= INSTW_W;
        ++*(interior ? bad_in : bad_out);
    }
}

int main() {
    const long SP = (long)INSTW_QP * INSTW_PLN + INSTW_GAP;
    g_w = (int8_t *)__Runtime_alloc_uncached((size_t)INSTW_MESH * INSTW_WTOT);
    aiehlc_plan_arrange(1, inst_w, g_w);
    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)INSTW_N * SP);
    int8_t *Q = (int8_t *)__Runtime_alloc_uncached((size_t)INSTW_N * SP);
    int8_t *eP = (int8_t *)malloc((size_t)INSTW_N * SP), *eQ = (int8_t *)malloc((size_t)INSTW_N * SP);
    int8_t *RS = NULL, *eRS = NULL;
#if INSTW_ADD
    RS = (int8_t *)__Runtime_alloc_uncached((size_t)INSTW_N * SP);
    eRS = (int8_t *)malloc((size_t)INSTW_N * SP);
#endif
    if (!P || !Q || !eP || !eQ || (INSTW_ADD && (!RS || !eRS))) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    memset(eP, 0x5A, (size_t)INSTW_N * SP), memset(eQ, 0x5A, (size_t)INSTW_N * SP);
    for (int i = 0; i < INSTW_N; i++) {
        int8_t *p = eP + i * SP, *q = eQ + i * SP;
        inst_fill(p, INSTW_CB, INSTW_ZP_IN, inst_x, 0, INSTW_CB, i);
        inst_fill(q, INSTW_QP, INSTW_ZP_OUT, inst_x, INSTW_CO, INSTW_CB, i); /* concat partner: planes CO..CB-1 */
        inst_fill(q, 0, 0, inst_ref, 0, INSTW_CO, i);                    /* expected output: planes 0..CO-1 */
#if INSTW_ADD /* the addend image: planes 0..CO-1 = the layer's addend, the rest zero (same geometry as Q) */
        inst_fill(eRS + i * SP, INSTW_QP, 0, inst_add, 0, INSTW_CO, i);
#endif
    }
    memcpy(P, eP, (size_t)INSTW_N * SP), memcpy(Q, eQ, (size_t)INSTW_N * SP);
#if INSTW_ADD
    memcpy(RS, eRS, (size_t)INSTW_N * SP);
#endif
    for (int i = 0; i < INSTW_N; i++)
        inst_poison(Q + i * SP, 0, INSTW_CO, 0x55);

    inst_run(P, Q, RS); // the first launch is a plain one (image 0): it loads the kernel and the plan
    long b1 = 0, b0 = 0;
    inst_cmp(Q, eQ, SP, 1, INSTW_CO, &b1, &b0);
    printf("[inst] layer %d, plain launch, image 0: %ld bad interior bytes, %ld bad other bytes\n", INSTW_LAYER, b1, b0);
    long fail = b1 + b0;
#if INSTW_ADD
    long r1 = 0, r0 = 0;
    inst_cmp(RS, eRS, SP, INSTW_N, INSTW_QP, &r1, &r0);
    printf("[inst] layer %d, plain launch: addend bytes changed %ld\n", INSTW_LAYER, r1 + r0);
    fail += r1 + r0;
#endif

    __Runtime_plan_image_buffer(P, (size_t)SP);
    __Runtime_plan_image_buffer(Q, (size_t)SP);
#if INSTW_ADD
    __Runtime_plan_image_buffer(RS, (size_t)SP);
#endif
    double us = 0, usum = 0;
    for (int pass = 0; pass < INSTW_PASSES; pass++) {
        for (int i = 0; i < INSTW_N; i++)
            inst_poison(Q + i * SP, 0, INSTW_CO, 0x55);
        XTime t0, t1;
        XTime_GetTime(&t0);
        __Runtime_plan_image_group(INSTW_N);
        inst_run(P, Q, RS); // n images of the layer
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / INSTW_N;
        long qi = 0, qo = 0, pi = 0, po = 0;
        inst_cmp(P, eP, SP, INSTW_N, INSTW_CB, &pi, &po);
        inst_cmp(Q, eQ, SP, INSTW_N, INSTW_QP, &qi, &qo);
        printf("[inst] layer %d N=%d pass %d: %.1f us/image; bad bytes: Q interior %ld, Q other %ld, P %ld\n",
               INSTW_LAYER, INSTW_N, pass, a, qi, qo, pi + po);
        fail += pi + po + qi + qo;
#if INSTW_ADD
        long ai = 0, ao = 0;
        inst_cmp(RS, eRS, SP, INSTW_N, INSTW_QP, &ai, &ao);
        fail += ai + ao;
        printf("[inst] pass %d: addend bytes changed %ld\n", pass, ai + ao);
#endif
        if (pass >= 1)
            us += a, usum += 1;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY inst_w layer=%d N=%d: %.1f us per image (mean of passes 1-%d)\n", INSTW_LAYER, INSTW_N,
           us / usum, INSTW_PASSES - 1);
    printf("GOLDEN %s: inst_w layer %d N=%d, %d passes, every byte of P / Q checked\n", fail ? "FAIL" : "PASS",
           INSTW_LAYER, INSTW_N, INSTW_PASSES);
    return fail ? 1 : 0;
}
