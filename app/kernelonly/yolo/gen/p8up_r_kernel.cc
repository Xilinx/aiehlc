/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Copy of p8up_kernel.cc (YOLO engine layer 57, up88) with the input port knobs exposed as macros, for the
 * layer-67 tuning round (<scratch>/g2/p8up67/NOTES.md). Defaults equal p8up_kernel.cc:
 * input depth 2, MemTile ring 2, broadcast along the mesh row. Geometry and arithmetic as p8up_kernel.cc.
 *   x = planes 64..127 of buffer 43, z = planes 0..63 of buffer 25; one output block (one plane) per store.
 ******************************************************************************/
#define P8U_IPL 4224      /* input plane: 22 rows x 24 px x 8 ch */
#define P8U_OPL 16128     /* output plane: 42 rows x 48 px x 8 ch */
#define P8U_IROW 160      /* one input row: 20 interior px x 8 ch */
#define P8U_OROW 320      /* one output row: 40 interior px x 8 ch */
#define P8U_IN0 (64 * P8U_IPL + (24 + 1) * 8) /* plane 64, row 1, px 1 */

#ifndef P8U_DX
#define P8U_DX 2 /* input port buffer depth */
#endif
#ifndef P8U_RING
#define P8U_RING 2 /* input MemTile ring depth */
#endif

// logical [plane][row][byte]: element address = offset + plane * (plane bytes) + row * (row pitch) + byte
#pragma aie_layout(x, 270536, 64:4224, 20:192, 160:1)
#pragma aie_layout(z, 392, 64:16128, 40:384, 320:1)

#define P8U_OPTS_X {.depth = P8U_DX, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = P8U_RING}

__global__ void layer_up(aie::port<input_window_int8 *, aie::shape<64, 20 * P8U_IROW>> x,
                         aie::port<output_window_int8 *, aie::shape<64, 40 * P8U_OROW>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    for (int j = 0; j < 16; j++) { // the mesh row's 16 planes, one per load
        const int pl = 16 * pm + j;
        const int8_t *a = aie::load_buffer(x, {pl, 0}, {1, 20 * P8U_IROW}, P8U_OPTS_X);
        if (j / 4 == pn) { // this core's planes; the other loads are only received
            int8_t *o = aie::store_buffer(z, {pl, 0}, {1, 40 * P8U_OROW}, {.depth = 2, .align = 64});
            for (int r = 0; r < 20; r++) {
                const int8_t *s = a + r * P8U_IROW;
                int8_t *d0 = o + 2 * r * P8U_OROW, *d1 = d0 + P8U_OROW;
                for (int i = 0; i < P8U_IROW / 32; i++) { // 4 px -> 8 px: each 8-byte pixel twice
                    const aie::vector<int8_t, 32> v = aie::load_unaligned_v<32>(s + 32 * i, 32);
                    const auto zz = aie::interleave_zip(v, v, 8);
                    aie::store_v(d0 + 64 * i, zz.first);
                    aie::store_v(d0 + 64 * i + 32, zz.second);
                    aie::store_v(d1 + 64 * i, zz.first);
                    aie::store_v(d1 + 64 * i + 32, zz.second);
                }
            }
            aie::commit(z);
        }
        aie::release(x);
    }
}
