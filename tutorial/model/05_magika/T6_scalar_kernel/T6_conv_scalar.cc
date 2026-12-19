// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
// T6: the conv on the AIE, scalar. One kernel; every core of the mesh runs it on its own part.
//   mesh row pm    -> which files: MK_FR files per row and launch
//   mesh column pn -> which weight slab: MK_SC output channels, the slabs of this launch
// A batch is MK_MR * MK_FR files. It takes MK_NL launches: launch L gives column pn the slab L * MK_MC + pn.
// Each file arrives as 32 rounds; a round is 20 input positions = 16 output positions.
#ifndef MK_S07_CONV_AIE_H
#define MK_S07_CONV_AIE_H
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

__global__ void mk_conv_scalar(aie::port<input_window_int8 *, aie::IFM, aie::shape<MK_MR * MK_FR * 32, MK_RB>> xa,
                          aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<MK_MC, MK_WS>> wb,
                          aie::port<output_window_int8 *, aie::OFM, aie::shape<MK_MR * MK_FR, MK_MC * MK_OB>> yc) {
    const int pm = aie::program_id(0); // mesh row: which files
    const int pn = aie::program_id(1); // mesh column: which slab of this launch
    // the slab stays in the core for the whole launch
    const int8_t *w = aie::load_buffer(wb, {pn, 0}, {1, MK_WS}, {.resident = true});
#if defined(__chess__)
    const unsigned long long t0 = aie::tile::current().cycles();
#endif
    for (int f = 0; f < MK_FR; f++) {
        int32_t mx[MK_SC], mn[MK_SC];
        for (int n = 0; n < MK_SC; n++) {
            mx[n] = -2147483647 - 1;
            mn[n] = 2147483647;
        }
        for (int b = 0; b < 32; b++) {
            // one round of file pm * MK_FR + f: 20 input positions, laid out [channel block cb][row][8 channels]
            const int8_t *x = aie::load_buffer(xa, {(pm * MK_FR + f) * 32 + b, 0}, {1, MK_RB}, {.depth = 2});
#if defined(__chess__)
            for (int n = 0; n < MK_SC; n++) {
                const int8_t *wn = w + (n / 8) * 160 * 64 + n % 8; // output n: block n / 8, column n % 8 of each 8x8 tile
                for (int m = 0; m < 16; m++) { // output position m of this round
                    int32_t acc = 0;
                    for (int cb = 0; cb < 32; cb++)
                        for (int t = 0; t < 5; t++)
                            for (int k = 0; k < 8; k++)
                                acc += x[cb * 192 + (m + t) * 8 + k] * wn[(cb * 5 + t) * 64 + k * 8];
                    mx[n] = acc > mx[n] ? acc : mx[n];
                    mn[n] = acc < mn[n] ? acc : mn[n];
                }
            }
#else
            // the kernel analysis runs this body on the PC: it only needs to see which bytes are read
            (void)x[0];
            (void)x[MK_RB - 1];
            (void)w[MK_WS - 1];
#endif
            aie::release(xa);
        }
        // this result of the core for the file: row = file, column block = the mesh column of the core
        int8_t *y = aie::store_buffer(yc, {pm * MK_FR + f, pn * MK_OB}, {1, MK_OB});
        int32_t *yo = (int32_t *)y;
#if defined(__chess__)
        for (int n = 0; n < MK_SC; n++) {
            yo[n] = mx[n];
            yo[MK_SC + n] = mn[n];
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
