/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Instance-generic 1x1 conv of a YOLO engine layer (stride 1, no fused add; SiLU or none), on the engine's own P8
 * buffers, in place. Every geometry number is a --define of the build (see inst2/defs.py):
 *   INST_CB     input planes (Cin / 8)            INST_CO    output planes (Cout / 8)
 *   INST_NR     interior rows (H)                 INST_W     interior px per row (W)
 *   INST_ACT    1 = SiLU table, 0 = none          INST_MESH  mesh rows = columns (4)
 *   RING_X / RING_W  MemTile ring depths (tuning knobs)
 * Everything else is derived below with #define arithmetic: the P8 pitch / plane / base, the 8-px tiles of a row
 * (the last tile shifted left to end at the row), the output planes per core and the 4-plane accumulator groups.
 * The layer's weights, bias, multiplier and SiLU table come from the generated inst_params.h / inst_data.h.
 *
 * Output planes. A core writes a window of INST_WP planes (INST_NG groups of INST_GS = min(4, OPC) planes) starting at plane
 * INST_WB(pm) = INST_WSTEP * pm, so the windows of the mesh columns tile the CO planes exactly: the first window
 * starts at plane 0 and the last ends at CO. INST_WSTEP = (CO - WP) / (MESH - 1) must be an integer; neighbouring
 * windows overlap when WP > WSTEP and then recompute the same planes (identical bytes written twice). The step
 * must be affine in the column index (the kernel analysis rejects a clamped window).
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "inst_params.h" // INST_S, INST_S1, inst_p[MESH][INST_PSZ]: per column B, M, SiLU table (layer constants)
#if defined(__chess__) || defined(AIE_API_X86EMU_H)
#include "requant.h"  // aiednn micro-kernel: exact requantize (src/aiednn/micro); aie:: is only visible here
#endif
#if defined(__chess__) && defined(INST_STAMPO)
__attribute__((noinline)) static unsigned inst_cyc() { return (unsigned)aie::tile::current().cycles(); }
#endif
/* INST_LUTB=2 (opt-in, the output is the same): the SiLU table's second array at DMb 0x7F400 (memory bank 3, the free
 * 1 KB under the klog area; never together with klog) and the first alone on the stack. The lookup reads both arrays
 * in one cycle: 0.52 cycle per byte in two 16 KB banks, 0.71 in one (aiehlc_lut8 L on the stack; skill
 * aielutbankconflict). The stack need falls by 1 KB. A link whose buffers or statics hold 0x7F400 fails loudly. */
#if defined(__chess__) && defined(INST_LUTB)
#if INST_LUTB
static int16_t chess_storage(DMb : 0x7F400) inst_lutcd[512];
#endif
#endif
// AIEHLC_KERNEL_PROLOGUE_END

#ifndef INST_XD
#define INST_XD 2
#endif
#ifndef INST_NOCOMP
#define INST_NOCOMP 0
#endif
#ifndef INST_ALOAD
#define INST_ALOAD 1
#endif
/* probe knobs (stream-rate measurement only; defaults = the production kernel):
   INST_OUTHALF 1 (needs NOCOMP 2): store only the first half of each core's window planes (block = OPL planes);
     the output tensor shrinks to INST_ZCO = MESH * (WP / 2) planes (give it as a literal --define: the layout
     pragma takes literals), so every element is still stored and the output bytes per image are WP / 2 / WP
   INST_INHALF 1 (needs NOCOMP 2): load the input block only of even rows (odd rows are stored, not loaded)
   INST_WKEEP 0: weights without .keep (re-streamed per launch / per image)
   INST_CMID k (needs NOCOMP 2, one block per image): the whole output block is stored first and committed after
     the input row k - 1 instead of after the last row -- moves the output burst inside the image, to see whether
     the input stall follows the output (layer 113: it does not; rows 1 .. 3 still wait, see INST_WPATH) */
