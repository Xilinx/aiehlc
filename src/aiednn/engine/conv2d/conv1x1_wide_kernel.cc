/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// aiednn conv1x1 wide: the int8 1x1 stride-1 convolution of a layer with many channels (256 .. 1024) in one launch
// per image group, on the caller's own P8 buffers, in place. The 1x1 kernel of conv1x1_kernel.cc holds a core's
// weights for the whole launch; here they do not fit a core, so they STREAM: one block per output plane, and the
// row's input planes stay loaded while the planes' blocks pass (the yolo engine family inst_w, row form, statement
// for statement). The arithmetic after the int32 accumulator is the epilogue policy of the layer record L.
//
//   aiednn_conv1x1w<L, CB, CO, NR, W, PITCH, ROWB, XP, XD, WD, WONCE, WKEEP, RING_X, RING_W, TREM, ..., XB, XREL>  (x, w, z)
//
// Template arguments (src/aiednn/engine/conv1x1.py derives them from a layer descriptor):
//   L         the layer record: `epilogue`, the policy's constants, `params()` = [MESH][epilogue::psz(CO / MESH)]
//   CB / CO   input / output planes (channels / 8; CO a multiple of MESH)
//   NR / W    rows and px per row;  PITCH  the P8 row pitch in bytes (a multiple of 64, at least 64 x tiles)
//   ROWB      output rows per stored block (divides NR / MESH)
//   XP        input planes per x chunk (divides CB): a chunk is XP pitch rows, a row's CB / XP chunks stay loaded
//   XD / WD   slots of the x / w port in the core (1 .. 4)
//   WONCE     1: the column's weight blocks once in the stream, replayed for every row; 0: one copy per row
//   WKEEP     1: the column's weight stream is held in its MemTile across launches (at most 480 KB); 0: it is read
//             from DDR every image through a MemTile ring of depth RING_W
//   RING_X    MemTile ring depth of the input stream
//   TREM      tiles left after the passes of three ((W + 7) / 8 % 3: 0, 1 or 2)
//   MESH      mesh rows = columns (4);  XW, WCF, ZW  the port shapes;  PLANE  bytes between two planes
//   XB        bytes of one plane row in an x block: PITCH (whole pitch rows, the default) or 8 W (the interior
//             bytes only: no pad columns streamed or held; W a multiple of 8)
//   XREL      1: the row's input is released BEFORE the activation pass of its output row, so the next row
//             streams in while the table runs (the one-launch family inst_wv's whole-row forms)
//
// Tensors (logical shapes; the caller's P8 buffers are mapped onto them by the `#pragma aie_layout` lines above the
// template, which aiehlc emits per instance):
//   x   [NR][CB XB]      plane rows of XB bytes from the first interior px on; a block is one row x XP planes
//   w   [MESH][WCF]      per mesh column, per round (row, or the one round of WONCE), per plane: [cb][k][n]
//   z   [NR][CO 8 W]
// Mesh: core (pm, pn) computes output planes (CO / MESH) pm .. and output rows (NR / MESH) pn ...
// The kernel prologue of the program includes aiehlc_lut8.h, and under
// `#if defined(__chess__) || defined(AIE_API_X86EMU_H)` conv_epilogue.h and conv1x1.h; then the layer records.

#pragma aie_layout(x, PITCH + 8, NR:PITCH, CB:PLANE, XB:1)
#pragma aie_layout(z, PITCH + 8, NR:PITCH, CO:PLANE, W * 8:1)
template <typename L, int CB, int CO, int NR, int W, int PITCH, int ROWB, int XP, int XD = 3, int WD = 4, int WONCE = 0,
          int WKEEP = 1, int RING_X = 1, int RING_W = 1, int TREM = 0, int MESH = 4, int XW = CB * PITCH,
          int WCF = (NR / MESH) * (CO / MESH) * CB * 64, int ZW = CO * W * 8, int PLANE = (NR + 2) * PITCH, int XB = PITCH,
          int XREL = 0>
