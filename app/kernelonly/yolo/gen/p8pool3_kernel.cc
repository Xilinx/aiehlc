/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * YOLO engine max-pool layers 44 / 45 / 46 (windows 5 / 9 / 13, stride 1) as ONE in-place kernel on the engine's
 * P8 batch buffer 34 (cat71: 128 planes of [22 rows][24 px][8 ch], plane 4224 B). All three layers read the same
 * input: planes 0..31 (layer 43's output). Layer 44 writes planes 32..63, 45 planes 64..95, 46 planes 96..127 of
 * the same buffer, through ONE output port (a shim tile has two S2MM channels; three ports do not fit).
 * One launch per image (or image group) replaces three launches.
 * Input: the interiors of planes 0..31 (rows 1..20, px 1..20 = 160 B per row), a 3-dim walk (see p8pl_kernel.cc).
 * Core (pm, pn): linear index L = pm * 4 + pn owns planes 2 L, 2 L + 1 of every layer: three output blocks of
 * 6,400 B per core and image, back to back in the port's logical dim 0 (group 3 L + l).
 * The core copies its own input planes out of the window before the pools run, so the broadcast stream moves on
 * (measured: 169.7 us per image with the pools run inside the window, 112.0 us with the copy).
 * Clipping: the window is clipped at the tensor edge (vertical: valid rows; horizontal: -128 on both sides), as in
 * p8pl_kernel.cc; the buffer's zero point is never read as a pool value.
 * The three ports take the buffer base as argument (layout offsets are relative to it).
 ******************************************************************************/
#define P3_PL 3200                   /* interior bytes of one plane: 20 rows x 160 B */
#define P3_H 20                      /* interior rows = pixels per row */
#define P3_ROW 160                   /* interior bytes of one row of one plane: 20 px x 8 ch */
#define P3_PPC 2                     /* planes per core */
#ifndef P3_IDEPTH
#define P3_IDEPTH 2                  /* input depth (port buffers: 2 x 6,400 + 2 x 6,400 <= 32 KB) */
#endif
#ifndef P3_ODEPTH
#define P3_ODEPTH 2                  /* output depth (ping-pong on the core: 2) */
#endif
#define P3_OPTS_X {.depth = P3_IDEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 2}

/* input: element offset 200 = plane 0, row 1, px 1 (interiors); logical [32 planes][20 rows x 160 B] */
#pragma aie_layout(x, 200, 32:4224, 20:192, 160:1)
/* output: one port for the three layers (one S2MM channel per column: a shim tile has two). Logical group
 * g = 3 L + l (L = pm * 4 + pn the core, l = 0 / 1 / 2 for layers 44 / 45 / 46: a core's three blocks are back to
 * back): planes 32 + 32 l + 2 L + p. */
#pragma aie_layout(z, 135368, 16:8448, 3:135168, 2:4224, 20:192, 160:1)

__global__ void layer_pool3(aie::port<input_window_int8 *, aie::shape<32, P3_PL>> x,
                            aie::port<output_window_int8 *, aie::shape<48, P3_PPC * P3_PL>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    alignas(64) static int8_t tbuf[64 + P3_H * 8 + 64 + 64];
    int8_t *const t = tbuf + 64; /* the vertical maximum of one output row; -128 on both sides */
    for (int i = 0; i < 64; i++)
        tbuf[i] = -128, tbuf[64 + P3_H * 8 + i] = -128, tbuf[128 + P3_H * 8 + i] = -128;
    alignas(64) static int8_t own[P3_PPC * P3_PL]; /* this core's input planes, copied out of the window */
    for (int j = 0; j < 4; j++) {
        const int8_t *win = aie::load_buffer(x, {(pm * 4 + j) * P3_PPC, 0}, {P3_PPC, P3_PL}, P3_OPTS_X);
        if (j == pn)
            for (int v = 0; v < P3_PPC * P3_PL / 32; v++)
                aie::store_v(own + v * 32, aie::load_unaligned_v<32>(win + v * 32, 8));
        aie::release(x); /* the stream moves on while the pools run from the copy */
    }
    {
        const int8_t *all = own;
        { /* layer 5: window 5 x 5 */
            const int half = 5 / 2;
            int8_t *o = aie::store_buffer(z, {(pm * 4 + pn) * 3 + 0, 0}, {1, P3_PPC * P3_PL}, {.depth = P3_ODEPTH, .align = 64});
            for (int p = 0; p < P3_PPC; p++) {
                const int8_t *a = all + p * P3_PL;
                for (int oh = 0; oh < P3_H; oh++) {
                    const int y0 = oh - half < 0 ? 0 : oh - half;
                    const int y1 = oh + half >= P3_H ? P3_H - 1 : oh + half;
                    for (int v = 0; v < P3_H * 8 / 32; v++) { /* vertical: the valid rows */
                        aie::vector<int8_t, 32> m = aie::load_unaligned_v<32>(a + y0 * P3_ROW + v * 32, 8);
                        for (int y = y0 + 1; y <= y1; y++)
                            m = aie::max(m, aie::load_unaligned_v<32>(a + y * P3_ROW + v * 32, 8));
                        aie::store_v(t + v * 32, m);
                    }
                    for (int v = 0; v < P3_H * 8 / 32; v++) { /* horizontal: 5 pixel-shifted loads */
                        const int8_t *q = t + (v * 4 - half) * 8;
                        aie::vector<int8_t, 32> m = aie::load_unaligned_v<32>(q, 8);
                        for (int d = 1; d < 5; d++)
                            m = aie::max(m, aie::load_unaligned_v<32>(q + d * 8, 8));
                        aie::store_v(o + p * P3_PL + oh * P3_ROW + v * 32, m);
                    }
                }
            }
            aie::commit(z);
        }
        { /* layer 9: window 9 x 9 */
            const int half = 9 / 2;
            int8_t *o = aie::store_buffer(z, {(pm * 4 + pn) * 3 + 1, 0}, {1, P3_PPC * P3_PL}, {.depth = P3_ODEPTH, .align = 64});
            for (int p = 0; p < P3_PPC; p++) {
                const int8_t *a = all + p * P3_PL;
                for (int oh = 0; oh < P3_H; oh++) {
                    const int y0 = oh - half < 0 ? 0 : oh - half;
                    const int y1 = oh + half >= P3_H ? P3_H - 1 : oh + half;
                    for (int v = 0; v < P3_H * 8 / 32; v++) { /* vertical: the valid rows */
                        aie::vector<int8_t, 32> m = aie::load_unaligned_v<32>(a + y0 * P3_ROW + v * 32, 8);
                        for (int y = y0 + 1; y <= y1; y++)
                            m = aie::max(m, aie::load_unaligned_v<32>(a + y * P3_ROW + v * 32, 8));
                        aie::store_v(t + v * 32, m);
                    }
                    for (int v = 0; v < P3_H * 8 / 32; v++) { /* horizontal: 9 pixel-shifted loads */
                        const int8_t *q = t + (v * 4 - half) * 8;
                        aie::vector<int8_t, 32> m = aie::load_unaligned_v<32>(q, 8);
                        for (int d = 1; d < 9; d++)
                            m = aie::max(m, aie::load_unaligned_v<32>(q + d * 8, 8));
                        aie::store_v(o + p * P3_PL + oh * P3_ROW + v * 32, m);
                    }
                }
            }
            aie::commit(z);
        }
        { /* layer 13: window 13 x 13 */
            const int half = 13 / 2;
            int8_t *o = aie::store_buffer(z, {(pm * 4 + pn) * 3 + 2, 0}, {1, P3_PPC * P3_PL}, {.depth = P3_ODEPTH, .align = 64});
            for (int p = 0; p < P3_PPC; p++) {
                const int8_t *a = all + p * P3_PL;
                for (int oh = 0; oh < P3_H; oh++) {
                    const int y0 = oh - half < 0 ? 0 : oh - half;
                    const int y1 = oh + half >= P3_H ? P3_H - 1 : oh + half;
                    for (int v = 0; v < P3_H * 8 / 32; v++) { /* vertical: the valid rows */
                        aie::vector<int8_t, 32> m = aie::load_unaligned_v<32>(a + y0 * P3_ROW + v * 32, 8);
                        for (int y = y0 + 1; y <= y1; y++)
                            m = aie::max(m, aie::load_unaligned_v<32>(a + y * P3_ROW + v * 32, 8));
                        aie::store_v(t + v * 32, m);
                    }
                    for (int v = 0; v < P3_H * 8 / 32; v++) { /* horizontal: 13 pixel-shifted loads */
                        const int8_t *q = t + (v * 4 - half) * 8;
                        aie::vector<int8_t, 32> m = aie::load_unaligned_v<32>(q, 8);
                        for (int d = 1; d < 13; d++)
                            m = aie::max(m, aie::load_unaligned_v<32>(q + d * 8, 8));
                        aie::store_v(o + p * P3_PL + oh * P3_ROW + v * 32, m);
                    }
                }
            }
            aie::commit(z);
        }
    }
}