#ifndef INST_CMID
#define INST_CMID 0
#endif
#ifndef INST_OUTHALF
#define INST_OUTHALF 0
#endif
#ifndef INST_INHALF
#define INST_INHALF 0
#endif
#ifndef INST_WKEEP
#define INST_WKEEP 1
#endif
/* INST_STAMPO=n (probe; GOLDEN fails by design in one image): the cycle totals of invocation n -- 8 words: TOT, GAP
   (the go-lock idle since the previous invocation ended), XLD (waits for an input row), WLD (the weight load), MAC
   (tiles: MAC + requantize), LUT, ZST (waits for an output block), ZCM (commits) -- written over the first 32 output
   bytes of the core in invocation n + 1; the test prints them. The timer is read in a noinline call (an inline read
   is scheduled across the lock acquire and the wait lands in the next interval). */
#if defined(INST_STAMPO) && defined(__chess__)
#define INST_TS(t) const unsigned t = inst_cyc();
#define INST_TE(v, t) v += inst_cyc() - t;
/* the wait of each of the invocation's first 24 input loads (words 8 .. 31 of the stamp: where in the image the
   input stream stands still; layer 113: 0.5-1 k cycles per row, 3-5.6 k on rows 1-3 of every image) */
#define INST_TXR(t)                                                                                          \
    if (st_inv == INST_STAMPO && c_n < 24)                                                                   \
        st_xr[c_n] = inst_cyc() - t;                                                                         \
    c_n++;
/* the stamps of invocation INST_STAMPO, written over the first 128 output bytes of the next invocation's block */
#define INST_STAMP_OUT                                                                                       \
    if (st_inv == INST_STAMPO + 1 && rb == 0) {                                                              \
        for (int i = 0; i < 32; i++)                                                                         \
            o[i] = ((const int8_t *)st_keep)[i];                                                             \
        for (int i = 0; i < 96; i++)                                                                         \
            o[32 + i] = ((const int8_t *)st_xr)[i];                                                          \
    }
#else
#define INST_TS(t)
#define INST_TE(v, t)
#define INST_TXR(t)
#endif
#if (INST_OUTHALF || INST_INHALF || INST_CMID) && INST_NOCOMP != 2
#error "INST_OUTHALF / INST_INHALF / INST_CMID are stream-only probes: they need INST_NOCOMP 2"
#endif
/* aligned loads (skill alignedwindowload): every x block offset is cb * IPX + off, a multiple of 64 bytes only when
   IPX = 8 W is, i.e. W a multiple of 8. A 20-px row (layer 35) keeps the unaligned x form; w is always aligned. */
#if INST_ALOAD && (INST_W % 8 == 0)
#define INST_XAL 1
#else
#define INST_XAL 0
#endif
/* input option set (INST_XPATH; default 0 = the production line). Variants differ only in the input port's options:
   1 no MemTile stage, 2 MemTile stage without ring, 3 ring 1 (INST_XRING 1), 4 ring INST_XRING (--define),
   5 today's line with .parts = 1. The .align clause is kept on every variant that has an aligned x form. */
#ifndef INST_XPATH
#define INST_XPATH 0
#endif
#ifndef INST_XRING
#define INST_XRING RING_X
#endif
#if INST_XPATH == 1
#define INST_XBODY .depth = INST_XD, .share = aie::share::broadcast
#elif INST_XPATH == 2
#define INST_XBODY .depth = INST_XD, .share = aie::share::broadcast, .stage = aie::stage::memtile
#elif INST_XPATH == 5
#define INST_XBODY .depth = INST_XD, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = INST_XRING, .parts = 1
#else
#define INST_XBODY .depth = INST_XD, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = INST_XRING
#endif
#if INST_XAL
#define INST_OPTS_X {INST_XBODY, .align = 64}
#define INST_LDX(p) aie::load_v<64>(p)
#else
#define INST_OPTS_X {INST_XBODY}
#define INST_LDX(p) aie::load_unaligned_v<64>((p), 32)
#endif
/* weight path (INST_WPATH; default 0 = one stream per core, {.stage = memtile_ring, .keep = true} without .share).
   Compilers before commit 1f8c2b28a IGNORED .keep on that path (plansynth.cpp synthPerCore wrote resident =
   "launch"): the shims read every core's block from DDR again for every image (4 x MESH x WBLK bytes; layer 113:
   98 KB beside 410 KB of input), an input stall on rows 1-3 of every image (skill instcvstreambound). Since that
   commit the plan honours .keep there (synthPerCoreKept: held in the column's MemTile) or the build fails (skill
   percorekeep). INST_WPATH 1 gives the held form with any compiler:
   1: the block is the same for the cores of a mesh row (it depends on pm only): one row-broadcast stream, held in
      the MemTile across launches (.stage = memtile, .keep), read from DDR on the first launch only. */
