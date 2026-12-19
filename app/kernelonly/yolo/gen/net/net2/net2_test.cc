/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * net2: two members of ONE kernel source (inst_cv_kernel.cc, the instance-generic 1x1 conv) with different shapes in
 * ONE program on ONE partition: layer 13 (member L13, 128 -> 64, 80x80) and layer 59 (member L59, 256 -> 128, 40x40).
 * The members are textual copies made by net_member.py (gen/net/L13, gen/net/L59; prefixed macros, defines at the
 * top of each copy, prefixed data headers). Launch order 13, 59, 13, 59, ... (each launch a group of INST_N images
 * on the member's own P8 batch buffers, in place, #pragma aie_layout), then repeats (13 13 59 59 ...).
 * Checked after EVERY launch: every byte of the four batch buffers (the launched member's output interiors against
 * the expected output; borders, pitch, partners, gaps, and the other member's buffers unchanged).
 * Test-only knobs stay --define values (same for both members): INST_N INST_PASSES INST_COL0 INST_ROW0 INST_ROW1
 * INST_ROT_STEP INST_GAP INST_MESH is per member (prefixed, in the copies).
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
#include "L59_inst_data.h"
#include "L59_inst_params.h"
#include "L59_inst_cv_kernel.cc"

#if L13_INST_CB != L13_INST_D_CB || L13_INST_CO != L13_INST_D_CO || L13_INST_NR != L13_INST_D_NR || L13_INST_W != L13_INST_D_W || L13_INST_ACT != L13_INST_D_ACT
#error "L13: the --define geometry differs from the layer data"
#endif
#if L59_INST_CB != L59_INST_D_CB || L59_INST_CO != L59_INST_D_CO || L59_INST_NR != L59_INST_D_NR || L59_INST_W != L59_INST_D_W || L59_INST_ACT != L59_INST_D_ACT
#error "L59: the --define geometry differs from the layer data"
#endif

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
void __Runtime_ctrl_high_throughput_enable(int on);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h" /* static inline aiehlc_plan_arrange_layer_inst_L13 / _L59 (one header for both kernels) */
#else
void aiehlc_plan_arrange_layer_inst_L13(int arg, const void *src, void *dst);
void aiehlc_plan_arrange_layer_inst_L59(int arg, const void *src, void *dst);
#endif

#define NET_M 2
typedef struct {
    int layer, CB, CO, NR, W, IPX, PITCH, PLANE, ZP_IN, ZP_OUT, WBLK;
    const int8_t *wdata, *xdata, *refdata;
    int8_t *w, *P, *Q, *eP, *eQ; /* device buffers and expected states */
    long SP;                     /* image stride of P and Q */
} Mem;
static Mem M[NET_M];

static void geo13(Mem *m) {
    m->layer = L13_INST_LAYER, m->CB = L13_INST_CB, m->CO = L13_INST_CO, m->NR = L13_INST_NR, m->W = L13_INST_W;
    m->IPX = L13_INST_IPX, m->PITCH = L13_INST_PITCH, m->PLANE = L13_INST_PLANE, m->ZP_IN = L13_INST_ZP_IN;
    m->ZP_OUT = L13_INST_ZP_OUT, m->WBLK = L13_INST_WBLK;
    m->wdata = L13_inst_w, m->xdata = L13_inst_x, m->refdata = L13_inst_ref;
}
static void geo59(Mem *m) {
    m->layer = L59_INST_LAYER, m->CB = L59_INST_CB, m->CO = L59_INST_CO, m->NR = L59_INST_NR, m->W = L59_INST_W;
    m->IPX = L59_INST_IPX, m->PITCH = L59_INST_PITCH, m->PLANE = L59_INST_PLANE, m->ZP_IN = L59_INST_ZP_IN;
    m->ZP_OUT = L59_INST_ZP_OUT, m->WBLK = L59_INST_WBLK;
    m->wdata = L59_inst_w, m->xdata = L59_inst_x, m->refdata = L59_inst_ref;
}

/* one member's launch on its own partition mesh (same columns for both members) */
static void run_m(int k, int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    /* one column more on the left: the control spine (control_plan_op_control_packet); the data plane stays on COL0.. */
    aieMesh mesh = device.partition({INST_COL0 - 1, INST_COL0 + INST_MESH - 1, INST_ROW0, INST_ROW1}, INST_MESH, INST_MESH);
    if (k == 0)
        layer_inst_L13<<<mesh>>>(x, M[0].w, z);
    else
        layer_inst_L59<<<mesh>>>(x, M[1].w, z);
}

static int rowmap(int rot, int r, int nr) { return (r + INST_ROT_STEP * rot) % nr; }

/* one P8 image of member m: `planes` planes of value zp, then planes [p0, p1) of src, interior rows rotated by rot */
static void fill(const Mem *m, int8_t *img, long planes, int zp, const int8_t *src, long p0, long p1, int rot) {
    memset(img, zp, planes * m->PLANE);
    for (long q = p0; q < p1; q++)
        for (long r = 0; r < m->NR; r++)
            memcpy(img + q * m->PLANE + (1 + r) * m->PITCH + 8,
                   src + q * m->PLANE + (1 + rowmap(rot, r, m->NR)) * m->PITCH + 8, m->IPX);
}

static void poison(const Mem *m, int8_t *img, long p0, long p1, int v) {
    for (long q = p0; q < p1; q++)
        for (long r = 0; r < m->NR; r++)
            memset(img + q * m->PLANE + (1 + r) * m->PITCH + 8, v, m->IPX);
}

/* differing bytes of n images (stride s): interior of the first `planes` planes against everything else */
static void cmp(const Mem *m, const int8_t *got, const int8_t *want, long s, long n, long planes, long *bin, long *bout) {
    for (long b = 0; b < n * s; b++) {
        if (got[b] == want[b])
            continue;
        const long o = b % s, rr = o % m->PLANE / m->PITCH, px = o % m->PITCH / 8;
        const int interior = o < planes * m->PLANE && rr >= 1 && rr <= m->NR && px >= 1 && px <= m->W;
        ++*(interior ? bin : bout);
    }
}

static void setup(int k) {
    Mem *m = &M[k];
    if (k == 0)
        geo13(m);
    else
        geo59(m);
    m->SP = (long)m->CB * m->PLANE + INST_GAP;
    m->w = (int8_t *)__Runtime_alloc_uncached((size_t)INST_MESH * m->WBLK);
    if (k == 0)
        aiehlc_plan_arrange_layer_inst_L13(1, m->wdata, m->w);
    else
        aiehlc_plan_arrange_layer_inst_L59(1, m->wdata, m->w);
    m->P = (int8_t *)__Runtime_alloc_uncached((size_t)INST_N * m->SP);
    m->Q = (int8_t *)__Runtime_alloc_uncached((size_t)INST_N * m->SP);
    m->eP = (int8_t *)malloc((size_t)INST_N * m->SP);
    m->eQ = (int8_t *)malloc((size_t)INST_N * m->SP);
    if (!m->P || !m->Q || !m->eP || !m->eQ) {
        printf("GOLDEN FAIL: out of memory (member %d)\n", m->layer);
        exit(1);
    }
    memset(m->eP, 0x5A, (size_t)INST_N * m->SP), memset(m->eQ, 0x5A, (size_t)INST_N * m->SP);
    for (int i = 0; i < INST_N; i++) {
        int8_t *p = m->eP + i * m->SP, *q = m->eQ + i * m->SP;
        fill(m, p, m->CB, m->ZP_IN, m->xdata, 0, m->CB, i);
        fill(m, q, m->CB, m->ZP_OUT, m->xdata, m->CO, m->CB, i); /* concat partner: planes CO..CB-1 */
        fill(m, q, 0, 0, m->refdata, 0, m->CO, i);              /* expected output: planes 0..CO-1 */
    }
    memcpy(m->P, m->eP, (size_t)INST_N * m->SP), memcpy(m->Q, m->eQ, (size_t)INST_N * m->SP);
}

/* differing bytes of the buffers of both members after a launch of member k over n images: member k's buffers over
   the n images it launched, the other member's over all INST_N (its images are unchanged by this launch) */
static long check_all(long bad[NET_M][2], int k, int n) {
    long tot = 0;
    for (int j = 0; j < NET_M; j++) {
        Mem *m = &M[j];
        const int ni = j == k ? n : INST_N;
        bad[j][0] = bad[j][1] = 0;
        long pi = 0, po = 0, qi = 0, qo = 0;
        cmp(m, m->P, m->eP, m->SP, ni, m->CB, &pi, &po);
        cmp(m, m->Q, m->eQ, m->SP, ni, m->CB, &qi, &qo);
        bad[j][0] = pi + po, bad[j][1] = qi + qo;
        tot += bad[j][0] + bad[j][1];
    }
    return tot;
}

static XTime g_t0, g_t1;
static long g_bad_of[NET_M]; /* differing bytes seen after the launches of each member */

/* one launch of member k over INST_N images (group), then every byte of every buffer checked */
static double launch(int k, int n) {
    Mem *m = &M[k];
    for (int i = 0; i < n; i++)
        poison(m, m->Q + i * m->SP, 0, m->CO, 0x55 + (i & 3));
    XTime_GetTime(&g_t0);
    if (n > 1)
        __Runtime_plan_image_group(n);
    run_m(k, m->P, m->Q);
    if (n > 1)
        __Runtime_plan_image_group(0);
    XTime_GetTime(&g_t1);
    long bad[NET_M][2];
    const long b = check_all(bad, k, n);
    g_bad_of[k] += bad[k][0] + bad[k][1];
    if (b)
        printf("[net2] after member %d: bad bytes L13 P %ld Q %ld, L59 P %ld Q %ld\n", M[k].layer, bad[0][0], bad[0][1],
               bad[1][0], bad[1][1]);
    return 1e6 * (double)(g_t1 - g_t0) / COUNTS_PER_SECOND;
}

int main() {
    __Runtime_ctrl_high_throughput_enable(1); /* AIE2PS control packets: before the device init (as prog6_test.cc) */
    setup(0);
    setup(1);
    long fail = 0;
    /* plain launches (image 0): load the programs, set each plan up */
    for (int k = 0; k < NET_M; k++) {
        const double us = launch(k, 1);
        printf("[net2] plain launch layer %d: %.1f us\n", M[k].layer, us);
    }
    for (int k = 0; k < NET_M; k++) {
        __Runtime_plan_image_buffer(M[k].P, (size_t)M[k].SP);
        __Runtime_plan_image_buffer(M[k].Q, (size_t)M[k].SP);
    }
    /* kind [0] after a switch (previous launch was the other member), [1] repeat */
    double sum[2][NET_M] = {{0}}, mx[2][NET_M] = {{0}};
    int cnt[2][NET_M] = {{0}};
    int prev = 1; /* the last plain launch was member 59 */
    int launches = 0;
    /* phase A: 13 59 13 59 ... (every launch after a switch); phase B: 13 13 59 59 (half are repeats) */
    for (int ph = 0; ph < 2; ph++)
        for (int r = 0; r < INST_PASSES; r++) {
            for (int j = 0; j < 4; j++) {
                const int k = ph == 0 ? j % 2 : (j < 2 ? 0 : 1);
                const int kind = (k == prev) ? 1 : 0;
                const double us = launch(k, INST_N);
                launches++;
                if (r > 0) /* round 0 of each phase is kept out of the means */
                    sum[kind][k] += us, cnt[kind][k]++, mx[kind][k] = us > mx[kind][k] ? us : mx[kind][k];
                printf("[net2] phase %c round %d layer %d (%s): %.1f us per group, %.2f us per image, bad so far %ld\n",
                       'A' + ph, r, M[k].layer, kind ? "repeat" : "after switch", us, us / INST_N, g_bad_of[k]);
                prev = k;
            }
        }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    for (int k = 0; k < NET_M; k++) {
        for (int kind = 0; kind < 2; kind++)
            if (cnt[kind][k])
                printf("PERF SUMMARY net2 layer=%d N=%d (%s): %.1f us per image (group %.1f us, max %.1f us, %d launches)\n",
                       M[k].layer, INST_N, kind ? "repeat" : "after switch", sum[kind][k] / cnt[kind][k] / INST_N,
                       sum[kind][k] / cnt[kind][k], mx[kind][k], cnt[kind][k]);
        if (cnt[0][k] && cnt[1][k])
            printf("PERF SWITCH net2 layer=%d: %.1f us per group (after switch - repeat)\n", M[k].layer,
                   sum[0][k] / cnt[0][k] - sum[1][k] / cnt[1][k]);
    }
    for (int k = 0; k < NET_M; k++) {
        printf("GOLDEN %s: net2 layer %d (member %s) every byte of P / Q checked after each of %d launches\n",
               g_bad_of[k] ? "FAIL" : "PASS", M[k].layer, k == 0 ? "L13" : "L59", launches / NET_M + 1);
        fail += g_bad_of[k];
    }
    printf("GOLDEN %s: net2 layers 13 and 59 in one program, %d launches of %d images\n", fail ? "FAIL" : "PASS",
           launches, INST_N);
    return fail ? 1 : 0;
}