__global__ void aiednn_conv1x1w(aie::port<input_window_int8 *, aie::shape<NR, XW>> x,
                                aie::port<input_window_int8 *, aie::shape<MESH, WCF>> w,
                                aie::port<output_window_int8 *, aie::shape<NR, ZW>> z) {
    typedef L::epilogue EP;
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM;
    constexpr int rows = NR / MESH, opc = CO / MESH, ipx = W * 8, nt = (W + 7) / 8, tgf = nt / 3;
    constexpr int nx = CB / XP, xch = XP * XB, wblk = CB * 64;
    static_assert(rows * MESH == NR && opc * MESH == CO && rows % ROWB == 0, "rows and planes split over the mesh, ROWB divides the core's rows");
    static_assert(nx * XP == CB && 64 * nt <= XB && TREM == nt % 3, "x chunks are whole planes, the 8-px tiles of a row lie in its XB bytes");
    static_assert(XW == CB * XB && ZW == CO * ipx && WCF == (WONCE ? 1 : rows) * opc * wblk, "the port shapes are those of the geometry");
    static_assert(!WKEEP || WCF <= 491520, "a kept weight stream fits the column's MemTile");
    static_assert(WKEEP || !WONCE, "one round replayed per row is a kept stream");
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    /* the column's parameter record: the int32 bias of its 8 opc channels, then the epilogue policy's part */
    const int8_t *pp = (const int8_t *)L::params() + pm * EP::psz(opc);
    EP::modes();
    EP::column ck;
    EP::column_load(ck, pp, opc);
    alignas(64) int32_t bpat[opc][64]; /* the bias of each plane on the 64 lanes of a tile */
    EP::plane64 pk[opc];               /* the requantize constants of each plane */
    for (int j = 0; j < opc; j++) {
        const aie::vector<int32_t, 32> b32 = aiednn::micro::ep_bias32(pp, j);
        aie::store_v(bpat[j], aie::concat(b32, b32));
        pk[j] = EP::plane64_load(pp, opc, j);
    }
    for (int rb = 0; rb < rows / ROWB; rb++) { /* output blocks of ROWB rows of the core's band */
        int8_t *o = aie::store_buffer(z, {rows * pn + ROWB * rb, opc * pm * ipx}, {ROWB, opc * ipx}, {.depth = 2, .align = 64});
        for (int q = 0; q < ROWB; q++) {
            const int r = ROWB * rb + q;
            const int R = rows * pn + r;
            int8_t *orow = o + q * opc * ipx;
            const int8_t *xc[nx];
            for (int c = 0; c < nx; c++)
                xc[c] = aie::load_buffer(x, {R, c * xch}, {1, xch},
                                         {.depth = XD, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X, .align = 64});
            for (int j = 0; j < opc; j++) { /* output plane opc pm + j */
#if WKEEP
                const int8_t *wp = aie::load_buffer(w, {pm, ((WONCE ? 0 : r) * opc + j) * wblk}, {1, wblk},
                                                    {.depth = WD, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64});
#else
                const int8_t *wp = aie::load_buffer(w, {pm, (r * opc + j) * wblk}, {1, wblk},
                                                    {.depth = WD, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_W, .align = 64});
#endif
                const aie::vector<int32_t, 64> bv = aie::load_v<64>(bpat[j]);
                const EP::plane64 mv = pk[j];
                for (int tg = 0; tg < tgf; tg++) /* passes of three 8-px tiles */
                    AIEDNN_C1W_PASS3(EP, MM, xc, nx, XP, XB, wp, bv, mv, orow + j * ipx, 3 * tg, ipx)
#if TREM == 1
                AIEDNN_C1W_PASS1(EP, MM, xc, nx, XP, XB, wp, bv, mv, orow + j * ipx, 3 * tgf, ipx)
#elif TREM == 2
                AIEDNN_C1W_PASS2(EP, MM, xc, nx, XP, XB, wp, bv, mv, orow + j * ipx, 3 * tgf, ipx)
#endif
                aie::release(w);
            }
#if XREL
            for (int c = 0; c < nx; c++)
                aie::release(x);
            AIEDNN_EP_ACTIVATE(EP, ck, orow, opc * ipx / 32) /* in place, while the next row streams in */
#else
            AIEDNN_EP_ACTIVATE(EP, ck, orow, opc * ipx / 32) /* in place, one row of the block */
            for (int c = 0; c < nx; c++)
                aie::release(x);
#endif
        }
        aie::commit(z);
    }
}
