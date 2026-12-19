/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Kernel of YOLO engine layer 99 (model.23.cls.0.0.0), a depthwise 3 x 3 stride-1 convolution
 * on 256 channels of 80 x 80 pixels, SiLU table, no fused add. Arithmetic of
 * convs2dw/convdw_core.h (ye_convdw_rows, checked on x86), inlined here without the fused-add
 * stage (layer 99 has none) so the kernel is one source file.
 *
 * Why layer 99 and not 52 / 98: both have a fused residual add (a fourth port); 99 keeps the ports
 * to x (input) and z (output). Its tensors are 1.8 MB in and 1.6 MB out, staged like cv2.
 *
 * In-place s1 variant of p8dw_kernel.cc: layer 99 on the engine's P8 batch buffers (x = buffer 57, z = buffer 77),
 * same arithmetic as dwg_s1_kernel.cc (the layout is the P8 plane order of p8dw_kernel.cc). Knobs for probes and steps (see dw99 NOTES):
 *   DWG_PROBE=1  compute off; S1_NOCOPY  no window copy; S1_RING3  one copy per row into a 3-slot ring with
 *   per-tap row pointers; S1_CW64  64-byte copy steps; S1_STAMP  klog cycle totals of core (0,0).
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "dwg_params.h" // dwg_wc (compact weights), dwg_B, dwg_M, dwg_lut (layer constants)

/* Layer geometry (defaults = YOLO layer 99: 256 channels, 80 x 80, P8 pitch 88 px). Layer 107 is the same geometry;
   the other depthwise layers set DW_CB / DW_H / DW_WPX (see dwl_geom.h for the literal pragma values). */
#ifndef DW_CB
#define DW_CB 32        /* channel blocks of 8 channels: 256 ch = 32, 512 ch = 64 */
#endif
#ifndef DW_H
#define DW_H 80         /* interior rows = interior pixels per row */
#endif
#ifndef DW_WPX
#define DW_WPX (DW_H + 8) /* P8 pixels per padded row (80 -> 88, 40 -> 48, 20 -> 24) */
#endif
#define DW1_CORES 4     /* mesh columns: q = pm * DW1_CORES + pn */
#define DW1_BPC (DW_CB / 16) /* channel blocks per core: cb0 = DW1_BPC * (4 pn + pm) */
#define DW1_NR (DW_H + 2)    /* padded input rows per core */
#define DW1_NO DW_H          /* output rows per core */
#define DW1_ROW (DW_WPX * 8) /* one padded P8 row of one block: DW_WPX px x 8 ch */
#define DW1_NPX 40      /* output pixels per chunk */
#define DW1_OBLK (DW_H * 8)  /* one output block: DW_H px x 8 ch */
#ifndef S1_IN_DEPTH
#define S1_IN_DEPTH 2 /* core depth of the input window (probe knob) */
#endif
#define DW1_OPTS_X {.depth = S1_IN_DEPTH, .stage = aie::stage::memtile_ring, .ring = 1}

/* The 9 taps of one dy row for chains 2 tp (ac) and 2 tp + 1 (bc). Plain: unaligned loads per tap.
   S1_SHUF: three aligned loads of the row and shuffle_down_fill for dx = 1, 2 (the engine dw_pair form). */
#ifdef S1_SHUF
#define S1_DY(W, ac, bc, pd, dy, tp)                                                                   \
    {                                                                                                  \
        const aie::vector<int8_t, 64> A0 = aie::load_v<64>((pd) + (2 * (tp)) * 64);                    \
        const aie::vector<int8_t, 64> B0 = aie::load_v<64>((pd) + (2 * (tp) + 1) * 64);                \
        const aie::vector<int8_t, 64> C0 = aie::load_v<64>((pd) + (2 * (tp) + 2) * 64);                \
        for (int dx = 0; dx < 3; dx++) {                                                               \
            const aie::vector<int8_t, 64> wt = aie::load_v<64>((W) + ((dy) * 3 + dx) * 64);            \
            aie::vector<int8_t, 64> a0 = A0;                                                           \
            aie::vector<int8_t, 64> a1 = B0;                                                           \
            if (dx > 0) {                                                                              \
                a0 = aie::shuffle_down_fill(A0, B0, 8 * dx);                                           \
                a1 = aie::shuffle_down_fill(B0, C0, 8 * dx);                                           \
            }                                                                                          \
            ac = aie::mac(ac, a0, wt);                                                                 \
            bc = aie::mac(bc, a1, wt);                                                                 \
        }                                                                                              \
    }
