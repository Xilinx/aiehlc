/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The kernel of the YOLO engine max-pool layers 44 / 45 / 46 (windows 5 / 9 / 13, stride 1), a copy
 * of ye_gen_pool_kernel.cc (name layer_plg, pool math unchanged). plg_test.cc includes this file after
 * its geometry #defines; aiehlc splices it into the entry source.
 *
 * A stride-1 max pool with a (2 * YP_HALF + 1)^2 window clipped at the tensor
 * edge (the SPPF's mp, mp(mp), mp(mp(mp)) are windows 5, 9 and 13 of one input).
 *   x, z: [YP_CB][YP_IR][YP_IB]  engine layout: a 1-pixel border, YP_IP pixels of
 *                                8 channels per row
 * Channel blocks by the linear core index (mesh row * 4 + mesh column), YP_PPC
 * planes per core. The input is broadcast along the mesh row, one core's planes
 * per block (a core uses its own block and only receives the other three), so a
 * row's stream reads the tensor in its own order; a core's output planes lie back
 * to back, so the tile-major output is the tensor's own order too. No host copy.
 * Clipping: the vertical maximum runs over the valid rows only; the horizontal
 * one over a row buffer with -128 on both sides. The border and the row padding
 * of an output plane are the input plane's (the buffer's zero point).
 ******************************************************************************/
__global__ void layer_plg(aie::port<input_window_int8 *, aie::shape<YP_CB * YP_IR, YP_IB>> x,
                           aie::port<output_window_int8 *, aie::shape<YP_CB * YP_IR, YP_IB>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    alignas(64) static int8_t tbuf[64 + YP_H * 8 + 64 + 64];
    int8_t *const t = tbuf + 64; // the vertical maximum of one output row; -128 on both sides
    for (int i = 0; i < 64; i++)
        tbuf[i] = -128, tbuf[64 + YP_H * 8 + i] = -128, tbuf[128 + YP_H * 8 + i] = -128;
    for (int j = 0; j < 4; j++) {
        const int8_t *all = aie::load_buffer(x, {(pm * 4 + j) * YP_PPC * YP_IR, 0}, {YP_PPC * YP_IR, YP_IB}, OPTS_ROW);
        if (j == pn) {
            for (int p = 0; p < YP_PPC; p++) {
                const int8_t *a = all + p * YP_PL;
                int8_t *dst = aie::store_buffer(z, {((pm * 4 + pn) * YP_PPC + p) * YP_IR, 0}, {YP_IR, YP_IB});
                for (int w = 0; w < YP_PL / 32; w++) // border and padding: the input plane's
                    aie::store_unaligned_v(dst + w * 32, aie::load_unaligned_v<32>(a + w * 32, 8), 8);
                for (int oh = 0; oh < YP_H; oh++) {
                    const int y0 = oh - YP_HALF < 0 ? 0 : oh - YP_HALF;
                    const int y1 = oh + YP_HALF >= YP_H ? YP_H - 1 : oh + YP_HALF;
#if PLG_PROBE /* compute-off probe: the row's loads and stores only (the result is wrong by design) */
                    for (int v = 0; v < YP_H * 8 / 32; v++)
                        aie::store_unaligned_v(dst + (oh + 1) * YP_IB + 8 + v * 32,
                                               aie::load_unaligned_v<32>(a + (oh + 1) * YP_IB + 8 + v * 32, 8), 8);
#else
                    for (int v = 0; v < YP_H * 8 / 32; v++) { // vertical: the valid rows
                        aie::vector<int8_t, 32> m = aie::load_unaligned_v<32>(a + (y0 + 1) * YP_IB + 8 + v * 32, 8);
                        for (int y = y0 + 1; y <= y1; y++)
                            m = aie::max(m, aie::load_unaligned_v<32>(a + (y + 1) * YP_IB + 8 + v * 32, 8));
                        aie::store_v(t + v * 32, m);
                    }
                    for (int v = 0; v < YP_H * 8 / 32; v++) { // horizontal: 2 * YP_HALF + 1 pixel-shifted loads
                        const int8_t *q = t + (v * 4 - YP_HALF) * 8;
                        aie::vector<int8_t, 32> m = aie::load_unaligned_v<32>(q, 8);
                        for (int d = 1; d <= 2 * YP_HALF; d++)
                            m = aie::max(m, aie::load_unaligned_v<32>(q + d * 8, 8));
                        aie::store_unaligned_v(dst + (oh + 1) * YP_IB + 8 + v * 32, m, 8);
                    }
#endif
                }
                aie::commit(z);
            }
        }
        aie::release(x);
    }
}
