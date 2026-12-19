/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * net3: a CHAIN of two members of DIFFERENT kernels on SHARED buffers, one program, one core program per member:
 * layer 13 (member L13, kernel inst_cv_kernel.cc: 1x1 conv 128 -> 64, 80x80, input buffer 11, output buffer 12) and
 * layer 15 (member L15, kernel inst_c3_kernel.cc: 3x3 conv 64 -> 64, 80x80, input buffer 12, output buffer 13).
 * The members are textual copies made by net_member.py (L13_*, L15_* in this directory; prefixed macros, defines at
 * the top of each copy, prefixed data headers). The chain is the table CHAIN below: a member is a row there.
 *
 * Per pass: buffer 11 is filled with layer 13's input (N images), then the chain runs: L13 twice (the second is a
 * repeat), L15 twice. Every launch is followed by a check of EVERY byte of all three buffers (the launched member's
 * output interior against its expected image, the rest of the image, the border, the gaps and the buffers the launch
 * did not write). Expected: buffer 12 = layer 13's real output (its golden, rotated per image as its input), buffer
 * 13 = layer 15's golden for its input; the host also checks once that layer 15's generated input equals layer 13's
 * output for every image (the chain premise).
 * Test-only knobs stay --define values: INST_N INST_PASSES INST_COL0 INST_ROW0 INST_ROW1 INST_ROT_STEP INST_GAP.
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
#pragma control_plan_op_control_packet
#pragma control_packet_mode(aot)

#include "L13_inst_data.h"
#include "L13_inst_params.h"
#include "L13_inst_cv_kernel.cc"
#include "L15_inst_data.h"
#include "L15_inst_params.h"
#include "L15_inst_c3_kernel.cc"

/* the chain premise, at compile time: one P8 geometry for both members, layer 13's output is layer 15's input */
#if L13_INST_CB != L13_INST_D_CB || L13_INST_CO != L13_INST_D_CO || L13_INST_NR != L13_INST_D_NR || L13_INST_W != L13_INST_D_W || L13_INST_ACT != L13_INST_D_ACT
#error "L13: the --define geometry differs from the layer data"
#endif
#if L15_INST3_CB != L15_INST3_D_CB || L15_INST3_CO != L15_INST3_D_CO || L15_INST3_NR != L15_INST3_D_NR || L15_INST3_W != L15_INST3_D_W || L15_INST3_ACT != L15_INST3_D_ACT
#error "L15: the --define geometry differs from the layer data"
#endif
#if L13_INST_CO != L15_INST3_CB || L13_INST_NR != L15_INST3_NR || L13_INST_W != L15_INST3_W
#error "layer 13 output (CO planes) is not layer 15 input (CB planes)"
#endif
#if L13_INST_PLANE != L15_INST3_PLANE || L13_INST_PITCH != L15_INST3_PITCH || L13_INST_BASE != L15_INST3_BASE || L13_INST_IPX != L15_INST3_IPX
#error "layer 13 output layout (aie_layout z) differs from the layer 15 input layout (aie_layout x)"
#endif
#if L13_INST_ZP_OUT != L15_INST_ZP_IN
#error "layer 13 output zero point is not layer 15 input zero point"
#endif

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
void __Runtime_ctrl_high_throughput_enable(int on);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h" /* static inline aiehlc_plan_arrange_layer_inst_L13 / _layer_inst3_L15 (one header, both kernels) */
#else
void aiehlc_plan_arrange_layer_inst_L13(int arg, const void *src, void *dst);
void aiehlc_plan_arrange_layer_inst3_L15(int arg, const void *src, void *dst);
#endif

/* the P8 geometry shared by the chain (checked above) */
#define G_PLANE L13_INST_PLANE
#define G_PITCH L13_INST_PITCH
#define G_NR L13_INST_NR
#define G_W L13_INST_W
#define G_IPX L13_INST_IPX
#define G_IMG15 (L15_INST3_CB * L15_INST3_PLANE) /* one layer 15 input image (all planes, borders included) */