#else
#define S1_DY(W, ac, bc, pd, dy, tp)                                                                   \
    {                                                                                                  \
        for (int dx = 0; dx < 3; dx++) {                                                               \
            const aie::vector<int8_t, 64> wt = aie::load_v<64>((W) + ((dy) * 3 + dx) * 64);            \
            const aie::vector<int8_t, 64> a0 = aie::load_unaligned_v<64>((pd) + (2 * (tp)) * 64 + dx * 8, 8);      \
            const aie::vector<int8_t, 64> a1 = aie::load_unaligned_v<64>((pd) + (2 * (tp) + 1) * 64 + dx * 8, 8);  \
            ac = aie::mac(ac, a0, wt);                                                                 \
            bc = aie::mac(bc, a1, wt);                                                                 \
        }                                                                                              \
    }
#endif
/* Row tail. The pair loop covers 128 B = 16 px per step, so a row of DW1_OBLK bytes that is not a multiple of 128
   (40 px: 320 B = 2 pairs + 64 B; 20 px: 160 B = 1 pair + 32 B) leaves its last bytes uncomputed. The tail is one
   64-B chunk (8 px) ending at the row's end, the single-chunk form of the pair arithmetic (taps read at +dx*8 of
   the chunk's own input bytes). For 20 px it overlaps the last pair's second half: the same values are stored twice,
   and the SiLU pass runs after both. Compiled out (an empty statement) when the row is a whole number of pairs. */
#if (DW_H * 8) % 128 != 0
#define DW1_T0 (DW1_OBLK - 64)
#define DW1_TAIL(W, BINIT, MV, P0, P1, P2, DSTP)                                                       \
    do {                                                                                               \
        aie::accum<acc32, 64> tc = BINIT;                                                              \
        for (int dy = 0; dy < 3; dy++) {                                                               \
            const int8_t *pd = dy == 0 ? (P0) : (dy == 1 ? (P1) : (P2));                               \
            for (int dx = 0; dx < 3; dx++) {                                                           \
                const aie::vector<int8_t, 64> wt = aie::load_v<64>((W) + ((dy) * 3 + dx) * 64);        \
                const aie::vector<int8_t, 64> a0 = aie::load_unaligned_v<64>((pd) + DW1_T0 + dx * 8, 8); \
                tc = aie::mac(tc, a0, wt);                                                             \
            }                                                                                          \
        }                                                                                              \
        for (int h = 0; h < 2; h++) {                                                                  \
            const aie::vector<int16_t, 32> ta = tc.extract<32>(h).to_vector<int16_t>(DW1_S1);          \
            S1_STORE_REQ((DSTP) + DW1_T0 + h * 32, (aie::mul(ta, MV)).to_vector<int8_t>(DW1_S - DW1_S1)); \
        }                                                                                              \
    } while (0)
#else
#define DW1_TAIL(W, BINIT, MV, P0, P1, P2, DSTP) ((void)0)
#endif
/* One output row of one channel block: taps dy read rows P0, P1, P2 (pointer to pixel c0 of each row).
   Phase stamps (S1_STAMP) go to c_mac / c_req / c_lut / c_out of the kernel body. S1_LUTOUT: the requantized
   bytes go straight to the output window and the SiLU table is applied in place there (no scratch copy). */
#define DW1_ROW_COMPUTE(W, BINIT, MV, P0, P1, P2, OUTP)                                                \
    do {                                                                                               \
        alignas(64) int8_t scratch[DW1_OBLK];                                                          \
        int8_t *dst = S1_DST(scratch, OUTP);                                                           \
        unsigned tp0 = S1_T();                                                                         \
        for (int tp = 0; tp < DW1_OBLK / 128; tp++) {                                                  \
            aie::accum<acc32, 64> ac = BINIT;                                                          \
            aie::accum<acc32, 64> bc = BINIT;                                                          \
            for (int dy = 0; dy < 3; dy++) {                                                           \
                const int8_t *pd = dy == 0 ? (P0) : (dy == 1 ? (P1) : (P2));                           \
                S1_DY(W, ac, bc, pd, dy, tp);                                                          \
            }                                                                                          \
            S1_ADD(c_mac, tp0);                                                                        \
            tp0 = S1_T();                                                                              \
            for (int h = 0; h < 2; h++) {                                                              \
                const aie::vector<int16_t, 32> ta = ac.extract<32>(h).to_vector<int16_t>(DW1_S1);     \
                const aie::vector<int16_t, 32> tb = bc.extract<32>(h).to_vector<int16_t>(DW1_S1);     \
                S1_STORE_REQ(dst + (2 * tp) * 64 + h * 32,                                             \
                             (aie::mul(ta, MV)).to_vector<int8_t>(DW1_S - DW1_S1));                    \
                S1_STORE_REQ(dst + (2 * tp + 1) * 64 + h * 32,                                         \
                             (aie::mul(tb, MV)).to_vector<int8_t>(DW1_S - DW1_S1));                    \
            }                                                                                          \
            S1_ADD(c_req, tp0);                                                                        \
            tp0 = S1_T();                                                                              \
        }                                                                                              \
        DW1_TAIL(W, BINIT, MV, P0, P1, P2, dst);                                                       \
        unsigned tl = S1_T();                                                                          \
        S1_LUT(dwg_L, dst, DW1_OBLK / 32); /* 20 pieces of 32 B: one call per block row */             \
        S1_ADD(c_lut, tl);                                                                             \
        tl = S1_T();                                                                                   \
        S1_COPYOUT(dst, OUTP, tl);                                                                     \
    } while (0)
