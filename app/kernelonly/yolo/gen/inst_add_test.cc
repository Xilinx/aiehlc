/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * One YOLO engine fused residual add as its own launch (inst_add_kernel.cc) on the engine's P8 batch buffers,
 * ADD_N images per host launch. Buffers (engine geometry, image stride ADD_SZ):
 *   V = the conv output without the add (input), RS = the addend (input), Z = the layer output (output)
 * The data (inst_add_data.h, inst_add_gen_data.py) are the layer's real v, a and out for image 0. Image i is the same
 * data with its interior rows rotated by 7 i (the add is pixelwise). Every pass checks every byte of Z (interiors
 * against the expected outputs, borders / pitch padding / gap unchanged) and every byte of V and RS unchanged.
 * Geometry comes from --define (inst_add_defs.py <layer>); nothing layer-specific is written here.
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
#ifndef ADD_COL0
#define ADD_COL0 7
#endif
#ifndef ADD_N
#define ADD_N 20
#endif
#define ADD_PASSES 4

#include "inst_add_params.h" /* ADD_AV, ADD_AA, ADD_AC, ADD_SH, ADD_D_NR, ADD_D_W, ADD_D_CO */
#include "inst_add_data.h"   /* inst_add_v, inst_add_a, inst_add_ref (P8 image 0) */
#include "inst_add_kernel.cc"

#if ADD_NR != ADD_D_NR || ADD_W != ADD_D_W || ADD_CO != ADD_D_CO
#error "the --define geometry differs from the layer data (regenerate with inst_add_gen_data.py / inst_add_defs.py)"
#endif
#if ADD_IPX != ADD_W * 8 || ADD_PITCH != ((ADD_W + 2 + 7) / 8) * 8 * 8 || ADD_PLANE != (ADD_NR + 2) * ADD_PITCH || ADD_BASE != ADD_PITCH + 8
#error "the buffer-position defines differ from the arithmetic of inst_add_kernel.cc"
#endif

#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#endif

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);

#define ADD_BUF ((size_t)ADD_CO * ADD_PLANE)                  /* one buffer of one image */
#define ADD_SZ ((ADD_BUF + 2 * 16384 + 63) & ~63L)            /* image stride (engine: GUARD 16384) */

static void add_run(int8_t *v, int8_t *z, int8_t *a) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({ADD_COL0, ADD_COL0 + 3, 0, 6}, 4, 4);
    layer_add<<<mesh>>>(v, a, z);
}

/* image i: the base image with its interior rows rotated by 7 i (the borders and the gap are the base's) */
static int add_rot(int i, int r) { return (r + 7 * i) % ADD_NR; }

static void add_image(int8_t *dst, const int8_t *src, int i) {
    memcpy(dst, src, ADD_BUF);
    for (long q = 0; q < ADD_CO; q++)
        for (long r = 0; r < ADD_NR; r++)
            memcpy(dst + q * ADD_PLANE + (1 + r) * ADD_PITCH + 8,
                   src + q * ADD_PLANE + (1 + add_rot(i, r)) * ADD_PITCH + 8, ADD_IPX);
}

/* interiors of all images := v */
static void add_poison(int8_t *Z, int v, int n) {
    for (int i = 0; i < n; i++)
        for (long q = 0; q < ADD_CO; q++)
            for (long r = 1; r <= ADD_NR; r++)
                memset(Z + i * ADD_SZ + q * ADD_PLANE + r * ADD_PITCH + 8, v, ADD_IPX);
}

/* differing bytes of n images (stride ADD_SZ): interior of the planes vs everything else */
static void add_cmp(const int8_t *got, const int8_t *want, long n, long *bad_in, long *bad_out) {
    for (long b = 0; b < n * ADD_SZ; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % ADD_SZ, rr = o % ADD_PLANE / ADD_PITCH, px = o % ADD_PITCH / 8;
        ++*(o < (long)ADD_BUF && rr >= 1 && rr <= ADD_NR && px >= 1 && px <= ADD_W ? bad_in : bad_out);
    }
}

int main() {
    int8_t *V = (int8_t *)__Runtime_alloc_uncached((size_t)ADD_N * ADD_SZ);
    int8_t *RS = (int8_t *)__Runtime_alloc_uncached((size_t)ADD_N * ADD_SZ);
    int8_t *Z = (int8_t *)__Runtime_alloc_uncached((size_t)ADD_N * ADD_SZ);
    int8_t *eV = (int8_t *)malloc((size_t)ADD_N * ADD_SZ), *eRS = (int8_t *)malloc((size_t)ADD_N * ADD_SZ);
    int8_t *eZ = (int8_t *)malloc((size_t)ADD_N * ADD_SZ);
    if (!V || !RS || !Z || !eV || !eRS || !eZ) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    for (int i = 0; i < ADD_N; i++) {
        int8_t *v = eV + i * ADD_SZ, *rs = eRS + i * ADD_SZ, *z = eZ + i * ADD_SZ;
        add_image(v, inst_add_v, i);
        add_image(rs, inst_add_a, i);
        add_image(z, inst_add_ref, i);
        memset(v + ADD_BUF, 0x5A, ADD_SZ - ADD_BUF);
        memset(rs + ADD_BUF, 0x5A, ADD_SZ - ADD_BUF);
        memset(z + ADD_BUF, 0x5A, ADD_SZ - ADD_BUF);
    }
    memcpy(V, eV, (size_t)ADD_N * ADD_SZ), memcpy(RS, eRS, (size_t)ADD_N * ADD_SZ), memcpy(Z, eZ, (size_t)ADD_N * ADD_SZ);
    add_poison(Z, 0x55, ADD_N);

    add_run(V, Z, RS); /* the first launch is a plain one (image 0): it loads the kernel and the plan */
    long zi = 0, zo = 0;
    add_cmp(Z, eZ, 1, &zi, &zo);
    printf("[add] plain launch, image 0: %ld bad interior bytes, %ld bad other bytes\n", zi, zo);
    long fail = zi + zo;

    __Runtime_plan_image_buffer(V, (size_t)ADD_SZ);
    __Runtime_plan_image_buffer(RS, (size_t)ADD_SZ);
    __Runtime_plan_image_buffer(Z, (size_t)ADD_SZ);
    double us = 0;
    for (int pass = 0; pass < ADD_PASSES; pass++) {
        add_poison(Z, 0x55 + pass, ADD_N);
        XTime t0, t1;
        XTime_GetTime(&t0);
        __Runtime_plan_image_group(ADD_N);
        add_run(V, Z, RS);
        XTime_GetTime(&t1);
        const double a = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / ADD_N;
        zi = zo = 0;
        long vi = 0, vo = 0, ri = 0, ro = 0;
        add_cmp(Z, eZ, ADD_N, &zi, &zo);
        add_cmp(V, eV, ADD_N, &vi, &vo);
        add_cmp(RS, eRS, ADD_N, &ri, &ro);
        printf("[add] N=%d pass %d: %.1f us/image; bad bytes: Z interior %ld, Z other %ld, V %ld, RS %ld\n", ADD_N,
               pass, a, zi, zo, vi + vo, ri + ro);
        fail += zi + zo + vi + vo + ri + ro;
        if (pass >= 1)
            us += a;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    printf("PERF SUMMARY add N=%d: %.1f us per image (mean of passes 1-%d)\n", ADD_N, us / (ADD_PASSES - 1),
           ADD_PASSES - 1);
    printf("GOLDEN %s: add N=%d, %d passes, every byte of V / RS / Z checked\n", fail ? "FAIL" : "PASS", ADD_N,
           ADD_PASSES);
    return fail ? 1 : 0;
}