#ifndef INST_WPATH
#define INST_WPATH 0
#endif
#if INST_WPATH == 1 && INST_ALOAD
#define INST_OPTS_W {.depth = 1, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64}
#define INST_LDW(p) aie::load_v<64>(p)
#elif INST_WPATH == 1
#define INST_OPTS_W {.depth = 1, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true}
#define INST_LDW(p) aie::load_unaligned_v<64>((p), 32)
#elif INST_ALOAD
#if INST_WKEEP
#define INST_OPTS_W {.resident = true, .stage = aie::stage::memtile_ring, .ring = RING_W, .keep = true, .align = 64}
#else
#define INST_OPTS_W {.resident = true, .stage = aie::stage::memtile_ring, .ring = RING_W, .align = 64}
#endif
#define INST_LDW(p) aie::load_v<64>(p)
#else
#if INST_WKEEP
#define INST_OPTS_W {.resident = true, .stage = aie::stage::memtile_ring, .ring = RING_W, .keep = true}
#else
#define INST_OPTS_W {.resident = true, .stage = aie::stage::memtile_ring, .ring = RING_W}
#endif
#define INST_LDW(p) aie::load_unaligned_v<64>((p), 32)
#endif
#define INST_WPAD (((INST_W + 2 + 7) / 8) * 8)
/* The buffer positions are defines of the build (inst2/defs.py): the aie_layout pragma takes literals only.
   The arithmetic below is the rule they must follow; the test checks the defines against it. */
#ifndef INST_IPX
#define INST_IPX (INST_W * 8)
#endif
#ifndef INST_PITCH
#define INST_PITCH (INST_WPAD * 8)
#endif
#ifndef INST_PLANE
#define INST_PLANE ((INST_NR + 2) * INST_PITCH)
#endif
#ifndef INST_BASE
#define INST_BASE (INST_PITCH + 8)
#endif
#define INST_NROW (INST_NR / INST_MESH)
#ifndef INST_ROWB
#define INST_ROWB INST_NROW
#endif
#define INST_NT ((INST_W + 7) / 8)
#define INST_TOFF(t) ((64 * (t) < INST_IPX - 64) ? 64 * (t) : INST_IPX - 64)
#ifndef INST_SPLIT
#define INST_SPLIT 2
#endif
#define INST_HALF (INST_CB / INST_SPLIT)
#define INST_NH (INST_CB / INST_HALF)
#define INST_OPC ((INST_CO + INST_MESH - 1) / INST_MESH)
#if INST_OPC < 4
#define INST_GS INST_OPC
#else
#define INST_GS 4
#endif
#define INST_NG ((INST_OPC + INST_GS - 1) / INST_GS)
#define INST_WP (INST_NG * INST_GS)
#define INST_WSTEP ((INST_CO - INST_WP) / (INST_MESH - 1))
#define INST_WB(pm) (INST_WSTEP * (pm))
#define INST_OPL (INST_OUTHALF ? INST_WP / 2 : INST_WP) /* planes per output block of a core window */
#if INST_OUTHALF
#define INST_ZPL INST_ZCO                /* planes of the output tensor (probe: the windows of OPL planes, no overlap) */
#define INST_ZWB(pm) (INST_OPL * (pm))
#else
#define INST_ZPL INST_CO
#define INST_ZWB(pm) INST_WB(pm)
#endif
#define INST_WBLK (INST_CB * INST_WP * 64)
#define INST_PSZ ((INST_WP * 48 + 256 + 63) / 64 * 64)

