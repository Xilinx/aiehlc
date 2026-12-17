/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// conv1d_maxmin: int8 Conv1D (kernel 5, 256 input channels) with the max-pool over all positions fused, as the
// per-channel MAX and MIN of the int32 accumulator. From the magika app (app/kernelonly/magika/magika_conv_hp.cc,
// commit c442c8a3 + the MK_PREFIX_HOST pipeline): a quasi-convex activation after an increasing affine map (magika:
// bias + GELU) reaches its maximum over the positions at the accumulator's max or min, so the host finishes the
// pool exactly from these two values.
//
// One C++ template, instantiated by aiehlc per launch:
//   conv1d_maxmin<MR, MC, SC, FR><<<mesh>>>(x, w, y)       mesh MR x MC
//     MR  mesh rows: each takes FR items (files) of the launch
//     MC  mesh columns: each holds ONE resident weight slab of SC output channels (column pn: slab pn of w)
//     SC  output channels per core (16 or 32)
//     FR  items per mesh row and launch (default 31: 31 x 32 rounds = 992 input buffers per core, one shim walk)
// A launch covers MR x FR items x MC x SC output channels; more channels = more launches over the same x (the
// caller passes the next MC slabs as w).
//
// Layouts (int8, all host-packed):
//   x [MR * FR * 32][6144]  item i = rows i * 32 .. i * 32 + 31: 32 rounds of 16 output positions (512 positions);
//                           a round = 32 channel blocks of 8 channels, each 24 positions x 8 B (192 B: the round's
//                           16 positions + 4 of halo, + 4 unused), position-major
//   w [MC][SC * 1280]       a slab = mmul B tiles [SC / 8 n-blocks][32 channel blocks][5 taps][8 k][8 n]:
//                           tile (nb, cb, t)[k][n] = W[o = nb * 8 + n][tap t][input channel cb * 8 + k]
//   y                       per core and item one record of SC * 8 + 32 B: int32 max[SC], int32 min[SC] over the
//                           item's 512 positions of acc[p][o] = sum_{t, c} x[p + t][c] W[o][t][c], then the core's
//                           cycle counter at the launch start and after the item (2 x uint64), 16 B zero.
//                           Tensor [MR * FR][MC * rec] (MC < 16) or [MC][MR * FR * rec] (16 <= MC <= 47: a
//                           packet-switched gather takes one id per core, and the control plane's id 16 leaves no
//                           run of 16 ids per mesh row, so each column gathers its rows); with
//                           #pragma output_tile_major in the program, core (pm, pn)'s record of item f is at
//                             MC < 16:  ((pm * MC + pn) * FR + f) * rec
//                             MC >= 16: ((pn * MR + pm) * FR + f) * rec              (conv1d_maxmin_yoff below)
// The compiler derives the DMA from the load_buffer / store_buffer blocks: w resident per core, x double-buffered.
// Peak: 8 x 8 x 8 int8 MAC per cycle per core (mmul<8,8,8>); 77 % of it at 2 x 4 in the magika app (its README).
#define C1M_RB 6144 /* one round: 32 channel blocks x 192 B */
#define C1M_ROUNDS 32

