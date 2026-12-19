/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * k x k stride-1 max pool of any P8 geometry, on the engine's own batch buffers, in place (#pragma aie_layout).
 * P8: a buffer is [planes][rows + 2][wst px][8 ch]; the interior starts at row 1, px 1 of a plane. Output byte
 * (plane, y, x, c) = the maximum of channel c over the window clipped at the tensor edge (the pool's neutral -128
 * padding): the buffer's border, zero point or not, is never read as a pool value.
 *
 * Every number of the geometry is a literal define of the member (p8mp_defs.py, from the layer file):
 *   MP_K window, MP_CB planes, MP_H x MP_W rows x px (any ratio), MP_ROW interior bytes of one row, MP_PITCH row
 *   pitch, MP_PLANE plane bytes, MP_OFF the interior's offset in a plane, MP_PPC = MP_CB / 16 planes per core,
 *   MP_CSTR = MP_PPC planes in bytes. x and z are the pointers of the layer's FIRST input / output plane (the SPPF
 *   pools read planes of the buffer they write: the planes are disjoint).
 * Input: the interiors of the MP_CB planes, logical [MP_CB planes][MP_H rows x MP_ROW B]; a mesh row's 4 * MP_PPC
 *   planes are broadcast along the row, MP_PPC planes per load (each core keeps its own).
 * Output: logical [16 core groups][MP_PPC planes x MP_H rows x MP_ROW B], core L = pm * 4 + pn owns planes
 *   L * MP_PPC ..: ONE block per core and image, so the shim BDs keep their iteration for the images of a launch
 *   group. With one plane per core the plane dim is left out of the layout line (MP_LAYOUT 1).
 * A row: the vertical maximum of the valid rows into a row buffer with -128 on both sides, then 2 * (MP_K / 2) + 1
 * pixel-shifted loads of it.
 ******************************************************************************/
#if !defined(MP_K) || !defined(MP_CB) || !defined(MP_LAYOUT)
#error "p8mp_kernel.cc: the geometry defines of p8mp_defs.py are missing (MP_K, MP_CB, MP_H, MP_W, ...)"
#endif
#define MP_HALF (MP_K / 2)
#define MP_PL (MP_H * MP_ROW)      /* interior bytes of one plane */
#define MP_NV ((MP_ROW + 31) / 32) /* 32-byte steps of one row */
#ifndef MP_DEPTH
#define MP_DEPTH 3 /* input port buffer depth */
#endif
#ifndef MP_RING
#define MP_RING 2 /* input MemTile ring depth */
#endif

/* element address = offset + plane * (plane bytes) + row * pitch + byte */
// clang-format off
#define MP_OPTS_X {.depth = MP_DEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = MP_RING}
#pragma aie_layout(x, MP_OFF, MP_CB:MP_PLANE, MP_H:MP_PITCH, MP_ROW:1)
#if MP_LAYOUT == 0
#pragma aie_layout(z, MP_OFF, 16:MP_CSTR, MP_PPC:MP_PLANE, MP_H:MP_PITCH, MP_ROW:1)
#else
#pragma aie_layout(z, MP_OFF, 16:MP_PLANE, MP_H:MP_PITCH, MP_ROW:1)
#endif
// clang-format on

__global__ void layer_mp(aie::port<input_window_int8 *, aie::shape<MP_CB, MP_PL>> x,
                         aie::port<output_window_int8 *, aie::shape<16, MP_PPC * MP_PL>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    alignas(64) static int8_t tbuf[64 + MP_NV * 32 + 64 + 64];
    int8_t *const t = tbuf + 64; /* the vertical maximum of one output row; -128 on both sides */
    for (int i = 0; i < 64; i++)
        tbuf[i] = -128;
    for (int i = MP_ROW; i < MP_NV * 32 + 128; i++)
        t[i] = -128;
#if MP_ROW % 32
    alignas(64) static int8_t hbuf[MP_NV * 32]; /* a row whose bytes are not whole 32-byte steps: computed here */
#endif
    for (int j = 0; j < 4; j++) {
        const int8_t *all = aie::load_buffer(x, {(pm * 4 + j) * MP_PPC, 0}, {MP_PPC, MP_PL}, MP_OPTS_X);
        if (j == pn) {
            /* the core's output: one block of MP_PPC planes x MP_H rows x MP_ROW B (plane-major) */
            int8_t *o = aie::store_buffer(z, {pm * 4 + pn, 0}, {1, MP_PPC * MP_PL}, {.depth = 2, .align = 64});
            for (int p = 0; p < MP_PPC; p++) {
                const int8_t *a = all + p * MP_PL; /* the plane's interior: row y at a + y * MP_ROW */
                for (int oh = 0; oh < MP_H; oh++) {
                    const int y0 = oh - MP_HALF < 0 ? 0 : oh - MP_HALF;
                    const int y1 = oh + MP_HALF >= MP_H ? MP_H - 1 : oh + MP_HALF;
                    for (int v = 0; v < MP_NV; v++) { /* vertical: the valid rows */
                        aie::vector<int8_t, 32> m = aie::load_unaligned_v<32>(a + y0 * MP_ROW + v * 32, 8);
                        for (int y = y0 + 1; y <= y1; y++)
                            m = aie::max(m, aie::load_unaligned_v<32>(a + y * MP_ROW + v * 32, 8));
                        aie::store_v(t + v * 32, m);
                    }
#if MP_ROW % 32
                    for (int i = MP_ROW; i < MP_NV * 32; i++) /* the last step read past the row */
                        t[i] = -128;
                    int8_t *const dst = hbuf;
#else
                    int8_t *const dst = o + p * MP_PL + oh * MP_ROW;
#endif
                    for (int v = 0; v < MP_NV; v++) { /* horizontal: 2 * HALF + 1 pixel-shifted loads */
                        const int8_t *q = t + (v * 4 - MP_HALF) * 8;
                        aie::vector<int8_t, 32> m = aie::load_unaligned_v<32>(q, 8);
                        for (int d = 1; d <= 2 * MP_HALF; d++)
                            m = aie::max(m, aie::load_unaligned_v<32>(q + d * 8, 8));
                        aie::store_v(dst + v * 32, m);
                    }
#if MP_ROW % 32
                    for (int i = 0; i < MP_ROW; i++)
                        o[p * MP_PL + oh * MP_ROW + i] = hbuf[i];
#endif
                }
            }
            aie::commit(z);
        }
        aie::release(x);
    }
}