#if !defined(INST_NO_XLAYOUT)
#pragma aie_layout(x, INST_BASE, INST_NR:INST_PITCH, INST_CB:INST_PLANE, INST_IPX:1)
#endif
#if !defined(INST_NO_ZLAYOUT) && INST_OUTHALF
#pragma aie_layout(z, INST_BASE, INST_NR:INST_PITCH, INST_ZCO:INST_PLANE, INST_IPX:1)
#elif !defined(INST_NO_ZLAYOUT)
#pragma aie_layout(z, INST_BASE, INST_NR:INST_PITCH, INST_CO:INST_PLANE, INST_IPX:1)
#endif

/* seed accumulator S of window plane p, tile t: the bias (first channel half) or the stored partial sums */
#define INST_SEED(S, p, t)                                                                                   \
    if (h == 0) {                                                                                            \
        aie::accum<acc32, 32> hb;                                                                            \
        hb.from_vector(bvj[p], 0);                                                                           \
        S.insert(0, hb);                                                                                     \
        S.insert(1, hb);                                                                                     \
    } else                                                                                                   \
        S.from_vector(aie::load_v<64>(&acc[p][t][0]), 0);

/* finish window plane p, tile t at byte offset off: store the partial sums (h = 0) or requantize into the row;
   the output is stored in two 32-byte halves, since a row tile may start on a 32-byte boundary only */
#define INST_FIN(RR, p, t, off)                                                                              \
    if (h != INST_NH - 1)                                                                                    \
        aie::store_v(&acc[p][t][0], RR.to_vector<int32_t>(0));                                               \
    else {                                                                                                   \
        const aie::vector<int8_t, 64> q8 = aiednn::micro::requant_s8_64<INST_S, INST_S1>(RR, mvj64[p]);                           \
        int8_t *dst = orow + (p) * INST_IPX + (off);                                                         \
        aie::store_v(dst, q8.extract<32>(0));                                                                \
        aie::store_v(dst + 32, q8.extract<32>(1));                                                           \
    }

__global__ void layer_inst(aie::port<input_window_int8 *, aie::shape<INST_NR, INST_CB * INST_IPX>> x,
                           aie::port<input_window_int8 *, aie::shape<INST_MESH, INST_WBLK>> w,
                           aie::port<output_window_int8 *, aie::shape<INST_NR, INST_ZPL * INST_IPX>> z) {
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> INST_MM;
    const int pm = aie::program_id(0), pn = aie::program_id(1);
#if defined(INST_STAMPO) && defined(__chess__)
    static int st_inv = 0;
    static unsigned st_keep[8], st_xr[24], st_out;
    int c_n = 0;
    unsigned c_x = 0, c_w = 0, c_m = 0, c_l = 0, c_z = 0, c_c = 0, c_t = 0;
    const unsigned st_gap = inst_cyc() - st_out;
#endif
    INST_TS(t_all)
    INST_TS(t_w)
    const int8_t *wp = aie::load_buffer(w, {pm, 0}, {1, INST_WBLK}, INST_OPTS_W);
    INST_TE(c_w, t_w)
    const int8_t *pp = (const int8_t *)inst_p + pm * INST_PSZ;
    const int32_t *Bv = (const int32_t *)(pp);
    const int16_t *Mv = (const int16_t *)(pp + INST_WP * 32);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
#if defined(INST_LUTB) && defined(__chess__) && INST_LUTB
    alignas(64) int16_t inst_lutab[512];
    aiehlc_lut8_set_at(inst_lutab, inst_lutcd, pp + INST_WP * 48);
#define INST_LUT_APPLY(d, n) aiehlc_lut8_apply_at(inst_lutab, inst_lutcd, d, n)
#else
    aiehlc_lut8 L;
    aiehlc_lut8_set(L, pp + INST_WP * 48);
#define INST_LUT_APPLY(d, n) aiehlc_lut8_apply(L, d, n)
#endif
    aie::vector<int32_t, 32> bvj[INST_WP];
    aie::vector<int16_t, 64> mvj64[INST_WP];
#if INST_ALOAD
    /* lane i of a 32-lane half is (pixel i / 8, channel i % 8): the 8 channels of plane p repeated 4 times, by concat */
    for (int p = 0; p < INST_WP; p++) {
        const aie::vector<int32_t, 8> b8 = aie::load_v<8>(Bv + 8 * p);
        const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8);
        bvj[p] = aie::concat(b16, b16);
        const aie::vector<int16_t, 8> m8 = aie::load_v<8>(Mv + 8 * p);
        const aie::vector<int16_t, 16> m16 = aie::concat(m8, m8);
        const aie::vector<int16_t, 32> m32 = aie::concat(m16, m16);
        mvj64[p] = aie::concat(m32, m32);
    }