/* ---- the chain: one row per member, in launch order ---- */
static void launch_L13(int8_t *x, int8_t *z);
static void launch_L15(int8_t *x, int8_t *z);
typedef void (*LaunchFn)(int8_t *x, int8_t *z);
typedef struct {
    int layer;          /* the engine layer of the member */
    int in_buf, out_buf; /* index into BUF */
    LaunchFn launch;    /* the member's launch on its mesh */
} Link;
static const Link CHAIN[] = {
    {13, 0, 1, launch_L13}, /* 1x1 conv 128 -> 64, 80x80: buffer 11 -> buffer 12 */
    {15, 1, 2, launch_L15}, /* 3x3 conv 64 -> 64, 80x80: buffer 12 -> buffer 13 */
};
#define NLINK ((int)(sizeof CHAIN / sizeof CHAIN[0]))

/* ---- the engine buffers of the chain: planes per image, border zero point, image stride ---- */
typedef struct {
    int id;                 /* the engine buffer id */
    int planes, zp;         /* planes per image, zero point of the border */
    long SP;                /* image stride */
    int8_t *dev;            /* device buffer: N images (uncached) */
    int8_t *exp;            /* expected contents: N images (cacheable) */
} Buf;
#define NBUF 3
static Buf BUF[NBUF] = {
    {11, L13_INST_CB, L13_INST_ZP_IN, 0, NULL, NULL},
    {12, L13_INST_CO, L13_INST_ZP_OUT, 0, NULL, NULL},
    {13, L15_INST3_CO, L15_INST_ZP_OUT, 0, NULL, NULL},
};

static int8_t *g_w[NLINK]; /* per member: the arranged weights (MESH columns) */

/* ---- one launch of member k: the member's mesh (the same columns for both members); the partition is written out
   in each launch function because the kernel analysis reads the launch mesh as text ---- */
static void launch_L13(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    /* one column more on the left: the control spine (control_plan_op_control_packet); the data plane stays on COL0.. */
    aieMesh mesh = device.partition({INST_COL0 - 1, INST_COL0 + L13_INST_MESH - 1, INST_ROW0, INST_ROW1}, L13_INST_MESH, L13_INST_MESH);
    layer_inst_L13<<<mesh>>>(x, g_w[0], z);
}
static void launch_L15(int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({INST_COL0 - 1, INST_COL0 + L15_INST3_MESH - 1, INST_ROW0, INST_ROW1}, L15_INST3_MESH, L15_INST3_MESH);
    layer_inst3_L15<<<mesh>>>(x, g_w[1], z);
}

static int rowmap(int rot, int r, int nr) { return (r + INST_ROT_STEP * rot) % nr; }

/* one P8 image: `planes` planes of value zp, then planes [p0, p1) of src, interior rows rotated by rot */
static void fill(int8_t *img, long planes, int zp, const int8_t *src, long p0, long p1, int rot) {
    memset(img, zp, planes * G_PLANE);
    for (long q = p0; q < p1; q++)
        for (long r = 0; r < G_NR; r++)
            memcpy(img + q * G_PLANE + (1 + r) * G_PITCH + 8,
                   src + q * G_PLANE + (1 + rowmap(rot, r, G_NR)) * G_PITCH + 8, G_IPX);
}

/* the interior of the first `planes` planes of images 0 .. n-1 of a buffer: set to a per-image value (the launch's output) */
static void poison(const Buf *b, int n) {
    for (int i = 0; i < n; i++)
        for (long q = 0; q < b->planes; q++)
            for (long r = 0; r < G_NR; r++)
                memset(b->dev + i * b->SP + q * G_PLANE + (1 + r) * G_PITCH + 8, 0x55 + (i & 3), G_IPX);
}

