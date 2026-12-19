/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// aiednn conv3x3 band: the int8 3x3 stride-1 convolution (padding 1) of one layer in one launch per image group, on
// the caller's own P8 buffers, as C++ template kernels. One text serves every model: the geometry is the template
// arguments, the model's arithmetic after the int32 accumulator (requantize, activation, fused residual add, the
// layout of the parameter record) is the epilogue policy of the layer record L (src/aiednn/engine/micro/conv_epilogue.h).
//
//   aiednn_conv3x3    <L, CB, CO, NR, W, ROWB, NQ, BAND2, RING_X>            (x, w, z)        conv + epilogue
//   aiednn_conv3x3_add<L, CB, CO, NR, W, ROWB, NQ, BAND2, RING_X, ADDCOPY>   (x, w, res, z)   + fused residual add
//
// The two kernels are one body: aiednn_conv3x3 is aiednn_conv3x3_add without the lines between `// add{` and
// `// }add` (src/aiednn/engine/test/test_conv3x3_band_twins.py holds them to that). They are two kernels because the
// add has a fourth port and a template parameter cannot select the port list (the text front end decides `#if`
// before it instantiates templates).
//
// Template arguments (example/aiednn/gen_conv3x3.py derives them from a layer descriptor, src/aiednn/engine/conv3x3_band.py):
//   L         the layer record (generated `<name>_layer.h`): `typedef <policy><L> epilogue`, the policy's constants,
//             `params()` = the [MESH][epilogue::psz(CO / MESH)] parameter records, one per mesh column
//   CB / CO   input / output planes (channels / 8);  NR / W  output rows and px per row
//   ROWB      output rows per stored block (divides NR / MESH; 2 ROWB (CO / MESH) 8 W <= 16 KB)
//   NQ        weight blocks per plane (a block 9 (CB / NQ) 64 B is at most 8 KB)
//   BAND2     1: two static band rows, the newest padded row is used in its DMA window (W a multiple of 8);
//             0: three band slots, shifted down one row per output row
//   RING_X    MemTile ring depth of the input stream
//   ADDCOPY   (add) 1: each addend row is copied out of its rider window and released in its round; 0: this row's
//             and the next row's addend windows are held until the row is computed
//   MESH      mesh rows = columns (4)
//   XR, XW, ZW, WCF   the port shapes (defaults derived; the generator passes them as literals)
//
// Tensors (logical shapes; the caller's P8 buffers are mapped onto them by the `#pragma aie_layout` lines above
// each template: aiehlc substitutes them per instance and emits them above each one, so layers of different buffer
// layouts are instances of this one text; PITCH = the P8 row pitch in bytes, PLANE = bytes between two planes):
//   x   [NR + 2][CB 8 (W + 2)]   padded rows (zero-point border), CB planes per row
//   w   [MESH][WCF]              per mesh column: for each output row of a core, its planes' NQ blocks,
//                                each [tap][cb][k][n] in mmul operand order (conv3x3_band.pack_weights)
//   res [NR + 2][CO 8 W]         the addend in padded rows (row k of the core at round k: it rides the x stream)
//   z   [NR][CO 8 W]
// Mesh: core (pm, pn) computes output planes (CO / MESH) pm .. and output rows (NR / MESH) pn ..; the weights are
// one broadcast stream per mesh column, kept in the column's MemTile for the launch group.
// Band: output row y needs padded rows y, y + 1, y + 2: one new padded row is loaded per output row.
//
// The kernel prologue of the program that instantiates the kernels (between its two prologue marker lines; this
// comment must not spell the markers, they are found by line):
//   #include "aiehlc_lut8.h"
//   #if defined(__chess__) || defined(AIE_API_X86EMU_H)
//   #include "conv_epilogue.h"
//   #include "conv3x3_band.h"
//   #endif
//   #include "<name>_layer.h"      (one per layer)
// Not in this kernel (the generator refuses such a layer): resident weights, a weight stream over 480 KB per column,
// more than 4 output planes per column, a mesh other than 4 x 4.

