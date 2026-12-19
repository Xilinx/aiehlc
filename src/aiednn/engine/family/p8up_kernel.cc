/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * YOLO engine layer 57 (up88: nearest 2x upsample, 512 x 20 x 20 -> 512 x 40 x 40) on the engine's own P8
 * batch buffers, in place (#pragma aie_layout). Geometry from ye_net.json layer 57:
 *   x = planes 64..127 of buffer 43 (cat140: 128 planes of [22 rows][24 px][8 ch], plane 4224 B)
 *   z = planes 0..63 of buffer 25 (cat89: 128 planes of [42 rows][48 px][8 ch], plane 16128 B); planes
 *       64..127 are the concat partner another layer writes
 * Interior pixels only: output (y, x) = input (y / 2, x / 2), 8 channels each.
 * Core (pm, pn) owns planes 16 pm + 4 pn .. + 3. A mesh row's 16 input planes arrive one plane per load,
 * broadcast along the row (each core keeps its 4); every core stores 4 blocks per image, one output plane each
 * (12,800 B) -- SEVERAL output blocks per image and core: the shim BD's iteration walks the blocks, so an image
 * group re-bases the output BDs per image (__Runtime_plan_image_group, doc "Tensor layout").
 ******************************************************************************/
#define P8U_IPL 4224      /* input plane: 22 rows x 24 px x 8 ch */
#define P8U_OPL 16128     /* output plane: 42 rows x 48 px x 8 ch */
#define P8U_IROW 160      /* one input row: 20 interior px x 8 ch */
#define P8U_OROW 320      /* one output row: 40 interior px x 8 ch */
#define P8U_IN0 (64 * P8U_IPL + (24 + 1) * 8) /* plane 64, row 1, px 1 */

// logical [plane][row][byte]: element address = offset + plane * (plane bytes) + row * (row pitch) + byte
#pragma aie_layout(x, 270536, 64:4224, 20:192, 160:1)
#pragma aie_layout(z, 392, 64:16128, 40:384, 320:1)

#define P8U_OPTS_X {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 2}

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
