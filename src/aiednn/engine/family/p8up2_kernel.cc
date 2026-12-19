/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Nearest x2 upsample of any P8 geometry, on the engine's own batch buffers, in place (#pragma aie_layout).
 * P8: a buffer is [planes][rows + 2][wst px][8 ch]; the interior starts at row 1, px 1 of a plane. The output
 * interior pixel (y, x) of a plane is the input pixel (y / 2, x / 2) of the same plane, 8 channels each.
 *
 * Every number of the geometry is a literal define of the member (p8up2_defs.py, from the layer file):
 *   UP2_CB planes, UP2_H x UP2_W input rows x px (any ratio), UP2_IROW / UP2_OROW interior bytes of one row,
 *   UP2_IPITCH / UP2_OPITCH row pitch, UP2_IPL / UP2_OPL plane bytes, UP2_XOFF / UP2_ZOFF the interior's offset in
 *   a plane. x and z are the pointers of the layer's FIRST input / output plane: the plane offset inside a concat
 *   buffer is the caller's.
 * The 16 cores (pm, pn) (pn = the mesh column, one shim) share the layer by UP2_MODE:
 *   0  UP2_CB = 16 * UP2_PPC: core (pm, pn) owns planes UP2_PPC * (4 pn + pm) + i, all UP2_RB = UP2_H rows
 *   1  UP2_CB = 4 * UP2_PPC:  column pn owns planes UP2_PPC * pn + i, core pm its rows pm * UP2_RB ..
 *   2  UP2_PPC = UP2_CB:      core (pm, pn) owns the rows (4 pn + pm) * UP2_RB .. of every plane
 * The two mesh axes are byte strides of the layouts (UP2_XMS / UP2_XNS, UP2_ZMS / UP2_ZNS); q = pm * 4 + pn.
 * Rows before planes (UP2_PM 0): x [16 * UP2_RB rows][UP2_PPC planes x UP2_IROW B], z [16 * UP2_OR rows][UP2_PPC
 *   planes x UP2_OROW B] (UP2_OR = 2 * UP2_RB); row q * UP2_RB + r = the core's input row r, its planes side by
 *   side. The core takes its rows in UP2_GL loads (1, or UP2_RB = one row per load) and stores UP2_GS blocks of
 *   UP2_OR / UP2_GS output rows (UP2_GS divides UP2_GL).
 * Planes before rows (UP2_PM 1; mode 0, several planes per core, one load and one block per image): x [16 *
 *   UP2_PPC planes][UP2_RB rows x UP2_IROW B], z [16 * UP2_PPC planes][UP2_OR rows x UP2_OROW B].
 * What a column's shim reads per image is then one walk of at most 3 address dimensions (p8up2_defs.py chooses).
 * A dim of one element is left out of the layout line (UP2_LAYOUT: bit 0 = one plane per core, bit 1 = one input
 * row per core; 4 = planes before rows). UP2_GS = 1 is one output block per core and image: the shim BDs keep
 * their iteration for the images of a launch group.
 ******************************************************************************/
#if !defined(UP2_CB) || !defined(UP2_LAYOUT) || !defined(UP2_GL)
#error "p8up2_kernel.cc: the geometry defines of p8up2_defs.py are missing (UP2_CB, UP2_H, UP2_W, ...)"
#endif
#define UP2_LR (UP2_RB / UP2_GL)  /* input rows per load */
#define UP2_LPS (UP2_GL / UP2_GS) /* loads per store */
#define UP2_SR (UP2_OR / UP2_GS)  /* output rows per store */
#if UP2_PM
#define UP2_XR (16 * UP2_PPC) /* the logical tensors: [planes][rows x bytes] */
#define UP2_XC (UP2_RB * UP2_IROW)
#define UP2_ZR (16 * UP2_PPC)
#define UP2_ZC (UP2_OR * UP2_OROW)
#else
#define UP2_XR (16 * UP2_RB) /* [rows][planes x bytes] */
#define UP2_XC (UP2_PPC * UP2_IROW)
#define UP2_ZR (16 * UP2_OR)
#define UP2_ZC (UP2_PPC * UP2_OROW)
#endif
#ifndef UP2_DX
#define UP2_DX 2 /* input port buffer depth */
#endif
#ifndef UP2_RING
#define UP2_RING 1 /* input MemTile ring depth */
#endif
#ifndef UP2_DO
#define UP2_DO 2 /* output port buffer depth */
#endif
#define UP2_OPTS_X {.depth = UP2_DX, .stage = aie::stage::memtile_ring, .ring = UP2_RING}

