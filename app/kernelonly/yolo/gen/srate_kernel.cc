/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Stream-rate probe for the 1x1 conv of YOLO engine layer 13 (inst_cv_kernel.cc). NO weights port and NO arithmetic:
 * the body loads the input blocks and stores output blocks filled with one constant (SR_VAL). Ports, shapes,
 * #pragma aie_layout lines, load_buffer / store_buffer calls and options are those of the layer-13 instance
 * (defines from inst2/defs.py / inst3/defs3.py 13). Variants, each a --define of the build:
 *   (none)        both streams as layer 13                                   (S0)
 *   SR_OSHRINK 1  input as layer 13, output shrunk to one 64-B block per core (S1, S3, S4, S7)
 *   SR_XSHRINK 1  output as layer 13, input shrunk to one 64-B block per core (S2, S5, S6)
 *   SR_XC        input channel planes in the port (16 = layer 13; 8 = half the bytes)           (S3)
 *   SR_XROWS     rows per input load_buffer, OSHRINK path                                      (S4 larger)
 *   SR_XSPLIT    loads per row (channel split), OSHRINK path                                  (S4 smaller)
 *   SR_OR        rows per output store_buffer (layer 13: INST_ROWB = 5)                         (S5)
 *   SR_XPATH 1   input without MemTile stage (direct stream); 0 = the layer-13 memtile_ring line (S7)
 ******************************************************************************/
#ifndef INST_XD
#define INST_XD 2
#endif
#ifndef SR_XPATH
#define SR_XPATH 0
#endif
#ifndef SR_XRING
#define SR_XRING RING_X
#endif
#ifndef SR_XC
#define SR_XC INST_CB
#endif
#ifndef SR_XROWS
#define SR_XROWS 1
#endif
#ifndef SR_XSPLIT
#define SR_XSPLIT 1
#endif
#ifndef SR_OR
#define SR_OR INST_ROWB
#endif
#ifndef SR_XSHRINK
#define SR_XSHRINK 0
#endif
#ifndef SR_OSHRINK
#define SR_OSHRINK 0
#endif
#ifndef SR_Z3
#define SR_Z3 0
#endif
#ifndef SR_VAL
#define SR_VAL 43
#endif

#if SR_XSHRINK && SR_OSHRINK
#error "SR_XSHRINK and SR_OSHRINK are both set: one port must stay as the layer's"
#endif
#if SR_XPATH == 1
#define SR_XBODY .depth = INST_XD, .share = aie::share::broadcast
#else
#define SR_XBODY .depth = INST_XD, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = SR_XRING
#endif
#define SR_OPTS_X {SR_XBODY, .align = 64}
#define SR_OPTS_Z {.depth = 2, .align = 64}

/* output planes per core and the window step, as inst_cv_kernel.cc (CO = 8, MESH = 4 -> WP 2, WSTEP 2) */
#define SR_OPC ((INST_CO + INST_MESH - 1) / INST_MESH)
#if SR_OPC < 4
#define SR_GS SR_OPC
#else
#define SR_GS 4
#endif
#define SR_NG ((SR_OPC + SR_GS - 1) / SR_GS)
#define SR_WP (SR_NG * SR_GS)
#define SR_WSTEP ((INST_CO - SR_WP) / (INST_MESH - 1))
#define SR_WB(pm) (SR_WSTEP * (pm))
#define SR_NROW (INST_NR / INST_MESH)
#define SR_NRB (SR_NROW / SR_OR)
#define SR_NH SR_XSPLIT
#define SR_HALF (SR_XC / SR_XSPLIT)

/* The port shapes are build defines (SR_XR x SR_XCOLS input, SR_ZR x SR_ZCOLS output): the front end reads a port's
   shape as text and does not evaluate #if, so they cannot be selected by a conditional here. The build script
   (srate_defs.sh) passes them for each variant. */
