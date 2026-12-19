/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The kernel of the generated YOLO engine upsample layer (ye_gen_up.cc and the
 * standalone check test_gen_up.cc include this file after their geometry
 * #defines; aiehlc splices it into the entry source). See ye_gen_up.cc for the
 * layout and the split.
 *   YG_CB  channel blocks        YG_H   input rows = pixels per row (no border)
 *   YG_IP / YG_OP  input / output row pitch in pixels
 *   YG_LP  planes per load (a divisor of the planes per core)
 *   YG_SR  output rows per store (a divisor of the output rows per plane)
 ******************************************************************************/
__global__ void layer_up(aie::port<input_window_int8 *, aie::shape<YG_CB * YG_IR, YG_IB>> x,
                         aie::port<output_window_int8 *, aie::shape<YG_CB * YG_OR, YG_OB>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    for (int j = 0; j < 4 * YG_PPC / YG_LP; j++) { // the mesh row's planes, YG_LP per load, broadcast along the row
        const int8_t *all =
            aie::load_buffer(x, {(pm * 4 * YG_PPC + j * YG_LP) * YG_IR, 0}, {YG_LP * YG_IR, YG_IB}, OPTS_ROW);
        if (j / (YG_PPC / YG_LP) == pn) { // this core's planes; the other loads are only received
            for (int p = 0; p < YG_LP; p++) {
                const int8_t *a = all + p * YG_IR * YG_IB;
                const int cb = pm * 4 * YG_PPC + j * YG_LP + p;
                for (int h = 0; h < YG_OR / YG_SR; h++) { // an output plane, YG_SR rows per store
                    int8_t *o = aie::store_buffer(z, {cb * YG_OR + h * YG_SR, 0}, {YG_SR, YG_OB});
                    for (int r = 0; r < YG_SR; r++) { // output row <- input row (row + 1) / 2
                        const int32_t *s = (const int32_t *)(a + ((h * YG_SR + r + 1) / 2) * YG_IB);
                        int32_t *d = (int32_t *)(o + r * YG_OB);
                        d[0] = s[0], d[1] = s[1];
                        for (int i = 1; i < YG_IP && 2 * i - 1 < YG_OP; i++) { // output pixels 2i - 1, 2i <- input pixel i
                            const int32_t lo = s[2 * i], hi = s[2 * i + 1];
                            d[4 * i - 2] = lo, d[4 * i - 1] = hi;
                            if (2 * i < YG_OP)
                                d[4 * i] = lo, d[4 * i + 1] = hi;
                        }
                    }
                    aie::commit(z);
                }
            }
        }
        aie::release(x);
    }
}
