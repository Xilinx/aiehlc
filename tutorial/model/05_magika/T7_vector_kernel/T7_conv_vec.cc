// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
// T7: the same kernel as T6_conv_scalar.cc with the inner loops on the matrix unit of the core (aie::mmul).
//   mesh row pm    -> which files: MK_FR files per row and launch
//   mesh column pn -> which weight slab: MK_SC output channels, the slabs of this launch
// A batch is MK_MR * MK_FR files. It takes MK_NL launches: launch L gives column pn the slab L * MK_MC + pn.
// Each file arrives as 32 rounds; a round is 20 input positions = 16 output positions.
#ifndef MK_S08_CONV_VEC_H
#define MK_S08_CONV_VEC_H
#include "../T5_c_stages/T5_api.h"
// The sizes the kernel uses. Keep these lines plain: a number, or sums, products and quotients of the others,
// and no comment after the value. The kernel analysis of the compiler reads them as text.
// mesh rows and columns
#ifndef MK_MR
#define MK_MR 2
#endif
#ifndef MK_MC
#define MK_MC 4
#endif
// files per mesh row and launch
#ifndef MK_FR
#define MK_FR 31
#endif
// output channels per core and launch
#define MK_SC 32
// bytes of a round: [32 channel blocks][24 rows][8 channels]
#define MK_RB 6144
// bytes of a slab: [4 blocks of 8 outputs][32 channel blocks][5 taps][8 k][8 n]
#define MK_WS (MK_SC * 1280)
// bytes a core writes per file: max[32] and min[32] as int32, then 8 int32 of cycle counts
#define MK_OB (MK_SC * 8 + 32)
// files per batch, slabs (16), launches per batch
#define MK_NB (MK_MR * MK_FR)
#define MK_NS (512 / MK_SC)
#define MK_NL ((MK_NS + MK_MC - 1) / MK_MC)

__global__ void mk_conv_vec(aie::port<input_window_int8 *, aie::IFM, aie::shape<MK_MR * MK_FR * 32, MK_RB>> xa,
                          aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<MK_MC, MK_WS>> wb,
                          aie::port<output_window_int8 *, aie::OFM, aie::shape<MK_MR * MK_FR, MK_MC * MK_OB>> yc) {
    const int pm = aie::program_id(0); // mesh row: which files
    const int pn = aie::program_id(1); // mesh column: which slab of this launch
    const int8_t *w = aie::load_buffer(wb, {pn, 0}, {1, MK_WS}, {.resident = true});
#if defined(__chess__)
    // one mmul step: 8 positions x 8 channels (64 int8) times 8 channels x 8 outputs (64 int8) -> 8 x 8 int32 sums
    using MM = aie::mmul<8, 8, 8, int8_t, int8_t>;
    const aie::accum<acc32, 64> zero = aie::zeros<acc32, 64>();
    const unsigned long long t0 = aie::tile::current().cycles();
#endif
    for (int f = 0; f < MK_FR; f++) {
#if defined(__chess__)
        // running max and min of this file: per block of 8 outputs, 8 positions x 8 outputs
        aie::vector<int32_t, 64> vmax[MK_SC / 8], vmin[MK_SC / 8];
        for (int nb = 0; nb < MK_SC / 8; nb++) {
            vmax[nb] = aie::broadcast<int32_t, 64>(-2147483647 - 1);
            vmin[nb] = aie::broadcast<int32_t, 64>(2147483647);
        }
#endif
        for (int b = 0; b < 32; b++) {
            const int8_t *x = aie::load_buffer(xa, {(pm * MK_FR + f) * 32 + b, 0}, {1, MK_RB}, {.depth = 2});
#if defined(__chess__)
            for (int nh = 0; nh < MK_SC / 16; nh++) { // 16 outputs at a time: blocks 2 nh and 2 nh + 1
                // 4 accumulators: positions 0..7 or 8..15 of the round, times output block 2 nh or 2 nh + 1
                MM c00(zero), c01(zero), c10(zero), c11(zero);
                const int8_t *__restrict pb0 = w + nh * 2 * 160 * 64; // tile (nb, cb, t) at ((nb * 32 + cb) * 5 + t) * 64
                const int8_t *__restrict pb1 = pb0 + 160 * 64;
                const int8_t *__restrict pa = x;
                for (int cb = 0; cb < 32; cb++)
                    chess_prepare_for_pipelining chess_loop_range(32, 32) {
                        // the 24 rows of this channel block: 3 vectors of 8 rows x 8 channels
                        const aie::vector<int8_t, 64> r0 = aie::load_v<64>(pa);
                        const aie::vector<int8_t, 64> r1 = aie::load_v<64>(pa + 64);
                        const aie::vector<int8_t, 64> r2 = aie::load_v<64>(pa + 128);
                        for (int t = 0; t < 5; t++)
                            chess_unroll_loop() {
                                // tap t: rows t .. t + 7 for positions 0..7, rows 8 + t .. 15 + t for positions 8..15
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
            // the kernel analysis runs this body on the PC: it only needs to see which bytes are read
            (void)x[0];
            (void)x[MK_RB - 1];
            (void)w[MK_WS - 1];
#endif
            aie::release(xa);
        }
        int8_t *y = aie::store_buffer(yc, {pm * MK_FR + f, pn * MK_OB}, {1, MK_OB});
#if defined(__chess__)
        int32_t *yo = (int32_t *)y;
        for (int nb = 0; nb < MK_SC / 8; nb++) { // fold the 8 positions of each block: 64 -> 32 -> 16 -> 8 values
            const aie::vector<int32_t, 32> a32 = aie::max(vmax[nb].extract<32>(0), vmax[nb].extract<32>(1));
            const aie::vector<int32_t, 16> a16 = aie::max(a32.extract<16>(0), a32.extract<16>(1));
            aie::store_v(yo + nb * 8, aie::max(a16.extract<8>(0), a16.extract<8>(1)));
            const aie::vector<int32_t, 32> i32 = aie::min(vmin[nb].extract<32>(0), vmin[nb].extract<32>(1));
            const aie::vector<int32_t, 16> i16 = aie::min(i32.extract<16>(0), i32.extract<16>(1));
            aie::store_v(yo + MK_SC + nb * 8, aie::min(i16.extract<8>(0), i16.extract<8>(1)));
        }
        const unsigned long long t1 = aie::tile::current().cycles();
        yo[2 * MK_SC] = (int32_t)(t0 & 0xffffffffu);
        yo[2 * MK_SC + 1] = (int32_t)(t0 >> 32);
        yo[2 * MK_SC + 2] = (int32_t)(t1 & 0xffffffffu);
        yo[2 * MK_SC + 3] = (int32_t)(t1 >> 32);
        yo[2 * MK_SC + 4] = yo[2 * MK_SC + 5] = yo[2 * MK_SC + 6] = yo[2 * MK_SC + 7] = 0;
#else
        for (int i = 0; i < MK_OB; i++)
            y[i] = 0;
#endif
        aie::commit(yc);
    }
    aie::release(wb);
}
#endif
