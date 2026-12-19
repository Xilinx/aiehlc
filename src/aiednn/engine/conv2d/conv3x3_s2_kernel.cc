/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// aiednn conv3x3 s2: the int8 3x3 STRIDE-2 convolution (padding 1) of one layer in one launch per image group, on
// the caller's own P8 buffers, in place, in the PASS form: per channel group the core splits its input rows into
// even and odd px once, then every output plane takes its weight block of the group ONCE and serves all the
// core's output rows with it; the partial sums of every (plane, row, tile) are kept between the channel groups.
// One text serves every model: the geometry is the template arguments, the arithmetic after the int32
// accumulator is the epilogue policy of the layer record L (src/aiednn/engine/micro/conv_epilogue.h, its 64-lane
// entries), the MAC pass is src/aiednn/engine/micro/conv3x3_s2.h.
//
//   aiednn_conv3x3s2<L, CB, CO, NR, W, PITCHI, PITCHO, G, RING_X>      (x, w, z)
//
// The walk (the yolo engine family inst_s2q, pass form, statement for statement): channel group cg = G input
// planes -> their x blocks (all 2 nrow + 1 padded input rows of the core, one plane each), split and released ->
// for each of the core's OPC output planes one weight block [g][tap][64] of the column's held stream -> the rows
// in pairs (six accumulator chains share a weight vector read), an odd last row alone -> after the last group the
// rows are requantized into one output block each, the activation runs in place.
//
// Template arguments (src/aiednn/engine/conv3x3_s2.py derives them from a layer descriptor):
//   L         the layer record (generated `<name>_layer.h`): `typedef <policy><L> epilogue`, the policy's constants,
//             `params()` = the [MESH][epilogue::psz(OPC)] parameter records
//   CB / CO   input / output planes (channels / 8)
//   NR / W    OUTPUT rows and px per row (the input is 2 NR x 2 W px); W is 20 or 24: rows of three 8-px tiles
//   PITCHI    row pitch in bytes of the input P8 buffer (a multiple of 64 holding px 0 .. 2 W)
//   PITCHO    row pitch in bytes of the output P8 buffer
//   G         input planes per weight block: 1 or 2 (the accumulators stay in registers across the G blocks)
//   RING_X    MemTile ring depth of the input stream
//   MESH      mesh rows = columns (4);  OPC = CO / MESH output planes per mesh column: 2, 4 or 8
//   XR, XW, WCF, ZW   the port shapes;  PLANEI / PLANEO  bytes between two planes of the caller's P8 buffers
//   (the generator passes every argument as a literal)
//
// Tensors (logical shapes; the caller's P8 buffers are mapped onto them by the `#pragma aie_layout` lines above the
// template, which aiehlc emits per instance):
//   x   [2 NR + 2][CB PITCHI]   padded rows; a block is the core's 2 nrow + 1 rows of one plane
//   w   [MESH][WCF]             per mesh column its blocks [cg][plane], each [g][tap][k][n] (mmul operand order)
//   z   [NR][CO 8 W]            interior rows; a block is one row of the core's OPC planes
// Mesh: core (pm, pn) computes output planes OPC pm .. and output rows (NR / MESH) pn ...
// The kernel prologue of the program (between its two prologue marker lines) includes aiehlc_lut8.h, and under
// `#if defined(__chess__) || defined(AIE_API_X86EMU_H)` conv_epilogue.h and conv3x3_s2.h; then the layer records.

#pragma aie_layout(x, 0, XR:PITCHI, CB:PLANEI, PITCHI:1)
#pragma aie_layout(z, PITCHO + 8, NR:PITCHO, CO:PLANEO, W * 8:1)
template <typename L, int CB, int CO, int NR, int W, int PITCHI, int PITCHO, int G = 2, int RING_X = 2, int MESH = 4,
          int OPC = CO / MESH, int XR = 2 * NR + 2, int XW = CB * PITCHI, int WCF = CB * OPC * 576, int ZW = CO * W * 8,
          int PLANEI = XR * PITCHI, int PLANEO = (NR + 2) * PITCHO>
