/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * prog6: six generated YOLO layers of different kinds in ONE program on ONE partition (columns P6_COL0 .. + 3),
 * launched in the order A B C D F E A B ... (p6_order: the members of one core program next to each other), each
 * launch a group of P6_N images in place on the engine's P8 batch buffers (#pragma aie_layout,
 * __Runtime_plan_image_group). The members (kernel files as in their standalone tests):
 *   A layer 59  conv 1x1      p8_cv_r_kernel.cc  layer_p8    P [n][32][42][48][8] -> Q planes 0..15
 *   B layer 43  conv 1x1 wide p8w_kernel.cc      layer_p8w   X [n][64][22][24][8] -> Z planes 0..31
 *   C layer 117 conv 3x3      p8c3_pn_kernel.cc  layer_p8c3  [n][8][22][24][8] -> [n][8][22][24][8]
 *   D layer 57  upsample 2x   p8up_kernel.cc     layer_up    [n][128][22][24][8] planes 64.. -> [n][128][42][48][8]
 *   E layer 99  depthwise 3x3 p8dw_s1_kernel.cc  layer_p8dw  [n][32][82][88][8] -> same geometry
 *   F layer 44  max pool 5x5  p8pl_kernel.cc     layer_p8pl  [n][128][22][24][8] planes 0..31 -> planes 32..63
 * Sequence: one plain launch of each (image 0; loads the programs, sets every plan up), then P6_ROUNDS rounds of
 * the order (every launch after a switch), then P6_REPEAT rounds with each member twice (the second a repeat).
 * Checked after EVERY launch: every byte of all eleven batch buffers (the launched layer's output interiors against
 * the expected output; borders, pitch padding, partner planes, the gaps between images, the inputs and every other
 * layer's output unchanged); the launched layer's output interiors are poisoned before it.
 * Build (core programs grouped by port count and program memory; the groups are build options):
 *   AIEHLC_PLAN_INPLACE=1 AIEHLC_DM_MIN_STACK=2048
 *   AIEHLC_SINGLE_ELF_GROUPS="layer_p8,layer_p8w;layer_p8c3;layer_up,layer_p8pl;layer_p8dw" \
 *   build.sh <name> app/kernelonly/yolo/gen/prog6_test.cc --single-elf --define S1_LUTOUT=1
 *     --define S1_LUTJOIN=1 --define S1_RING3=1 --define S1_CW64=1 --define S1_SHUF=1
 * --define P6_PROF=1: the runtime's launch sub-timers per member and launch kind (as prog2_test.cc).
 * --define P6_CTRL=0: core programs loaded over the config bus (MMIO, ~0.64 us per word per tile: 75-155 ms per
 * load). Default 1: over the control-packet plane -- the partition gets one more column on the left (P6_COL0 - 1,
 * the control spine; the data plane stays on P6_COL0 .. + 3) and a load is ONE broadcast packet stream that writes
 * the same image into all 16 cores (program memory + initialized data; port buffers are not written).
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
#ifndef P6_COL0
#define P6_COL0 7
#endif
#ifndef P6_CTRL
#define P6_CTRL 1
#endif
#if P6_CTRL
#pragma control_plan_op_control_packet
#pragma control_packet_mode(aot)
#define P6_PCOL0 (P6_COL0 - 1) /* + the control spine column */
#else
#define P6_PCOL0 P6_COL0
#endif
#ifndef P6_N
#define P6_N 20
#endif
#ifndef P6_ROUNDS
#define P6_ROUNDS 3
#endif
#ifndef P6_REPEAT
#define P6_REPEAT 1
#endif

#include "c3_data.h"       // c3_w: layer 117's packed weights
#include "cv2_data.h"      // cv2_w: layer 59's packed weights
#include "dwg_data.h"      // dwg_xs / dwg_ref: 4 inputs of layer 99 with their reference outputs
#include "p8_chain_data.h" // p8_in / p8_ref1: layer 59
#include "p8c3_data.h"     // p8c3_in / p8c3_ref: 20 images of layer 117
#include "p8pl_data.h"     // p8pl_x0 / p8pl_crc: layer 44
#include "p8w_data.h"      // p8w_in / p8w_ref / p8w_w: layer 43
#include "p8_cv_r_kernel.cc"
#include "p8w_kernel.cc"
#include "p8c3_pn_kernel.cc"
#include "p8up_kernel.cc"
#include "p8dw_s1_kernel.cc"
#include "p8pl_kernel.cc"

void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
unsigned __Runtime_plan_reloads(void);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange_layer_p8(int arg, const void *src, void *dst);
void aiehlc_plan_arrange_layer_p8w(int arg, const void *src, void *dst);
void aiehlc_plan_arrange_layer_p8c3(int arg, const void *src, void *dst);
#endif
#if defined(P6_PROF) && P6_PROF
void __Runtime_launch_prof_enable(int on);
int __Runtime_launch_prof_get(unsigned long long *ticks, unsigned int *calls, int n);
void __Runtime_host_split_wait_ticks(unsigned long long *ticks, unsigned int *calls);
#define P6_NC 15 /* the runtime's 14 categories + the wait for the array */
static void p6_prof_now(unsigned long long *t) {
    unsigned int c[P6_NC];
    __Runtime_launch_prof_get(t, c, P6_NC - 1);
    __Runtime_host_split_wait_ticks(&t[P6_NC - 1], c);
}
#endif

#define P6_K 6
static const char *const p6_name[P6_K] = {"59 conv1x1", "43 wide1x1", "117 conv3x3", "57 up", "99 dw", "44 pool"};
static const int p6_layer[P6_K] = {59, 43, 117, 57, 99, 44};
/* launch order: the members of one core program next to each other (pool before dw: up + pool share one) */
#ifndef P6_ROT /* --define P6_ROT=r: start the order at its r-th member (which member follows a program load) */
#define P6_ROT 0
#endif
static const int p6_base_order[P6_K] = {0, 1, 2, 3, 5, 4};
static int p6_order[P6_K];
#define P6_GUARD 16384L
#define P6_STRIDE(b) (((b) + 2 * P6_GUARD + 63) & ~63L) /* the engine's image stride */

/* ---- A: layer 59 (p8_chain_r_test.cc) ---- */
#define A_PLANE 16128L
#define A_S (32 * A_PLANE + 4096L)
#define A_ROT(i, r) (((r) + 7 * (i)) % 40)
static void a_fill(int8_t *img, long planes, int zp, const int8_t *src, long p0, long p1, int rot) {
    memset(img, zp, planes * A_PLANE);
    for (long q = p0; q < p1; q++)
        for (long r = 0; r < 40; r++)
            memcpy(img + q * A_PLANE + (1 + r) * 384 + 8, src + q * A_PLANE + (1 + A_ROT(rot, r)) * 384 + 8, 320);
}
static void a_poison(int8_t *img, int v) {
    for (long q = 0; q < 16; q++)
        for (long r = 0; r < 40; r++)
            memset(img + q * A_PLANE + (1 + r) * 384 + 8, v, 320);
}
/* ---- B: layer 43 (p8w_test.cc) ---- */
#define B_PLANE 4224L
#define B_SI P6_STRIDE(64 * B_PLANE)
#define B_SO P6_STRIDE(128 * B_PLANE)
#define B_ROT(i, r) (((r) + 3 * (i)) % 20)
static void b_make_in(int8_t *img, int i) {
    memset(img, 0x5A, B_SI);
    memset(img, -121, 64 * B_PLANE);
    for (long q = 0; q < 64; q++)
        for (long r = 0; r < 20; r++)
            memcpy(img + q * B_PLANE + (1 + r) * 192 + 8, p8w_in + q * B_PLANE + (1 + B_ROT(i, r)) * 192 + 8, 160);
}
static void b_make_out(int8_t *img, int i) {
    memset(img, 0x5A, B_SO);
    for (long q = 0; q < 128; q++)
        memset(img + q * B_PLANE, q < 32 ? -2 : (int)(0x33 + q), B_PLANE);
    for (long q = 0; q < 32; q++)
        for (long r = 0; r < 20; r++)
            memcpy(img + q * B_PLANE + (1 + r) * 192 + 8, p8w_ref + q * B_PLANE + (1 + B_ROT(i, r)) * 192 + 8, 160);
}
static void b_poison(int8_t *img, int v) {
    for (long q = 0; q < 32; q++)
        for (long r = 0; r < 20; r++)
            memset(img + q * B_PLANE + (1 + r) * 192 + 8, v, 160);
}
/* ---- C: layer 117 (p8c3_test.cc) ---- */
#define C_IMG (8 * 4224L)
#define C_S P6_STRIDE(C_IMG)
static void c_make(int8_t *dst, const int8_t *img) {
    memcpy(dst, img, C_IMG);
    memset(dst + C_IMG, 0x5A, C_S - C_IMG);
}
static void c_poison(int8_t *img, int v) {
    for (long q = 0; q < 8; q++)
        for (long r = 0; r < 20; r++)
            memset(img + q * 4224L + (1 + r) * 192 + 8, v, 160);
}
/* ---- D: layer 57 upsample (p8up_test.cc) ---- */
#define D_XB 540672L
#define D_ZB 2064384L
#define D_SX P6_STRIDE(D_XB)
#define D_SZ P6_STRIDE(D_ZB)
static uint32_t s_rng = 12345u;
static int8_t p6_rand(void) { return (int8_t)((s_rng = s_rng * 1664525u + 1013904223u) >> 24); }
static void d_fill(int8_t *x, int8_t *z) {
    memset(x, -119, D_XB), memset(x + D_XB, 0x5A, D_SX - D_XB);
    memset(z, -119, D_ZB), memset(z + D_ZB, 0x5A, D_SZ - D_ZB);
    for (long q = 0; q < 128; q++)
        for (long r = 1; r <= 20; r++)
            for (long b = 0; b < P8U_IROW; b++)
                x[q * P8U_IPL + r * 192 + 8 + b] = p6_rand();
    for (long q = 0; q < 128; q++)
        for (long y = 0; y < 40; y++)
            for (long px = 0; px < 40; px++)
                for (long c = 0; c < 8; c++)
                    z[q * P8U_OPL + (1 + y) * 384 + (1 + px) * 8 + c] =
                        q < 64 ? x[(64 + q) * P8U_IPL + (1 + y / 2) * 192 + (1 + px / 2) * 8 + c] : p6_rand();
}
static void d_poison(int8_t *z, int v) {
    for (long q = 0; q < 64; q++)
        for (long y = 1; y <= 40; y++)
            memset(z + q * P8U_OPL + y * 384 + 8, v, P8U_OROW);
}
/* ---- E: layer 99 depthwise (p8dw_s1_test.cc) ---- */
#define E_PL 57728L
#define E_B (32 * E_PL)
#define E_S P6_STRIDE(E_B)
#define E_IN (16 * 82 * 1408L)
#define E_OUT (16 * 80 * 1280L)
#define E_K(i) (((i) + (i) / 4) % 4)
static void e_fill(int i, int8_t *x, int8_t *z) {
    const int8_t *xs = dwg_xs + E_K(i) * E_IN, *ref = dwg_ref + E_K(i) * E_OUT;
    memset(x + E_B, 0x5A, E_S - E_B);
    memset(z, -120, E_B), memset(z + E_B, 0x5A, E_S - E_B);
    for (long p = 0; p < 32; p++) {
        for (long R = 0; R < 82; R++)
            memcpy(x + p * E_PL + R * 704, xs + ((p / 2) * 82 + R) * 1408 + (p % 2) * 704, 704);
        for (long r = 0; r < 80; r++)
            memcpy(z + p * E_PL + (r + 1) * 704 + 8, ref + ((p / 2) * 80 + r) * 1280 + (p % 2) * 640, 640);
    }
}
static void e_poison(int8_t *z, int v) {
    for (long p = 0; p < 32; p++)
        for (long r = 1; r <= 80; r++)
            memset(z + p * E_PL + r * 704 + 8, v, 640);
}
/* ---- F: layer 44 max pool (p8pl_test.cc) ---- */
#define F_XB 540672L
#define F_S P6_STRIDE(F_XB)
static void f_make(int i, int8_t *img) {
    const int8_t *base = (const int8_t *)p8pl_x0;
    const int dcb = (5 * i) % P8PL_CB, dy = (7 * i) % P8PL_H, dx = (11 * i) % P8PL_H;
    memset(img, -2, F_XB), memset(img + F_XB, 0x5A, F_S - F_XB);
    for (int q = 0; q < 32; q++)
        for (int y = 0; y < P8PL_H; y++)
            for (int x = 0; x < P8PL_H; x++)
                memcpy(img + q * 4224L + (y + 1) * 192 + (x + 1) * 8,
                       base + ((q + dcb) % P8PL_CB) * 4224L + ((y + dy) % P8PL_H + 1) * 192 +
                           ((x + dx) % P8PL_H + 1) * 8,
                       8);
    for (int q = 32; q < 128; q++)
        for (int y = 0; y < P8PL_H; y++)
            for (int x = 0; x < P8PL_H; x++)
                for (int c = 0; c < 8; c++)
                    img[q * 4224L + (y + 1) * 192 + (x + 1) * 8 + c] = p6_rand();
}
/* the expected image: the input with the output planes' interiors := clipped max pool of planes 0..31 */
static void f_expect(const int8_t *pre, int8_t *dst) {
    memcpy(dst, pre, F_S);
    const int h = P8PL_HALF;
    for (int cb = 0; cb < P8PL_CB; cb++)
        for (int y = 0; y < P8PL_H; y++)
            for (int px = 0; px < P8PL_H; px++)
                for (int c = 0; c < 8; c++) {
                    int m = -128;
                    for (int yy = y - h; yy <= y + h; yy++)
                        for (int xx = px - h; xx <= px + h; xx++)
                            if (yy >= 0 && yy < P8PL_H && xx >= 0 && xx < P8PL_H) {
                                const int v = pre[cb * 4224L + ((yy + 1) * 24 + xx + 1) * 8 + c];
                                m = v > m ? v : m;
                            }
                    dst[(P8PL_OUT_PLANE + cb) * 4224L + ((y + 1) * 24 + px + 1) * 8 + c] = (int8_t)m;
                }
}
static void f_poison(int8_t *img, int v) {
    for (int q = 0; q < P8PL_CB; q++)
        for (int y = 0; y < P8PL_H; y++)
            memset(img + (P8PL_OUT_PLANE + q) * 4224L + (y + 1) * 192 + 8, v, P8PL_ROW);
}

/* ---- the buffers: [member] input / output (pool: one buffer), their image strides and expected states ---- */
static int8_t *g_in[P6_K], *g_out[P6_K], *g_ein[P6_K], *g_eout[P6_K];
static long g_sin[P6_K], g_sout[P6_K];
static int8_t *g_wa, *g_wb, *g_wc;

static void p6_run(int k, int8_t *x, int8_t *z) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({P6_PCOL0, P6_COL0 + 3, 0, 6}, 4, 4);
    if (k == 0)
        layer_p8<<<mesh>>>(x, g_wa, z);
    else if (k == 1)
        layer_p8w<<<mesh>>>(x, g_wb, z);
    else if (k == 2)
        layer_p8c3<<<mesh>>>(x, g_wc, z);
    else if (k == 3)
        layer_up<<<mesh>>>(x, z);
    else if (k == 4)
        layer_p8dw<<<mesh>>>(x, z);
    else
        layer_p8pl<<<mesh>>>(x, z);
}

