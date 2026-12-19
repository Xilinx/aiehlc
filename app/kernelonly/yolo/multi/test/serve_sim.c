/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* The serving logic of ../serve/multi_serve.h on the build machine (test_serve.py compiles and runs this): the
 * launcher's context is stubbed, every instance is a thread that plays the program (the hooks in the order
 * multi_serve_hooks.py gives them, DMA polls between them, a "network" whose heads are a function of the image),
 * and main() is the host: it fills slots, checks every answer, runs a loop on the board with requests beside it,
 * then asks for the end.
 * Prints SIM PASS and returns 0 when every answer was the expected one. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MI_N 3
#define MI_BATCH 4
#define MI_RUN 7
#define MI_SERVE_SLOTS 10
#define SIM_H 6
#define SIM_W 20
#define MI_SERVE_IN_BYTES (SIM_H * SIM_W * 3)
#define SIM_HEADS 2
#define MI_SERVE_OUT_BYTES (2 * 4 * 5 * 8 + 1 * 2 * 3 * 8)
#define MI_SERVE_FILL_US 300
#define MI_ALIGN __attribute__((aligned(256)))
#define COUNTS_PER_SECOND 1000000000ULL
#define SIM_STEPS 9
#define SIM_FIRST_OUT 5

typedef uint64_t XTime;
typedef struct {
    volatile int alive;
} inst_t;
typedef struct {
    volatile uint64_t progress;
    unsigned long polls;
} MI_ALIGN inst_hot;
static inst_t g_i[MI_N];
static inst_hot g_hot[MI_N];
static XTime g_start;
static __thread int t_me = -1;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static __thread int t_depth;

