/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Instance-generic fused residual add of a YOLO engine layer, as its OWN launch (the conv runs without the add and
 * writes its output into a scratch P8 buffer v of the output geometry). Element-wise, on the engine's P8 buffers:
 *   out = sat8(rsr(v Av + a Aa + C, SH)),   rsr(t, s) = (t + 2^(s-1)) >> s
 * with v the conv's int8 output after requantize and activation, a the addend (int8, same geometry), and Av, Aa,
 * C, SH the layer's constants (inst_add_params.h, from the layer's npz: add_Av, add_Aa, add_C, add_SH).
 * Every geometry number is a --define of the build (inst_add_defs.py prints them):
 *   ADD_NR   interior rows (H)          ADD_W   interior px per row (W)       ADD_CO  planes (Cout / 8)
 *   ADD_ROWB rows per output block (default 1)
 * ADD_IPX, ADD_PITCH, ADD_PLANE, ADD_BASE are the P8 positions (the aie_layout pragma needs literals; the test
 * checks the defines against the arithmetic below).
 * Core (pm, pn) (mesh 4 x 4): output planes ADD_PPC pm .. (ADD_PPC pm + ADD_PPC - 1), rows ADD_NROW pn .. +ADD_NROW-1.
 * Streams (the layer 53 form, add_kernel.cc): v is one broadcast stream per mesh row (every core of a row reads the
 * whole row of all planes through a MemTile ring; each core takes its planes), a is per core (each core loads the
 * block it produces: its planes, its rows). The vector code is the add step of inst_wa_kernel.cc (inst_add_row):
 * 32-lane int8 x int16 multiply-accumulate, rounding shift, saturation.
 * The two per-core streams of v and a (two distinct streams per core) were refused: "no free path" in the plan
 * (inst_add_test build, layer 47, 2026-12-07).
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "inst_add_params.h" // ADD_AV, ADD_AA, ADD_AC, ADD_SH: the layer's add constants (inst_add_gen_data.py)
// AIEHLC_KERNEL_PROLOGUE_END

#ifndef ADD_ROWB
#define ADD_ROWB 1
#endif
#define ADD_MESH 4
/* the aie_layout pragma takes literals only: inst_add_defs.py passes ADD_IPX / ADD_PITCH / ADD_PLANE / ADD_BASE as
   numbers; the expressions below are the rule the test checks them against */
#ifndef ADD_IPX
#define ADD_IPX (ADD_W * 8)                         /* one plane row of the interior: W px x 8 ch */
#endif
#ifndef ADD_PITCH
#define ADD_PITCH (((ADD_W + 2 + 7) / 8) * 8 * 8)   /* one P8 row: WPAD px x 8 ch */
#endif
#ifndef ADD_PLANE
#define ADD_PLANE ((ADD_NR + 2) * ADD_PITCH)        /* one P8 plane */
#endif
#ifndef ADD_BASE
#define ADD_BASE (ADD_PITCH + 8)                    /* element address of interior (row 1, px 1) */
#endif
#define ADD_NROW (ADD_NR / ADD_MESH)                /* rows per core */
#define ADD_PPC (ADD_CO / ADD_MESH)                 /* output planes per core */
#define ADD_ORB (ADD_PPC * ADD_IPX)                 /* one output row block of a core: its planes x one row */
#define ADD_NB (ADD_NROW / ADD_ROWB)                /* output blocks per core and image */

#pragma aie_layout(v, ADD_BASE, ADD_NR:ADD_PITCH, ADD_CO:ADD_PLANE, ADD_IPX:1)
#pragma aie_layout(a, ADD_BASE, ADD_NR:ADD_PITCH, ADD_CO:ADD_PLANE, ADD_IPX:1)
#pragma aie_layout(z, ADD_BASE, ADD_NR:ADD_PITCH, ADD_CO:ADD_PLANE, ADD_IPX:1)

#ifndef ADD_RING_V
#define ADD_RING_V 2 /* the broadcast stream of v: NR row chunks, the ring divides them */
#endif
#define ADD_OPTS_V {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = ADD_RING_V}
#define ADD_OPTS_A {.depth = 2}

__global__ void layer_add(aie::port<input_window_int8 *, aie::shape<ADD_NR, ADD_CO * ADD_IPX>> v,
                          aie::port<input_window_int8 *, aie::shape<ADD_NR, ADD_CO * ADD_IPX>> a,
                          aie::port<output_window_int8 *, aie::shape<ADD_NR, ADD_CO * ADD_IPX>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    const aie::vector<int16_t, 32> av = aie::broadcast<int16_t, 32>((int16_t)ADD_AV);
    const aie::vector<int16_t, 32> aa = aie::broadcast<int16_t, 32>((int16_t)ADD_AA);
    const aie::vector<int32_t, 32> cv = aie::broadcast<int32_t, 32>((int32_t)ADD_AC);
    for (int rb = 0; rb < ADD_NB; rb++) { /* output blocks of ADD_ROWB rows of the core's planes */
        int8_t *o = aie::store_buffer(z, {ADD_NROW * pn + ADD_ROWB * rb, ADD_PPC * pm * ADD_IPX},
                                      {ADD_ROWB, ADD_ORB}, {.depth = 2, .align = 64});
        for (int q = 0; q < ADD_ROWB; q++) {
            const int R = ADD_NROW * pn + ADD_ROWB * rb + q;
            const int8_t *vr = aie::load_buffer(v, {R, 0}, {1, ADD_CO * ADD_IPX}, ADD_OPTS_V);
            const int8_t *ar = aie::load_buffer(a, {R, ADD_PPC * pm * ADD_IPX}, {1, ADD_ORB}, ADD_OPTS_A);
            const int8_t *vp = vr + ADD_PPC * pm * ADD_IPX; /* this core's planes of the row */
            int8_t *orow = o + q * ADD_ORB;
            for (int k = 0; k < ADD_ORB; k += 32) {
                aie::accum<acc32, 32> ra;
                ra.from_vector(cv, 0);
                ra = aie::mac(ra, aie::load_unaligned_v<32>(vp + k), av);
                ra = aie::mac(ra, aie::load_unaligned_v<32>(ar + k), aa);
                aie::store_v(orow + k, ra.to_vector<int8_t>(ADD_SH));
            }
            aie::release(v);
            aie::release(a);
        }
        aie::commit(z);
    }
}
