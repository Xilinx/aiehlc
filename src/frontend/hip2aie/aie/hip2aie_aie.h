// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// hip2aie_aie.h -- host helpers shared by every AIE program hip2aie generates (copied next to it):
// data / reference / crc from gplan_ref.h (the same numbers as the HIP and CPU versions), the mmul operand
// packing, the measured AIE clock, and the PERF SUMMARY / GOLDEN report lines. Host side only: nothing
// here is seen by the AIE kernel.
#ifndef HIP2AIE_AIE_H
#define HIP2AIE_AIE_H

#include "gplan_ref.h"
#include "simplegemm_peak.h"

// [rows][K] row-major -> every (br x kc) chunk's bytes in mmul operand order, placed where the chunk's DMA
// reads them (row r0 + p / kc, column k0 + p % kc for chunk byte p).
// kn = 0: [mi][kb][8 row][8 k] (A operand); kn = 1: [ni][kb][8 k][8 row] (B operand).
static void h2a_pack(const int8_t *src, int8_t *dst, long rows, long K, int br, int kc, int kn) {
    const int kb = kc / 8;
    for (long r0 = 0; r0 < rows; r0 += br)
        for (long k0 = 0; k0 < K; k0 += kc)
            for (int ti = 0; ti < br / 8; ti++)
                for (int ki = 0; ki < kb; ki++)
                    for (int u = 0; u < 8; u++)
                        for (int v = 0; v < 8; v++) {
                            const long r = r0 + ti * 8 + (kn ? v : u), k = k0 + ki * 8 + (kn ? u : v);
                            const long p = (long)(ti * kb + ki) * 64 + u * 8 + v;
                            dst[(r0 + p / kc) * K + k0 + p % kc] = src[r * K + k];
                        }
}

// [rows][cols] -> [cols][rows] of es-byte elements (an element transpose is not a DMA operation: the host does it
// once, outside the launches)
static void h2a_transpose(const void *src, void *dst, long rows, long cols, int es) {
    for (long r = 0; r < rows; r++)
        for (long c = 0; c < cols; c++)
            memcpy((char *)dst + (c * rows + r) * es, (const char *)src + (r * cols + c) * es, es);
}

// AIE array clock measured in the run: the shim PL-module Timer_Low (AIE cycles) against the A78 generic
// timer, median of 3 windows of 20 ms. 0 when the timer is not readable.
#define H2A_AIE_ARRAY_BASE 0x20000000000ULL
#define H2A_AIE_COL_SHIFT 25
#define H2A_PL_TIMER_LOW 0x340F8ULL
static double h2a_aie_clock(unsigned shim_col) {
    double w[3];
#if defined(__aarch64__) && !defined(__AIESIM__) && !defined(__linux__)
    volatile uint32_t *tl =
        (volatile uint32_t *)(uintptr_t)(H2A_AIE_ARRAY_BASE + ((uint64_t)shim_col << H2A_AIE_COL_SHIFT) +
                                         H2A_PL_TIMER_LOW);
    for (int r = 0; r < 3; r++) {
        XTime x0, x1, x2;
        XTime_GetTime(&x0);
        const uint32_t c0 = *tl;
        do
            XTime_GetTime(&x1);
        while (gp_ms(x0, x1) < 20.0);
        const uint32_t c1 = *tl;
        XTime_GetTime(&x2);
        w[r] = (double)(uint32_t)(c1 - c0) / (gp_ms(x0, x2) * 1e3);
    }
#else
    (void)shim_col;
    for (int r = 0; r < 3; r++)
        w[r] = 0;
#endif
    const double lo = w[0] < w[1] ? w[0] : w[1], hi = w[0] < w[1] ? w[1] : w[0];
    return w[2] < lo ? lo : (w[2] > hi ? hi : w[2]);
}

static void h2a_sort(double *v, int n) {
    for (int a = 1; a < n; a++)
        for (int b = a; b > 0 && v[b] < v[b - 1]; b--) {
            const double t = v[b];
            v[b] = v[b - 1];
            v[b - 1] = t;
        }
}

// steady = median of calls 2 .. n (call 1 also loads the kernel); % of the mesh's peak (peak_mac MAC / cycle
// for all its cores: 512 per core int8, 256 bf16 / fp16, 128 fp32) at the measured clock
static void h2a_perf(const char *name, double *ms, int n, double mac, double mhz, double peak_mac) {
    const double peak_ms = mhz > 0 ? mac / (peak_mac * mhz * 1e6) * 1e3 : 0;
    for (int i = 0; i < n; i++)
        printf("[%s] call %d: %.3f ms -> %.3f %% of peak\n", name, i + 1, ms[i],
               peak_ms > 0 ? 100 * peak_ms / ms[i] : 0);
    double *st = ms + 1;
    const int ns = n - 1;
    h2a_sort(st, ns);
    const double med = ns % 2 ? st[ns / 2] : 0.5 * (st[ns / 2 - 1] + st[ns / 2]);
    printf("PERF SUMMARY %s steady %.3f ms median (%.3f %% of peak @ %.0f MHz), best %.3f ms (%.3f %%)\n", name, med,
           peak_ms > 0 ? 100 * peak_ms / med : 0, mhz, st[0], peak_ms > 0 ? 100 * peak_ms / st[0] : 0);
}

// The GOLDEN line, identical in form to the HIP / CPU / gemm_plan ones (same sampling, rule and crc32). got
// returns C[i][j]'s raw bits (int8 sign-extended, 16-bit / 32-bit patterns), as gplan_ref.h expects.
typedef int32_t (*h2a_got_fn)(void *ctx, long i, long j);
typedef struct {
    h2a_got_fn got;
    void *ctx;
    uint32_t crc;
    int ob; /* output element bytes */
} h2a_got_t;
static int32_t h2a_got_crc(void *v, long i, long j) {
    h2a_got_t *g = (h2a_got_t *)v;
    const int32_t x = g->got(g->ctx, i, j);
    if (g->ob == 1) {
        const uint8_t b = (uint8_t)x;
        g->crc = gpref_crc32_upd(g->crc, &b, 1);
    } else if (g->ob == 2)
        g->crc = gpref_crc32_u16le(g->crc, (uint16_t)x);
    else
        g->crc = gpref_crc32_u32le(g->crc, (uint32_t)x);
    return g->ob == 1 ? (int32_t)(int8_t)x : x;
}
static int h2a_golden(int dtype, const void *A, const void *B, long M, long N, long K, h2a_got_fn got, void *ctx) {
    const uint32_t in_crc = gpref_in_crc(dtype, A, B, M, N, K);
    h2a_got_t g = {got, ctx, 0xFFFFFFFFu, (int)gpref_out_bytes(dtype)};
    const gpref_res_t r = gpref_check(dtype, A, B, M, N, K, h2a_got_crc, &g);
    if (r.bad)
        printf("MISMATCH first C[%ld][%ld]: got %d want %d (rule %s)\n", r.first_bad_i, r.first_bad_j, (int)r.first_got,
               (int)r.first_want, gpref_rule(dtype));
    printf("GOLDEN %s shape=%ldx%ldx%ld dtype=%s checked=%ld bad=%ld in_crc=%08x ref_crc=%08x out_crc=%08x\n",
           r.pass ? "PASS" : "FAIL", M, N, K, gpref_dtype(dtype), r.checked, r.bad, (unsigned)in_crc,
           (unsigned)r.ref_crc, (unsigned)(g.crc ^ 0xFFFFFFFFu));
    return r.pass;
}

#endif
