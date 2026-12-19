/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * YOLO engine layer 67 (up105: nearest 2x upsample, 512 x 40 x 40 -> 512 x 80 x 80) on the engine's own P8
 * batch buffers, in place (#pragma aie_layout). Geometry from ye_net.json layer 67:
 *   x = planes 32..95 of buffer 50 (cat123: 96 planes of [42 rows][48 px][8 ch], plane 16,128 B; interior
 *       rows 1..40, px 1..40)
 *   z = planes 0..63 of buffer 17 (cat106: 128 planes of [82 rows][88 px][8 ch], plane 57,728 B; interior
 *       rows 1..80, px 1..80); planes 64..127 are the concat partner another layer writes
 * Interior pixels only: output (y, x) = input (y / 2, x / 2), 8 channels each.
 *
 * Core (pm, pn) owns planes 16 pn + 4 pm + i (i = 0..3), so a mesh column's four cores own 16 consecutive planes
 * and its shim reads them in one walk (the p8dw layout). Each core produces its 4 planes row band by row band:
 * one store per H output rows, block = H rows x 4 planes x 640 B (the planes side by side in the row, so a
 * block is one 3-dim walk: rows, planes, bytes). The store iteration step is H * 704 B, constant over the core's
 * 80 / H blocks. One input load per 2 output rows = one input row of the core's 4 planes (1,280 B).
 * A plane's full output (51,200 B) would not fit one port buffer, which is why the planes are banded.
 ******************************************************************************/
#ifndef P8U67_H
#define P8U67_H 2 /* output rows per store (80 / H stores per core per image, each H * 2560 B) */
#endif
#define P8U67_IROW 320   /* one input row of one plane: 40 px x 8 ch */
#define P8U67_OROW 640   /* one output row of one plane: 80 px x 8 ch */
#define P8U67_OPLANES 4  /* planes per core */
#define P8U67_IN_ROWS (P8U67_OPLANES * P8U67_IROW)  /* 1280: one input row of the core's 4 planes */
#define P8U67_OUT_ROWS (P8U67_OPLANES * P8U67_OROW) /* 2560: one output row of the core's 4 planes */
#ifndef P8U67_DX
#define P8U67_DX 2 /* input port buffer depth */
#endif
#ifndef P8U67_RING
#define P8U67_RING 1 /* input MemTile ring depth */
#endif
#ifndef P8U67_DO
#define P8U67_DO 2 /* output port buffer depth */
#endif
#define P8U67_OPTS_X {.depth = P8U67_DX, .stage = aie::stage::memtile_ring, .ring = P8U67_RING}

// logical [core row][byte]: x row q * 40 + R = input row R of the core's planes; z row q * 80 + r = output row r
// q = pm * 4 + pn; plane of (pm, pn, i) = 16 pn + 4 pm + i; plane stride 16,128 (x) / 57,728 (z)
#pragma aie_layout(x, 516488, 4:64512, 4:258048, 40:384, 4:16128, 320:1) /* plane 32, row 1, px 1 */
#pragma aie_layout(z, 712, 4:230912, 4:923648, 80:704, 4:57728, 640:1)

__global__ void layer_up67(aie::port<input_window_int8 *, aie::shape<16 * 40, P8U67_IN_ROWS>> x,
                           aie::port<output_window_int8 *, aie::shape<16 * 80, P8U67_OUT_ROWS>> z) {
    const int q = aie::program_id(0) * 4 + aie::program_id(1);
    for (int g = 0; g < 80 / P8U67_H; g++) {
        const int R0 = g * P8U67_H / 2; /* first input row of this store */
        int8_t *o = nullptr;            /* the output window of this store */
        for (int k = 0; k < P8U67_H / 2; k++) { /* input rows of this store: output rows 2k, 2k + 1 */
            const int8_t *a = aie::load_buffer(x, {q * 40 + R0 + k, 0}, {1, P8U67_IN_ROWS}, P8U67_OPTS_X);
            if (k == 0)
                o = aie::store_buffer(z, {q * 80 + g * P8U67_H, 0}, {P8U67_H, P8U67_OUT_ROWS},
                                      {.depth = P8U67_DO, .align = 64});
            for (int i = 0; i < P8U67_OPLANES; i++) {
                const int8_t *s = a + i * P8U67_IROW;
                int8_t *d0 = o + 2 * k * P8U67_OUT_ROWS + i * P8U67_OROW, *d1 = d0 + P8U67_OUT_ROWS;
                for (int v = 0; v < P8U67_IROW / 32; v++) { // 4 px -> 8 px: each 8-byte pixel twice
                    const aie::vector<int8_t, 32> in = aie::load_unaligned_v<32>(s + 32 * v, 32);
                    const auto zz = aie::interleave_zip(in, in, 8);
                    aie::store_v(d0 + 64 * v, zz.first);
                    aie::store_v(d0 + 64 * v + 32, zz.second);
                    aie::store_v(d1 + 64 * v, zz.first);
                    aie::store_v(d1 + 64 * v + 32, zz.second);
                }
            }
            aie::release(x);
        }
        aie::commit(z);
    }
}