/* differing bytes of n images: interior of the buffer's planes -> *bin, everything else (borders, pitch slack, gaps) -> *bout */
static void cmp(const Buf *b, long n, long *bin, long *bout) {
    const long s = b->SP, tot = n * s;
    for (long k = 0; k < tot; k++) {
        if (b->dev[k] == b->exp[k])
            continue;
        const long o = k % s, rr = o % G_PLANE / G_PITCH, px = o % G_PITCH / 8;
        const int interior = o < b->planes * G_PLANE && rr >= 1 && rr <= G_NR && px >= 1 && px <= G_W;
        ++*(interior ? bin : bout);
    }
}

static const char *const BUF_NAME[NBUF] = {"layer 13 input", "layer 13 output = layer 15 input", "layer 15 output"};
static XTime g_t0, g_t1;
static long g_bad[NBUF]; /* differing bytes seen in each buffer over all checks */
static long g_checks;    /* launches checked */

/* the checks after a launch of member k over n images: the output and the input buffer over the n images it launched,
   the other buffers over all INST_N images (this launch does not write them) */
static long check_all(int k, int n) {
    long tot = 0;
    for (int b = 0; b < NBUF; b++) {
        const int touched = b == CHAIN[k].in_buf || b == CHAIN[k].out_buf;
        long bin = 0, bout = 0;
        cmp(&BUF[b], touched ? n : INST_N, &bin, &bout);
        g_bad[b] += bin + bout;
        tot += bin + bout;
        if (bin + bout)
            printf("[net3] after layer %d: buffer %d (%s): bad bytes interior %ld, other %ld\n", CHAIN[k].layer,
                   BUF[b].id, BUF_NAME[b], bin, bout);
    }
    g_checks++;
    return tot;
}

/* one launch of member k over n images (a group when n > 1), then every byte checked. Returns us. */
static double launch(int k, int n) {
    const Link *L = &CHAIN[k];
    poison(&BUF[L->out_buf], n);
    XTime_GetTime(&g_t0);
    if (n > 1)
        __Runtime_plan_image_group(n);
    L->launch(BUF[L->in_buf].dev, BUF[L->out_buf].dev);
    if (n > 1)
        __Runtime_plan_image_group(0);
    XTime_GetTime(&g_t1);
    check_all(k, n);
    return 1e6 * (double)(g_t1 - g_t0) / COUNTS_PER_SECOND;
}

/* the chain premise, host side: layer 15's generated input image i equals layer 13's expected output image i (all bytes) */
static long premise_mismatch(void) {
    long bad = 0;
    for (int i = 0; i < INST_N; i++)
        for (long k = 0; k < G_IMG15; k++)
            bad += L15_inst_xs[i * G_IMG15 + k] != BUF[1].exp[i * BUF[1].SP + k];
    return bad;
}

static void setup(void) {
    for (int b = 0; b < NBUF; b++) {
        Buf *m = &BUF[b];
        m->SP = (long)m->planes * G_PLANE + INST_GAP;
        m->dev = (int8_t *)__Runtime_alloc_uncached((size_t)INST_N * m->SP);
        m->exp = (int8_t *)malloc((size_t)INST_N * m->SP);
        if (!m->dev || !m->exp) {
            printf("GOLDEN FAIL: out of memory (buffer %d)\n", m->id);
            exit(1);
        }
        memset(m->exp, 0x5A, (size_t)INST_N * m->SP);
    }
    for (int i = 0; i < INST_N; i++) {
        fill(BUF[0].exp + i * BUF[0].SP, BUF[0].planes, BUF[0].zp, L13_inst_x, 0, BUF[0].planes, i);
        fill(BUF[1].exp + i * BUF[1].SP, BUF[1].planes, BUF[1].zp, L13_inst_ref, 0, BUF[1].planes, i);
        memcpy(BUF[2].exp + i * BUF[2].SP, L15_inst_refs + i * G_IMG15, G_IMG15);
    }
    for (int b = 0; b < NBUF; b++)
        memcpy(BUF[b].dev, BUF[b].exp, (size_t)INST_N * BUF[b].SP);
    g_w[0] = (int8_t *)__Runtime_alloc_uncached((size_t)L13_INST_MESH * L13_INST_WBLK);
    aiehlc_plan_arrange_layer_inst_L13(1, L13_inst_w, g_w[0]);
    g_w[1] = (int8_t *)__Runtime_alloc_uncached((size_t)L15_INST3_MESH * L15_INST3_WCOL);
    aiehlc_plan_arrange_layer_inst3_L15(1, L15_inst_w, g_w[1]);
    printf("[net3] host premise: layer 15 input == layer 13 output, %ld bytes differ over %d images\n",
           premise_mismatch(), INST_N);
}