template <int MR, int MC, int SC, int FR = 31>
__global__ void conv1d_maxmin(aie::port<input_window_int8 *, aie::IFM, aie::shape<MR * FR * 32, 6144>> xa,
                              aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<MC, SC * 1280>> wb,
                              aie::port<output_window_int8 *, aie::OFM,
                                        aie::shape<((MC / 16 + 1) / 2) * MC + (1 - (MC / 16 + 1) / 2) * MR * FR,
                                                   ((MC / 16 + 1) / 2) * MR * FR * (SC * 8 + 32) +
                                                       (1 - (MC / 16 + 1) / 2) * MC * (SC * 8 + 32)>> yc) {
    static_assert(SC == 16 || SC == 32, "conv1d_maxmin: SC (output channels per core) is 16 or 32");
    static_assert(MC <= 47, "conv1d_maxmin: MC <= 47");
    constexpr int OB = SC * 8 + 32;           // one record
    constexpr bool YCOL = (MC / 16 + 1) / 2;  // the gather per mesh column (MC >= 16)
    const int pm = aie::program_id(0);        // mesh row: which items
    const int pn = aie::program_id(1);        // mesh col: which slab
    // this launch's slab: SC output channels as mmul B tiles, resident
    const int8_t *w = aie::load_buffer(wb, {pn, 0}, {1, SC * 1280}, {.resident = true});
#if defined(__chess__)
    using MM = aie::mmul<8, 8, 8, int8_t, int8_t>;
    const aie::accum<acc32, 64> zero = aie::zeros<acc32, 64>();
    const unsigned long long t0 = aie::tile::current().cycles();
#endif
    for (int f = 0; f < FR; f++) {
#if defined(__chess__)
        aie::vector<int32_t, 64> vmax[4], vmin[4];
        for (int nb = 0; nb < SC / 8; nb++) {
            vmax[nb] = aie::broadcast<int32_t, 64>(-2147483647 - 1);
            vmin[nb] = aie::broadcast<int32_t, 64>(2147483647);
        }
#endif
        for (int b = 0; b < C1M_ROUNDS; b++) {
            // 20 input rows -> 16 output positions: channel block cb = 24 rows x 8 B at cb * 192
            const int8_t *x = aie::load_buffer(xa, {(pm * FR + f) * 32 + b, 0}, {1, C1M_RB}, {.depth = 2});
#if defined(__chess__)
            for (int nh = 0; nh < SC / 16; nh++) { // output channels 16 nh .. 16 nh + 15: n-blocks 2 nh, 2 nh + 1
                MM c00(zero), c01(zero), c10(zero), c11(zero);
                const int8_t *__restrict pb0 = w + nh * 2 * 160 * 64; // tile (nb, cb, t) at ((nb * 32 + cb) * 5 + t) * 64
                const int8_t *__restrict pb1 = pb0 + 160 * 64;
                const int8_t *__restrict pa = x;
                for (int cb = 0; cb < 32; cb++)
                    chess_prepare_for_pipelining chess_loop_range(32, 32) {
                        const aie::vector<int8_t, 64> r0 = aie::load_v<64>(pa);
                        const aie::vector<int8_t, 64> r1 = aie::load_v<64>(pa + 64);
                        const aie::vector<int8_t, 64> r2 = aie::load_v<64>(pa + 128);
                        for (int t = 0; t < 5; t++)
                            chess_unroll_loop() {
                                const aie::vector<int8_t, 64> a0 = aie::shuffle_down_fill(r0, r1, 8 * t);
                                const aie::vector<int8_t, 64> a1 = aie::shuffle_down_fill(r1, r2, 8 * t);
                                const aie::vector<int8_t, 64> b0 = aie::load_v<64>(pb0 + t * 64);
                                const aie::vector<int8_t, 64> b1 = aie::load_v<64>(pb1 + t * 64);
                                c00.mac(a0, b0);
                                c01.mac(a0, b1);
                                c10.mac(a1, b0);
                                c11.mac(a1, b1);
                            }
                        pa += 192;
                        pb0 += 5 * 64;
                        pb1 += 5 * 64;
                    }
                const aie::vector<int32_t, 64> v00 = c00.to_vector<int32_t>(0), v10 = c10.to_vector<int32_t>(0);
                const aie::vector<int32_t, 64> v01 = c01.to_vector<int32_t>(0), v11 = c11.to_vector<int32_t>(0);
                vmax[2 * nh] = aie::max(vmax[2 * nh], aie::max(v00, v10));
                vmin[2 * nh] = aie::min(vmin[2 * nh], aie::min(v00, v10));
                vmax[2 * nh + 1] = aie::max(vmax[2 * nh + 1], aie::max(v01, v11));
                vmin[2 * nh + 1] = aie::min(vmin[2 * nh + 1], aie::min(v01, v11));
            }
#else
            for (int cb = 0; cb < 32; cb += 31) {
                (void)aie::load_unaligned_v<64>(x + cb * 192, 32);
                (void)aie::load_unaligned_v<64>(x + cb * 192 + 128, 32);
                (void)aie::load_unaligned_v<64>(w + (((SC / 8 - 1) * 32 + cb) * 5 + 4) * 64, 32);
            }
#endif
            aie::release(xa);
        }
        const int yr = YCOL ? pn : pm * FR + f, yo_c = YCOL ? (pm * FR + f) * OB : pn * OB;
        int8_t *y = aie::store_buffer(yc, {yr, yo_c}, {1, OB});
#if defined(__chess__)
        int32_t *yo = (int32_t *)y;
        for (int nb = 0; nb < SC / 8; nb++) { // reduce the 8 rows (positions) of each 8x8 tile
            const aie::vector<int32_t, 32> a32 = aie::max(vmax[nb].extract<32>(0), vmax[nb].extract<32>(1));
            const aie::vector<int32_t, 16> a16 = aie::max(a32.extract<16>(0), a32.extract<16>(1));
            aie::store_v(yo + nb * 8, aie::max(a16.extract<8>(0), a16.extract<8>(1)));
            const aie::vector<int32_t, 32> i32 = aie::min(vmin[nb].extract<32>(0), vmin[nb].extract<32>(1));
            const aie::vector<int32_t, 16> i16 = aie::min(i32.extract<16>(0), i32.extract<16>(1));
            aie::store_v(yo + SC + nb * 8, aie::min(i16.extract<8>(0), i16.extract<8>(1)));
        }
        const unsigned long long t1 = aie::tile::current().cycles();
        yo[2 * SC] = (int32_t)(t0 & 0xffffffffu);
        yo[2 * SC + 1] = (int32_t)(t0 >> 32);
        yo[2 * SC + 2] = (int32_t)(t1 & 0xffffffffu);
        yo[2 * SC + 3] = (int32_t)(t1 >> 32);
        yo[2 * SC + 4] = yo[2 * SC + 5] = yo[2 * SC + 6] = yo[2 * SC + 7] = 0;
#else
        for (int i = 0; i < OB; i++)
            y[i] = 0;
#endif
        aie::commit(yc);
    }
    aie::release(wb);
}

// host: byte offset of core (pm, pn)'s record of item f in y (#pragma output_tile_major)
static inline size_t conv1d_maxmin_yoff(int mr, int mc, int sc, int fr, int pm, int f, int pn) {
    const size_t ob = (size_t)sc * 8 + 32;
    return mc >= 16 ? (((size_t)pn * mr + pm) * fr + f) * ob : (((size_t)pm * mc + pn) * fr + f) * ob;
}
