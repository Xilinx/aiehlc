/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * YOLO engine layer 99 (model.23.cls.0.0.0: depthwise 3 x 3, 256 channels, 80 x 80 px, SiLU) on the engine's own
 * P8 batch buffers, in place (#pragma aie_layout): the arithmetic of dwg_kernel.cc, both tensors declared with their
 * memory layout instead of a host-staged copy.
 *   x = buffer 57 (c121: 32 planes of [82 rows][88 px][8 ch], plane 57,728 B, zero-point borders), all planes
 *   z = buffer 77 (c162, same geometry), interior pixels (rows 1..80, px 1..80) of all planes
 * Logical tensors as dwg_kernel.cc (row q * 82 + R of x = padded row R of the core's two planes side by side; row
 * q * 80 + r of z = interior row r of its two planes), q = pm * 4 + pn the linear core index. The layout maps
 * core (pm, pn) to planes 8 pn + 2 pm + i (i = 0, 1), so a mesh column's four cores own 8 consecutive planes and
 * its shim reads them in one 3-dim walk; the weights / bias / multiplier follow the physical plane.
 * Each core stores 80 / DWG_RPS blocks per image (several blocks per image: the output shim BDs iterate over them
 * and an image group re-bases them per image, __Runtime_plan_image_group).
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "dwg_params.h" // dwg_wc (compact weights), dwg_B, dwg_M, dwg_lut (layer constants)

#define DW1_CORES 4     /* mesh columns: q = pm * DW1_CORES + pn */
#define DW1_NR 82       /* padded input rows per core */
#define DW1_NO 80       /* output rows per core */
#define DW1_ROW 704     /* one padded P8 row of one block: 88 px x 8 ch */
#define DW1_NPX 40      /* output pixels per chunk */
#define DW1_OBLK 640    /* one output block: 80 px x 8 ch */
#define DW1_OPTS_X {.depth = 2, .stage = aie::stage::memtile_ring, .ring = 1}

/* One output row of one channel block, 8 channels x DW1_NPX pixels (the convdw_core.h arithmetic
   without the fused-add stage). Expanded inside the kernel body: the aie:: API is only legal there,
   and the prologue is also compiled for the host.
   W: weights [9 taps][64 B]; BB, MM: bias (int32 x 8) and multiplier (int16 x 8) of the 8 channels;
   LUTP: SiLU table; XX: padded (row 0, col c0) of the chunk, row dy at XX + dy * DW1_ROW;
   OUTP: interior pixel c0 of the output row. */
#define DW1_ROW_COMPUTE(W, BINIT, MV, XX, OUTP)                                                        \
    do {                                                                                               \
        alignas(64) int8_t scratch[DW1_OBLK];                                                          \
        for (int tp = 0; tp < DW1_OBLK / 128; tp++) { /* tiles 2 tp and 2 tp + 1: two accumulator chains */ \
            aie::accum<acc32, 64> ac = BINIT;                                                          \
            aie::accum<acc32, 64> bc = BINIT;                                                          \
            for (int dy = 0; dy < 3; dy++)                                                             \
                for (int dx = 0; dx < 3; dx++) {                                                       \
                    const aie::vector<int8_t, 64> wt = aie::load_v<64>((W) + (dy * 3 + dx) * 64);      \
                    const aie::vector<int8_t, 64> a0 =                                                 \
                        aie::load_unaligned_v<64>((XX) + dy * DW1_ROW + (2 * tp) * 64 + dx * 8, 8);    \
                    const aie::vector<int8_t, 64> a1 =                                                 \
                        aie::load_unaligned_v<64>((XX) + dy * DW1_ROW + (2 * tp + 1) * 64 + dx * 8, 8); \
                    ac = aie::mac(ac, a0, wt);                                                         \
                    bc = aie::mac(bc, a1, wt);                                                         \
                }                                                                                      \
            for (int h = 0; h < 2; h++) {                                                              \
                const aie::vector<int16_t, 32> ta = ac.extract<32>(h).to_vector<int16_t>(DW1_S1);     \
                const aie::vector<int16_t, 32> tb = bc.extract<32>(h).to_vector<int16_t>(DW1_S1);     \
                aie::store_v(scratch + (2 * tp) * 64 + h * 32,                                         \
                             (aie::mul(ta, MV)).to_vector<int8_t>(DW1_S - DW1_S1));                    \
                aie::store_v(scratch + (2 * tp + 1) * 64 + h * 32,                                     \
                             (aie::mul(tb, MV)).to_vector<int8_t>(DW1_S - DW1_S1));                    \
            }                                                                                          \
        }                                                                                              \
        aiehlc_lut8_apply(dwg_L, scratch, DW1_OBLK / 32); /* 20 pieces of 32 B: one call per block row */ \
        for (int i = 0; i < DW1_OBLK; i += 32)                                                         \
            aie::store_unaligned_v((OUTP) + i, aie::load_v<32>(scratch + i), 8);                       \
    } while (0)
// AIEHLC_KERNEL_PROLOGUE_END
/* Output rows per store (DWG_RPS): 80 / DWG_RPS stores per core per image, rows computed straight into the
   store window (no staging copy). DWG_RPS = 2 is the dw1 layout (40 stores of 2560 B). */
#ifndef DWG_RPS
#define DWG_RPS 10
#endif
#ifndef DWG_PROBE
#define DWG_PROBE 0 /* 1 = compute off (timing probe; the golden check fails by design) */
#endif

// x: element (q * 82 + R, i * 704 + b) of core q = 4 pm + pn -> plane 8 pn + 2 pm + i, padded row R, byte b
#pragma aie_layout(x, 0, 4:115456, 4:461824, 82:704, 2:57728, 704:1)
// z: element (q * 80 + r, i * 640 + b) -> plane 8 pn + 2 pm + i, row r + 1, byte 8 + b (interior px 1..80)
#pragma aie_layout(z, 712, 4:115456, 4:461824, 80:704, 2:57728, 640:1)

// Per core: the 3-row window of both blocks (slots 0..5 per block: row R at slot R % 3 and R % 3 + 3,
// so the three rows of an output row are slots s, s+1, s+2 with s = r % 3, contiguous at pitch 704 B)
// and the output stores: store g holds rows g * DWG_RPS .. +DWG_RPS-1 of both blocks (row r at (r % DWG_RPS) *
// 1280, block i at i * 640).
__global__ void layer_p8dw(aie::port<input_window_int8 *, aie::shape<DW1_CORES * DW1_CORES * DW1_NR, 2 * DW1_ROW>> x,
                          aie::port<output_window_int8 *, aie::shape<DW1_CORES * DW1_CORES * DW1_NO, 2 * DW1_OBLK>> z) {
    alignas(64) int8_t win[2][6][DW1_ROW];
    alignas(64) int8_t wl[2][9 * 64]; /* the two blocks of this core: 9 taps x (8 px x 8 ch), px replicated */
    int8_t *o = nullptr; /* the output window of the current store */
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    const int q0 = aie::program_id(0) * DW1_CORES + aie::program_id(1);
    const int cb0 = 8 * aie::program_id(1) + 2 * aie::program_id(0); /* the core's first physical channel block */
    aie::accum<acc32, 64> binit[2]; /* per block: the bias of its 8 channels in every pixel lane */
    aie::vector<int16_t, 32> mvv[2]; /* per block: the requant multiplier of its 8 channels */
    for (int bi = 0; bi < 2; bi++) {
        for (int t = 0; t < 9; t++)
            for (int px = 0; px < 8; px++)
                for (int ch = 0; ch < 8; ch++)
                    wl[bi][t * 64 + px * 8 + ch] = dwg_wc[((cb0 + bi) * 9 + t) * 8 + ch];
        alignas(64) int32_t bpat[32];
        alignas(64) int16_t mpat[32];
        for (int i = 0; i < 32; i++) {
            bpat[i] = dwg_B[(cb0 + bi) * 8 + (i & 7)];
            mpat[i] = dwg_M[(cb0 + bi) * 8 + (i & 7)];
        }
        aie::accum<acc32, 32> bh;
        bh.from_vector(aie::load_v<32>(bpat), 0);
        binit[bi].insert(0, bh);
        binit[bi].insert(1, bh);
        mvv[bi] = aie::load_v<32>(mpat);
    }
    aiehlc_lut8 dwg_L;
    aiehlc_lut8_set(dwg_L, dwg_lut);
    for (int R = 0; R < DW1_NR; R++) {
        // one padded row of both blocks: 1408 B
        const int8_t *xr = aie::load_buffer(x, {(aie::program_id(0) * DW1_CORES + aie::program_id(1)) * DW1_NR + R, 0},
                                            {1, 2 * DW1_ROW}, DW1_OPTS_X);
        for (int i = 0; i < 2; i++) {
            int8_t *s0 = &win[i][R % 3][0];
            int8_t *s1 = &win[i][R % 3 + 3][0];
            for (int k = 0; k < DW1_ROW; k += 32) {
                const aie::vector<int8_t, 32> v = aie::load_v<32>(xr + i * DW1_ROW + k);
                aie::store_v(s0 + k, v);
                aie::store_v(s1 + k, v);
            }
        }
        aie::release(x);
        if (R >= 2) { // output row r = R - 2 uses padded rows r, r + 1, r + 2 (the last one is R)
            const int r = R - 2;
            const int s = r % 3;
            const int rb = r % DWG_RPS;
            if (rb == 0) /* the store of rows r .. r + DWG_RPS - 1 */
                o = aie::store_buffer(z, {q0 * DW1_NO + r, 0}, {DWG_RPS, 2 * DW1_OBLK});
            for (int bi = 0; bi < 2; bi++) {
                /* the macro's own loop variables are not visible to these arguments: precompute them */
                const int8_t *w = wl[bi];
                const int8_t *xw = &win[bi][s][0];
                int8_t *ob = o + rb * 2 * DW1_OBLK + bi * DW1_OBLK;
#if DWG_PROBE != 1 /* probe 1: compute off (loads, window copies and stores kept) */
                DW1_ROW_COMPUTE(w, binit[bi], mvv[bi], xw, ob);
#endif
            }
            if (rb == DWG_RPS - 1)
                aie::commit(z);
        }
    }
}
