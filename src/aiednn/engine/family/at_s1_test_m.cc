/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Member copy of at_s1_test.cc (yolo26m layer 51, attention, at_s1_kernel.cc) for a chain (net_gen3). The same
 * checks, split into the member API:
 *   <F>_member_init()                          nothing to prepare (the kernel has no weights)
 *   <F>_member_fill(x, sx, n)                  the input of n images: image i = [kv | q] at x + i * sx (AT_IN bytes),
 *                                              the natural tensors of image i rolled by 3 i rows, in plan DDR order
 *   <F>_member_poison(z, sz, n, v)             the output of n images (n * AT_IMGOUT bytes) := v (sz unused)
 *   <F>_member_launch(x, z, res, n)            n = 1: one plain launch (x = image 0, z = its output);
 *                                              n > 1: one launch group (x = group base, stride AT_IN; z = group output,
 *                                              tile t of image i at t * n * 6400 + i * 6400). res unused.
 *   <F>_member_check(x, sx, z, sz, n)          bad bytes of the n images' outputs against the layer's golden (at_out).
 *                                              Image i is compared as image i of the batch (rolled by 3 i). x unused.
 *                                              The golden is the data's own input (at_in): valid only when the chain's
 *                                              input is at_in (the standalone data). A chain needs a software reference.
 * main() exists only when NET_CHAIN is not defined.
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

#ifndef AT_COL0
#define AT_COL0 7
#endif
#ifndef GRP_N
#define GRP_N 10
#endif
#define AT_IMG 20
#define AT_PASSES 3
#define AT_KV (4L * 38400)     /* per image: 4 heads x [V 0..7 | K^T 0, 1 | K^T 2, 3] (kv port, 6 x 6400 B) */
#define AT_Q (16L * 3200)      /* per image: 16 cores x the Q slice (q port) */
#define AT_IN (AT_KV + AT_Q)   /* per image in the input buffer: kv then q */
#define AT_IMGOUT (16L * 6400) /* per image: 16 output tiles, tile-major */

#include "at_data.h" /* at_in [512][20][20], at_out [256][20][20] (the stored image) */
/* A chain: the compiler reads the z layout of the nearest pragma above a kernel; this kernel has no layout of its own,
   so it names the identity layout of z (rows of 3200 B, as the port is declared). */
#ifdef NET_CHAIN
#pragma aie_layout(z, 0, 32:3200, 3200:1)
#endif
#include "at_s1_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_group_stride(int n, void *base, size_t image);
void __Runtime_plan_out_group(void *base, size_t bytes);
#if __has_include("aiehlc_plan.h") // aiehlc_plan_arrange(arg, src, dst): the DDR order the plan's shim transfers read stream arg
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

static void at_run(int8_t *kv, int8_t *q, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
#ifdef NET_CHAIN /* a chain: one spare column left of the mesh grants the control spine (as the old chain) */
    aieMesh mesh = device.partition({AT_COL0 - 1, AT_COL0 + 3, 0, 6}, 4, 4);
#else
    aieMesh mesh = device.partition({AT_COL0, AT_COL0 + 3, 0, 6}, 4, 4);
#endif
    layer_at<<<mesh>>>(kv, q, z);
}

/* source token n = row * 20 + px of image i (rolled by s rows) */
static int src_tok(long n, int s) { return (int)((((n / 20) - s + 20) % 20) * 20 + n % 20); }