static XTime now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (XTime)ts.tv_sec * 1000000000ULL + (XTime)ts.tv_nsec;
}
static double us_since(XTime t, XTime t0) { return 1e6 * (double)(int64_t)(t - t0) / COUNTS_PER_SECOND; }
static void publish(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static int me_inst(void) { return t_me; }
static void lk(void) {
    if (!t_depth++)
        pthread_mutex_lock(&g_mu);
}
static void unlk(void) {
    if (!--t_depth)
        pthread_mutex_unlock(&g_mu);
}
static void waiting(int k) { g_hot[k].progress = now(); }
static void sv_inst_end(int k);
static void inst_done(int k, int rc) {
    sv_inst_end(k);
    g_i[k].alive = 0;
    printf("SIM instance %d ended rc %d\n", k, rc);
    pthread_exit(NULL);
}

#include "../serve/multi_serve.h"

/* geometry of the program's buffers: padded planes, one border row and one border word before the interior */
#define IN_PITCH ((SIM_W + 2) * 8)
#define IN_PLANE ((SIM_H + 2) * IN_PITCH)
static const long g_hc[SIM_HEADS][3] = {{2, 4, 5}, {1, 2, 3}}; /* planes, h, w */
static int8_t g_in[MI_N][MI_BATCH][IN_PLANE];
static int8_t *g_out[MI_N][SIM_HEADS];
static long g_pl[SIM_HEADS], g_pitch[SIM_HEADS], g_stride[SIM_HEADS];

/* the "network": a head byte = position + a checksum of the image's P8 interior */
static uint8_t net_sum(const int8_t *img) {
    unsigned s = 0;
    for (int r = 0; r < SIM_H; r++)
        for (int x = 0; x < SIM_W * 8; x++)
            s = s * 31 + (uint8_t)img[(1 + r) * IN_PITCH + 8 + x];
    return (uint8_t)(s ^ (s >> 8) ^ (s >> 16));
}
static uint8_t rgb_sum(const uint8_t *rgb) { /* what the host expects for an image */
    unsigned s = 0;
    for (int p = 0; p < SIM_H * SIM_W; p++)
        for (int l = 0; l < 8; l++)
            s = s * 31 + (uint8_t)(l < 3 ? rgb[3 * p + l] ^ 0x80 : 0);
    return (uint8_t)(s ^ (s >> 8) ^ (s >> 16));
}
static uint8_t head_byte(uint8_t sum, int j, long i) { return (uint8_t)(sum + 7 * j + 3 * i); }

static void poll(int k, int n) { /* DMA polls of instance k, as poll_k of the launcher */
    for (int i = 0; i < n; i++) {
        g_hot[k].polls++;
        sv_slice(k);
    }
}

static void *instance(void *arg) {
    const int k = (int)(intptr_t)arg;
    t_me = k;
    multi_serve_buf in = {g_in[k][0], IN_PLANE, 1, IN_PLANE, IN_PITCH, SIM_H, SIM_W, 3, 1.0 / 255, -128},
                    out[SIM_HEADS];
    for (int j = 0; j < SIM_HEADS; j++)
        out[j] = (multi_serve_buf){g_out[k][j], g_stride[j], g_hc[j][0],         g_pl[j], g_pitch[j],
                                   g_hc[j][1],  g_hc[j][2],  8 * g_hc[j][0] - 4, 0.5,     -3};
    multi_serve_io(&in, out, SIM_HEADS, SIM_FIRST_OUT);
    for (int n; (n = multi_serve_pass()) > 0;) {
        uint8_t sum[MI_BATCH];
        for (int g = 0; g < SIM_STEPS; g++) {
            multi_serve_member(g);
            if (g == 0) /* the first member reads the image buffer */
                for (int i = 0; i < n; i++)
                    sum[i] = net_sum(g_in[k][i]);
            if (g == SIM_FIRST_OUT) /* the heads are written from here on */
                for (int j = 0; j < SIM_HEADS; j++)
                    for (int i = 0; i < n; i++)
                        for (long q = 0; q < g_hc[j][0]; q++)
                            for (long r = 0; r < g_hc[j][1]; r++)
                                for (long x = 0; x < g_hc[j][2] * 8; x++)
                                    g_out[k][j][i * g_stride[j] + q * g_pl[j] + (1 + r) * g_pitch[j] + 8 + x] =
                                        (int8_t)head_byte(sum[i], j, (q * g_hc[j][1] + r) * g_hc[j][2] * 8 + x);
            poll(k, (int)((g * 37 + k * 11 + g_hot[k].polls) %
                          (k ? 23 : 3))); /* instance 0 hardly polls: the copies at the hooks */
        }
        sv_pass_end(k);
    }
    sv_inst_end(k);
    g_i[k].alive = 0;
    return NULL;
}

static uint8_t g_rgb[MI_SERVE_SLOTS][MI_SERVE_IN_BYTES];
static void put_image(int slot, unsigned seed) {
    for (int i = 0; i < MI_SERVE_IN_BYTES; i++)
        g_rgb[slot][i] = (uint8_t)(seed = seed * 1103515245u + 12345u, seed >> 16);
    memcpy(nb_mailbox + YOLOM_IN_OFF(MI_SERVE_SLOTS) + (size_t)slot * MI_SERVE_IN_BYTES, g_rgb[slot],
           MI_SERVE_IN_BYTES);
}
static long check_slot(int slot) { /* wrong bytes of a slot's answer */
    const uint8_t *o =
        nb_mailbox + YOLOM_OUT_OFF(MI_SERVE_SLOTS, MI_SERVE_IN_BYTES) + (size_t)slot * MI_SERVE_OUT_BYTES;
    const uint8_t sum = rgb_sum(g_rgb[slot]);
    long bad = 0, off = 0;
    for (int j = 0; j < SIM_HEADS; j++) {
        const long n = g_hc[j][0] * g_hc[j][1] * g_hc[j][2] * 8;
        for (long i = 0; i < n; i++)
            bad += o[off + i] != head_byte(sum, j, i);
        off += n;
    }
    return bad;
}
/* a failed expectation: counted, and said */
#define EXPECT(cond, ...) ((cond) ? 0 : (printf("SIM wrong: " __VA_ARGS__), printf("\n"), 1))
static uint32_t state(int slot) { return __atomic_load_n(&sv_slot((uint32_t)slot)->state, __ATOMIC_ACQUIRE); }
static void set_ready(int slot, uint64_t id, uint32_t flags) {
    sv_slot((uint32_t)slot)->req_id = id, sv_slot((uint32_t)slot)->flags = flags;
    __atomic_store_n(&sv_slot((uint32_t)slot)->state, (uint32_t)YOLOM_READY, __ATOMIC_RELEASE);
}

int main(void) {
    pthread_t th[MI_N];
    long bad = 0, answers = 0;
    unsigned seed = 1, used = 0;
    g_start = now();
    for (int j = 0; j < SIM_HEADS; j++) {
        g_pitch[j] = (g_hc[j][2] + 3) * 8, g_pl[j] = (g_hc[j][1] + 2) * g_pitch[j],
        g_stride[j] = g_hc[j][0] * g_pl[j] + 64;
        for (int k = 0; k < MI_N; k++)
            g_out[k][j] = calloc((size_t)MI_BATCH, (size_t)g_stride[j]);
    }
    for (int k = 0; k < MI_N; k++) /* as the launcher: every instance is alive before the first one runs */
        g_i[k].alive = 1;
    for (int k = 0; k < MI_N; k++)
        pthread_create(&th[k], NULL, instance, (void *)(intptr_t)k);
    while (__atomic_load_n(&sv_hdr()->magic, __ATOMIC_ACQUIRE) != YOLOM_MAGIC)
        ;
    const yolom_hdr *h = sv_hdr();
    if (h->nslots != MI_SERVE_SLOTS || h->nheads != SIM_HEADS || h->heads[0].bytes != 2 * 4 * 5 * 8 ||
        h->heads[0].c != 12 || h->out_off != h->in_off + MI_SERVE_SLOTS * MI_SERVE_IN_BYTES || h->ninstances != MI_N ||
        h->batch != MI_BATCH)
        bad += EXPECT(0, "the header");
    for (int round = 0; round < 3000; round++) { /* requests of 1 .. all slots, new images every time */
        const int n = 1 + (int)(seed % MI_SERVE_SLOTS);
        for (int s = 0; s < n; s++)
            put_image(s, seed += 77);
        for (int s = 0; s < n; s++)
            set_ready(s, (uint64_t)round << 8 | (unsigned)s, 0);
        for (int s = 0; s < n; s++) {
            while (state(s) != YOLOM_DONE)
                if (state(s) == YOLOM_ERROR)
                    return printf("SIM FAIL: slot %d ERROR %u\n", s, sv_slot((uint32_t)s)->error), 1;
            const yolom_slot *sl = sv_slot((uint32_t)s);
            bad += EXPECT(check_slot(s) == 0, "round %d slot %d: %ld bytes of the answer", round, s, check_slot(s));
            bad += EXPECT(sl->req_id == ((uint64_t)round << 8 | (unsigned)s) && sl->instance < MI_N &&
                              sl->pass_images >= 1 && sl->pass_images <= MI_BATCH && sl->t_done_us >= sl->t_claim_us,
                          "round %d slot %d: req_id %llu, instance %u, %u images, claim %llu done %llu", round, s,
                          (unsigned long long)sl->req_id, sl->instance, sl->pass_images,
                          (unsigned long long)sl->t_claim_us, (unsigned long long)sl->t_done_us);
            used |= 1u << sl->instance;
            answers++;
        }
        for (int s = 0; s < n; s++)
            __atomic_store_n(&sv_slot((uint32_t)s)->state, (uint32_t)YOLOM_FREE, __ATOMIC_RELEASE);
    }
    const uint64_t done0 = h->images_done;
    const int nloop = MI_SERVE_SLOTS - 2;
    for (int s = 0; s < nloop; s++) /* the loop on the board: no host traffic */
        put_image(s, seed += 77), set_ready(s, (uint64_t)s, YOLOM_F_KEEP | YOLOM_F_LOOP);
    for (int round = 0; round < 2000;
         round++) /* requests beside the loop: they are served, and before the loop's slots */
        for (int s = nloop; s < MI_SERVE_SLOTS; s++) {
            put_image(s, seed += 77);
            set_ready(s, 5, 0);
            while (state(s) != YOLOM_DONE)
                ;
            bad += EXPECT(check_slot(s) == 0, "request %d beside the loop, slot %d: %ld bytes of the answer", round, s,
                          check_slot(s));
            answers++;
            __atomic_store_n(&sv_slot((uint32_t)s)->state, (uint32_t)YOLOM_FREE, __ATOMIC_RELEASE);
        }
    while (__atomic_load_n(&h->images_done, __ATOMIC_ACQUIRE) < done0 + 20000)
        ;
    for (int s = 0; s < nloop; s++)
        __atomic_store_n(&sv_slot((uint32_t)s)->flags, (uint32_t)YOLOM_F_KEEP, __ATOMIC_RELEASE);
    for (int s = 0; s < nloop; s++) {
        while (state(s) != YOLOM_DONE)
            ;
        bad += EXPECT(check_slot(s) == 0 && sv_slot((uint32_t)s)->req_id == (uint64_t)s &&
                          sv_slot((uint32_t)s)->flags == YOLOM_F_KEEP,
                      "end of the loop, slot %d: %ld bytes of the answer, req_id %llu, flags %u", s, check_slot(s),
                      (unsigned long long)sv_slot((uint32_t)s)->req_id, sv_slot((uint32_t)s)->flags);
    }
    const uint64_t looped = h->images_done - done0 - 2 * 2000, hb = h->heartbeat;
    __atomic_store_n(&sv_hdr()->quit, YOLOM_QUIT, __ATOMIC_RELEASE);
    for (int k = 0; k < MI_N; k++)
        pthread_join(th[k], NULL);
    sv_report();
    bad += EXPECT(used == MI_RUN && h->images_done == (uint64_t)answers + looped && hb != 0 && h->passes_done != 0,
                  "instances used 0x%x, %llu images counted for %ld answers + %llu looped, heartbeat %llu", used,
                  (unsigned long long)h->images_done, answers, (unsigned long long)looped, (unsigned long long)hb);
    printf("SIM %s: %ld answers checked, %llu images in the loop, instances used 0x%x, heartbeat %llu, %ld wrong\n",
           bad ? "FAIL" : "PASS", answers, (unsigned long long)looped, used, (unsigned long long)hb, bad);
    return bad != 0;
}