#pragma aie_layout(x, 0, XR:PITCH, CB:PLANE, (W + 2) * 8:1)
#pragma aie_layout(z, PITCH + 8, NR:PITCH, CO:PLANE, W * 8:1)
template <typename L, int CB, int CO, int NR, int W, int ROWB, int NQ, int BAND2, int RING_X, int MESH = 4,
          int XR = NR + 2, int XW = CB * (W + 2) * 8, int ZW = CO * W * 8,
          int WCF = (NR / MESH) * (CO / MESH) * 9 * CB * 64, int PITCH = (W + 2) * 8, int PLANE = XR * PITCH>
__global__ void aiednn_conv3x3(aie::port<input_window_int8 *, aie::shape<XR, XW>> x,
                               aie::port<input_window_int8 *, aie::shape<MESH, WCF>> w,
                               aie::port<output_window_int8 *, aie::shape<NR, ZW>> z) {
    typedef L::epilogue EP;
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM;
    constexpr int nrow = NR / MESH, opc = CO / MESH, nt = (W + 7) / 8, rowp = 64 * nt;
    constexpr int ipx = W * 8, ipx2 = (W + 2) * 8, cbs = CB / NQ, blkb = 9 * cbs * 64, nblk = nrow / ROWB;
    constexpr int brow = BAND2 ? XW : XW + 128; /* a band row; the slack is for the overhang of the last 8-px tile */
    static_assert(opc == 1 || opc == 2 || opc == 4, "1, 2 or 4 output planes per mesh column (CO = MESH, 2 MESH or 4 MESH)");
    static_assert(nrow * MESH == NR && opc * MESH == CO, "rows and planes must split over the mesh");
    static_assert(XR == NR + 2 && XW == CB * ipx2 && ZW == CO * ipx, "the port shapes are those of the geometry");
    static_assert(XW % 32 == 0, "a padded row block must be a multiple of 32 bytes");
    static_assert(cbs * NQ == CB && blkb <= 8192, "a weight block is at most 8 KB: more blocks per plane (NQ)");
    static_assert(WCF == nrow * opc * NQ * blkb && WCF <= 491520, "the column's weight stream is kept in its MemTile (480 KB)");
    static_assert(nblk * ROWB == nrow, "the output block rows must divide the core's rows (ROWB)");
    static_assert(!BAND2 || W % 8 == 0, "BAND2 needs rows of whole 8-px tiles (no slack behind a band row)");
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    /* the column's parameter record: the int32 bias of its 8 opc channels, then the epilogue policy's part */
    const int8_t *pp = (const int8_t *)L::params() + pm * EP::psz(opc);
    const int32_t *bp = (const int32_t *)pp;
    EP::modes();
    EP::column ck;
    EP::column_load(ck, pp, opc);
    /* the requantize constants of the core's planes; loaded here, before the bias patterns (loaded inside the bias
       loop below, chess kept three more vector moves in the q31 add loop: +1.3 us per image on ResNet-18 layer 3) */
    EP::plane pk[opc];
    for (int p = 0; p < opc; p++)
        pk[p] = EP::plane_load(pp, opc, p);
    alignas(64) int32_t bpat[opc][32];
    for (int p = 0; p < opc; p++)
        for (int i = 0; i < 32; i++) /* lane i of a 32-lane half is (pixel i / 8, channel i % 8) */
            bpat[p][i] = bp[8 * p + (i & 7)];
    aie::accum<acc32, 64> binit[opc]; /* the bias starts each plane's accumulator */
    for (int p = 0; p < opc; p++) {
        const aie::vector<int32_t, 32> bv = aie::load_v<32>(bpat[p]);
        aie::accum<acc32, 32> bh;
        bh.from_vector(bv, 0);
        binit[p].insert(0, bh);
        binit[p].insert(1, bh);
    }
#if BAND2
    alignas(64) static int8_t band[2][brow];
#else
    alignas(64) static int8_t band[3][brow];
#endif
    alignas(64) static int8_t sc[opc][rowp]; /* one output row, requantized: nt tiles of 8 px per plane */
#if NQ > 1
    alignas(64) static int32_t sacc[nt][64]; /* partial sums of one plane's tiles between its weight blocks */
#endif
    { /* padded row 0 of the core's band */
        const int8_t *xr = aie::load_buffer(x, {nrow * pn + 0, 0}, {1, XW},
                                            {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X});
        AIEDNN_C3_COPY(band[0], xr, XW)
        aie::release(x);
        AIEDNN_C3_ZERO(band[0], XW, brow)
    }
    { /* padded row 1 */
        const int8_t *xr = aie::load_buffer(x, {nrow * pn + 1, 0}, {1, XW},
                                            {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X});
        AIEDNN_C3_COPY(band[1], xr, XW)
        aie::release(x);
        AIEDNN_C3_ZERO(band[1], XW, brow)
    }
    for (int rb = 0; rb < nblk; rb++) {
        int8_t *o = aie::store_buffer(z, {nrow * pn + ROWB * rb, opc * pm * ipx}, {ROWB, opc * ipx}, {.depth = 2, .align = 64});
        for (int q = 0; q < ROWB; q++) {
            const int y = ROWB * rb + q; /* output row of the core: padded rows y, y + 1, y + 2 */
#if !BAND2
            /* fixed slots: slot 0 = padded row y, slot 1 = y + 1, slot 2 = y + 2. Rows shift down, then row y + 2 loads */
            if (y > 0) {
                AIEDNN_C3_COPY(band[0], band[1], brow)
                AIEDNN_C3_COPY(band[1], band[2], brow)
            }
#endif
            const int8_t *xr = aie::load_buffer(x, {nrow * pn + y + 2, 0}, {1, XW},
                                                {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X});
#if BAND2
            /* band rows 0 (padded row y) and 1 (y + 1) are static; row y + 2 is used in its DMA window until the row is done */
            const int8_t *rp[3] = {band[0], band[1], xr};
#else
            AIEDNN_C3_COPY(band[2], xr, XW)
            aie::release(x);
            AIEDNN_C3_ZERO(band[2], XW, brow)
            const int8_t *rp[3] = {band[0], band[1], band[2]};
#endif
            int8_t *orow = o + q * opc * ipx;
            for (int p = 0; p < opc; p++) { /* plane p: its NQ weight blocks of this row, one block at a time */
                for (int h = 0; h < NQ; h++) {
                    const int8_t *ws = aie::load_buffer(w, {pm, ((y * opc + p) * NQ + h) * blkb}, {1, blkb},
                                                        {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64});
                    for (int t = 0; t < nt; t++) { /* pixels 8 t .. 8 t + 7 */
                        aie::accum<acc32, 64> ai = binit[p];
#if NQ > 1
                        if (h > 0) { /* the partial sums of the earlier blocks */
                            aie::accum<acc32, 32> s0, s1;
                            s0.from_vector(aie::load_v<32>(sacc[t]), 0);
                            s1.from_vector(aie::load_v<32>(sacc[t] + 32), 0);
                            ai.insert(0, s0);
                            ai.insert(1, s1);
                        }
#endif
                        MM m(ai);
                        for (int dy = 0; dy < 3; dy++)
                            for (int dx = 0; dx < 3; dx++)
                                for (int cbl = 0; cbl < cbs; cbl++)
                                    m.mac(aie::load_unaligned_v<64>(rp[dy] + (h * cbs + cbl) * ipx2 + t * 64 + dx * 8, 8),
                                          aie::load_v<64>(ws + ((dy * 3 + dx) * cbs + cbl) * 64));
                        const aie::accum<acc32, 64> r = m.to_accum();
#if NQ > 1
                        if (h < NQ - 1) {
                            aie::store_v(sacc[t], r.extract<32>(0).to_vector<int32_t>(0));
                            aie::store_v(sacc[t] + 32, r.extract<32>(1).to_vector<int32_t>(0));
                        } else {
                            AIEDNN_C3_REQ(EP, r, pk[p], sc[p] + t * 64)
                        }
#else
                        AIEDNN_C3_REQ(EP, r, pk[p], sc[p] + t * 64)
#endif
                    }
                    aie::release(w);
                }
            }
#if BAND2 /* the row y + 1 becomes the oldest; the newest row (still in its window) enters the band */
            AIEDNN_C3_COPY(band[0], band[1], brow)
            AIEDNN_C3_COPY(band[1], xr, XW)
            aie::release(x);
#endif
            AIEDNN_EP_ACTIVATE(EP, ck, &sc[0][0], opc * rowp / 32)
            for (int p = 0; p < opc; p++)
                for (int i = 0; i < ipx; i += 32) /* pixels 0 .. W - 1 of the plane row; the overhang is dropped */
                    aie::store_v(orow + p * ipx + i, aie::load_v<32>(sc[p] + i));
        }
        aie::commit(z);
    }
}