/* element address = offset + pm * (pm stride) + pn * (pn stride) + row * pitch + plane * (plane bytes) + byte */
// clang-format off
#if UP2_LAYOUT == 0
#pragma aie_layout(x, UP2_XOFF, 4:UP2_XMS, 4:UP2_XNS, UP2_RB:UP2_IPITCH, UP2_PPC:UP2_IPL, UP2_IROW:1)
#pragma aie_layout(z, UP2_ZOFF, 4:UP2_ZMS, 4:UP2_ZNS, UP2_OR:UP2_OPITCH, UP2_PPC:UP2_OPL, UP2_OROW:1)
#elif UP2_LAYOUT == 1
#pragma aie_layout(x, UP2_XOFF, 4:UP2_XMS, 4:UP2_XNS, UP2_RB:UP2_IPITCH, UP2_IROW:1)
#pragma aie_layout(z, UP2_ZOFF, 4:UP2_ZMS, 4:UP2_ZNS, UP2_OR:UP2_OPITCH, UP2_OROW:1)
#elif UP2_LAYOUT == 2
#pragma aie_layout(x, UP2_XOFF, 4:UP2_XMS, 4:UP2_XNS, UP2_PPC:UP2_IPL, UP2_IROW:1)
#pragma aie_layout(z, UP2_ZOFF, 4:UP2_ZMS, 4:UP2_ZNS, UP2_OR:UP2_OPITCH, UP2_PPC:UP2_OPL, UP2_OROW:1)
#elif UP2_LAYOUT == 3
#pragma aie_layout(x, UP2_XOFF, 4:UP2_XMS, 4:UP2_XNS, UP2_IROW:1)
#pragma aie_layout(z, UP2_ZOFF, 4:UP2_ZMS, 4:UP2_ZNS, UP2_OR:UP2_OPITCH, UP2_OROW:1)
#else
#pragma aie_layout(x, UP2_XOFF, 4:UP2_XMS, 4:UP2_XNS, UP2_PPC:UP2_IPL, UP2_RB:UP2_IPITCH, UP2_IROW:1)
#pragma aie_layout(z, UP2_ZOFF, 4:UP2_ZMS, 4:UP2_ZNS, UP2_PPC:UP2_OPL, UP2_OR:UP2_OPITCH, UP2_OROW:1)
#endif
// clang-format on

/* one input row s of one plane -> its two output rows d0, d1 (a macro: the kernel body is the whole core program) */
#if UP2_IROW % 32 == 0
#define UP2_ROW(s, d0, d1)                                                                                             \
    for (int v = 0; v < UP2_IROW / 32; v++) { /* 4 px -> 8 px: each 8-byte pixel twice */                              \
        const aie::vector<int8_t, 32> in = aie::load_unaligned_v<32>((s) + 32 * v, 32);                                \
        const auto zz = aie::interleave_zip(in, in, 8);                                                                \
        aie::store_v((d0) + 64 * v, zz.first);                                                                         \
        aie::store_v((d0) + 64 * v + 32, zz.second);                                                                   \
        aie::store_v((d1) + 64 * v, zz.first);                                                                         \
        aie::store_v((d1) + 64 * v + 32, zz.second);                                                                   \
    }
#else /* px per row not a multiple of 4: byte by byte (the vector form needs whole 32-byte steps) */
#define UP2_ROW(s, d0, d1)                                                                                             \
    for (int b = 0; b < UP2_IROW; b++) {                                                                               \
        const int8_t c = (s)[b];                                                                                       \
        const int e = 2 * (b & ~7) + (b & 7);                                                                          \
        (d0)[e] = c, (d0)[e + 8] = c, (d1)[e] = c, (d1)[e + 8] = c;                                                    \
    }
#endif

__global__ void layer_up2(aie::port<input_window_int8 *, aie::shape<UP2_XR, UP2_XC>> x,
                          aie::port<output_window_int8 *, aie::shape<UP2_ZR, UP2_ZC>> z) {
    const int q = aie::program_id(0) * 4 + aie::program_id(1);
#if UP2_PM /* one load and one block: the core's planes one after the other */
    const int8_t *a = aie::load_buffer(x, {q * UP2_PPC, 0}, {UP2_PPC, UP2_XC}, UP2_OPTS_X);
    int8_t *o = aie::store_buffer(z, {q * UP2_PPC, 0}, {UP2_PPC, UP2_ZC}, {.depth = UP2_DO, .align = 64});
    for (int k = 0; k < UP2_PPC * UP2_RB; k++) { /* k = plane * RB + row: output rows 2 k, 2 k + 1 of the block */
        const int8_t *s = a + k * UP2_IROW;
        int8_t *d0 = o + 2 * k * UP2_OROW, *d1 = d0 + UP2_OROW;
        UP2_ROW(s, d0, d1)
    }
    aie::release(x);
    aie::commit(z);
#else
    for (int g = 0; g < UP2_GS; g++) {
        int8_t *o = nullptr; /* the output block of this store: UP2_SR rows of the core's planes */
        for (int l = 0; l < UP2_LPS; l++) {
            const int8_t *a =
                aie::load_buffer(x, {q * UP2_RB + (g * UP2_LPS + l) * UP2_LR, 0}, {UP2_LR, UP2_XC}, UP2_OPTS_X);
            if (l == 0)
                o = aie::store_buffer(z, {q * UP2_OR + g * UP2_SR, 0}, {UP2_SR, UP2_ZC},
                                      {.depth = UP2_DO, .align = 64});
            for (int k = 0; k < UP2_LR * UP2_PPC; k++) { /* input row k / PPC of plane k % PPC of this load */
                const int8_t *s = a + k * UP2_IROW;
                int8_t *d0 = o + (2 * (l * UP2_LR + k / UP2_PPC) * UP2_PPC + k % UP2_PPC) * UP2_OROW, *d1 = d0 + UP2_ZC;
                UP2_ROW(s, d0, d1)
            }
            aie::release(x);
        }
        aie::commit(z);
    }
#endif
}
