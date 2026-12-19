/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// aiednn conv3x3 s2 row: the int8 3x3 STRIDE-2 convolution (padding 1) of one layer in one launch per image group,
// on the caller's own P8 buffers, in place, in the ROW form: one output row at a time, the column's held weights
// replayed per row. For rows of ONE tile group (five or three 8-px tiles: W 36 / 40 or 20 / 24) whose partial sums
// of all the core's rows would not fit the core (conv2d/conv3x3_s2_kernel.cc, the pass form, keeps those).
// One text serves every model: the geometry is the template arguments, the arithmetic after the int32 accumulator
// is the epilogue policy of the layer record L (src/aiednn/engine/micro/conv_epilogue.h, its 64-lane entries), the MAC
// pass is src/aiednn/engine/micro/conv3x3_s2.h.
//
//   aiednn_conv3x3s2r<L, CB, CO, NR, W, PITCHI, PITCHO, G, GH, XP, RING_X>      (x, w, z)
//
// The walk (the yolo engine family inst_s2q, XP form, statement for statement): per output row, per channel group
// of G GH input planes, per output plane: the plane's tile accumulators stay in registers across its GH weight
// blocks of G input planes each. The input blocks (three padded rows of one plane) are split into even / odd px
// into a ring of G GH + XP entries: the group's blocks not split yet before plane 0, then one block of the NEXT
// group after each of the first XP planes (under the MAC pass, so the input stream never waits for the split).
//
// Template arguments (src/aiednn/engine/conv3x3_s2.py derives them from a layer descriptor):
//   L         the layer record (generated `<name>_layer.h`): `typedef <policy><L> epilogue`, the policy's constants,
//             `params()` = the [MESH][epilogue::psz(OPC)] parameter records
//   CB / CO   input / output planes (channels / 8)
//   NR / W    OUTPUT rows and px per row (the input is 2 NR x 2 W px)
//   PITCHI    row pitch in bytes of the input P8 buffer (a multiple of 64 holding px 0 .. 2 W)
//   PITCHO    row pitch in bytes of the output P8 buffer
//   G         input planes per weight block (G x 576 B);  GH  weight blocks per accumulator group
//   XP        input blocks of the next group split ahead (1 .. 7, at most G GH)
//   RING_X    MemTile ring depth of the input stream
//   MESH      mesh rows = columns (4);  OPC = CO / MESH output planes per mesh column: 2, 4 or 8
//   XR, XW, WCF, ZW   the port shapes;  PLANEI / PLANEO  bytes between two planes of the caller's P8 buffers
//   (the generator passes every argument as a literal)
//
// Tensors (logical shapes; the caller's P8 buffers are mapped onto them by the `#pragma aie_layout` lines above the
// template, which aiehlc emits per instance):
//   x   [2 NR + 2][CB PITCHI]   padded rows; a block is the three rows of one plane under an output row
//   w   [MESH][WCF]             per mesh column its blocks [cg][plane][h], each [g][tap][k][n] (mmul operand order)
//   z   [NR][CO 8 W]            interior rows; a block is one row of the core's OPC planes
// Mesh: core (pm, pn) computes output planes OPC pm .. and output rows (NR / MESH) pn ...
// The kernel prologue of the program (between its two prologue marker lines) includes aiehlc_lut8.h, and under
// `#if defined(__chess__) || defined(AIE_API_X86EMU_H)` conv_epilogue.h and conv3x3_s2.h; then the layer records.

#pragma aie_layout(x, 0, XR:PITCHI, CB:PLANEI, PITCHI:1)
#pragma aie_layout(z, PITCHO + 8, NR:PITCHO, CO:PLANEO, W * 8:1)
template <typename L, int CB, int CO, int NR, int W, int PITCHI, int PITCHO, int G, int GH, int XP, int RING_X = 2,
          int MESH = 4, int OPC = CO / MESH, int XR = 2 * NR + 2, int XW = CB * PITCHI, int WCF = CB * OPC * 576,
          int ZW = CO * W * 8, int PLANEI = XR * PITCHI, int PLANEO = (NR + 2) * PITCHO>