__global__ void aiednn_conv3x3s2(aie::port<input_window_int8 *, aie::shape<XR, XW>> x,
                                 aie::port<input_window_int8 *, aie::shape<MESH, WCF>> w,
                                 aie::port<output_window_int8 *, aie::shape<NR, ZW>> z) {
    typedef L::epilogue EP;
    constexpr int nrow = NR / MESH, nt = (W + 7) / 8, owb = W * 8, kin = PITCHI / 64, ni = 2 * nrow + 1;
    constexpr int need = 32 * kin > 64 * (nt + 1) ? 32 * kin : 64 * (nt + 1);
    constexpr int evb = (need + 63) / 64 * 64;                                   /* even px of a row: tiles 0 .. nt */
    constexpr int odb = ((32 * kin > 64 * nt ? 32 * kin : 64 * nt) + 63) / 64 * 64; /* odd px of a row: tiles 0 .. nt - 1 */
    constexpr int lastl = owb - 64 * (nt - 1);                                   /* bytes the row's last tile stores */
    static_assert(nrow * MESH == NR && OPC * MESH == CO, "rows and planes must split over the mesh");
    static_assert(OPC == 2 || OPC == 4 || OPC == 8, "2, 4 or 8 output planes per mesh column");
    static_assert(nt == 3 && (lastl == 32 || lastl == 64), "rows of three 8-px tiles: W is 20 or 24");
    static_assert(PITCHI % 64 == 0 && PITCHI >= 8 * (2 * W + 1), "the input pitch is whole 64-byte vectors holding px 0 .. 2 W");
    static_assert((G == 1 || G == 2) && CB % G == 0, "G is 1 or 2 and divides the input planes");
    static_assert(XR == 2 * NR + 2 && XW == CB * PITCHI && ZW == CO * owb && WCF == CB * OPC * 576, "the port shapes are those of the geometry");
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    /* the column's parameter record: the int32 bias of its 8 OPC channels, then the epilogue policy's part */
    const int8_t *pp = (const int8_t *)L::params() + pm * EP::psz(OPC);
    EP::modes();
    const int32_t *Bv = (const int32_t *)pp;
    EP::column ck;
    EP::column_load(ck, pp, OPC);
    /* partial sums [2 planes][rows][tiles][64], one static per plane pair, and the split rows as one static per
       input plane of the group: the linker places them around the port buffers */
    alignas(64) static int32_t acq0[2][nrow][nt][64];
#if OPC > 2
    alignas(64) static int32_t acq1[2][nrow][nt][64];
#endif
#if OPC > 4
    alignas(64) static int32_t acq2[2][nrow][nt][64];
    alignas(64) static int32_t acq3[2][nrow][nt][64];
#endif
#if OPC == 8
#define AIEDNN_S2_ACCP(ob) (((ob) < 4 ? ((ob) < 2 ? &acq0[0][0][0][0] : &acq1[0][0][0][0]) : ((ob) < 6 ? &acq2[0][0][0][0] : &acq3[0][0][0][0])) + ((ob) & 1) * (nrow * nt * 64))
#elif OPC == 4
#define AIEDNN_S2_ACCP(ob) (((ob) < 2 ? &acq0[0][0][0][0] : &acq1[0][0][0][0]) + ((ob) & 1) * (nrow * nt * 64))
#else
#define AIEDNN_S2_ACCP(ob) (&acq0[0][0][0][0] + ((ob) & 1) * (nrow * nt * 64))
#endif
    alignas(64) static int8_t ev0[ni][evb]; /* input plane 0 of the group: even px 2i at entry i of each input row */
    alignas(64) static int8_t od0[ni][odb]; /* the same, odd px 2i + 1 at entry i */
#if G > 1
    alignas(64) static int8_t ev1[ni][evb]; /* input plane 1 */
    alignas(64) static int8_t od1[ni][odb];
#define AIEDNN_S2_EV(g) ((g) ? &ev1[0][0] : &ev0[0][0])
#define AIEDNN_S2_OD(g) ((g) ? &od1[0][0] : &od0[0][0])
#else
#define AIEDNN_S2_EV(g) (&ev0[0][0])
#define AIEDNN_S2_OD(g) (&od0[0][0])
#endif
    /* per channel group: split its G input blocks (all the core's input rows), then every output plane takes its
       weight block of the group once and MACs all the core's rows with it */
    for (int cg = 0; cg < CB / G; cg++) {
        for (int g = 0; g < G; g++) {
            const int8_t *xb = aie::load_buffer(x, {2 * nrow * pn, (cg * G + g) * PITCHI}, {ni, PITCHI},
                                                {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X, .align = 64});
            int8_t *evg = AIEDNN_S2_EV(g);
            int8_t *odg = AIEDNN_S2_OD(g);
            for (int row = 0; row < ni; row++)
                AIEDNN_S2_SPLIT(xb + row * PITCHI, kin, evg + row * evb, odg + row * odb)
            aie::release(x);
        }
        for (int ob = 0; ob < OPC; ob++) {
            const int8_t *wb = aie::load_buffer(w, {pm, (OPC * cg + ob) * (G * 576)}, {1, G * 576},
                                                {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64});
            int32_t *ap = AIEDNN_S2_ACCP(ob);
            int r0 = 0;
            for (; r0 + 1 < nrow; r0 += 2)
                aiednn::micro::s2_pair3(AIEDNN_S2_EV(0) + 2 * r0 * evb, AIEDNN_S2_EV(1) + 2 * r0 * evb, AIEDNN_S2_OD(0) + 2 * r0 * odb,
                                        AIEDNN_S2_OD(1) + 2 * r0 * odb, evb, odb, wb, Bv, ap + r0 * (nt * 64),
                                        ap + (r0 + 1) * (nt * 64), ob, cg == 0, G);
            if (r0 < nrow)
                aiednn::micro::s2_one3(AIEDNN_S2_EV(0) + 2 * r0 * evb, AIEDNN_S2_EV(1) + 2 * r0 * evb, AIEDNN_S2_OD(0) + 2 * r0 * odb,
                                       AIEDNN_S2_OD(1) + 2 * r0 * odb, evb, odb, wb, Bv, ap + r0 * (nt * 64), ob, cg == 0, G);
            aie::release(w);
        }
    }
    /* requantize each row (OPC planes x W px) into its output block, then the activation in place */
    for (int r = 0; r < nrow; r++) {
        int8_t *o = aie::store_buffer(z, {nrow * pn + r, OPC * owb * pm}, {1, OPC * owb}, {.depth = 2, .align = 64});
        for (int ob = 0; ob < OPC; ob++) {
            const EP::plane64 mv = EP::plane64_load(pp, OPC, ob); /* the requantize constants of plane ob */
            const int32_t *ar = AIEDNN_S2_ACCP(ob) + r * (nt * 64);
            for (int t = 0; t < nt; t++) {
                aie::accum<acc32, 64> s;
                s.from_vector(aie::load_v<64>(ar + 64 * t), 0);
                const aie::vector<int8_t, 64> q = EP::requant64(s, mv);
                int8_t *dst = o + owb * ob + 64 * t;
                if (t < nt - 1 || lastl == 64)
#if (W * 8) % 64 == 0
                    aie::store_v(dst, q);
#else
                    aie::store_unaligned_v(dst, q, 32);
#endif
                else
                    aie::store_unaligned_v(dst, q.extract<32>(0), 32); /* the last tile: its W % 8 px only */
            }
        }
        AIEDNN_EP_ACTIVATE(EP, ck, o, OPC * owb / 32) /* in place: the OPC planes of the block */
        aie::commit(z);
    }
#undef AIEDNN_S2_ACCP
#undef AIEDNN_S2_EV
#undef AIEDNN_S2_OD
}