int main() {
    __Runtime_ctrl_high_throughput_enable(1); /* AIE2PS control packets: before the device init (as prog6_test.cc) */
    setup();
    long fail = 0;
    /* plain launches (image 0): load the programs; the chain order, one image each */
    for (int k = 0; k < NLINK; k++) {
        const double us = launch(k, 1);
        printf("[net3] plain launch layer %d: %.1f us\n", CHAIN[k].layer, us);
    }
    for (int b = 0; b < NBUF; b++)
        __Runtime_plan_image_buffer(BUF[b].dev, (size_t)BUF[b].SP);
    /* per member: [0] after a switch (the previous launch was another member), [1] repeat (the same member again) */
    double sum[2][NLINK] = {{0}}, mx[2][NLINK] = {{0}};
    int cnt[2][NLINK] = {{0}};
    double chain_sum = 0;
    int chain_cnt = 0, launches = 0;
    int prev = NLINK - 1; /* the last plain launch */
    for (int r = 0; r < INST_PASSES; r++) {
        memcpy(BUF[0].dev, BUF[0].exp, (size_t)INST_N * BUF[0].SP); /* fill buffer 11: layer 13's input */
        double pass_us = 0;
        for (int k = 0; k < NLINK; k++)
            for (int rep = 0; rep < 2; rep++) {
                const int kind = (k == prev) ? 1 : 0;
                const double us = launch(k, INST_N);
                launches++;
                if (r > 0) /* round 0 is kept out of the means */
                    sum[kind][k] += us, cnt[kind][k]++, pass_us += us, mx[kind][k] = us > mx[kind][k] ? us : mx[kind][k];
                printf("[net3] pass %d layer %d (%s): %.1f us per group, %.2f us per image, bad so far %ld\n", r,
                       CHAIN[k].layer, kind ? "repeat" : "after switch", us, us / INST_N, g_bad[CHAIN[k].out_buf]);
                prev = k;
            }
        if (r > 0)
            chain_sum += pass_us, chain_cnt++;
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    for (int k = 0; k < NLINK; k++) {
        for (int kind = 0; kind < 2; kind++)
            if (cnt[kind][k])
                printf("PERF SUMMARY net3 layer=%d N=%d (%s): %.1f us per image (group %.1f us, max %.1f us, %d launches)\n",
                       CHAIN[k].layer, INST_N, kind ? "repeat" : "after switch", sum[kind][k] / cnt[kind][k] / INST_N,
                       sum[kind][k] / cnt[kind][k], mx[kind][k], cnt[kind][k]);
        if (cnt[0][k] && cnt[1][k])
            printf("PERF SWITCH net3 layer=%d: %.1f us per group (after switch - repeat)\n", CHAIN[k].layer,
                   sum[0][k] / cnt[0][k] - sum[1][k] / cnt[1][k]);
    }
    if (chain_cnt)
        printf("PERF SUMMARY net3 chain N=%d: %.1f us per image (two launches of each member per pass, %d passes)\n",
               INST_N, chain_sum / chain_cnt / INST_N, chain_cnt);
    for (int b = 0; b < NBUF; b++) {
        printf("GOLDEN %s: net3 buffer %d (%s) every byte checked after each of %ld launches\n",
               g_bad[b] ? "FAIL" : "PASS", BUF[b].id, BUF_NAME[b], g_checks);
        fail += g_bad[b];
    }
    printf("GOLDEN %s: net3 chain layers 13 -> 15 on buffers 11 -> 12 -> 13, %d launches of %d images\n",
           fail ? "FAIL" : "PASS", launches, INST_N);
    return fail ? 1 : 0;
}