// x: element (q * 82 + R, i * 704 + b) of core q = 4 pm + pn -> plane 8 pn + 2 pm + i, padded row R, byte b
// (literal values per geometry: the pragma takes literals; the clang pragma handler only sees the active branch)
#if DW_CB == 32 && DW_H == 80 && DW_WPX == 88
#pragma aie_layout(x, 0, 4:115456, 4:461824, 82:704, 2:57728, 704:1)
#pragma aie_layout(z, 712, 4:115456, 4:461824, 80:704, 2:57728, 640:1)
#elif DW_CB == 32 && DW_H == 40 && DW_WPX == 48
#pragma aie_layout(x, 0, 4:32256, 4:129024, 42:384, 2:16128, 384:1)
#pragma aie_layout(z, 392, 4:32256, 4:129024, 40:384, 2:16128, 320:1)
#elif DW_CB == 64 && DW_H == 40 && DW_WPX == 48
#pragma aie_layout(x, 0, 4:64512, 4:258048, 42:384, 4:16128, 384:1)
#pragma aie_layout(z, 392, 4:64512, 4:258048, 40:384, 4:16128, 320:1)
#elif DW_CB == 32 && DW_H == 20 && DW_WPX == 24
#pragma aie_layout(x, 0, 4:8448, 4:33792, 22:192, 2:4224, 192:1)
#pragma aie_layout(z, 200, 4:8448, 4:33792, 20:192, 2:4224, 160:1)
#elif DW_CB == 64 && DW_H == 20 && DW_WPX == 24
#pragma aie_layout(x, 0, 4:16896, 4:67584, 22:192, 4:4224, 192:1)
#pragma aie_layout(z, 200, 4:16896, 4:67584, 20:192, 4:4224, 160:1)
#else
#error "dw layer geometry: no aie_layout literals for this DW_CB / DW_H / DW_WPX"
#endif
/* S1_LUTB=1 (opt-in, with S1_LUTJOIN or the plain per-block lookup; the output is the same): the SiLU table's second
 * array at DMb 0x7F400 (memory bank 3, the free 1 KB under the klog area; never together with klog / S1_STAMP) and the
 * first alone on the stack: the lookup reads both in one cycle, 0.52 cycle per byte in two 16 KB banks against 0.71
 * with both on the stack (skill aielutbankconflict). A link whose buffers or statics hold 0x7F400 fails loudly. */