__global__ void aiednn_conv3x3s2r(aie::port<input_window_int8 *, aie::shape<XR, XW>> x,
                                  aie::port<input_window_int8 *, aie::shape<MESH, WCF>> w,
                                  aie::port<output_window_int8 *, aie::shape<NR, ZW>> z) {
    typedef L::epilogue EP;
    typedef aiednn::micro::s2_mm MM;
    constexpr int nrow = NR / MESH, nt = (W + 7) / 8, owb = W * 8, kin = PITCHI / 64, gg = G * GH, ring = gg + XP;
    constexpr int evb = ((32 * kin > 64 * (nt + 1) ? 32 * kin : 64 * (nt + 1)) + 63) / 64 * 64; /* a split row: tiles 0 .. nt */
    constexpr int lastl = owb - 64 * (nt - 1);                                                 /* bytes the row's last tile stores */
    static_assert(nrow * MESH == NR && OPC * MESH == CO, "rows and planes must split over the mesh");
    static_assert(OPC == 2 || OPC == 4 || OPC == 8, "2, 4 or 8 output planes per mesh column");
    static_assert((nt == 5 || nt == 3) && (lastl == 32 || lastl == 64), "one tile group per row: W is 36 / 40 or 20 / 24");
    static_assert(PITCHI % 64 == 0 && PITCHI >= 8 * (2 * W + 1), "the input pitch is whole 64-byte vectors holding px 0 .. 2 W");
    static_assert(G >= 1 && GH >= 1 && CB % gg == 0 && G * 576 <= 4096, "G GH divides the input planes, two weight blocks fit the port");
    static_assert(XP >= 1 && XP <= 7 && XP <= gg, "1 <= XP <= 7, and the blocks split ahead belong to the next group only (XP <= G GH)");
    static_assert(XR == 2 * NR + 2 && XW == CB * PITCHI && ZW == CO * owb && WCF == CB * OPC * 576, "the port shapes are those of the geometry");
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    /* the column's parameter record: the int32 bias of its 8 OPC channels, then the epilogue policy's part */
    const int8_t *pp = (const int8_t *)L::params() + pm * EP::psz(OPC);
    EP::modes();
    const int32_t *Bv = (const int32_t *)pp;
    EP::column ck;
    EP::column_load(ck, pp, OPC);
    alignas(64) static int32_t accs[OPC][nt][64]; /* partial sums: the planes x px tiles of the output row */
    alignas(64) static int8_t ev[ring][3][evb];   /* ring entry, input row dy: even px 2i at entry i */
    alignas(64) static int8_t od[ring][3][evb];   /* the same, odd px 2i + 1 at entry i */
    int xh = 0, xa = 0; /* ring entry of the current group's first block; its blocks split so far */
    int xr = 0, xc = 0; /* the next input block to load: output row xr of the core, input plane xc */
#define AIEDNN_S2R_RI(q) ((xh + (q)) >= ring ? (xh + (q)) - ring : (xh + (q)))
#define AIEDNN_S2R_EV(q) (&ev[AIEDNN_S2R_RI(q)][0][0])
#define AIEDNN_S2R_OD(q) (&od[AIEDNN_S2R_RI(q)][0][0])
    for (int r = 0; r < nrow; r++) {
        int8_t *o = aie::store_buffer(z, {nrow * pn + r, OPC * owb * pm}, {1, OPC * owb}, {.depth = 2, .align = 64});
        /* per group, plane ob = [split n input blocks][MAC the plane's GH weight blocks]. n = the group's blocks not
           split ahead (ob 0), then one block of the next group after each of the first XP planes. The input blocks
           are loaded in tensor order (row, plane) through the one call below, whatever group they belong to. */
        for (int cg = 0; cg < CB / gg; cg++) {
            int xn = 0; /* blocks of the next group split so far */
            for (int ob = 0; ob < OPC; ob++) {
                const int np = ob == 0 ? gg - xa : ((xn < XP && xr < nrow) ? 1 : 0);
                for (int i = 0; i < np; i++) {
                    int q = xh + (ob == 0 ? xa : gg + xn);
                    if (q >= ring)
                        q -= ring;
                    if (q >= ring)
                        q -= ring;
                    if (ob == 0)
                        xa++;
                    else
                        xn++;
                    const int8_t *xb = aie::load_buffer(x, {2 * nrow * pn + 2 * xr, xc * PITCHI}, {3, PITCHI},
                                                        {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X, .align = 64});
                    for (int dy = 0; dy < 3; dy++)
                        AIEDNN_S2_SPLIT(xb + dy * PITCHI, kin, ev[q][dy], od[q][dy])
                    aie::release(x);
                    if (++xc == CB) {
                        xc = 0;
                        xr++;
                    }
                }
                int32_t *ap = &accs[ob][0][0];
                const aie::vector<int32_t, 8> b8 = aie::load_v<8>(Bv + 8 * ob);
                const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8);
                const aie::vector<int32_t, 32> b32 = aie::concat(b16, b16);
                const aie::vector<int32_t, 64> b64 = aie::concat(b32, b32);
#if (W + 7) / 8 == 5
                aie::accum<acc32, 64> s0, s1, s2, s3, s4;
                if (cg == 0) {
                    s0.from_vector(b64, 0); s1.from_vector(b64, 0); s2.from_vector(b64, 0); s3.from_vector(b64, 0); s4.from_vector(b64, 0);
                } else {
                    s0.from_vector(aie::load_v<64>(ap), 0); s1.from_vector(aie::load_v<64>(ap + 64), 0); s2.from_vector(aie::load_v<64>(ap + 128), 0);
                    s3.from_vector(aie::load_v<64>(ap + 192), 0); s4.from_vector(aie::load_v<64>(ap + 256), 0);
                }
                MM m0(s0), m1(s1), m2(s2), m3(s3), m4(s4);
#else
                aie::accum<acc32, 64> s0, s1, s2;
                if (cg == 0) {
                    s0.from_vector(b64, 0); s1.from_vector(b64, 0); s2.from_vector(b64, 0);
                } else {
                    s0.from_vector(aie::load_v<64>(ap), 0); s1.from_vector(aie::load_v<64>(ap + 64), 0); s2.from_vector(aie::load_v<64>(ap + 128), 0);
                }
                MM m0(s0), m1(s1), m2(s2);
#endif
                for (int h = 0; h < GH; h++) {
                    const int8_t *wb = aie::load_buffer(w, {pm, ((OPC * cg + ob) * GH + h) * (G * 576)}, {1, G * 576},
                                                        {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64});
#if (W + 7) / 8 == 5
                    AIEDNN_S2R_MAC5(AIEDNN_S2R_EV, AIEDNN_S2R_OD, evb, h * G, wb, G)
#else
                    AIEDNN_S2R_MAC3(AIEDNN_S2R_EV, AIEDNN_S2R_OD, evb, h * G, wb, G)
#endif
                    aie::release(w);
                }
                aie::store_v(ap, m0.to_accum().to_vector<int32_t>(0));
                aie::store_v(ap + 64, m1.to_accum().to_vector<int32_t>(0));
                aie::store_v(ap + 128, m2.to_accum().to_vector<int32_t>(0));
#if (W + 7) / 8 == 5
                aie::store_v(ap + 192, m3.to_accum().to_vector<int32_t>(0));
                aie::store_v(ap + 256, m4.to_accum().to_vector<int32_t>(0));
#endif
            }
            xh += gg; /* the next group's entries follow in the ring; xn of them are split already */
            if (xh >= ring)
                xh -= ring;
            xa = xn;
        }
        /* requantize the row (OPC planes x W px) into its output block, then the activation in place */
        for (int ob = 0; ob < OPC; ob++) {
            const EP::plane64 mv = EP::plane64_load(pp, OPC, ob); /* the requantize constants of plane ob */
            for (int t = 0; t < nt; t++) {
                aie::accum<acc32, 64> s;
                s.from_vector(aie::load_v<64>(accs[ob][t]), 0);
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
#undef AIEDNN_S2R_RI
#undef AIEDNN_S2R_EV
#undef AIEDNN_S2R_OD
}
