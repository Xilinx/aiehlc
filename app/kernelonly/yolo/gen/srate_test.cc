/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Stream-rate probe harness for srate_kernel.cc (layer-13 geometry, see inst3/defs3.py 13). The kernel reads no weights
 * and computes nothing: each output byte it writes is SR_VAL, and every other byte of the output buffer must stay at
 * the poison value 0x55. The input is never checked (the kernel does not read it), the input buffer must stay unchanged.
 * Buffers and launch group as inst_cv_test.cc: P (input) and Q (output) are P8 images INST_PLANE*planes + INST_GAP
 * apart, n = INST_N images per __Runtime_plan_image_group.
 *   SR_TAG selects the variant name printed in the PERF SUMMARY line (0 = S0 ... 7 = S7).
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

#include "srate_kernel.cc"

#ifndef SR_TAG
#define SR_TAG 0
#endif

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);

#define SR_PLN INST_PLANE
#define SR_PIT INST_PITCH
#define SR_IN_B (INST_CB * SR_PLN)
#define SR_SP (SR_IN_B + INST_GAP)
#define SR_POISON 0x55

static const char *const SR_NAMES[] = {"S0", "S1", "S2", "S3", "S4", "S5", "S6", "S7"};

static void sr_run(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({INST_COL0, INST_COL0 + INST_MESH - 1, INST_ROW0, INST_ROW1}, INST_MESH, INST_MESH);
    srate_k<<<mesh>>>(x, z);
}

/* 1 if the kernel must write byte o of one output image */
static int sr_want(long o) {
#if SR_OSHRINK
    return o < (long)INST_MESH * INST_MESH * 64; /* the output tensor [MESH][MESH*64] at offset 0 */
#else
    if (o >= (long)INST_CO * SR_PLN)
        return 0;
    const long rr = o % SR_PLN / SR_PIT, px = o % SR_PIT / 8;
    return rr >= 1 && rr <= INST_NR && px >= 1 && px <= INST_W;
#endif
}

/* bytes of n output images (stride SP) that differ from what the kernel must have left */
static long sr_check_out(const int8_t *Q, long n, long SP) {
    long bad = 0;
    for (long i = 0; i < n; i++)
        for (long o = 0; o < SP; o++) {
            const int want = sr_want(o) ? SR_VAL : SR_POISON;
            if (Q[i * SP + o] != want)
                ++bad;
        }
    return bad;
}

int main() {
    const long SP = SR_SP;
    int8_t *P = (int8_t *)__Runtime_alloc_uncached((size_t)INST_N * SP);
    int8_t *Q = (int8_t *)__Runtime_alloc_uncached((size_t)INST_N * SP);
    int8_t *eP = (int8_t *)malloc((size_t)INST_N * SP);
    if (!P || !Q || !eP) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    for (long k = 0; k < (long)INST_N * SP; k++)
        eP[k] = (int8_t)(k * 31 + 7);
    memcpy(P, eP, (size_t)INST_N * SP);

    memset(Q, SR_POISON, (size_t)INST_N * SP);
    sr_run(P, Q); /* plain launch: loads the kernel and the plan */
    long fail = sr_check_out(Q, 1, SP);
    printf("[srate] %s plain launch, image 0: %ld bad output bytes\n", SR_NAMES[SR_TAG], fail);

    __Runtime_plan_image_buffer(P, (size_t)SP);
    __Runtime_plan_image_buffer(Q, (size_t)SP);
    double us = 0, usum = 0;
    for (int pass = 0; pass < INST_PASSES; pass++) {
        memset(Q, SR_POISON, (size_t)INST_N * SP);
        XTime t0, t1;
        XTime_GetTime(&t0);
        __Runtime_plan_image_group(INST_N);
        sr_run(P, Q);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / INST_N;
        const long qb = sr_check_out(Q, INST_N, SP);
        const long pb = memcmp(P, eP, (size_t)INST_N * SP) != 0;
        printf("[srate] %s N=%d pass %d: %.1f us/image; bad output bytes %ld; input changed %ld\n", SR_NAMES[SR_TAG],
               INST_N, pass, a, qb, pb);
        fail += qb + pb;
        if (pass >= 1)
            us += a, usum += 1;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY srate %s N=%d: %.1f us per image (mean of passes 1-%d)\n", SR_NAMES[SR_TAG], INST_N, us / usum,
           INST_PASSES - 1);
    printf("GOLDEN %s: srate %s N=%d, %d passes, every output byte checked\n", fail ? "FAIL" : "PASS", SR_NAMES[SR_TAG],
           INST_N, INST_PASSES);
    return fail ? 1 : 0;
}
