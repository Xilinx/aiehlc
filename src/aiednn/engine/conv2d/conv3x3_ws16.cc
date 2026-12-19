// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// conv3x3_ws16.cc -- aiednn template: weight-stationary int8 3x3 conv (stride 1, pad 1), 16 output channels per core,
// 16 cores, for the ResNet-18 shapes 56 x 56 x 64 -> 64 and 14 x 14 x 256 -> 256 (any H = W,
// Cin % 8 == 0, Cout % 16 == 0, whose port buffers fit core memory). A program #defines the knobs, includes this file
// and writes its own host main with: w16_pack_x / w16_pack_w (DDR layouts), aiehlc_plan_arrange(0, xp, x2) / (1, wp,
// w2), w16_run(x2, w2, z) per call, w16_got (tile-major output -> NHWC index) for the check.
// kit-env: AIEHLC_DM_MIN_STACK=2048
// Knobs: W16_H (= W), W16_CI, W16_CO, W16_N (images per call, a multiple of the mesh rows), W16_MR (mesh rows: 4 for
// Cout 64, 2 otherwise; mesh columns MC = 16 / MR), W16_OBR (output rows per stored block; a core stores at most 64
// blocks per call). Example program: example/aiednn/m3conv/ws16conv3x3.cc. palmyra213 2026-12-12, N 32, kitbench,
// every output byte checked: 56x56x64 -> 64: 16.97 us / image = 83.2 % of 16 x 512 MAC / cycle at 1000 MHz;
// 14x14x256 -> 256: 17.58 us = 80.3 %.
//
// Mesh: core (pm, pn) holds the weights of co group g = p MC + pn (16 co x 9 x Cin bytes) in phase p = 0 .. P - 1,
// P = Cout / 16 / MC (56x56x64: 4 x 4 mesh, P 1; 14x14x256: 2 x 8 mesh, P 2 -- one weight reload per call);
// mesh row pm takes images pm N / MR .. + N / MR - 1, each image row broadcast to the MC cores of the row.
// DDR layouts (host side, outside the timed call):
//   x  [MR pm][P p][N / MR images][H rows][CB = Cin / 8][SL slots][8 ci] (the mesh row's images once per phase),
//      SL = 8 ceil((W + 2) / 8), slot s = padded px s (slot 0 and W + 1 .. SL - 1 zero): one image row per block (RB
//      bytes), streamed into a 4-slot ring (3 rows held, 1 in flight)
//   w  [MC pn][P p][CB][3 kh][3 kw][2 ct][8 ci][8 co], co = 16 (p MC + pn) + 8 ct + co8 (mmul B operand order), held in
//      the core for its phase and in the MemTiles across calls ({.keep})
//   z  tile-major [MR pm][MC pn][P p][N / MR images][BPI blocks][OBR rows][2 ct][WO px][8 co] (output_tile_major),
//      WO = W rounded up to 8 (px W .. WO - 1 garbage); read through w16_got
// Compute: the PT x 2 register block (PT px tiles of 8 x 2 co tiles of 8, PT <= 4), K = 9 taps x Cin; the kw taps
// come from aligned 64 B loads + shuffle_down_fill (+8 / +16 bytes = 1 / 2 slots); kernel rows 0-1 and 2 in two MAC
// loops on the same accumulators (three in one loop spill the register file in the 32-co form, conv3x3_ws.cc).
// Top / bottom pad rows are not streamed: output rows 0 and H - 1 run 2 kernel rows.
// out = saturate_int8((sum + 128) >> 8) (W16_SHIFT; rounding positive_inf = round half up).
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma control_plan_op_control_packet
#pragma control_packet_mode(aot)
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#pragma persistent_kernel
#include <stddef.h>
#ifndef W16_H
#define W16_H 56
#endif
#ifndef W16_CI
#define W16_CI 64
#endif
#ifndef W16_CO
#define W16_CO 64
#endif
#ifndef W16_N
#define W16_N 32
#endif
#ifndef W16_OBR
#if W16_H == 56
#define W16_OBR 8
#elif W16_H == 14
#define W16_OBR 7
#else
#define W16_OBR W16_H
#endif
#endif
#define W16_SHIFT 8
#define W16_W W16_H
#define W16_CB (W16_CI / 8)
#define W16_SL (8 * ((W16_W + 2 + 7) / 8)) // slots per row
#define W16_NT ((W16_W + 7) / 8)           // px tiles computed per row
#define W16_CS (W16_SL * 8)                // bytes per ci block of a row
#define W16_RB (W16_CB * W16_CS)           // input row bytes
#define W16_KWB 128                        // weight bytes per (cb, kh, kw): 2 ct x 8 x 8
#define W16_KHB (3 * W16_KWB)              // per (cb, kh)
#define W16_CBB (3 * W16_KHB)              // per cb
#define W16_WB (W16_CB * W16_CBB)          // weights per core
#define W16_G (W16_CO / 16)                // co groups
#define W16_WO (8 * W16_NT)                // output px per row as stored (W rounded up to 8)
#define W16_ORB (2 * W16_WO * 8)           // output row bytes
#define W16_OB (W16_OBR * W16_ORB)         // output block bytes
#define W16_BPI (W16_H / W16_OBR)          // output blocks per image
#ifndef W16_MR
#if W16_CO == 64
#define W16_MR 4
#else
#define W16_MR 2
#endif
#endif
#define W16_MC (16 / W16_MR)     // mesh columns (16 cores)
#define W16_P (W16_G / W16_MC)   // weight phases per call: mesh column pn takes co group p MC + pn
#define W16_NPC (W16_N / W16_MR) // images per mesh row (per core, per phase)
#if W16_P * W16_MC != W16_G || W16_NPC * W16_MR != W16_N
#error "W16_CO / 16 must be a multiple of the mesh columns and W16_N of the mesh rows"
#endif
#define W16_ROUNDS (W16_P * W16_NPC * W16_BPI) // output blocks per core per call (<= 64)
#if W16_ROUNDS > 64
#error "more than 64 output blocks per core per call: raise W16_OBR"
#endif
#if W16_H % W16_OBR
#error "W16_OBR must divide W16_H"
#endif

