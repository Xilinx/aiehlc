/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// aiednn conv3x3 s2 any: the int8 3x3 STRIDE-2 convolution (padding 1) of one layer in one launch per image group,
// on the caller's own P8 buffers, in place, for ANY geometry: output rows of any number of 8-px tiles (W a multiple
// of 4 px), any number of rows per core, 1 or more output planes per mesh column, layers with fewer output planes
// than mesh columns (the mesh columns then take px strips), a 3-channel stem (one P8 input plane, the weights of
// the channels it does not have are zero) and the fused residual add. The two measured forms of yolo26m
// (conv2d/conv3x3_s2_kernel.cc, the pass form, W 20 / 24; conv3x3_s2_row_kernel.cc, the row form, W 36 / 40) stay
// what they are; this is the row form without their geometry limits.
// One text serves every model: the geometry is the template arguments, the arithmetic after the int32 accumulator
// is the epilogue policy of the layer record L (src/aiednn/engine/micro/conv_epilogue.h), the MAC pass of a tile
// group is src/aiednn/engine/micro/conv3x3_s2.h.
//
//   aiednn_conv3x3s2a<L, CB, CO, NR, W, PITCHI, PITCHO, G, TG, PXS, XALL, ROWB, ADD, RING_X>
//       ADD 0: (x, w, z)      ADD 1: (x, w, res, z), the fused residual add
//
// The walk, per output row of the core: per channel group of G input planes its three padded input rows are split
// into even / odd px; then every output plane takes its weight block of the group (G x 576 B) once and MACs the
// row's tiles with it, TG tiles at a time in registers, the partial sums of the row kept in memory between the
// blocks. After the last group the row is requantized into the output block, activated and (ADD) added in place.
//
// Template arguments (src/aiednn/engine/conv3x3_s2.py derives them from a layer descriptor, walk "any"):
//   L         the layer record (generated `<name>_layer.h`): `typedef <policy><L> epilogue`, the policy's constants,
//             `params()` = the [MESH][epilogue::psz(OPC)] parameter records
//   CB / CO   input / output planes (channels / 8, a stem's 3 channels are one plane)
//   NR / W    OUTPUT rows and px per row (the input is 2 NR x 2 W px); NR a multiple of MESH, W of 4
//   PITCHI    row pitch in bytes of the input P8 buffer (a multiple of 64 holding px 0 .. 2 W)
//   PITCHO    row pitch in bytes of the output P8 buffer
//   G         input planes per weight block;  TG  tiles per accumulator group: 1, 2, 3, 4 or 5, dividing the tiles
//   PXS       1: mesh column pm computes output planes (CO / MESH) pm .. of every px; MESH: every column computes
//             all CO planes of the px strip (W / MESH) pm .. (a layer with fewer planes than mesh columns)
//   XALL      how the input rows reach the core (the shim walk of each has at most three address dimensions):
//             0: a block is the three padded rows of ONE plane under an output row (CB rounds per output row; the
//                row between two output rows is read twice); the core holds the split rows of G planes
//             1: the three rows of ALL CB planes in one block, plane after plane (x is then the plane-major view
//                [CB][2 NR + 2][PITCHI] of the same buffer): one round per output row -- the fused add's form, its
//                addend block rides each round (rider and host have one block per round each)
//             2: every padded row once, in order, one plane per block; the core holds three split rows of all CB
//                planes and moves the last to the first after each output row (rows too long for a block of
//                three, and px strips: a core splits only its own strip of the row)
//   ROWB      output rows per stored block (divides NR / MESH)
//   ADD       1: the layer has a fused residual add (port `res`: the addend at the output geometry); 0: none
//   RING_X    MemTile ring depth of the input stream
//   MESH      mesh rows = columns (4);  XS0, XS1, WCF, ZS0, ZS1, RW  the port shapes (the generator passes literals:
//             x [2 NR + 2][CB PITCHI]; z PXS 1: [NR][CO 8 W], PXS > 1: [NR CO][8 W])
//   XD0, XT0, XD1, XT1  the two outer levels (count, byte step) of the x layout: rows then planes (2 NR + 2,
//             PITCHI, CB, PLANEI), with XALL 1 planes then rows (CB, PLANEI, 2 NR + 2, PITCHI)
//   PLANEI / PLANEO  bytes between two planes of the caller's P8 buffers
//
// Tensors (the caller's P8 buffers are mapped onto the logical tensors by the `#pragma aie_layout` lines above the
// template, which aiehlc emits per instance; the two shapes of z are two views of the same layout):
//   x    rows of planes of pitch bytes; a block is three padded rows of one plane or of all planes, or one row of
//        one plane (XALL). The four cores of a mesh row share the stream of their rows
//   w    [MESH][WCF]  per mesh column its blocks [cg][plane], each [g][tap][k][n] (mmul operand order); with PXS > 1
//        every column's stream holds all the planes
//   res  [NR][CO 8 W] the addend's interior rows; one block per output row, loaded before the row's input block
//        (it rides the input stream)
//   z    interior rows; a block is ROWB rows of the core's planes (and px strip)
// Mesh: core (pm, pn) computes output rows (NR / MESH) pn ...
// The kernel prologue of the program (between its two prologue marker lines) includes aiehlc_lut8.h, and under
// `#if defined(__chess__) || defined(AIE_API_X86EMU_H)` conv_epilogue.h and conv3x3_s2.h; then the layer records.