static void p6_poison(int k, int8_t *img, int v) {
    if (k == 0)
        a_poison(img, v);
    else if (k == 1)
        b_poison(img, v);
    else if (k == 2)
        c_poison(img, v);
    else if (k == 3)
        d_poison(img, v);
    else if (k == 4)
        e_poison(img, v);
    else
        f_poison(img, v);
}

/* differing bytes of n images at stride s (memcmp per image first: the buffers are uncached) */
static long g_first_bad; /* the first differing byte of the last p6_cmp that found one (image * s + offset) */
static long p6_cmp(const int8_t *got, const int8_t *want, long s, long n) {
    long bad = 0;
    for (long i = 0; i < n; i++) {
        if (!memcmp(got + i * s, want + i * s, (size_t)s))
            continue;
        for (long b = i * s; b < (i + 1) * s; b++)
            if (got[b] != want[b]) {
                if (!bad)
                    g_first_bad = b;
                bad++;
            }
    }
    return bad;
}

static XTime g_lt0, g_lt1;
/* one launch of member k over n images (n == 1: a plain launch), then every byte of every buffer checked */
static long p6_launch(int k, int n, double *us) {
    for (int i = 0; i < n; i++)
        p6_poison(k, g_out[k] + i * g_sout[k], 0x55 + (i & 3));
    XTime t0, t1;
    XTime_GetTime(&t0);
    if (n > 1)
        __Runtime_plan_image_group(n);
    p6_run(k, g_in[k], g_out[k]);
    if (n > 1)
        __Runtime_plan_image_group(0);
    XTime_GetTime(&t1);
    g_lt0 = t0, g_lt1 = t1;
    *us = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND;
    long bad = 0;
    for (int m = 0; m < P6_K; m++) {
        const long bi = g_in[m] == g_out[m] ? 0 : p6_cmp(g_in[m], g_ein[m], g_sin[m], P6_N);
        const long bo = p6_cmp(g_out[m], g_eout[m], g_sout[m], P6_N);
        if (bi || bo)
            printf("[prog6] after layer %d n=%d: layer %d buffers bad bytes in %ld out %ld (last bad buffer: first at "
                   "image %ld offset %ld)\n",
                   p6_layer[k], n, p6_layer[m], bi, bo, g_first_bad / (bo ? g_sout[m] : g_sin[m]),
                   g_first_bad % (bo ? g_sout[m] : g_sin[m]));
        bad += bi + bo;
    }
    return bad;
}

