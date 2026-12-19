/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * wf: ws_kernel.cc + WS_WKEEP (rate study, untracked). WS_WKEEP 1: weights held in the MemTile (.keep).
 *   WS_PROBE   0 compute on; 1 compute off (x loads kept); 2 stream only (no x loads, no MAC);
 *              3 MACs on, x cut to 64 B per row (the MACs read the weight block as x)
 *   WS_RING    weight MemTile ring depth (.ring)           default 1
 *   WS_PL      output planes per weight block (1 or 2)     default 1
 *   WS_WDEPTH  core-side depth of the weight load          default 2
 *   WS_WSHARE  1: .share = broadcast on the weights        default 1
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "w1_params.h" // w1_b[256] int32, w1_m[256] int16 (layer constants, static const)
// AIEHLC_KERNEL_PROLOGUE_END

#define W1_S 22
#define W1_S1 7
#define W1_ROWS 5
#define W1_PX 24
#define W1_HALF 6144
#define W1_WBLK 4096 /* bytes of one output plane's packed weights */
#define W1_WN 40     /* planes per group x rows: 40 x 4096 B per group (the port's second dim) */
#ifndef WS_PROBE
#define WS_PROBE 0
#endif
#ifndef WS_RING
#define WS_RING 1
#endif
#ifndef WS_PL
#define WS_PL 1
#endif
#ifndef WS_WDEPTH
#define WS_WDEPTH 2
#endif
#ifndef WS_WSHARE
#define WS_WSHARE 1
#endif
#define WS_NB (8 / WS_PL)      /* weight blocks per row */
#define WS_WSZ (WS_PL * W1_WBLK)
#ifndef WS_XDEPTH
#define WS_XDEPTH 2
#endif
#define OPTS_X {.depth = WS_XDEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 1}
#ifndef WS_WKEEP
#define WS_WKEEP 0
#endif
#if WS_WKEEP
#define OPTS_W {.depth = WS_WDEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true}
#elif WS_WSHARE
#define OPTS_W {.depth = WS_WDEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = WS_RING}
#else
#define OPTS_W {.depth = WS_WDEPTH, .stage = aie::stage::memtile_ring, .ring = WS_RING}
#endif

