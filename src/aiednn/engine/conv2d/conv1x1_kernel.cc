/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// aiednn conv1x1: the int8 1x1 stride-1 convolution of one layer in one launch per image group, on the caller's own
// P8 buffers, in place. One text serves every model: the geometry is the template arguments, the arithmetic after
// the int32 accumulator is the epilogue policy of the layer record L (src/aiednn/engine/micro/conv_epilogue.h, its 64-lane
// entries: a tile of 8 px x 8 channels is requantized in one step).
//
//   aiednn_conv1x1<L, CB, CO, NR, W, PITCH, ROWB, NQ, XRING, WSHARE, RING_W>      (x, w, z)
//
// The walk (the yolo engine family inst_cv, statement for statement): a core holds the weights of its output planes
// for the whole launch; per output row it loads the row's input planes (in NQ channel parts), runs 8-px tiles with
// up to four output planes per accumulator group, requantizes into the output block and applies the activation in
// place; an output block holds ROWB rows.
//
// Template arguments (src/aiednn/engine/conv1x1.py derives them from a layer descriptor):
//   L         the layer record (generated `<name>_layer.h`): `typedef <policy><L> epilogue`, the policy's constants,
//             `params()` = the [MESH][epilogue::psz(WP)] parameter records
//   CB / CO   input / output planes (channels / 8; CO padded up so that the windows below tile it)
//   NR / W    rows and px per row
//   PITCH     the P8 row pitch in bytes
//   ROWB      output rows per stored block (divides NR / MESH)
//   NQ        channel parts per row: the x block is CB / NQ planes of one row; with NQ > 1 the partial sums of a row
//             are kept between the parts
//   XRING     the input stream: 0 = broadcast to the mesh row straight from the shim; N >= 1 = through a MemTile
//             ring of depth N
//   WSHARE    the weight stream: 1 = one stream per mesh column, held in its MemTile across launches (the block
//             depends on the column only); 0 = one stream per core through a MemTile ring of depth RING_W, kept
//   MESH      mesh rows = columns (4);  WP, XW, WBLK, ZW  derived shapes (the generator passes literals)
//   PLANE     bytes between two planes of the caller's P8 buffers ((NR + 2) PITCH)
//
// Output planes. A core writes a window of WP planes (ng groups of gs = min(4, opc) planes) starting at plane
// wstep * pm, so the windows of the mesh columns tile the CO planes: the first starts at plane 0, the last ends at
// CO. Neighbouring windows overlap when WP > wstep and then compute the same planes (identical bytes twice). The
// step is affine in the column index (the kernel analysis rejects a clamped window).
//
// Tensors (logical shapes; the caller's P8 buffers are mapped onto them by the `#pragma aie_layout` lines above the
// template, which aiehlc emits per instance):
//   x   [NR][CB 8 W]     interior rows; a block is one row x CB / NQ planes
//   w   [MESH][WBLK]     per mesh column its WP planes, each [cb][k][n] (mmul operand order)
//   z   [NR][CO 8 W]
// Mesh: core (pm, pn) computes output planes wstep pm .. + WP and output rows (NR / MESH) pn ...
// The kernel prologue of the program (between its two prologue marker lines) includes aiehlc_lut8.h, and under
// `#if defined(__chess__) || defined(AIE_API_X86EMU_H)` conv_epilogue.h and conv1x1.h; then the layer records.

#pragma aie_layout(x, PITCH + 8, NR:PITCH, CB:PLANE, W * 8:1)
#pragma aie_layout(z, PITCH + 8, NR:PITCH, CO:PLANE, W * 8:1)
template <typename L, int CB, int CO, int NR, int W, int PITCH, int ROWB, int NQ = 1, int XRING = 0, int WSHARE = 1,
          int RING_W = 1, int MESH = 4, int WP = CO / MESH, int XW = CB * W * 8, int WBLK = CB * WP * 64,
          int ZW = CO * W * 8, int PLANE = (NR + 2) * PITCH>