// AIEHLC_KERNEL_PROLOGUE_BEGIN
#if defined(__chess__)
typedef aie::mmul<8, 8, 8, int8_t, int8_t> W16MM;
typedef aie::vector<int8_t, 64> W16V;
// tile I of a group's row data (I = PT: the tile after the group, only for the kw shifts; LAST: no such tile in the
// row -- reuse tile PT - 1: its shifted-in bytes only reach px past W)
template <int I, int PT, bool LAST> inline W16V w16_ld(const int8_t *__restrict p, W16V prev) {
    if constexpr (I > PT || (I == PT && LAST))
        return prev;
    else
        return aie::load_v<64>(p + 64 * I);
}
#define W16_MAC2(I, A, B0, B1)                                                                                         \
    if constexpr (PT > I) {                                                                                            \
        (c##I##0).mac(A, B0);                                                                                          \
        (c##I##1).mac(A, B1);                                                                                          \
    }
// one kernel row: the 3 kw taps of PT tiles x 2 co tiles over one ci block
#define W16_KH(RP, WP)                                                                                                 \
    {                                                                                                                  \
        const W16V v0 = aie::load_v<64>(RP);                                                                           \
        const W16V v1 = w16_ld<1, PT, LAST>(RP, v0);                                                                   \
        const W16V v2 = w16_ld<2, PT, LAST>(RP, v1);                                                                   \
        const W16V v3 = w16_ld<3, PT, LAST>(RP, v2);                                                                   \
        const W16V v4 = w16_ld<4, PT, LAST>(RP, v3);                                                                   \
        {                                                                                                              \
            const W16V b0 = aie::load_v<64>(WP), b1 = aie::load_v<64>((WP) + 64);                                      \
            W16_MAC2(0, v0, b0, b1)                                                                                    \
            W16_MAC2(1, v1, b0, b1)                                                                                    \
            W16_MAC2(2, v2, b0, b1)                                                                                    \
            W16_MAC2(3, v3, b0, b1)                                                                                    \
        }                                                                                                              \
        {                                                                                                              \
            const W16V b0 = aie::load_v<64>((WP) + 128), b1 = aie::load_v<64>((WP) + 192);                             \
            W16_MAC2(0, aie::shuffle_down_fill(v0, v1, 8), b0, b1)                                                     \
            W16_MAC2(1, aie::shuffle_down_fill(v1, v2, 8), b0, b1)                                                     \
            W16_MAC2(2, aie::shuffle_down_fill(v2, v3, 8), b0, b1)                                                     \
            W16_MAC2(3, aie::shuffle_down_fill(v3, v4, 8), b0, b1)                                                     \
        }                                                                                                              \
        {                                                                                                              \
            const W16V b0 = aie::load_v<64>((WP) + 256), b1 = aie::load_v<64>((WP) + 320);                             \
            W16_MAC2(0, aie::shuffle_down_fill(v0, v1, 16), b0, b1)                                                    \
            W16_MAC2(1, aie::shuffle_down_fill(v1, v2, 16), b0, b1)                                                    \
            W16_MAC2(2, aie::shuffle_down_fill(v2, v3, 16), b0, b1)                                                    \
            W16_MAC2(3, aie::shuffle_down_fill(v3, v4, 16), b0, b1)                                                    \
        }                                                                                                              \
    }
// store tile I's 8 px x 8 co of co tile J at px 8 (T0 + I) of the output row ([2 ct][WO px][8 co]; px >= W unused)
#define W16_ST1(I, J)                                                                                                  \
    if constexpr (PT > I)                                                                                              \
        aie::store_v(o + J * (W16_WO * 8) + 64 * (T0 + I), (c##I##J).template to_vector<int8_t>(W16_SHIFT));
// One accumulator group: px tiles T0 .. T0 + PT - 1 of one output row x the core's 16 output channels, over NK kernel
// rows (r0 .. : the input rows of kh, kh + 1, ..; w: the weights of the first of them) x 3 kw x Cin.
template <int T0, int PT, int NK>
__attribute__((noinline)) void w16_group(const int8_t *__restrict r0, const int8_t *__restrict r1,
                                         const int8_t *__restrict r2, const int8_t *__restrict w,
                                         int8_t *__restrict o) {
    constexpr bool LAST = 8 * (T0 + PT) >= W16_SL;
    r0 += 64 * T0;
    r1 += 64 * T0;
    r2 += 64 * T0;
    const aie::accum<acc32, 64> z = aie::zeros<acc32, 64>();
    W16MM c00(z), c01(z), c10(z), c11(z), c20(z), c21(z), c30(z), c31(z);
    /* kernel rows 0, 1 */
    for (int cb = 0; cb < W16_CB; cb++)
        chess_prepare_for_pipelining chess_loop_range(W16_CB, W16_CB) {
            W16_KH(r0, w)
            W16_KH(r1, w + W16_KHB)
            r0 += W16_CS;
            r1 += W16_CS;
            w += W16_CBB;
        }
    if constexpr (NK == 3) {
        /* kernel row 2: the same accumulators */
        const int8_t *__restrict w2 = w - W16_CB * W16_CBB + 2 * W16_KHB;
        for (int cb = 0; cb < W16_CB; cb++)
            chess_prepare_for_pipelining chess_loop_range(W16_CB, W16_CB) {
                W16_KH(r2, w2)
                r2 += W16_CS;
                w2 += W16_CBB;
            }
    }
    W16_ST1(0, 0)
    W16_ST1(0, 1)
    W16_ST1(1, 0)
    W16_ST1(1, 1)
    W16_ST1(2, 0)
    W16_ST1(2, 1)
    W16_ST1(3, 0)
    W16_ST1(3, 1)
}
// one output row: the row's px tiles in groups of at most 4
template <int NK>
inline void w16_row(const int8_t *r0, const int8_t *r1, const int8_t *r2, const int8_t *w, int8_t *o) {
    if constexpr (W16_NT <= 4) {
        w16_group<0, W16_NT, NK>(r0, r1, r2, w, o);
    } else {
        w16_group<0, 4, NK>(r0, r1, r2, w, o);
        w16_group<4, W16_NT - 4, NK>(r0, r1, r2, w, o);
    }
}
#endif
// AIEHLC_KERNEL_PROLOGUE_END

#define W16_OPTS_X                                                                                                     \
    {.depth = 4, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 4, .align = 64}
#define W16_OPTS_W {.depth = 1, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64}

// x rows: [mesh row pm][phase p][NPC images][H] (each phase re-reads the mesh row's images: the host lays them out
// P times); w: [pn][p] (co group p MC + pn); z blocks: [pm][p][NPC images][BPI blocks] x [pn] -- every core's walk is
// linear.
__global__ void
ws16conv(aie::port<input_window_int8 *, aie::IFM, aie::shape<W16_P * W16_N * W16_H, W16_RB>> x,
         aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<W16_G, W16_WB>> w,
         aie::port<output_window_int8 *, aie::OFM, aie::shape<W16_P * W16_N * W16_BPI, W16_MC * W16_OB>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
#if defined(__chess__)
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
#endif
    for (int p = 0; p < W16_P; p++) {
        const int8_t *wt = aie::load_buffer(w, {pn * W16_P + p, 0}, {1, W16_WB}, W16_OPTS_W);
        for (int i = 0; i < W16_NPC; i++) {
            const int img = (pm * W16_P + p) * W16_NPC + i; // in x's / z's layout
            const int8_t *ra = aie::load_buffer(x, {img * W16_H, 0}, {1, W16_RB}, W16_OPTS_X);
            const int8_t *rb = aie::load_buffer(x, {img * W16_H + 1, 0}, {1, W16_RB}, W16_OPTS_X);
            for (int ob = 0; ob < W16_BPI; ob++) {
                int8_t *o =
                    aie::store_buffer(z, {img * W16_BPI + ob, pn * W16_OB}, {1, W16_OB}, {.depth = 2, .align = 64});
                for (int yy = 0; yy < W16_OBR; yy++) {
                    const int y = ob * W16_OBR + yy;
                    int8_t *orow = o + yy * W16_ORB;
                    if (y == 0) {
                        /* top edge: kernel rows 1, 2 on input rows 0, 1 */
#if defined(__chess__)
                        w16_row<2>(ra, rb, rb, wt + W16_KHB, orow);
#endif
                    } else if (y == W16_H - 1) {
                        /* bottom edge: kernel rows 0, 1 on input rows H - 2, H - 1 */
#if defined(__chess__)
                        w16_row<2>(ra, rb, rb, wt, orow);
#endif
                        aie::release(x);
                        aie::release(x);
                    } else {
                        const int8_t *rc = aie::load_buffer(x, {img * W16_H + y + 1, 0}, {1, W16_RB}, W16_OPTS_X);
#if defined(__chess__)
                        w16_row<3>(ra, rb, rc, wt, orow);
#endif
                        aie::release(x);
                        ra = rb;
                        rb = rc;
                    }
                    (void)orow;
                }
                aie::commit(z);
            }
        }
        aie::release(w);
    }
}

// ---- host helpers ----
#include <string.h>
void __Runtime_ctrl_high_throughput_enable(int on);
void __Runtime_ctrl_pmap_enable(int on);
void __Runtime_buffer_device_written(void *ptr, size_t size);
void *__Runtime_alloc_uncached(size_t bytes);
#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
#endif

static void w16_run(int8_t *x, int8_t *w, int8_t *z) {
    __Runtime_ctrl_high_throughput_enable(1);
    __Runtime_ctrl_pmap_enable(0);
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({2, 2 + W16_MC, 0, 6}, W16_MR, W16_MC); // the control-packet column + the mesh's
    ws16conv<<<mesh>>>(x, w, z);
}

static long w16_xp_bytes(int n) { return (long)W16_P * n * W16_H * W16_RB; }
static long w16_w_bytes(void) { return (long)W16_G * W16_WB; }
static long w16_z_bytes(void) { return (long)W16_P * W16_N * W16_BPI * W16_MC * W16_OB; }

// z as the cores wrote it (tile-major [pm][pn][round][block]) -> NHWC element idx
static const int8_t *w16_zt;
static int32_t w16_got(void *, long idx) {
    const long c = idx % W16_CO, px = (idx / W16_CO) % W16_W, y = (idx / ((long)W16_CO * W16_W)) % W16_H,
               n = idx / ((long)W16_CO * W16_W * W16_H);
    const long g = c / 16, ct = (c % 16) / 8, pm = n / W16_NPC, pn = g % W16_MC, p = g / W16_MC;
    const long core = pm * W16_MC + pn, round = (p * W16_NPC + n % W16_NPC) * W16_BPI + y / W16_OBR;
    const long off =
        (core * (long)W16_ROUNDS + round) * W16_OB + (y % W16_OBR) * W16_ORB + ct * (W16_WO * 8) + px * 8 + c % 8;
    return w16_zt[off];
}

// host layouts (outside the timed calls); X NHWC [N][H][W][Cin], Wt [Cout][3][3][Cin]
// x: [pm][p][NPC images][row][cb][slot][8], slot = padded px (image n = pm NPC + i, laid out once per phase)
static void w16_pack_x(const int8_t *X, int8_t *Xp, int N) {
    memset(Xp, 0, w16_xp_bytes(N));
    for (long n = 0; n < N; n++)
        for (long p = 0; p < W16_P; p++) {
            const long img = ((n / W16_NPC) * W16_P + p) * W16_NPC + n % W16_NPC;
            for (long r = 0; r < W16_H; r++)
                for (long px = 0; px < W16_W; px++)
                    for (long c = 0; c < W16_CI; c++)
                        Xp[(img * W16_H + r) * W16_RB + (c / 8) * W16_CS + (px + 1) * 8 + c % 8] =
                            X[((n * W16_H + r) * W16_W + px) * W16_CI + c];
        }
}
static void w16_pack_w(const int8_t *Wt, int8_t *Wp) { // [pn][p][cb][kh][kw][ct][ci 8][co 8], g = p MC + pn
    for (long co = 0; co < W16_CO; co++)
        for (long kh = 0; kh < 3; kh++)
            for (long kw = 0; kw < 3; kw++)
                for (long ci = 0; ci < W16_CI; ci++) {
                    const long g = co / 16, ct = (co % 16) / 8, row = (g % W16_MC) * W16_P + g / W16_MC;
                    Wp[row * W16_WB + (ci / 8) * W16_CBB + kh * W16_KHB + kw * W16_KWB + ct * 64 + (ci % 8) * 8 +
                       co % 8] = Wt[((co * 3 + kh) * 3 + kw) * W16_CI + ci];
                }
}