#if defined(__chess__) && defined(S1_LUTB)
#if defined(S1_LUTREG) || defined(S1_LUTAT) || defined(S1_STAMP)
#error "p8dw_s1_kernel.cc: S1_LUTB is not combined with S1_LUTREG / S1_LUTAT / S1_STAMP"
#endif
static int16_t chess_storage(DMb : 0x7F400) s1_lutcd[512];
#endif
// AIEHLC_KERNEL_PROLOGUE_END
#ifndef DWG_RPS
#define DWG_RPS 10
#endif
#ifndef DWG_PROBE
#define DWG_PROBE 0 /* 1 = compute off (timing probe; the golden check fails by design) */
#endif
#if defined(S1_STAMP) && defined(__chess__)
#define S1_T() ((unsigned)aie::tile::current().cycles())
#define S1_ADD(v, t0) ((v) += S1_T() - (t0))
#else
#define S1_T() 0u
#define S1_ADD(v, t0) ((void)(v), (void)(t0))
#endif
#if defined(S1_LUTREG) && defined(__chess__) /* requantize -> SiLU in registers, one store (no LUT pass) */
#define S1_STORE_REQ(P, V) aie::store_v((P), s1_lk.fetch(V))
#else
#define S1_STORE_REQ(P, V) aie::store_v((P), (V))
#endif
#ifdef S1_LUTOUT
#define S1_DST(scratch, OUTP) (OUTP)
#else
#define S1_DST(scratch, OUTP) (scratch)
#endif
#if defined(S1_NOLUT) || defined(S1_LUTJOIN) || defined(S1_LUTREG)
#define S1_LUT(L, d, n) ((void)0) /* S1_LUTJOIN: the SiLU runs once per row for both blocks (body) */
#elif defined(S1_LUTAT) && defined(__chess__) /* ab / cd as two arrays (aiehlc_lut8_apply_at): a placement test for the bank rule */
#define S1_LUT(L, d, n) aiehlc_lut8_apply_at(s1_lab, s1_lcd, d, n)
#elif defined(S1_LUTB) && defined(__chess__)
#define S1_LUT(L, d, n) aiehlc_lut8_apply_at(s1_lutab, s1_lutcd, d, n)
#else
#define S1_LUT(L, d, n) aiehlc_lut8_apply(L, d, n)
#endif
#if defined(S1_LUTB) && defined(__chess__)
#define S1_LUT_JOIN(d, n) aiehlc_lut8_apply_at(s1_lutab, s1_lutcd, d, n)
#else
#define S1_LUT_JOIN(d, n) aiehlc_lut8_apply(dwg_L, d, n)
#endif
#ifdef S1_LUTOUT /* the requantized bytes are already in the output window */
#define S1_COPYOUT(dst, OUTP, tl) S1_ADD(c_out, tl)
#else
#define S1_COPYOUT(dst, OUTP, tl)                                                                       \
    do {                                                                                               \
        for (int i = 0; i < DW1_OBLK; i += 32)                                                         \
            aie::store_unaligned_v((OUTP) + i, aie::load_v<32>((dst) + i), 8);                         \
        S1_ADD(c_out, tl);                                                                             \
    } while (0)
#endif