static int p6_alloc(int k, long sin, long sout, int same) {
    g_sin[k] = sin, g_sout[k] = sout;
    g_in[k] = (int8_t *)__Runtime_alloc_uncached((size_t)P6_N * sin);
    g_ein[k] = (int8_t *)malloc((size_t)P6_N * sin);
    g_out[k] = same ? g_in[k] : (int8_t *)__Runtime_alloc_uncached((size_t)P6_N * sout);
    g_eout[k] = same ? g_ein[k] : (int8_t *)malloc((size_t)P6_N * sout);
    return g_in[k] && g_ein[k] && g_out[k] && g_eout[k];
}

/* weights arranged once per member (as each standalone test) */
static void p6_weights(void) {
    g_wa = (int8_t *)__Runtime_alloc_uncached((size_t)4 * 8192 * 4);
    aiehlc_plan_arrange_layer_p8(1, cv2_w, g_wa);
    int8_t *wrep = (int8_t *)malloc((size_t)4 * P8W_WN * 4096);
    for (int pm = 0; pm < 4; pm++)
        for (int r = 0; r < P8W_WN / 8; r++)
            for (int j = 0; j < 8; j++)
                memcpy(wrep + ((long)pm * P8W_WN + r * 8 + j) * 4096, &p8w_w[(pm * 8 + j) * 4096], 4096);
    g_wb = (int8_t *)__Runtime_alloc_uncached((size_t)4 * P8W_WN * 4096);
    aiehlc_plan_arrange_layer_p8w(1, wrep, g_wb);
    free(wrep);
    g_wc = (int8_t *)__Runtime_alloc_uncached((size_t)sizeof(c3_w) * 4);
    aiehlc_plan_arrange_layer_p8c3(1, c3_w, g_wc);
}