/* the natural kv and q tensors of image i (rolled by s = 3 i mod 20 rows) */
static void at_fill_src(const int8_t *src, int s, int8_t *kv, int8_t *q) {
    for (int hh = 0; hh < 4; hh++) {
        int8_t *dst = kv + hh * 38400;
        for (int b = 0; b < 8; b++) /* V blocks [400][8]: channel block 32 + 8 hh + b */
            for (int n = 0; n < 400; n++)
                for (int l = 0; l < 8; l++)
                    dst[b * 3200 + n * 8 + l] = src[((32 + 8 * hh + b) * 8 + l) * 400 + src_tok(n, s)];
        for (int b = 0; b < 4; b++) /* K^T of K block 16 + 4 hh + b: [jb 50][c 8][j 8], B[c][j] = K[8 jb + j][8 b + c] */
            for (int jb = 0; jb < 50; jb++)
                for (int c = 0; c < 8; c++)
                    for (int j = 0; j < 8; j++)
                        dst[25600 + b * 3200 + jb * 64 + c * 8 + j] =
                            src[((16 + 4 * hh + b) * 8 + c) * 400 + src_tok(8 * jb + j, s)];
    }
    for (int t = 0; t < 16; t++) {
        const int hh = t / 4, r = t % 4;
        int8_t *tq = q + t * 3200;
        for (int b = 0; b < 4; b++) /* Q blocks: [100][8] of query share r */
            for (int tl = 0; tl < 100; tl++)
                for (int l = 0; l < 8; l++)
                    tq[b * 800 + tl * 8 + l] = src[((4 * hh + b) * 8 + l) * 400 + src_tok(100 * r + tl, s)];
    }
}

/* the natural tensors of image i (rolled by 3 i rows), from the standalone data */
static void at_fill(int i, int8_t *kv, int8_t *q) { at_fill_src(at_in, (3 * i) % 20, kv, q); }

/* bad bytes of image gi (rolled by 3 gi) in output byte k of its tile-major layout; got(k) gives the byte */
static long at_check_with(int gi, const int8_t *zb, long stride_tile, long base_img) {
    const int s = (3 * gi) % 20;
    long bad = 0;
    for (int t = 0; t < 16; t++)
        for (int vb = 0; vb < 8; vb++)
            for (int tl = 0; tl < 100; tl++)
                for (int l = 0; l < 8; l++) {
                    const int ch = (t / 4) * 64 + vb * 8 + l;
                    const int8_t want = at_out[ch * 400 + src_tok(100 * (t % 4) + tl, s)];
                    const long off = t * stride_tile + base_img + vb * 800 + tl * 8 + l;
                    bad += zb[off] != want;
                }
    return bad;
}

/* ---- member API ---- */
static int8_t *g_outz; /* the group output buffer the plan's output stream is registered on */

#ifdef NET_CHAIN
/* A chain: the input and output are the chain's P8 planes (input 64 planes, output 32 planes, as the engine buffers
   of layer 51). The kernel reads kv / q (plan order) and writes tile-major output, so the member bridges both sides
   on the host: input planes -> channel-major [512][20][20] -> at_fill_src -> plan arrangement (cacheable staging,
   flushed); output tiles -> the P8 interior (cacheable staging, invalidated). The border of each output image is the
   chain_out image's (the layer's constant padding). Chain image stride: P8 bytes + the chain's 4096 B gap. */
#define AT_P8_PLANES_IN 64L
#define AT_P8_PLANES_OUT 32L
#define AT_P8_IMG (AT_P8_PLANES_OUT * 4224L)
#define AT_CH_SX (AT_P8_PLANES_IN * 4224L + 4096L) /* chain input image stride (net_gen3 checks it) */
#define AT_CH_SZ (AT_P8_IMG + 4096L)               /* chain output image stride (net_gen3 checks it) */
static int8_t *g_kvn, *g_qn, *g_chw, *g_in_s, *g_out_s;
static double g_bridge_us; /* host bridge time of this member since its last check (both sides, all launches) */

static int8_t *al64(size_t n) {
    uintptr_t p = (uintptr_t)malloc(n + 64);
    return p ? (int8_t *)((p + 63) & ~(uintptr_t)63) : NULL;
}