#pragma aie_layout(x, 0, XD0 : XT0, XD1 : XT1, PITCHI : 1)
#pragma aie_layout(z, PITCHO + 8, NR : PITCHO, CO : PLANEO, W * 8 : 1)
#pragma aie_layout(res, PITCHO + 8, NR : PITCHO, CO : PLANEO, W * 8 : 1)
template <typename L, int CB, int CO, int NR, int W, int PITCHI, int PITCHO, int G, int TG, int PXS, int XALL, int ROWB,
          int ADD, int RING_X, int MESH, int XS0, int XS1, int XD0, int XT0, int XD1, int XT1, int WCF, int ZS0,
          int ZS1, int RW, int PLANEI, int PLANEO>
__global__ void aiednn_conv3x3s2a(
#if XALL == 1
    aie::port<input_window_int8 *, aie::shape<CB, XS0, PITCHI>> x,
#endif
#if XALL != 1
    aie::port<input_window_int8 *, aie::shape<XS0, XS1>> x,
#endif
    aie::port<input_window_int8 *, aie::shape<MESH, WCF>> w,
#if ADD
    aie::port<input_window_int8 *, aie::shape<NR, RW>> res,
#endif
    aie::port<output_window_int8 *, aie::shape<ZS0, ZS1>> z) {
    typedef L::epilogue EP;
    constexpr int opc = CO * PXS / MESH, wc = W / PXS, nrow = NR / MESH, ntc = (wc + 7) / 8, owc = wc * 8;
    constexpr int xsb = PXS == 1 ? PITCHI : (16 * wc + 8 + 63) / 64 * 64; /* bytes of an input row the core reads */
    constexpr int kin = xsb / 64, xpl = XALL ? CB : G;                    /* split planes the core holds */
    constexpr int evb =
        ((32 * kin > 64 * (ntc + 1) ? 32 * kin : 64 * (ntc + 1)) + 63) / 64 * 64; /* a split row: tiles 0 .. ntc */
    constexpr int lastl = owc - 64 * (ntc - 1);                                   /* bytes the row's last tile stores */
    static_assert(nrow * MESH == NR && opc * MESH == CO * PXS && wc * PXS == W,
                  "rows, planes and px strips must split over the mesh");
    static_assert((PXS == 1 || PXS == MESH) && opc >= 1 && (lastl == 32 || lastl == 64),
                  "PXS is 1 or MESH; the core's px are a multiple of 4");
    static_assert(PITCHI % 64 == 0 && PITCHI >= 8 * (2 * W + 1) && 16 * wc * (PXS - 1) + xsb <= PITCHI,
                  "the input pitch is whole 64-byte vectors holding px 0 .. 2 W");
    static_assert(G >= 1 && CB % G == 0 && G * 576 <= 4096 && (CB / G) * opc >= 2,
                  "G divides the input planes, two weight blocks fit the port, a round has at least two blocks");
    static_assert((TG >= 1 && TG <= 5) && ntc % TG == 0 && nrow % ROWB == 0,
                  "TG divides the row's tiles, ROWB the core's rows");
    static_assert(
        XALL >= 0 && XALL <= 2 && (PXS == 1 || XALL == 2) && (ADD == 0 || (XALL == 1 && PXS == 1)),
        "px strips take the input row by row (XALL 2), the fused add blocks of all planes (XALL 1) and whole rows");
    static_assert(WCF == CB * opc * 576 && RW == CO * W * 8,
                  "the weight and addend port shapes are those of the geometry");
    static_assert(XALL == 1 ? (XD0 == CB && XT0 == PLANEI && XD1 == XS0 && XT1 == PITCHI)
                            : (XD0 == XS0 && XT0 == PITCHI && XD1 == CB && XT1 == PLANEI),
                  "the x layout is rows of planes, with XALL 1 planes of rows");
    static_assert(XS0 == 2 * NR + 2 && XS1 == CB * PITCHI &&
                      (PXS == 1 ? (ZS0 == NR && ZS1 == CO * W * 8) : (ZS0 == NR * CO && ZS1 == W * 8)),
                  "the x / z port shapes are those of the geometry");
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    /* the column's parameter record: the int32 bias of its 8 opc channels, then the epilogue policy's part */
    const int8_t *pp = (const int8_t *)L::params() + pm * EP::psz(opc);
    EP::modes();
    const int32_t *Bv = (const int32_t *)pp;
    EP::column ck;
    EP::column_load(ck, pp, opc);
    alignas(64) static int32_t accs[opc][ntc][64]; /* partial sums: the planes x px tiles of the output row */
    alignas(64) static int8_t ev[xpl][3][evb];     /* held plane, input row dy: even px 2i at entry i */
    alignas(64) static int8_t od[xpl][3][evb];     /* the same, odd px 2i + 1 at entry i */
#if ADD
    const EP::addk ak = EP::add_load();
    alignas(64) static int8_t arow[opc * owc]; /* the addend of the output row, per plane */
#endif
#define AIEDNN_S2A_EV(q) (&ev[q0 + (q)][0][0] + 64 * t0)
#define AIEDNN_S2A_OD(q) (&od[q0 + (q)][0][0] + 64 * t0)
#if XALL == 2
    for (int g = 0; g < CB; g++) { /* the first padded row of the core's band; xo: the core's px strip in the row */
        const int8_t *xb = aie::load_buffer(x, {2 * nrow * pn, g * PITCHI}, {1, PITCHI},
                                            {.depth = 2,
                                             .share = aie::share::broadcast,
                                             .stage = aie::stage::memtile_ring,
                                             .ring = RING_X,
                                             .align = 64});
        AIEDNN_S2_SPLIT(xb + 16 * wc * (PXS == 1 ? 0 : pm), kin, ev[g][0], od[g][0])
        aie::release(x);
    }
#endif
    for (int rb = 0; rb < nrow / ROWB; rb++) {
#if PXS == 1
        int8_t *o =
            aie::store_buffer(z, {nrow * pn + ROWB * rb, opc * owc * pm}, {ROWB, opc * owc}, {.depth = 2, .align = 64});
#else
        int8_t *o =
            aie::store_buffer(z, {(nrow * pn + ROWB * rb) * CO, owc * pm}, {ROWB * CO, owc}, {.depth = 2, .align = 64});
#endif
        for (int q = 0; q < ROWB; q++) {
            const int R = nrow * pn + ROWB * rb + q; /* the output row: padded input rows 2 R .. 2 R + 2 */
            int8_t *orow = o + q * opc * owc;
#if ADD
            { /* the addend of this row (the rider's block comes before its host's): copied, released */
                const int8_t *ag = aie::load_buffer(res, {R, opc * owc * pm}, {1, opc * owc},
                                                    {.depth = 2, .stage = aie::stage::memtile_ring});
                AIEDNN_S2A_COPY(arow, ag, opc * owc)
                aie::release(res);
            }
#endif
#if XALL == 1
            { /* the three rows of all planes: [plane][dy][PITCHI] */
                const int8_t *xb = aie::load_buffer(x, {0, 2 * R, 0}, {CB, 3, PITCHI},
                                                    {.depth = 2,
                                                     .share = aie::share::broadcast,
                                                     .stage = aie::stage::memtile_ring,
                                                     .ring = RING_X,
                                                     .align = 64});
                for (int g = 0; g < CB; g++)
                    for (int dy = 0; dy < 3; dy++)
                        AIEDNN_S2_SPLIT(xb + (g * 3 + dy) * xsb, kin, ev[g][dy], od[g][dy])
                aie::release(x);
            }
#elif XALL == 2
            if (R != nrow * pn) /* the last row of the output row before is the first of this one */
                for (int g = 0; g < CB; g++) {
                    AIEDNN_S2A_COPY(ev[g][0], ev[g][2], evb)
                    AIEDNN_S2A_COPY(od[g][0], od[g][2], evb)
                }
            for (int dy = 1; dy < 3; dy++) /* the two new padded rows, each plane's row once */
                for (int g = 0; g < CB; g++) {
                    const int8_t *xb = aie::load_buffer(x, {2 * R + dy, g * PITCHI}, {1, PITCHI},
                                                        {.depth = 2,
                                                         .share = aie::share::broadcast,
                                                         .stage = aie::stage::memtile_ring,
                                                         .ring = RING_X,
                                                         .align = 64});
                    AIEDNN_S2_SPLIT(xb + 16 * wc * (PXS == 1 ? 0 : pm), kin, ev[g][dy], od[g][dy])
                    aie::release(x);
                }
#endif
            for (int cg = 0; cg < CB / G; cg++) {
#if XALL
                const int q0 = cg * G; /* the group's planes among the held ones */
#else
                const int q0 = 0;
                for (int g = 0; g < G; g++) { /* the three rows of plane cg G + g */
                    const int8_t *xb = aie::load_buffer(x, {2 * R, (cg * G + g) * PITCHI}, {3, PITCHI},
                                                        {.depth = 2,
                                                         .share = aie::share::broadcast,
                                                         .stage = aie::stage::memtile_ring,
                                                         .ring = RING_X,
                                                         .align = 64});
                    for (int dy = 0; dy < 3; dy++)
                        AIEDNN_S2_SPLIT(xb + dy * PITCHI, kin, ev[g][dy], od[g][dy])
                    aie::release(x);
                }
#endif
                for (int ob = 0; ob < opc; ob++) {
                    const int8_t *wb = aie::load_buffer(w, {pm, (opc * cg + ob) * (G * 576)}, {1, G * 576},
                                                        {.depth = 2,
                                                         .share = aie::share::broadcast,
                                                         .stage = aie::stage::memtile,
                                                         .keep = true,
                                                         .align = 64});
                    for (int t0 = 0; t0 < ntc; t0 += TG) {
                        int32_t *ap = &accs[ob][t0][0];
#if TG == 5
                        AIEDNN_S2A_GROUP5(AIEDNN_S2A_EV, AIEDNN_S2A_OD, evb, wb, G, cg == 0, Bv, ob, ap)
#elif TG == 4
                        AIEDNN_S2A_GROUP4(AIEDNN_S2A_EV, AIEDNN_S2A_OD, evb, wb, G, cg == 0, Bv, ob, ap)
#elif TG == 3
                        AIEDNN_S2A_GROUP3(AIEDNN_S2A_EV, AIEDNN_S2A_OD, evb, wb, G, cg == 0, Bv, ob, ap)
#elif TG == 2
                        AIEDNN_S2A_GROUP2(AIEDNN_S2A_EV, AIEDNN_S2A_OD, evb, wb, G, cg == 0, Bv, ob, ap)
#else
                        AIEDNN_S2A_GROUP1(AIEDNN_S2A_EV, AIEDNN_S2A_OD, evb, wb, G, cg == 0, Bv, ob, ap)
#endif
                    }
                    aie::release(w);
                }
            }
            /* requantize the row (opc planes x the core's px) into the output block, then the activation in place */
            for (int ob = 0; ob < opc; ob++) {
                const EP::plane64 mv = EP::plane64_load(pp, opc, ob); /* the requantize constants of plane ob */
                for (int t = 0; t < ntc; t++) {
                    aie::accum<acc32, 64> s;
                    s.from_vector(aie::load_v<64>(accs[ob][t]), 0);
                    const aie::vector<int8_t, 64> qv = EP::requant64(s, mv);
                    int8_t *dst = orow + owc * ob + 64 * t;
                    if (t < ntc - 1 || lastl == 64)
#if (W / PXS * 8) % 64 == 0
                        aie::store_v(dst, qv);
#else
                        aie::store_unaligned_v(dst, qv, 32);
#endif
                    else
                        aie::store_unaligned_v(dst, qv.extract<32>(0), 32); /* the last tile: its 4 px only */
                }
            }
            AIEDNN_EP_ACTIVATE(EP, ck, orow, opc * owc / 32) /* in place: the opc planes of the row */
#if ADD
            for (int ob = 0; ob < opc; ob++)
                AIEDNN_S2A_ADDROW(EP, orow + ob * owc, arow + ob * owc, owc, ak)
#endif
        }
        aie::commit(z);
    }
#undef AIEDNN_S2A_EV
#undef AIEDNN_S2A_OD
}