/* every buffer's expected state (the layer's output = its expected output) and its device copy */
static int p6_data(void) {
    if (!p6_alloc(0, A_S, A_S, 0) || !p6_alloc(1, B_SI, B_SO, 0) || !p6_alloc(2, C_S, C_S, 0) ||
        !p6_alloc(3, D_SX, D_SZ, 0) || !p6_alloc(4, E_S, E_S, 0) || !p6_alloc(5, F_S, F_S, 1))
        return 0;
    memset(g_ein[0], 0x5A, (size_t)P6_N * A_S), memset(g_eout[0], 0x5A, (size_t)P6_N * A_S);
    for (int i = 0; i < P6_N; i++) {
        a_fill(g_ein[0] + i * A_S, 32, P8_ZP_IN, p8_in, 0, 32, i);
        a_fill(g_eout[0] + i * A_S, 32, P8_ZP_OUT, p8_in, 16, 32, i); /* concat partner: planes 16..31 */
        a_fill(g_eout[0] + i * A_S, 0, 0, p8_ref1, 0, 16, i);         /* expected layer-59 output: planes 0..15 */
        b_make_in(g_ein[1] + i * B_SI, i);
        b_make_out(g_eout[1] + i * B_SO, i);
        c_make(g_ein[2] + i * C_S, p8c3_in + (long)i * C_IMG);
        c_make(g_eout[2] + i * C_S, p8c3_ref + (long)i * C_IMG);
        d_fill(g_ein[3] + i * D_SX, g_eout[3] + i * D_SZ);
        e_fill(i, g_ein[4] + i * E_S, g_eout[4] + i * E_S);
        int8_t *pre = (int8_t *)malloc((size_t)F_S);
        if (!pre)
            return 0;
        f_make(i, pre);
        f_expect(pre, g_ein[5] + i * F_S);
        free(pre);
    }
    for (int k = 0; k < P6_K; k++) {
        memcpy(g_in[k], g_ein[k], (size_t)P6_N * g_sin[k]);
        if (g_out[k] != g_in[k])
            memcpy(g_out[k], g_eout[k], (size_t)P6_N * g_sout[k]);
    }
    return 1;
}

