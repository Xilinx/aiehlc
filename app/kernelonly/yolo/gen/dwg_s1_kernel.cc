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
 * s1 variant of dwg_kernel.cc (same arithmetic and layout). Knobs for probes and steps (see dw99 NOTES):
 *   DWG_PROBE=1  compute off; S1_NOCOPY  no window copy; S1_RING3  one copy per row into a 3-slot ring with
 *   per-tap row pointers; S1_CW64  64-byte copy steps; S1_STAMP  klog cycle totals of core (0,0).
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "dwg_params.h" // dwg_wc (compact weights), dwg_B, dwg_M, dwg_lut (layer constants)

#define DW1_CORES 4     /* mesh columns: q = pm * DW1_CORES + pn */
#define DW1_NR 82       /* padded input rows per core */
#define DW1_NO 80       /* output rows per core */
#define DW1_ROW 704     /* one padded P8 row of one block: 88 px x 8 ch */
#define DW1_NPX 40      /* output pixels per chunk */
#define DW1_OBLK 640    /* one output block: 80 px x 8 ch */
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
        unsigned tl = S1_T();                                                                          \
        S1_LUT(dwg_L, dst, DW1_OBLK / 32); /* 20 pieces of 32 B: one call per block row */             \
        S1_ADD(c_lut, tl);                                                                             \
        tl = S1_T();                                                                                   \
        S1_COPYOUT(dst, OUTP, tl);                                                                     \
    } while (0)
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
#else
#define S1_LUT(L, d, n) aiehlc_lut8_apply(L, d, n)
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

__global__ void layer_dw1(aie::port<input_window_int8 *, aie::shape<DW1_CORES * DW1_CORES * DW1_NR, 2 * DW1_ROW>> x,
                          aie::port<output_window_int8 *, aie::shape<DW1_CORES, DW1_CORES * DW1_NO * 2 * DW1_OBLK>> z) {
    alignas(64) int8_t win[2][6][DW1_ROW];
    alignas(64) int8_t wl[2][9 * 64];
    int8_t *o = nullptr;
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    const int q0 = aie::program_id(0) * DW1_CORES + aie::program_id(1);
    aie::accum<acc32, 64> binit[2];
    aie::vector<int16_t, 32> mvv[2];
    for (int bi = 0; bi < 2; bi++) {
        for (int t = 0; t < 9; t++)
            for (int px = 0; px < 8; px++)
                for (int ch = 0; ch < 8; ch++)
                    wl[bi][t * 64 + px * 8 + ch] = dwg_wc[((2 * q0 + bi) * 9 + t) * 8 + ch];
        alignas(64) int32_t bpat[32];
        alignas(64) int16_t mpat[32];
        for (int i = 0; i < 32; i++) {
            bpat[i] = dwg_B[(2 * q0 + bi) * 8 + (i & 7)];
            mpat[i] = dwg_M[(2 * q0 + bi) * 8 + (i & 7)];
        }
        aie::accum<acc32, 32> bh;
        bh.from_vector(aie::load_v<32>(bpat), 0);
        binit[bi].insert(0, bh);
        binit[bi].insert(1, bh);
        mvv[bi] = aie::load_v<32>(mpat);
    }
    aiehlc_lut8 dwg_L;
    aiehlc_lut8_set(dwg_L, dwg_lut);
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
                                            {1, 2 * DW1_ROW}, DW1_OPTS_X);
        S1_ADD(c_wait, tw);
        unsigned tc = S1_T();
#ifndef S1_NOCOPY
        for (int i = 0; i < 2; i++) {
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
                o = aie::store_buffer(z, {aie::program_id(0), aie::program_id(1) * DW1_NO * 2 * DW1_OBLK + r * 2 * DW1_OBLK},
                                      {1, DWG_RPS * 2 * DW1_OBLK});
            S1_ADD(c_sto, tsto);
            for (int bi = 0; bi < 2; bi++) {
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
                int8_t *ob = o + rb * 2 * DW1_OBLK + bi * DW1_OBLK;
                unsigned tcp = S1_T();
#if DWG_PROBE != 1
                DW1_ROW_COMPUTE(w, binit[bi], mvv[bi], p0, p1, p2, ob);
#endif
                S1_ADD(c_comp, tcp);
            }
#if defined(S1_LUTJOIN) && !defined(S1_LUTREG) && DWG_PROBE != 1 /* both blocks of the row are contiguous: one 40-piece lookup */
            {
                unsigned tlj = S1_T();
                aiehlc_lut8_apply(dwg_L, o + rb * 2 * DW1_OBLK, 2 * DW1_OBLK / 32);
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
