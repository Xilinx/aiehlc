/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * YOLO engine max-pool layers 44 / 45 / 46 (windows 5 / 9 / 13, stride 1) on the engine's own P8 batch buffer
 * (buffer 34, cat71: 128 planes of [22 rows][24 px][8 ch], plane 4224 B), in place (#pragma aie_layout).
 * Geometry from ye_net.json: mp68 / mp69 / mp70 all read in_blk 0 (planes 0..31 = layer 43's output) and write
 * out_blk 32 / 64 / 96 of the same buffer (planes 32..63 / 64..95 / 96..127): reads and writes are disjoint.
 * Input: the interiors of planes 0..31 (rows 1..20, px 1..20 = 160 B per row), logical [32 planes][20 rows x 160 B].
 *   The borders are not read (the window is clipped, see below), so the shim walk is 3-dim: planes x rows x 160 B.
 *   A walk over whole padded planes would merge into 2 dims, and the runtime's image iteration is only added to
 *   3- or 4-dim BDs (rt_img_bd), so the image group would read image 0 for every image.
 * Output: the interior only (rows 1..20, px 1..20), logical [16 core groups][2 planes x 20 rows x 160 B]; the
 *   borders are the buffer's zero point, written once by the host (kernels write interiors only).
 * Core (pm, pn): linear index L = pm * 4 + pn owns planes 2 L, 2 L + 1. One output block per core and image:
 *   2 planes x 20 rows x 160 B = 6,400 B, one store_buffer (a 3-dim walk), so the image group needs no re-base.
 * Clipping: the window is clipped at the tensor edge (vertical: valid rows only; horizontal: -128 on both sides
 * of the row buffer). The buffer's zero point is never read as a pool value, so the pool's -128 neutral padding
 * is kept without relying on the border values.
 * Input broadcast along the mesh row (OPTS_X), as plg_kernel.cc.
 * The layer is selected by P8PL_LAYER (44, 45 or 46; default 44): the output plane base is a literal in the
 * #pragma below (the pragma text is not macro-expanded).
 ******************************************************************************/
#ifndef P8PL_LAYER
#define P8PL_LAYER 44
#endif
#if P8PL_LAYER == 44
#define P8PL_K 5
#define P8PL_OUT_PLANE 32
#elif P8PL_LAYER == 45
#define P8PL_K 9
#define P8PL_OUT_PLANE 64
#elif P8PL_LAYER == 46
#define P8PL_K 13
#define P8PL_OUT_PLANE 96
#else
#error "P8PL_LAYER must be 44, 45 or 46"
#endif
#define P8PL_HALF (P8PL_K / 2)
#define P8PL_CB 32                   /* input channel blocks (planes) of the layer */
#define P8PL_H 20                    /* interior rows = pixels per row */
#define P8PL_ROW 160                 /* interior bytes of one row of one plane: 20 px x 8 ch */
#define P8PL_PL (P8PL_H * P8PL_ROW)  /* interior bytes of one plane: 3,200 B */
#define P8PL_PPC 2                   /* planes per core */
#ifndef P8PL_DEPTH
#define P8PL_DEPTH 3 /* input depth (as plg: 28.1 us vs 38.8 us at depth 2) */
#endif
#ifndef P8PL_RING
#define P8PL_RING 2
#endif
#define P8PL_OPTS_X {.depth = P8PL_DEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = P8PL_RING}

/* input: element offset 200 = plane 0, row 1, px 1 (interiors); logical [32 planes][20 rows x 160 B] */
#pragma aie_layout(x, 200, 32:4224, 20:192, 160:1)
/* output: element offset = plane P8PL_OUT_PLANE, row 1, px 1 (200 B into the plane). Logical [16 core groups][2 planes
 * x 20 rows x 160 B]: the core's group L = pm * 4 + pn is dim 0 alone (a mesh axis may split one dim only). */
#if P8PL_LAYER == 44
#pragma aie_layout(z, 135368, 16:8448, 2:4224, 20:192, 160:1)
#elif P8PL_LAYER == 45
#pragma aie_layout(z, 270536, 16:8448, 2:4224, 20:192, 160:1)
#else
#pragma aie_layout(z, 405704, 16:8448, 2:4224, 20:192, 160:1)
#endif

__global__ void layer_p8pl(aie::port<input_window_int8 *, aie::shape<P8PL_CB, P8PL_PL>> x,
                           aie::port<output_window_int8 *, aie::shape<16, P8PL_PPC * P8PL_PL>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    alignas(64) static int8_t tbuf[64 + P8PL_H * 8 + 64 + 64];
    int8_t *const t = tbuf + 64; /* the vertical maximum of one output row; -128 on both sides */
    for (int i = 0; i < 64; i++)
        tbuf[i] = -128, tbuf[64 + P8PL_H * 8 + i] = -128, tbuf[128 + P8PL_H * 8 + i] = -128;
    for (int j = 0; j < 4; j++) {
        const int8_t *all = aie::load_buffer(x, {(pm * 4 + j) * P8PL_PPC, 0}, {P8PL_PPC, P8PL_PL}, P8PL_OPTS_X);
        if (j == pn) {
            /* the core's output: one block of 2 planes x 20 rows x 160 B (plane-major), group L = pm * 4 + pn */
            int8_t *o = aie::store_buffer(z, {pm * 4 + pn, 0}, {1, P8PL_PPC * P8PL_PL}, {.depth = 2, .align = 64});
            for (int p = 0; p < P8PL_PPC; p++) {
                const int8_t *a = all + p * P8PL_PL; /* the plane's interior: row y at a + y * 160 */
                for (int oh = 0; oh < P8PL_H; oh++) {
                    const int y0 = oh - P8PL_HALF < 0 ? 0 : oh - P8PL_HALF;
                    const int y1 = oh + P8PL_HALF >= P8PL_H ? P8PL_H - 1 : oh + P8PL_HALF;
                    for (int v = 0; v < P8PL_H * 8 / 32; v++) { /* vertical: the valid rows */
                        aie::vector<int8_t, 32> m = aie::load_unaligned_v<32>(a + y0 * P8PL_ROW + v * 32, 8);
                        for (int y = y0 + 1; y <= y1; y++)
                            m = aie::max(m, aie::load_unaligned_v<32>(a + y * P8PL_ROW + v * 32, 8));
                        aie::store_v(t + v * 32, m);
                    }
                    for (int v = 0; v < P8PL_H * 8 / 32; v++) { /* horizontal: 2 * HALF + 1 pixel-shifted loads */
                        const int8_t *q = t + (v * 4 - P8PL_HALF) * 8;
                        aie::vector<int8_t, 32> m = aie::load_unaligned_v<32>(q, 8);
                        for (int d = 1; d <= 2 * P8PL_HALF; d++)
                            m = aie::max(m, aie::load_unaligned_v<32>(q + d * 8, 8));
                        aie::store_v(o + p * P8PL_PL + oh * P8PL_ROW + v * 32, m);
                    }
                }
            }
            aie::commit(z);
        }
        aie::release(x);
    }
}