#if P6_CTRL
void __Runtime_ctrl_high_throughput_enable(int on);
#endif
int main() {
#if P6_CTRL
    __Runtime_ctrl_high_throughput_enable(1); /* AIE2PS control packets: before the device init (conv2dstem.cc) */
#endif
    for (int o = 0; o < P6_K; o++)
        p6_order[o] = p6_base_order[(o + P6_ROT) % P6_K];
    p6_weights();
    if (!p6_data()) {
        printf("GOLDEN FAIL: out of memory\n");
        return 1;
    }
    long fail = 0;
    double us;
    for (int o = 0; o < P6_K; o++) { /* plain launches: load the programs and set each plan up (image 0) */
        const int k = p6_order[o];
        const unsigned r0 = __Runtime_plan_reloads();
        const long b = p6_launch(k, 1, &us);
        fail += b;
        printf("[prog6] plain launch layer %d: %.1f us, core program loads %u, %s\n", p6_layer[k], us,
               __Runtime_plan_reloads() - r0, b ? "BAD" : "ok");
    }
    for (int k = 0; k < P6_K; k++) {
        __Runtime_plan_image_buffer(g_in[k], (size_t)g_sin[k]);
        if (g_out[k] != g_in[k])
            __Runtime_plan_image_buffer(g_out[k], (size_t)g_sout[k]);
    }
    /* [kind][member]: kind 0 = after a switch (from the member before it in A..F), 1 = a repeat */
    double sum[2][P6_K], mx[2][P6_K];
    int cnt[2][P6_K];
    unsigned rel[2][P6_K];
    memset(sum, 0, sizeof sum), memset(mx, 0, sizeof mx), memset(cnt, 0, sizeof cnt), memset(rel, 0, sizeof rel);
#if defined(P6_PROF) && P6_PROF
    static double prof[2][P6_K][P6_NC];
    __Runtime_launch_prof_enable(1);
#endif
    int last = p6_order[P6_K - 1], launches = 0;
    for (int r = 0; r < P6_ROUNDS + P6_REPEAT; r++)
        for (int j = 0; j < (r < P6_ROUNDS ? P6_K : 2 * P6_K); j++) {
            const int k = p6_order[r < P6_ROUNDS ? j : j / 2], kind = k == last ? 1 : 0;
            const unsigned r0 = __Runtime_plan_reloads();
#if defined(P6_PROF) && P6_PROF
            unsigned long long q0[P6_NC], q1[P6_NC];
            p6_prof_now(q0);
#endif
            const long b = p6_launch(k, P6_N, &us);
#if defined(P6_PROF) && P6_PROF
            p6_prof_now(q1);
            if (r > 0 || kind)
                for (int t = 0; t < P6_NC; t++)
                    prof[kind][k][t] += 1e6 * (double)(long long)(q1[t] - q0[t]) / COUNTS_PER_SECOND;
#endif
            const unsigned loads = __Runtime_plan_reloads() - r0;
            fail += b;
            launches++;
            printf("[prog6] round %d layer %d (%s): %.1f us per group, %.2f us per image, core program loads %u, %s\n",
                   r, p6_layer[k], kind ? "repeat" : "after switch", us, us / P6_N, loads, b ? "BAD" : "ok");
            if (r > 0 || kind) { /* round 0 is the first group of each member: kept out of the means */
                sum[kind][k] += us, cnt[kind][k]++, rel[kind][k] += loads;
                mx[kind][k] = us > mx[kind][k] ? us : mx[kind][k];
            }
            last = k;
        }
    __Runtime_plan_image_buffer(NULL, 0);
    double tot_sw = 0;
    for (int o = 0; o < P6_K; o++) {
        const int k = p6_order[o];
        for (int kind = 0; kind < 2; kind++)
            if (cnt[kind][k])
                printf("PERF SUMMARY prog6 layer %d (%s) %s: %.1f us per group of %d (max %.1f), %.2f us per image, "
                       "%.1f core program loads per group (%d groups)\n",
                       p6_layer[k], p6_name[k], kind ? "repeat" : "after switch", sum[kind][k] / cnt[kind][k], P6_N,
                       mx[kind][k], sum[kind][k] / cnt[kind][k] / P6_N, (double)rel[kind][k] / cnt[kind][k],
                       cnt[kind][k]);
        if (cnt[0][k] && cnt[1][k]) {
            const double sw = sum[0][k] / cnt[0][k] - sum[1][k] / cnt[1][k];
            tot_sw += sw;
            printf("PERF SWITCH prog6 %d -> %d: %.1f us (after switch - repeat)\n",
                   p6_layer[p6_order[(o + P6_K - 1) % P6_K]], p6_layer[k], sw);
        }
    }
    printf("PERF SWITCH prog6 one round of %d switches: %.1f us, %.2f us per image\n", P6_K, tot_sw, tot_sw / P6_N);
#if defined(P6_PROF) && P6_PROF
    static const char *pn[P6_NC] = {"elf", "route", "bdcfg", "cache", "start", "klog", "note",
                                    "lock", "chan", "mode", "go", "ctrl", "io", "prog", "wait_io"};
    for (int k = 0; k < P6_K; k++)
        for (int kind = 0; kind < 2; kind++)
            if (cnt[kind][k]) {
                printf("PROF prog6 layer %d %s (us per group; start includes wait_io):", p6_layer[k],
                       kind ? "repeat" : "after switch");
                double h = 0;
                for (int t = 0; t < P6_NC; t++) {
                    printf(" %s %.1f", pn[t], prof[kind][k][t] / cnt[kind][k]);
                    h += t < P6_NC - 1 ? prof[kind][k][t] : 0;
                }
                printf(" | not in a category %.1f\n", sum[kind][k] / cnt[kind][k] - h / cnt[kind][k]);
            }
#endif
    printf("GOLDEN %s: prog6 layers 59 43 117 57 99 44 on one partition, %d launch groups of %d images, every byte "
           "of all eleven batch buffers checked after each\n",
           fail ? "FAIL" : "PASS", launches, P6_N);
    return fail ? 1 : 0;
}