static int at_member_init(void) {
    g_kvn = (int8_t *)malloc((size_t)AT_KV);
    g_qn = (int8_t *)malloc((size_t)AT_Q);
    g_chw = (int8_t *)malloc((size_t)512 * 400);
    g_in_s = al64((size_t)AT_IMG * AT_IN);
    g_out_s = al64((size_t)AT_IMG * AT_IMGOUT);
    return !g_kvn || !g_qn || !g_chw || !g_in_s || !g_out_s;
}

/* the chain's P8 input images x (stride AT_CH_SX) -> the group staging g_in_s (plan order), flushed */
static void at_bridge_in(const int8_t *x, int n) {
    for (int i = 0; i < n; i++) {
        const int8_t *xi = x + (long)i * AT_CH_SX;
        for (int ch = 0; ch < 512; ch++)
            for (int r = 0; r < 20; r++)
                for (int c = 0; c < 20; c++)
                    g_chw[ch * 400 + r * 20 + c] = xi[(ch / 8) * 4224 + ((r + 1) * 24 + c + 1) * 8 + ch % 8];
        at_fill_src(g_chw, 0, g_kvn, g_qn); /* the chain's image: no roll */
        aiehlc_plan_arrange(0, g_kvn, g_in_s + (long)i * AT_IN);
        aiehlc_plan_arrange(1, g_qn, g_in_s + (long)i * AT_IN + AT_KV);
    }
    Xil_DCacheFlushRange((INTPTR)(uintptr_t)g_in_s, (u32)(n * AT_IN));
}

/* the group output tiles (tile t of image i at t * n * 6400 + i * 6400) -> the chain's P8 images z (stride sz) */
static void at_bridge_out(int n, int8_t *z, long sz) {
    for (int i = 0; i < n; i++) {
        int8_t *zi = z + (long)i * sz;
        for (int t = 0; t < 16; t++)
            for (int vb = 0; vb < 8; vb++)
                for (int tl = 0; tl < 100; tl++) {
                    const int tok = 100 * (t % 4) + tl, row = tok / 20, col = tok % 20;
                    for (int l = 0; l < 8; l++) {
                        const int ch = (t / 4) * 64 + vb * 8 + l;
                        zi[(ch / 8) * 4224 + ((row + 1) * 24 + col + 1) * 8 + l] =
                            g_out_s[(long)t * n * 6400 + (long)i * 6400 + vb * 800 + tl * 8 + l];
                    }
                }
    }
}
#else
static int at_member_init(void) { return 0; }
#endif

static void at_member_fill(int8_t *x, long sx, int n) {
    int8_t *kvn = (int8_t *)malloc((size_t)AT_KV), *qn = (int8_t *)malloc((size_t)AT_Q);
    if (!kvn || !qn)
        return;
    for (int i = 0; i < n; i++) {
        at_fill(i, kvn, qn);
        aiehlc_plan_arrange(0, kvn, x + (long)i * sx);
        aiehlc_plan_arrange(1, qn, x + (long)i * sx + AT_KV);
    }
    free(kvn);
    free(qn);
}

static void at_member_poison(int8_t *z, long sz, int n, int v) {
#ifdef NET_CHAIN
    for (int i = 0; i < n; i++)
        memset(z + (long)i * sz, v, (size_t)AT_P8_IMG);
#else
    (void)sz;
    memset(z, v, (size_t)n * AT_IMGOUT);
#endif
}

/* the group output buffer is registered once (__Runtime_plan_out_group) before its first group */
static void at_member_out(int8_t *z) {
    if (z != g_outz) {
        __Runtime_plan_out_group(z, (size_t)AT_IMGOUT);
        g_outz = z;
    }
}