#else
    alignas(64) int32_t bpat[INST_WP][32];
    alignas(64) int16_t mpat[INST_WP][32];
    for (int p = 0; p < INST_WP; p++)
        for (int i = 0; i < 32; i++) { /* lane i of a 32-lane half is (pixel i / 8, channel i % 8) */
            bpat[p][i] = Bv[8 * p + (i & 7)];
            mpat[p][i] = Mv[8 * p + (i & 7)];
        }
    for (int p = 0; p < INST_WP; p++) {
        bvj[p] = aie::load_v<32>(bpat[p]);
        mvj64[p] = aie::concat(aie::load_v<32>(mpat[p]), aie::load_v<32>(mpat[p]));
    }
#endif
    alignas(64) int32_t acc[INST_WP][INST_NT][64]; /* partial sums of the first channel half, per plane and tile */
    for (int rb = 0; rb < INST_NROW / INST_ROWB; rb++) { /* output blocks of ROWB rows of the core's window */
    INST_TS(t_z)
    int8_t *o = aie::store_buffer(z, {INST_NROW * pn + INST_ROWB * rb, INST_ZWB(pm) * INST_IPX},
                                  {INST_ROWB, INST_OPL * INST_IPX}, {.depth = 2, .align = 64});
    INST_TE(c_z, t_z)
#if INST_CMID
    for (int i = 0; i < INST_ROWB * INST_OPL * INST_IPX; i += 32) /* probe: the block's bytes first */
        aie::store_v(o + i, aie::broadcast<int8_t, 32>(0));
#if defined(INST_STAMPO) && defined(__chess__)
    INST_STAMP_OUT
#endif
#endif
    for (int q = 0; q < INST_ROWB; q++) {
        const int r = INST_ROWB * rb + q;
        const int R = INST_NROW * pn + r;
        int8_t *orow = o + q * INST_OPL * INST_IPX;
        for (int h = 0; h < INST_NH; h++) { /* channel half: planes HALF h .. HALF h + HALF - 1 */
#if INST_INHALF
            const bool inld = (q % 2) == 0; /* probe: odd rows are not loaded */
            const int8_t *xr = nullptr;
            if (inld)
                xr = aie::load_buffer(x, {R, INST_HALF * h * INST_IPX}, {1, INST_HALF * INST_IPX}, INST_OPTS_X);
#else
            INST_TS(t_x)
            const int8_t *xr = aie::load_buffer(x, {R, INST_HALF * h * INST_IPX}, {1, INST_HALF * INST_IPX}, INST_OPTS_X);
            INST_TXR(t_x)
            INST_TE(c_x, t_x)
#endif
            INST_TS(t_m)
            for (int t = 0; t < INST_NT; t++) { /* 8 px per tile at byte offset off */
                const int off = INST_TOFF(t);
                for (int g = 0; g < INST_NG; g++) { /* four window planes per group */
#if INST_NOCOMP == 2
                    for (int p = 0; p < INST_GS; p++) {
                        if (INST_CMID || INST_GS * g + p >= INST_OPL)
                            break;
                        const aie::vector<int8_t, 32> z32 = aie::broadcast<int8_t, 32>(0);
                        aie::store_v(orow + (INST_GS * g + p) * INST_IPX + INST_TOFF(t), z32);
                        aie::store_v(orow + (INST_GS * g + p) * INST_IPX + INST_TOFF(t) + 32, z32);
                    }
                    continue;
#endif
                    aie::accum<acc32, 64> s0, s1, s2, s3;
                    INST_SEED(s0, INST_GS * g + 0, t)
                    if (INST_GS > 1) { /* one plane per core (CO 4 on 4 columns): no plane 1, no m1 */
                        INST_SEED(s1, INST_GS * g + 1, t)
                    }
                    if (INST_GS > 2) { /* a 3-plane group (padded CO 12 on 4 columns: INST_OPC 3) has no plane 3 */
                        INST_SEED(s2, INST_GS * g + 2, t)
                    }
                    if (INST_GS > 3) {
                        INST_SEED(s3, INST_GS * g + 3, t)
                    }
                    INST_MM m0(s0), m1(s1), m2(s2), m3(s3);
#pragma chess_prepare_for_pipelining
#if !INST_NOCOMP
                    for (int cb = 0; cb < INST_HALF; cb++) {
                        const aie::vector<int8_t, 64> a = INST_LDX(xr + cb * INST_IPX + off);
                        m0.mac(a, INST_LDW(wp + ((INST_GS * g + 0) * INST_CB + INST_HALF * h + cb) * 64));
                        if (INST_GS > 1)
                            m1.mac(a, INST_LDW(wp + ((INST_GS * g + 1) * INST_CB + INST_HALF * h + cb) * 64));
                        if (INST_GS > 2)
                            m2.mac(a, INST_LDW(wp + ((INST_GS * g + 2) * INST_CB + INST_HALF * h + cb) * 64));
                        if (INST_GS > 3)
                            m3.mac(a, INST_LDW(wp + ((INST_GS * g + 3) * INST_CB + INST_HALF * h + cb) * 64));
                    }
#endif
                    const aie::accum<acc32, 64> r0 = m0.to_accum();
                    INST_FIN(r0, INST_GS * g + 0, t, off)
                    if (INST_GS > 1) {
                        const aie::accum<acc32, 64> r1 = m1.to_accum();
                        INST_FIN(r1, INST_GS * g + 1, t, off)
                    }
                    if (INST_GS > 2) {
                        const aie::accum<acc32, 64> r2 = m2.to_accum();
                        INST_FIN(r2, INST_GS * g + 2, t, off)
                    }
                    if (INST_GS > 3) {
                        const aie::accum<acc32, 64> r3 = m3.to_accum();
                        INST_FIN(r3, INST_GS * g + 3, t, off)
                    }
                }
            }
            INST_TE(c_m, t_m)
#if INST_NOCOMP != 2
            INST_TS(t_l)
            if (INST_ACT && h == INST_NH - 1)
                INST_LUT_APPLY(orow, INST_WP * INST_IPX / 32); /* in place */
            INST_TE(c_l, t_l)
#endif
#if INST_INHALF
            if (inld)
#endif
            aie::release(x);
        }
#if INST_CMID
        if (q == INST_CMID - 1)
            aie::commit(z); /* probe: the output leaves here */
#endif
    }
#if defined(INST_STAMPO) && defined(__chess__) && !INST_CMID
    INST_STAMP_OUT
#endif
    INST_TS(t_c)
#if !INST_CMID
    aie::commit(z);
#endif
    INST_TE(c_c, t_c)
    }
    INST_TE(c_t, t_all)
#if defined(INST_STAMPO) && defined(__chess__)
    if (st_inv++ == INST_STAMPO) {
        st_keep[0] = c_t, st_keep[1] = st_gap, st_keep[2] = c_x, st_keep[3] = c_w;
        st_keep[4] = c_m, st_keep[5] = c_l, st_keep[6] = c_z, st_keep[7] = c_c;
    }
    st_out = inst_cyc();
#endif
    aie::release(w);
}