#if !defined(SR_XR) || !defined(SR_XCOLS) || !defined(SR_ZR) || !defined(SR_ZCOLS)
#error "srate: the port shapes SR_XR / SR_XCOLS / SR_ZR / SR_ZCOLS must be build defines (see srate_defs.sh)"
#endif

#if !SR_XSHRINK
#pragma aie_layout(x, INST_BASE, INST_NR:INST_PITCH, SR_XC:INST_PLANE, INST_IPX:1)
#endif
#if !SR_OSHRINK
#pragma aie_layout(z, INST_BASE, INST_NR:INST_PITCH, INST_CO:INST_PLANE, INST_IPX:1)
#endif

/* fill n bytes (a multiple of 64) at p with SR_VAL: a macro, since kernel-visible helpers must be macros */
#define SR_FILL(p, n)                                                                                        \
    do {                                                                                                     \
        const aie::vector<int8_t, 64> sr_v_ = aie::broadcast<int8_t, 64>(SR_VAL);                            \
        for (int sr_k_ = 0; sr_k_ < (n); sr_k_ += 64)                                                        \
            aie::store_v((p) + sr_k_, sr_v_);                                                                \
    } while (0)

__global__ void srate_k(aie::port<input_window_int8 *, aie::shape<SR_XR, SR_XCOLS>> x,
                        aie::port<output_window_int8 *, aie::shape<SR_ZR, SR_ZCOLS>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
#if SR_XSHRINK
    /* output only: one 64-B input block per core and image, then the layer's output blocks */
    (void)aie::load_buffer(x, {pn, 0}, {1, 64}, SR_OPTS_X);
    aie::release(x);
    for (int rb = 0; rb < SR_NRB; rb++) {
        int8_t *o = aie::store_buffer(z, {SR_NROW * pn + SR_OR * rb, SR_WB(pm) * INST_IPX},
                                      {SR_OR, SR_WP * INST_IPX}, SR_OPTS_Z);
        SR_FILL(o, SR_OR * SR_WP * INST_IPX);
        aie::commit(z);
    }
#elif SR_OSHRINK
    /* input only: the layer's input loads (SR_XROWS rows, SR_HALF channel planes each), then one 64-B output block */
    for (int i = 0; i < SR_NROW / SR_XROWS; i++)
        for (int h = 0; h < SR_NH; h++) {
            (void)aie::load_buffer(x, {SR_NROW * pn + SR_XROWS * i, SR_HALF * h * INST_IPX},
                                   {SR_XROWS, SR_HALF * INST_IPX}, SR_OPTS_X);
            aie::release(x);
        }
#if SR_Z3
    /* 3-D output port [MESH][MESH][64]: one block per core, a 3-dim BD walk (images iterate, see tensorlayoutinplace) */
    int8_t *o = aie::store_buffer(z, {pn, pm, 0}, {1, 1, 64}, SR_OPTS_Z);
#else
    int8_t *o = aie::store_buffer(z, {pn, pm * 64}, {1, 64}, SR_OPTS_Z);
#endif
    SR_FILL(o, 64);
    aie::commit(z);
#else
    /* both streams: the layer-13 loop structure (one input row per load, one output block of SR_OR rows) */
    for (int rb = 0; rb < SR_NRB; rb++) {
        int8_t *o = aie::store_buffer(z, {SR_NROW * pn + SR_OR * rb, SR_WB(pm) * INST_IPX},
                                      {SR_OR, SR_WP * INST_IPX}, SR_OPTS_Z);
        for (int q = 0; q < SR_OR; q++) {
            const int R = SR_NROW * pn + SR_OR * rb + q;
            for (int h = 0; h < SR_NH; h++) {
                (void)aie::load_buffer(x, {R, SR_HALF * h * INST_IPX}, {1, SR_HALF * INST_IPX}, SR_OPTS_X);
                aie::release(x);
            }
            SR_FILL(o + q * SR_WP * INST_IPX, SR_WP * INST_IPX);
        }
        aie::commit(z);
    }
#endif
}
