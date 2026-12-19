/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// aiednn conv3x3 pass: the int8 3x3 stride-1 convolution (padding 1) of one layer in one launch per image group, on
// the caller's own P8 buffers, in the PASS form: the column's weights cross the array once per image (one held round
// per mesh column, replayed per row group), each pass serves RPP output rows of a core, the partial sums of every
// (row, plane, tile) are kept between the passes. One text serves every model: the geometry is the template
// arguments, the arithmetic after the int32 accumulator is the epilogue policy of the layer record L
// (src/aiednn/engine/micro/conv_epilogue.h), the tile micro-kernels are the macros of src/aiednn/engine/micro/conv3x3_pass.h.
//
//   aiednn_conv3x3p<L, CB, CO, NR, W, PITCH, ROWB, RPP, NQ, TG, RING_X, ADD, ADDP, VR, VW>
//       ADD 0: (x, w, z)      ADD 1: (x, w, res, z), the fused residual add
//
// One template kernel: the parameter ADD selects the port list (`#if ADD` around the `res` port and the add's
// lines). aiehlc resolves the conditionals of an instance after the arguments are substituted
// (src/llvm/convautotile/kernel_template.cpp), so every text reader sees the port list of that instance.
//
// Template arguments (src/aiednn/engine/conv3x3_pass.py derives them from a layer descriptor):
//   L         the layer record (generated `<name>_layer.h`): `typedef <policy><L> epilogue`, the policy's constants,
//             ZP_OUT (the output border value), `params()` = the [MESH][epilogue::psz(CO / MESH)] parameter records
//   CB / CO   input / output planes (channels / 8)
//   NR / W    rows and px per row of the RUN (rows split over the mesh, W as the tile group needs)
//   PITCH     the P8 row pitch in bytes (a multiple of 64): the x block holds whole pitch rows
//   ROWB      output rows per stored block (divides NR / MESH);  RPP  output rows per pass (divides ROWB)
//   NQ        passes per row group = weight blocks per plane (a block 9 (CB / NQ) 64 B is at most 8 KB)
//   TG        tile group: 1 = one accumulator per 8-px tile (W = 8 NT); 3 = the three tiles of W 20 / 24 together;
//             5 = five tile accumulators together (W = 8 NT, NT a multiple of 5)
//   RING_X    MemTile ring depth of the input stream
//   ADD       1: the layer has a fused residual add (port `res`); 0: none
//   ADDP      (ADD 1) 0: one add chain per 32 bytes; 2: four independent chains per 128-byte step
//   VR / VW   valid rows / px of the tensor inside the run (VR = NR, VW = W: no mask). Cells outside get ZP_OUT
//   MESH      mesh rows = columns (4);  XR, WCF, ZW, RRS, RW  the port shapes (the generator passes literals)
//   PLANE     bytes between two planes of the caller's P8 buffers (XR PITCH: planes of NR + 2 pitch rows)
//
// Tensors (logical shapes; the caller's P8 buffers are mapped onto them by the `#pragma aie_layout` lines above
// the template: aiehlc substitutes them per instance and emits them above each one, so layers of different
// buffer layouts are instances of this one text):
//   x   [CB][NR + 2][PITCH]     planes of padded rows; pass h of a row group loads {CB / NQ, RPP + 2, PITCH}
//   w   [MESH][WCF]             per mesh column ONE round of blocks [h][p], each [tap][cbl][k][n] (mmul order)
//   res [NR NQ / RPP][CO RSEG]  the addend's interior rows of a row group in NQ segments of RSEG = RPP PITCH / NQ
//                               bytes per plane (it rides the x stream, so it comes in the core's rounds)
//   z   [NR][CO 8 W]
// Mesh: core (pm, pn) computes output planes (CO / MESH) pm .. and output rows (NR / MESH) pn ...
// The kernel prologue of the program (between its two prologue marker lines) includes aiehlc_lut8.h, and under
// `#if defined(__chess__) || defined(AIE_API_X86EMU_H)` conv_epilogue.h, conv3x3_band.h, conv3x3_pass.h; then the
// layer records.