__global__ void layer_p8dw(aie::port<input_window_int8 *, aie::shape<DW1_CORES * DW1_CORES * DW1_NR, DW1_BPC * DW1_ROW>> x,
                          aie::port<output_window_int8 *, aie::shape<DW1_CORES * DW1_CORES * DW1_NO, DW1_BPC * DW1_OBLK>> z) {
    alignas(64) int8_t win[DW1_BPC][6][DW1_ROW];
    alignas(64) int8_t wl[DW1_BPC][9 * 64];
    int8_t *o = nullptr;
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    const int q0 = aie::program_id(0) * DW1_CORES + aie::program_id(1);
    const int cb0 = DW1_BPC * (4 * aie::program_id(1) + aie::program_id(0)); /* the core's first physical channel block */
    aie::accum<acc32, 64> binit[DW1_BPC];
    aie::vector<int16_t, 32> mvv[DW1_BPC];
    for (int bi = 0; bi < DW1_BPC; bi++) {
        for (int t = 0; t < 9; t++)
            for (int px = 0; px < 8; px++)
                for (int ch = 0; ch < 8; ch++)
                    wl[bi][t * 64 + px * 8 + ch] = dwg_wc[((cb0 + bi) * 9 + t) * 8 + ch];
        alignas(64) int32_t bpat[32];
        alignas(64) int16_t mpat[32];
        for (int i = 0; i < 32; i++) {
            bpat[i] = dwg_B[(cb0 + bi) * 8 + (i & 7)];
            mpat[i] = dwg_M[(cb0 + bi) * 8 + (i & 7)];
        }
        aie::accum<acc32, 32> bh;
        bh.from_vector(aie::load_v<32>(bpat), 0);
        binit[bi].insert(0, bh);
        binit[bi].insert(1, bh);
        mvv[bi] = aie::load_v<32>(mpat);
    }
#if defined(S1_LUTB) && defined(__chess__)
    alignas(64) int16_t s1_lutab[512];
    aiehlc_lut8_set_at(s1_lutab, s1_lutcd, dwg_lut);
#else
    aiehlc_lut8 dwg_L;
    aiehlc_lut8_set(dwg_L, dwg_lut);
#endif
#if defined(S1_LUTREG) && defined(__chess__)
    typedef aie::lut<4, int8_t, int8_t> S1Lut;
    typedef aie::parallel_lookup<int8_t, S1Lut, aie::lut_oor_policy::truncate> S1Lookup;
    const S1Lut s1_lut(256, (const int8_t *)dwg_L.ab, (const int8_t *)dwg_L.cd);
    S1Lookup s1_lk(s1_lut, 0, 128);
#endif
#if defined(S1_LUTAT) && defined(__chess__)
    alignas(64) int16_t s1_lab[512];
    alignas(64) int16_t s1_lcd[512];
    aiehlc_lut8_set_at(s1_lab, s1_lcd, dwg_lut);
#endif
    unsigned c_wait = 0, c_copy = 0, c_comp = 0, c_sto = 0, c_mac = 0, c_req = 0, c_lut = 0, c_out = 0;
    const unsigned t_all = S1_T();
    for (int R = 0; R < DW1_NR; R++) {
        unsigned tw = S1_T();
        const int8_t *xr = aie::load_buffer(x, {(aie::program_id(0) * DW1_CORES + aie::program_id(1)) * DW1_NR + R, 0},
                                            {1, DW1_BPC * DW1_ROW}, DW1_OPTS_X);
        S1_ADD(c_wait, tw);
        unsigned tc = S1_T();
#ifndef S1_NOCOPY
        for (int i = 0; i < DW1_BPC; i++) {
#ifdef S1_RING3
            int8_t *s0 = &win[i][R % 3][0];
            int8_t *s1 = s0;
            (void)s1;
#else
            int8_t *s0 = &win[i][R % 3][0];
            int8_t *s1 = &win[i][R % 3 + 3][0];
#endif
#ifdef S1_CW64
            for (int k = 0; k < DW1_ROW; k += 64) {
                const aie::vector<int8_t, 64> v = aie::load_unaligned_v<64>(xr + i * DW1_ROW + k, 32);
                aie::store_v(s0 + k, v);
#ifndef S1_RING3
                aie::store_v(s1 + k, v);
#endif
            }
#else
            for (int k = 0; k < DW1_ROW; k += 32) {
                const aie::vector<int8_t, 32> v = aie::load_v<32>(xr + i * DW1_ROW + k);
                aie::store_v(s0 + k, v);
#ifndef S1_RING3
                aie::store_v(s1 + k, v);
#endif
            }
#endif
        }
#endif
        aie::release(x);
        S1_ADD(c_copy, tc);
        if (R >= 2) {
            const int r = R - 2;
            const int s = r % 3;
            const int rb = r % DWG_RPS;
            unsigned tsto = S1_T();
            if (rb == 0)
                o = aie::store_buffer(z, {q0 * DW1_NO + r, 0}, {DWG_RPS, DW1_BPC * DW1_OBLK});
            S1_ADD(c_sto, tsto);
            for (int bi = 0; bi < DW1_BPC; bi++) {
                const int8_t *w = wl[bi];
#ifdef S1_RING3
                const int8_t *p0 = &win[bi][r % 3][0];
                const int8_t *p1 = &win[bi][(r + 1) % 3][0];
                const int8_t *p2 = &win[bi][(r + 2) % 3][0];
#else
                const int8_t *p0 = &win[bi][s][0];
                const int8_t *p1 = &win[bi][s + 1][0];
                const int8_t *p2 = &win[bi][s + 2][0];
#endif
                int8_t *ob = o + rb * DW1_BPC * DW1_OBLK + bi * DW1_OBLK;
                unsigned tcp = S1_T();
#if DWG_PROBE != 1
                DW1_ROW_COMPUTE(w, binit[bi], mvv[bi], p0, p1, p2, ob);
#endif
                S1_ADD(c_comp, tcp);
            }
#if defined(S1_LUTJOIN) && !defined(S1_LUTREG) && DWG_PROBE != 1 /* both blocks of the row are contiguous: one 40-piece lookup */
            {
                unsigned tlj = S1_T();
                S1_LUT_JOIN(o + rb * DW1_BPC * DW1_OBLK, DW1_BPC * DW1_OBLK / 32);
                S1_ADD(c_lut, tlj);
            }
#endif
            if (rb == DWG_RPS - 1) {
                unsigned tcm = S1_T();
                aie::commit(z);
                S1_ADD(c_sto, tcm);
            }
        }
    }
#if defined(S1_STAMP) && defined(__chess__)
    if (q0 == 0) {
        klog("WAIT", (int32_t)c_wait);
        klog("COPY", (int32_t)c_copy);
        klog("COMP", (int32_t)c_comp);
        klog("STO ", (int32_t)c_sto);
        klog("MAC ", (int32_t)c_mac);
        klog("REQ ", (int32_t)c_req);
        klog("LUT ", (int32_t)c_lut);
        klog("OUT ", (int32_t)c_out);
        klog("TOT ", (int32_t)(S1_T() - t_all));
    }
#endif
}