__global__ void layer_w1(aie::port<input_window_int8 *, aie::shape<20, 64 * W1_PX * 8>> x,
                         aie::port<input_window_int8 *, aie::shape<4, W1_WN * W1_WBLK>> w,
                         aie::port<output_window_int8 *, aie::shape<32, 4 * 5 * 160>> z) {
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> W1_MM;
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    alignas(64) int32_t bpat[8][64];
    alignas(64) int16_t mpat[8][64];
    for (int j = 0; j < 8; j++)
        for (int i = 0; i < 64; i++) {
            bpat[j][i] = w1_b[64 * pm + 8 * j + (i & 7)];
            mpat[j][i] = w1_m[64 * pm + 8 * j + (i & 7)];
        }
    const aie::vector<int16_t, 64> mvj[8] = {aie::load_v<64>(mpat[0]), aie::load_v<64>(mpat[1]),
                                            aie::load_v<64>(mpat[2]), aie::load_v<64>(mpat[3]),
                                            aie::load_v<64>(mpat[4]), aie::load_v<64>(mpat[5]),
                                            aie::load_v<64>(mpat[6]), aie::load_v<64>(mpat[7])};
    alignas(64) int8_t lrow[W1_ROWS][8][160];
    for (int r = 0; r < W1_ROWS; r++) {
        const int R = W1_ROWS * pn + r;
        const int8_t *xa = nullptr, *xb = nullptr;
        if (WS_PROBE == 3) { /* probe: x as one 64 B block per row, the MACs read the weight block as x */
            const int8_t *xs = aie::load_buffer(x, {R, 0}, {1, 64}, OPTS_X);
            (void)xs;
        } else if (WS_PROBE != 2) {
            xa = aie::load_buffer(x, {R, 0}, {1, W1_HALF}, OPTS_X);
            xb = aie::load_buffer(x, {R, W1_HALF}, {1, W1_HALF}, OPTS_X);
        } else {
            /* stream only: the input is loaded as one 64 B block per row (the analysis needs a load of x) */
            const int8_t *xs = aie::load_buffer(x, {R, 0}, {1, 64}, OPTS_X);
            (void)xs;
        }
        for (int jj = 0; jj < WS_NB; jj++) {
            const int8_t *wblk = aie::load_buffer(w, {pm, (r * 8 + jj * WS_PL) * W1_WBLK}, {1, WS_WSZ}, OPTS_W);
            for (int pl = 0; pl < WS_PL; pl++) {
                const int j = jj * WS_PL + pl;
                const int8_t *wp = wblk + pl * W1_WBLK;
                const aie::vector<int32_t, 64> bv = aie::load_v<64>(bpat[j]);
                aie::accum<acc32, 64> s;
                s.from_vector(bv, 0);
                W1_MM m0(s), m1(s), m2(s);
#pragma chess_prepare_for_pipelining
                for (int cb = 0; cb < 32; cb++) {
                    const aie::vector<int8_t, 64> b = aie::load_unaligned_v<64>(wp + cb * 64, 32);
                    if (WS_PROBE == 0 || WS_PROBE == 3) {
                        const int8_t *p = WS_PROBE == 3 ? wp + (cb & 15) * 192 : xa + cb * W1_PX * 8;
                        m0.mac(aie::load_unaligned_v<64>(p, 32), b);
                        m1.mac(aie::load_unaligned_v<64>(p + 64, 32), b);
                        m2.mac(aie::load_unaligned_v<64>(p + 128, 32), b);
                    } else {
                        (void)b;
                    }
                }
#pragma chess_prepare_for_pipelining
                for (int cb = 32; cb < 64; cb++) {
                    const aie::vector<int8_t, 64> b = aie::load_unaligned_v<64>(wp + cb * 64, 32);
                    if (WS_PROBE == 0 || WS_PROBE == 3) {
                        const int8_t *p = WS_PROBE == 3 ? wp + (cb & 15) * 192 : xb + (cb - 32) * W1_PX * 8;
                        m0.mac(aie::load_unaligned_v<64>(p, 32), b);
                        m1.mac(aie::load_unaligned_v<64>(p + 64, 32), b);
                        m2.mac(aie::load_unaligned_v<64>(p + 128, 32), b);
                    } else {
                        (void)b;
                    }
                }
                const aie::accum<acc32, 64> qs[3] = {m0.to_accum(), m1.to_accum(), m2.to_accum()};
                for (int t = 0; t < 3; t++) {
                    const aie::vector<int16_t, 64> t1 = qs[t].to_vector<int16_t>(W1_S1);
                    const aie::accum<acc32, 64> pr = aie::mul(t1, aie::load_v<64>(mpat[j]));
                    const aie::vector<int8_t, 64> v = pr.to_vector<int8_t>(W1_S - W1_S1);
                    int8_t *dst = lrow[r][j] + 64 * t;
                    if (t < 2)
                        aie::store_unaligned_v(dst, v, 32);
                    else
                        aie::store_unaligned_v(dst, v.extract<32>(0), 32);
                }
            }
            aie::release(w);
        }
        if (WS_PROBE < 2) {
            aie::release(x);
            aie::release(x);
        } else {
            aie::release(x);
        }
    }
    for (int half = 0; half < 2; half++) {
        int8_t *o = aie::store_buffer(z, {2 * (4 * pm + pn) + half, 0}, {1, 4 * 5 * 160});
        for (int jj = 0; jj < 4; jj++)
            for (int r = 0; r < W1_ROWS; r++)
                for (int k = 0; k < 5; k++)
                    aie::store_unaligned_v(o + jj * 800 + r * 160 + 32 * k,
                                           aie::load_unaligned_v<32>(lrow[r][4 * half + jj] + 32 * k, 32), 32);
        aie::commit(z);
    }
}