__global__ void aiednn_conv1x1(aie::port<input_window_int8 *, aie::shape<NR, XW>> x,
                               aie::port<input_window_int8 *, aie::shape<MESH, WBLK>> w,
                               aie::port<output_window_int8 *, aie::shape<NR, ZW>> z) {
    typedef L::epilogue EP;
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM;
    constexpr int nrow = NR / MESH, ipx = W * 8, nt = (W + 7) / 8, cbs = CB / NQ;
    constexpr int opc = (CO + MESH - 1) / MESH, gs = opc < 4 ? opc : 4, ng = (opc + gs - 1) / gs;
    constexpr int wstep = (CO - WP) / (MESH - 1);
    static_assert(nrow * MESH == NR && nrow % ROWB == 0, "ROWB must divide the core's rows, the rows split over the mesh");
    static_assert(WP == ng * gs && wstep * (MESH - 1) == CO - WP && wstep <= WP, "the plane windows of the columns tile CO");
    static_assert(cbs * NQ == CB && XW == CB * ipx && ZW == CO * ipx && WBLK == CB * WP * 64, "the port shapes are those of the geometry");
    static_assert(ipx >= 64 && ipx % 32 == 0 && XRING >= 0, "a row is at least one 8-px tile, whole 32-byte steps");
    const int pm = aie::program_id(0), pn = aie::program_id(1);
#if WSHARE
    const int8_t *wp = aie::load_buffer(w, {pm, 0}, {1, WBLK},
                                        {.depth = 1, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64});
#else
    const int8_t *wp = aie::load_buffer(w, {pm, 0}, {1, WBLK},
                                        {.resident = true, .stage = aie::stage::memtile_ring, .ring = RING_W, .keep = true, .align = 64});
#endif
    /* the column's parameter record: the int32 bias of its 8 WP channels, then the epilogue policy's part */
    const int8_t *pp = (const int8_t *)L::params() + pm * EP::psz(WP);
    EP::modes();
    EP::column ck;
    EP::column_load(ck, pp, WP);
    aie::vector<int32_t, 32> bvj[WP]; /* the bias of each window plane on the 32 lanes of a tile half */
    EP::plane64 pk[WP];               /* the requantize constants of each window plane */
    for (int p = 0; p < WP; p++) {
        bvj[p] = aiednn::micro::ep_bias32(pp, p);
        pk[p] = EP::plane64_load(pp, WP, p);
    }
    alignas(64) int32_t acc[WP][nt][64]; /* partial sums of the earlier channel parts (NQ > 1), per plane and tile */
    for (int rb = 0; rb < nrow / ROWB; rb++) { /* output blocks of ROWB rows of the core's window */
        int8_t *o = aie::store_buffer(z, {nrow * pn + ROWB * rb, wstep * pm * ipx}, {ROWB, WP * ipx}, {.depth = 2, .align = 64});
        for (int q = 0; q < ROWB; q++) {
            const int R = nrow * pn + ROWB * rb + q;
            int8_t *orow = o + q * WP * ipx;
            for (int h = 0; h < NQ; h++) { /* channel part: planes cbs h .. cbs h + cbs - 1 */
#if XRING == 0 && W % 8 == 0
                const int8_t *xr = aie::load_buffer(x, {R, cbs * h * ipx}, {1, cbs * ipx},
                                                    {.depth = 2, .share = aie::share::broadcast, .align = 64});
#elif XRING == 0
                const int8_t *xr = aie::load_buffer(x, {R, cbs * h * ipx}, {1, cbs * ipx}, {.depth = 2, .share = aie::share::broadcast});
#elif W % 8 == 0
                const int8_t *xr = aie::load_buffer(x, {R, cbs * h * ipx}, {1, cbs * ipx},
                                                    {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = XRING, .align = 64});
#else
                const int8_t *xr = aie::load_buffer(x, {R, cbs * h * ipx}, {1, cbs * ipx},
                                                    {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = XRING});
#endif
                for (int t = 0; t < nt; t++) { /* 8 px per tile at byte offset off; the last tile ends at the row */
                    const int off = (64 * t < ipx - 64) ? 64 * t : ipx - 64;
                    for (int g = 0; g < ng; g++) { /* up to four window planes per group */
                        aie::accum<acc32, 64> s0, s1, s2, s3;
                        AIEDNN_C1_SEED(s0, bvj[gs * g + 0], acc[gs * g + 0][t], h == 0)
                        if (gs > 1) {
                            AIEDNN_C1_SEED(s1, bvj[gs * g + 1], acc[gs * g + 1][t], h == 0)
                        }
                        if (gs > 2) {
                            AIEDNN_C1_SEED(s2, bvj[gs * g + 2], acc[gs * g + 2][t], h == 0)
                        }
                        if (gs > 3) {
                            AIEDNN_C1_SEED(s3, bvj[gs * g + 3], acc[gs * g + 3][t], h == 0)
                        }
                        MM m0(s0), m1(s1), m2(s2), m3(s3);
#pragma chess_prepare_for_pipelining
                        for (int cb = 0; cb < cbs; cb++) {
#if W % 8 == 0
                            const aie::vector<int8_t, 64> a = aie::load_v<64>(xr + cb * ipx + off);
#else
                            const aie::vector<int8_t, 64> a = aie::load_unaligned_v<64>(xr + cb * ipx + off, 32);
#endif
                            m0.mac(a, aie::load_v<64>(wp + ((gs * g + 0) * CB + cbs * h + cb) * 64));
                            if (gs > 1)
                                m1.mac(a, aie::load_v<64>(wp + ((gs * g + 1) * CB + cbs * h + cb) * 64));
                            if (gs > 2)
                                m2.mac(a, aie::load_v<64>(wp + ((gs * g + 2) * CB + cbs * h + cb) * 64));
                            if (gs > 3)
                                m3.mac(a, aie::load_v<64>(wp + ((gs * g + 3) * CB + cbs * h + cb) * 64));
                        }
                        const aie::accum<acc32, 64> r0 = m0.to_accum();
                        AIEDNN_C1_FIN(EP, r0, acc[gs * g + 0][t], pk[gs * g + 0], orow + (gs * g + 0) * ipx + off, h == NQ - 1)
                        if (gs > 1) {
                            const aie::accum<acc32, 64> r1 = m1.to_accum();
                            AIEDNN_C1_FIN(EP, r1, acc[gs * g + 1][t], pk[gs * g + 1], orow + (gs * g + 1) * ipx + off, h == NQ - 1)
                        }
                        if (gs > 2) {
                            const aie::accum<acc32, 64> r2 = m2.to_accum();
                            AIEDNN_C1_FIN(EP, r2, acc[gs * g + 2][t], pk[gs * g + 2], orow + (gs * g + 2) * ipx + off, h == NQ - 1)
                        }
                        if (gs > 3) {
                            const aie::accum<acc32, 64> r3 = m3.to_accum();
                            AIEDNN_C1_FIN(EP, r3, acc[gs * g + 3][t], pk[gs * g + 3], orow + (gs * g + 3) * ipx + off, h == NQ - 1)
                        }
                    }
                }
                if (h == NQ - 1)
                    AIEDNN_EP_ACTIVATE(EP, ck, orow, WP * ipx / 32) /* in place */
                aie::release(x);
            }
        }
        aie::commit(z);
    }
    aie::release(w);
}