#pragma aie_layout(x, 0, CB:PLANE, XR:PITCH, PITCH:1)
#pragma aie_layout(z, PITCH + 8, NR:PITCH, CO:PLANE, W * 8:1)
#pragma aie_layout(res, PITCH + 8, RRS:RPP * PITCH / NQ, CO:PLANE, RPP * PITCH / NQ:1)
template <typename L, int CB, int CO, int NR, int W, int PITCH, int ROWB, int RPP, int NQ, int TG, int RING_X,
          int ADD = 0, int ADDP = 0, int VR = NR, int VW = W, int MESH = 4, int XR = NR + 2,
          int WCF = (CO / MESH) * 9 * CB * 64, int ZW = CO * W * 8, int RRS = NR * NQ / RPP,
          int RW = CO * (RPP * PITCH / NQ), int PLANE = XR * PITCH>
__global__ void aiednn_conv3x3p(aie::port<input_window_int8 *, aie::shape<CB, XR, PITCH>> x,
                                aie::port<input_window_int8 *, aie::shape<MESH, WCF>> w,
#if ADD
                                aie::port<input_window_int8 *, aie::shape<RRS, RW>> res,
#endif
                                aie::port<output_window_int8 *, aie::shape<NR, ZW>> z) {
    typedef L::epilogue EP;
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM;
    constexpr int nrow = NR / MESH, opc = CO / MESH, nt = (W + 7) / 8, ipx = W * 8;
    constexpr int cbs = CB / NQ, blkb = 9 * cbs * 64, nblk = nrow / ROWB, xpl = (RPP + 2) * PITCH;
    static_assert(opc == 1 || opc == 2 || opc == 4, "1, 2 or 4 output planes per mesh column (CO = MESH, 2 MESH or 4 MESH)");
    static_assert(nrow * MESH == NR && opc * MESH == CO, "rows and planes must split over the mesh");
    static_assert(XR == NR + 2 && ZW == CO * ipx && PITCH % 64 == 0, "the port shapes are those of the geometry");
    static_assert(cbs * NQ == CB && blkb <= 8192, "a weight block is at most 8 KB: more blocks per plane (NQ)");
    static_assert(WCF == opc * NQ * blkb && WCF <= 491520, "one round of the column's weight blocks, kept in its MemTile");
    static_assert(nblk * ROWB == nrow && ROWB % RPP == 0, "RPP must divide ROWB and ROWB the core's rows");
    static_assert(TG == 1 || TG == 3 || TG == 5, "the tile group is 1, 3 or 5");
    static_assert(TG != 1 || (W == 8 * nt && nt * 64 <= PITCH), "TG 1: a row is whole 8-px tiles inside the pitch");
    /* TG 1, the pitch ends with the row's px: the last tile's padded px 8 NT, 8 NT + 1 feed masked px only */
    static_assert(TG != 1 || nt * 64 + 64 <= PITCH || VW <= W - 2, "TG 1: the last tile reads past the row pitch");
    static_assert(TG != 3 || ((W == 20 || W == 24) && W * 8 + 32 <= PITCH), "TG 3: W 20 or 24");
    static_assert(TG != 5 || (W == 8 * nt && nt % 5 == 0 && nt * 64 + 64 <= PITCH), "TG 5: W = 8 NT, NT a multiple of 5");
    static_assert(VR <= NR && VW <= W && VR > NR - nrow, "the valid region lies in the run");
#if ADD
    constexpr int rseg = RPP * PITCH / NQ; /* bytes of one addend segment per plane */
    static_assert(rseg * NQ == RPP * PITCH && rseg % 16 == 0, "an addend segment is RPP PITCH / NQ bytes, whole 16-byte steps");
    static_assert(RRS * RPP == NR * NQ && RW == CO * rseg, "the addend port is [NR NQ / RPP][CO RSEG]");
    static_assert(ADDP == 0 || (ADDP == 2 && ipx % 128 == 0), "ADDP 2 needs plane rows of whole 128-byte steps");
#endif
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    /* the column's parameter record: the int32 bias of its 8 opc channels, then the epilogue policy's part */
    const int8_t *pp = (const int8_t *)L::params() + pm * EP::psz(opc);
    EP::modes();
    EP::column ck;
    EP::column_load(ck, pp, opc);
    EP::plane pk[opc]; /* the requantize constants of the core's planes */
    for (int p = 0; p < opc; p++)
        pk[p] = EP::plane_load(pp, opc, p);
    aie::accum<acc32, 64> binit[opc]; /* the bias starts each plane's accumulator */
    for (int p = 0; p < opc; p++)
        binit[p] = aiednn::micro::ep_bias64(pp, p);
    /* the partial sums of every (row of the pass, plane, tile) between the passes */
    alignas(64) static int32_t qacc[RPP][opc][nt][64];
#if ADD
    const EP::addk ak = EP::add_load();
    alignas(64) static int8_t arow[opc][RPP * PITCH]; /* the addend bytes of the pass's rows, per plane */
#endif
    for (int rb = 0; rb < nblk; rb++) {
        int8_t *o = aie::store_buffer(z, {nrow * pn + ROWB * rb, opc * pm * ipx}, {ROWB, opc * ipx}, {.depth = 2, .align = 64});
        for (int q = 0; q < ROWB; q += RPP) { /* q is the first of the RPP output rows of a pass */
            const int y = ROWB * rb + q;      /* output row of the core: padded rows y .. y + RPP + 1 */
            int8_t *orow = o + q * opc * ipx;
            for (int h = 0; h < NQ; h++) {
#if ADD
                { /* the addend segment of this round (the rider's chunk comes before its host's): copied, released */
                    const int8_t *ag = aie::load_buffer(res, {(nrow / RPP * pn + y / RPP) * NQ + h, opc * pm * rseg}, {1, opc * rseg},
                                                        {.depth = 2, .stage = aie::stage::memtile_ring});
                    for (int p = 0; p < opc; p++)
                        AIEDNN_C3P_SEGCOPY(arow[p] + h * rseg, ag + p * rseg, rseg)
                    aie::release(res);
                }
#endif
                /* CB / NQ planes x (RPP + 2) padded rows: the rows of all RPP output rows of this pass */
                const int8_t *xg = aie::load_buffer(x, {h * cbs, nrow * pn + y, 0}, {cbs, RPP + 2, PITCH},
                                                    {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X, .align = 64});
                for (int p = 0; p < opc; p++) {
                    /* block (h, p) of the column's held round: the same for every row group */
                    const int8_t *ws = aie::load_buffer(w, {pm, (h * opc + p) * blkb}, {1, blkb},
                                                        {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64});
                    for (int r = 0; r < RPP; r++) { /* row r of the pass reads the block from its padded row r on */
                        const int8_t *const xb = xg + r * PITCH;
                        int32_t (*const qa)[64] = qacc[r][p];
                        int8_t *const sc = orow + (r * opc + p) * ipx;
#if TG == 5
                        for (int tg = 0; tg < nt; tg += 5)
                            AIEDNN_C3P_GROUP5(EP, MM, xb, xpl, PITCH, ws, cbs, h, h == NQ - 1, binit[p], qa, pk[p], sc, tg)
#elif TG == 3 && W == 20
                        AIEDNN_C3P_GROUP3_W20(EP, MM, xb, xpl, PITCH, ws, cbs, h, h == NQ - 1, binit[p], qa, pk[p], sc)
#elif TG == 3
                        AIEDNN_C3P_GROUP3_W24(EP, MM, xb, xpl, PITCH, ws, cbs, h, h == NQ - 1, binit[p], qa, pk[p], sc)
#else
                        for (int t = 0; t < nt; t++)
                            AIEDNN_C3P_TILE1(EP, MM, xb, xpl, PITCH, ws, cbs, h, h == NQ - 1, binit[p], qa, pk[p], sc, t)
#endif
                    }
                    aie::release(w);
                }
                aie::release(x);
            }
            /* the RPP rows of the pass in the output block: activation, fused add, valid region, all in place */
            AIEDNN_EP_ACTIVATE(EP, ck, orow, RPP * opc * ipx / 32)
            for (int r = 0; r < RPP; r++) {
#if ADD
                for (int p = 0; p < opc; p++)
#if ADDP == 2
                    AIEDNN_C3P_ADDROW4(EP, orow + (r * opc + p) * ipx, arow[p] + r * PITCH, ipx, ak)
#else
                    AIEDNN_C3_ADDROW(EP, orow + (r * opc + p) * ipx, arow[p] + r * PITCH, ipx, ak)
#endif
#endif
#if VR < NR || VW < W
                AIEDNN_C3P_MASKROW(orow + r * opc * ipx, opc, ipx, VW, nrow * pn + y + r >= VR, L::ZP_OUT)
#endif
            }
        }
        aie::commit(z);
    }
}