#pragma aie_layout(x, 0, XR:PITCH, CB:PLANE, (W + 2) * 8:1)
#pragma aie_layout(z, PITCH + 8, NR:PITCH, CO:PLANE, W * 8:1)
#pragma aie_layout(res, 8, XR:PITCH, CO:PLANE, W * 8:1)
template <typename L, int CB, int CO, int NR, int W, int ROWB, int NQ, int BAND2, int RING_X, int ADDCOPY, int MESH = 4,
          int XR = NR + 2, int XW = CB * (W + 2) * 8, int ZW = CO * W * 8,
          int WCF = (NR / MESH) * (CO / MESH) * 9 * CB * 64, int PITCH = (W + 2) * 8, int PLANE = XR * PITCH>
__global__ void aiednn_conv3x3_add(aie::port<input_window_int8 *, aie::shape<XR, XW>> x,
                                   aie::port<input_window_int8 *, aie::shape<MESH, WCF>> w,
                                   aie::port<input_window_int8 *, aie::shape<XR, ZW>> res,
                                   aie::port<output_window_int8 *, aie::shape<NR, ZW>> z) {
    typedef L::epilogue EP;
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM;
    constexpr int nrow = NR / MESH, opc = CO / MESH, nt = (W + 7) / 8, rowp = 64 * nt;
    constexpr int ipx = W * 8, ipx2 = (W + 2) * 8, cbs = CB / NQ, blkb = 9 * cbs * 64, nblk = nrow / ROWB;
    constexpr int brow = BAND2 ? XW : XW + 128; /* a band row; the slack is for the overhang of the last 8-px tile */
    static_assert(opc == 1 || opc == 2 || opc == 4, "1, 2 or 4 output planes per mesh column (CO = MESH, 2 MESH or 4 MESH)");
    static_assert(nrow * MESH == NR && opc * MESH == CO, "rows and planes must split over the mesh");
    static_assert(XR == NR + 2 && XW == CB * ipx2 && ZW == CO * ipx, "the port shapes are those of the geometry");
    static_assert(XW % 32 == 0, "a padded row block must be a multiple of 32 bytes");
    static_assert(cbs * NQ == CB && blkb <= 8192, "a weight block is at most 8 KB: more blocks per plane (NQ)");
    static_assert(WCF == nrow * opc * NQ * blkb && WCF <= 491520, "the column's weight stream is kept in its MemTile (480 KB)");
    static_assert(nblk * ROWB == nrow, "the output block rows must divide the core's rows (ROWB)");
    static_assert(!BAND2 || W % 8 == 0, "BAND2 needs rows of whole 8-px tiles (no slack behind a band row)");
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    /* the column's parameter record: the int32 bias of its 8 opc channels, then the epilogue policy's part */
    const int8_t *pp = (const int8_t *)L::params() + pm * EP::psz(opc);
    const int32_t *bp = (const int32_t *)pp;
    EP::modes();
    EP::column ck;
    EP::column_load(ck, pp, opc);
    /* the requantize constants of the core's planes; loaded here, before the bias patterns (loaded inside the bias
       loop below, chess kept three more vector moves in the q31 add loop: +1.3 us per image on ResNet-18 layer 3) */
    EP::plane pk[opc];
    for (int p = 0; p < opc; p++)
        pk[p] = EP::plane_load(pp, opc, p);
    alignas(64) int32_t bpat[opc][32];
    for (int p = 0; p < opc; p++)
        for (int i = 0; i < 32; i++) /* lane i of a 32-lane half is (pixel i / 8, channel i % 8) */
            bpat[p][i] = bp[8 * p + (i & 7)];
    aie::accum<acc32, 64> binit[opc]; /* the bias starts each plane's accumulator */
    for (int p = 0; p < opc; p++) {
        const aie::vector<int32_t, 32> bv = aie::load_v<32>(bpat[p]);
        aie::accum<acc32, 32> bh;
        bh.from_vector(bv, 0);
        binit[p].insert(0, bh);
        binit[p].insert(1, bh);
    }
#if BAND2
    alignas(64) static int8_t band[2][brow];
#else
    alignas(64) static int8_t band[3][brow];
#endif
    // add{
    const EP::addk ak = EP::add_load();
    // }add
    alignas(64) static int8_t sc[opc][rowp]; /* one output row, requantized: nt tiles of 8 px per plane */
#if NQ > 1
    alignas(64) static int32_t sacc[nt][64]; /* partial sums of one plane's tiles between its weight blocks */
#endif
    // add{
#if ADDCOPY
    alignas(64) static int8_t arow[2][opc * ipx]; /* addend rows y + 1 (in use) and y + 2, by parity */
#else
    const int8_t *ar_cur = 0; /* the addend row of the output row being computed (rider round y + 1) */
#endif
    { /* round 0: addend padded row 0 (the border, unused): acquired and released */
        const int8_t *r0 = aie::load_buffer(res, {nrow * pn + 0, opc * pm * ipx}, {1, opc * ipx},
                                            {.depth = 2, .stage = aie::stage::memtile_ring});
        (void)r0;
        aie::release(res);
    }
    // }add
    { /* padded row 0 of the core's band */
        const int8_t *xr = aie::load_buffer(x, {nrow * pn + 0, 0}, {1, XW},
                                            {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X});
        AIEDNN_C3_COPY(band[0], xr, XW)
        aie::release(x);
        AIEDNN_C3_ZERO(band[0], XW, brow)
    }
    // add{
    { /* round 1: addend padded row 1 = output row 0's addend */
        const int8_t *ag = aie::load_buffer(res, {nrow * pn + 1, opc * pm * ipx}, {1, opc * ipx},
                                            {.depth = 2, .stage = aie::stage::memtile_ring});
#if ADDCOPY
        AIEDNN_C3_COPY(arow[1], ag, opc * ipx)
        aie::release(res);
#else
        ar_cur = ag; /* held until output row 0 is done */
#endif
    }
    // }add
    { /* padded row 1 */
        const int8_t *xr = aie::load_buffer(x, {nrow * pn + 1, 0}, {1, XW},
                                            {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X});
        AIEDNN_C3_COPY(band[1], xr, XW)
        aie::release(x);
        AIEDNN_C3_ZERO(band[1], XW, brow)
    }
    for (int rb = 0; rb < nblk; rb++) {
        int8_t *o = aie::store_buffer(z, {nrow * pn + ROWB * rb, opc * pm * ipx}, {ROWB, opc * ipx}, {.depth = 2, .align = 64});
        for (int q = 0; q < ROWB; q++) {
            const int y = ROWB * rb + q; /* output row of the core: padded rows y, y + 1, y + 2 */
#if !BAND2
            /* fixed slots: slot 0 = padded row y, slot 1 = y + 1, slot 2 = y + 2. Rows shift down, then row y + 2 loads */
            if (y > 0) {
                AIEDNN_C3_COPY(band[0], band[1], brow)
                AIEDNN_C3_COPY(band[1], band[2], brow)
            }
#endif
            // add{
            /* rider round y + 2 (its host round, before the host's row): padded addend row y + 2 */
            const int8_t *ar_next = aie::load_buffer(res, {nrow * pn + y + 2, opc * pm * ipx}, {1, opc * ipx},
                                                     {.depth = 2, .stage = aie::stage::memtile_ring});
#if ADDCOPY
            AIEDNN_C3_COPY(arow[(y + 2) & 1], ar_next, opc * ipx)
            aie::release(res);
#endif
            // }add
            const int8_t *xr = aie::load_buffer(x, {nrow * pn + y + 2, 0}, {1, XW},
                                                {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X});
#if BAND2
            /* band rows 0 (padded row y) and 1 (y + 1) are static; row y + 2 is used in its DMA window until the row is done */
            const int8_t *rp[3] = {band[0], band[1], xr};
#else
            AIEDNN_C3_COPY(band[2], xr, XW)
            aie::release(x);
            AIEDNN_C3_ZERO(band[2], XW, brow)
            const int8_t *rp[3] = {band[0], band[1], band[2]};
#endif
            int8_t *orow = o + q * opc * ipx;
            for (int p = 0; p < opc; p++) { /* plane p: its NQ weight blocks of this row, one block at a time */
                for (int h = 0; h < NQ; h++) {
                    const int8_t *ws = aie::load_buffer(w, {pm, ((y * opc + p) * NQ + h) * blkb}, {1, blkb},
                                                        {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64});
                    for (int t = 0; t < nt; t++) { /* pixels 8 t .. 8 t + 7 */
                        aie::accum<acc32, 64> ai = binit[p];
#if NQ > 1
                        if (h > 0) { /* the partial sums of the earlier blocks */
                            aie::accum<acc32, 32> s0, s1;
                            s0.from_vector(aie::load_v<32>(sacc[t]), 0);
                            s1.from_vector(aie::load_v<32>(sacc[t] + 32), 0);
                            ai.insert(0, s0);
                            ai.insert(1, s1);
                        }
#endif
                        MM m(ai);
                        for (int dy = 0; dy < 3; dy++)
                            for (int dx = 0; dx < 3; dx++)
                                for (int cbl = 0; cbl < cbs; cbl++)
                                    m.mac(aie::load_unaligned_v<64>(rp[dy] + (h * cbs + cbl) * ipx2 + t * 64 + dx * 8, 8),
                                          aie::load_v<64>(ws + ((dy * 3 + dx) * cbs + cbl) * 64));
                        const aie::accum<acc32, 64> r = m.to_accum();
#if NQ > 1
                        if (h < NQ - 1) {
                            aie::store_v(sacc[t], r.extract<32>(0).to_vector<int32_t>(0));
                            aie::store_v(sacc[t] + 32, r.extract<32>(1).to_vector<int32_t>(0));
                        } else {
                            AIEDNN_C3_REQ(EP, r, pk[p], sc[p] + t * 64)
                        }
#else
                        AIEDNN_C3_REQ(EP, r, pk[p], sc[p] + t * 64)
#endif
                    }
                    aie::release(w);
                }
            }
#if BAND2 /* the row y + 1 becomes the oldest; the newest row (still in its window) enters the band */
            AIEDNN_C3_COPY(band[0], band[1], brow)
            AIEDNN_C3_COPY(band[1], xr, XW)
            aie::release(x);
#endif
            AIEDNN_EP_ACTIVATE(EP, ck, &sc[0][0], opc * rowp / 32)
            // add{
            /* after the activation (engine order: table, then the add) */
            for (int p = 0; p < opc; p++)
#if ADDCOPY
                AIEDNN_C3_ADDROW(EP, sc[p], arow[(y + 1) & 1] + p * ipx, ipx, ak)
#else
                AIEDNN_C3_ADDROW(EP, sc[p], ar_cur + p * ipx, ipx, ak)
#endif
            // }add
            for (int p = 0; p < opc; p++)
                for (int i = 0; i < ipx; i += 32) /* pixels 0 .. W - 1 of the plane row; the overhang is dropped */
                    aie::store_v(orow + p * ipx + i, aie::load_v<32>(sc[p] + i));
            // add{
#if !ADDCOPY /* the oldest addend window (row y + 1, used above) is released; row y + 2 is held for the next row */
            aie::release(res);
            ar_cur = ar_next;
#endif
            // }add
        }
        aie::commit(z);
    }
    // add{
#if !ADDCOPY /* the last round's addend row (padded row NR + 1) is not used */
    aie::release(res);
#endif
    // }add
}
