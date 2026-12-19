/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * gwalk: a grouped copy on the engine's P8 buffers, in place (test of the in-place walk stepped by the BD
 * iteration, DESIGN.md of the walk). Geometry of YOLO engine layer 115 (64 channels = 8 planes, 40 x 40 px):
 *   x: one image = [8 planes][42 padded rows][48 px][8 ch]; logical [42 * 8 rows][336 B], element (prow, plane, b)
 *      at 384 prow + 16128 plane + b. The interior is padded rows 1..40, px 1..40 (bytes 8..327 of a row).
 *   z: one image = the same geometry; logical [40 rows][8 planes x 320 B] at 392 + 384 R + 16128 q + b, so the
 *      interior of z is at the same physical positions as the interior of x.
 * Core (pm, pn): output rows 10 pn .. 10 pn + 9 (logical), planes 2 pm and 2 pm + 1. It runs 10 / GW_R rounds; round g
 * loads the padded rows 10 pn + GW_R g .. + GW_R + 1 (GW_R + 2 rows, all 8 planes, 10752 B for GW_R = 2; the
 * neighbouring rounds overlap by 2 rows) and stores GW_R output rows x 2 planes x 320 B in place.
 * Copy: output interior (physical row Y + 1, px X + 1) := input interior at the same position, Y = output row.
 * Every byte of every output interior is data from the matching input byte, so a wrong row or plane fails GOLDEN.
 ******************************************************************************/
/* element offset 0 = prow 0, plane 0, byte 0; x: 42 padded rows x 8 planes x 336 B (pitch 384 B, plane 16128 B) */
#pragma aie_layout(x, 0, 42:384, 8:16128, 336:1)
/* element offset 392 = padded row 1, px 1 of plane 0; z: 40 rows x 8 planes x 320 B */
#pragma aie_layout(z, 392, 40:384, 8:16128, 320:1)

#ifndef GW_R
#define GW_R 2           /* output rows per round: must divide 10 (rows per core) */
#endif
#define GW_ROUNDS (10 / GW_R)
#define GW_BW 336        /* one padded row of one plane: 42 px x 8 ch */
#define GW_BLK ((GW_R + 2) * 8) /* block rows: GW_R + 2 padded rows x 8 planes */
#define GW_OW 320        /* one interior row of one plane: 40 px x 8 ch */
#ifndef RING_X
#define RING_X 1
#endif
#define OPTS_X {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X}

__global__ void gwalk(aie::port<input_window_int8 *, aie::shape<336, 336>> x,
                      aie::port<output_window_int8 *, aie::shape<40, 8 * GW_OW>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    for (int g = 0; g < GW_ROUNDS; g++) {
        const int8_t *xb = aie::load_buffer(x, {(10 * pn + GW_R * g) * 8, 0}, {GW_BLK, GW_BW}, OPTS_X);
        int8_t *o = aie::store_buffer(z, {10 * pn + GW_R * g, 2 * GW_OW * pm}, {GW_R, 2 * GW_OW}, {.depth = 2, .align = 64});
        for (int r = 0; r < GW_R; r++)
            for (int p = 0; p < 2; p++) {
                /* padded row r + 1 of this round (the interior row of output row r), plane 2 pm + p, px 1 .. 40 */
                const int8_t *src = xb + ((r + 1) * 8 + 2 * pm + p) * GW_BW + 8;
                for (int i = 0; i < GW_OW; i++)
                    o[r * 2 * GW_OW + p * GW_OW + i] = src[i];
            }
        aie::release(x);
        aie::commit(z);
    }
}