static int at_member_launch(int8_t *x, int8_t *z, int8_t *res, int n) {
    (void)res; /* no fused add */
#ifdef NET_CHAIN
    XTime t0, t1, t2, t3;
    XTime_GetTime(&t0);
    at_bridge_in(x, n);
    XTime_GetTime(&t1);
    if (n <= 1) {
        at_run(g_in_s, g_in_s + AT_KV, g_out_s);
        Xil_DCacheInvalidateRange((INTPTR)(uintptr_t)g_out_s, (u32)AT_IMGOUT);
        XTime_GetTime(&t2);
        at_bridge_out(1, z, AT_CH_SZ);
        XTime_GetTime(&t3);
        g_bridge_us += 1e6 * (double)(t1 - t0 + t3 - t2) / COUNTS_PER_SECOND;
    } else {
        /* One plain launch per image, NOT a launch group. The group form cannot fold this input: shim BD 14 walks
           4 blocks of 3200 B at a 12800 B stride (num_dims 2), so the runtime's rt_grp_stride_walk refuses it
           ("does not read one launch linearly -- no group form"). The group then reads image 0 for every image
           while its channel starts repeat n times: wrong images (ng51a: GOLDEN FAIL at N=20, N=1 passes) and
           unbalanced channels that hang the next member's launches (bis57: 51 -> 52c wait_io TIMEOUT). */
        double bridge_us = 0.0;
        for (int i = 0; i < n; i++) {
            at_run(g_in_s + (long)i * AT_IN, g_in_s + (long)i * AT_IN + AT_KV, g_out_s);
            Xil_DCacheInvalidateRange((INTPTR)(uintptr_t)g_out_s, (u32)AT_IMGOUT);
            XTime_GetTime(&t2);
            at_bridge_out(1, z + (long)i * AT_CH_SZ, AT_CH_SZ);
            XTime_GetTime(&t3);
            bridge_us += 1e6 * (double)(t3 - t2) / COUNTS_PER_SECOND;
        }
        g_bridge_us += 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND + bridge_us;
    }
    return 0;
#else
    if (n <= 1) {
        at_run(x, x + AT_KV, z);
        return 0;
    }
    at_member_out(z);
    __Runtime_plan_group_stride(n, x, (size_t)AT_IN);
    at_run(x, x + AT_KV, z);
    __Runtime_plan_group_stride(0, 0, 0);
    return 0;
#endif
}

static long at_member_check(const int8_t *x, long sx, const int8_t *z, long sz, int n) {
    (void)x, (void)sx;
#ifdef NET_CHAIN /* the interiors of the chain's golden (chain_out, P8 images) */
    (void)sz;
    long bad = 0;
    for (int i = 0; i < n; i++) {
        const int8_t *want = chain_out + (long)i * AT_P8_IMG, *got = z + (long)i * AT_CH_SZ;
        long bad_i = 0;
        for (long q = 0; q < AT_P8_PLANES_OUT; q++)
            for (long r = 1; r <= 20; r++)
                for (long px = 1; px <= 20; px++)
                    for (long l = 0; l < 8; l++) {
                        const long o = q * 4224 + (r * 24 + px) * 8 + l;
                        if (got[o] != want[o] && bad_i++ == 0)
                            printf("[at] chain image %d first bad: plane %ld row %ld col %ld lane %ld got %d want %d\n", i,
                                   q, r - 1, px - 1, l, got[o], want[o]);
                    }
        printf("[at] chain image %d bad %ld\n", i, bad_i);
        bad += bad_i;
    }
    printf("[at] chain: host bridge %.1f us per image (since the last check, in-launch)\n",
           g_bridge_us / (n > 0 ? n : 1));
    g_bridge_us = 0;
    return bad;
#else
    (void)sz;
    long bad = 0;
    for (int i = 0; i < n; i++)
        bad += at_check_with(i, z, (long)n * 6400, (long)i * 6400);
    return bad;
#endif
}

#ifndef NET_CHAIN
int main() {
    int8_t *xg = (int8_t *)__Runtime_alloc_uncached((size_t)AT_IMG * AT_IN); /* [kv | q] of each image */
    int8_t *z = (int8_t *)__Runtime_alloc_uncached((size_t)AT_IMG * AT_IMGOUT);
    int8_t *yg = (int8_t *)__Runtime_alloc_uncached((size_t)GRP_N * AT_IMGOUT); /* the group's output buffer */
    if (!xg || !z || !yg || at_member_init()) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    at_member_fill(xg, AT_IN, AT_IMG); /* the natural tensors of each image, in the DDR order the plan reads them */

    at_member_launch(xg, z, NULL, 1); /* the first launch loads the kernel and the plan; it must be a plain launch */

    long fail = 0;
    double sum = 0;
    for (int pass = 0; pass < AT_PASSES; pass++) {
        long bad = 0;
        double us_sum = 0;
        for (int i = 0; i < AT_IMG; i++) {
            int8_t *zi = z + (long)i * AT_IMGOUT;
            at_member_poison(zi, 0, 1, 0x55);
            XTime t0, t1;
            XTime_GetTime(&t0);
            at_member_launch(xg + (long)i * AT_IN, zi, NULL, 1);
            XTime_GetTime(&t1);
            us_sum += 1000.0 * 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
            const long b = at_check_with(i, zi, 6400, 0);
            if (b)
                printf("[at] N=1 pass %d image %d: %ld bad bytes\n", pass, i, b);
            bad += b;
        }
        printf("[at] N=1 pass %d: %.1f us per image, %ld bad bytes\n", pass, us_sum / AT_IMG, bad);
        fail += bad;
        if (pass >= 1)
            sum += us_sum / AT_IMG;
    }
    printf("PERF SUMMARY at layer 51: %.1f us per image (N=1, mean of passes 1-%d)\n", sum / (AT_PASSES - 1),
           AT_PASSES - 1);

    /* N = GRP_N: the launch group. Group g covers images g GRP_N .. g GRP_N + GRP_N - 1; launch i of a group writes
       tile t of its image at t * 6400 * n + i * 6400 of the group buffer (__Runtime_plan_out_group). */
    long gfail = 0;
    double gsum = 0;
    at_member_out(yg);
    for (int pass = 0; pass < AT_PASSES; pass++) {
        long bad = 0;
        double ms = 0;
        for (int g = 0; g < AT_IMG / GRP_N; g++) {
            int8_t *x = xg + (long)g * GRP_N * AT_IN;
            at_member_poison(yg, 0, GRP_N, 0x55);
            XTime t0, t1;
            XTime_GetTime(&t0);
            at_member_launch(x, yg, NULL, GRP_N);
            XTime_GetTime(&t1);
            ms += 1000.0 * (double)(t1 - t0) / COUNTS_PER_SECOND;
            for (int i = 0; i < GRP_N; i++) {
                const long b = at_check_with(g * GRP_N + i, yg, (long)GRP_N * 6400, (long)i * 6400);
                if (b)
                    printf("[at] N=%d pass %d group %d image %d: %ld bad bytes\n", GRP_N, pass, g, i, b);
                bad += b;
            }
        }
        const double us = 1000.0 * ms / AT_IMG;
        printf("[at] N=%d pass %d: %.1f us per image, %ld bad bytes (member check of group 0: %ld)\n", GRP_N, pass, us,
               bad, at_member_check(xg, AT_IN, yg, 0, GRP_N));
        gfail += bad;
        if (pass >= 1)
            gsum += us;
    }
    printf("PERF SUMMARY at layer 51 N=%d: %.1f us per image (mean of passes 1-%d)\n", GRP_N,
           gsum / (AT_PASSES - 1), AT_PASSES - 1);
    fail += gfail;
    printf("GOLDEN %s: at layer 51, %d images x %d passes (N=1 and N=%d), %ld bytes per image\n",
           fail ? "FAIL" : "PASS", AT_IMG, AT_PASSES, GRP_N, (long)AT_IMGOUT);
    return fail ? 1 : 0;
}
#endif
