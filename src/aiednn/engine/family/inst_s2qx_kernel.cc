/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * inst_s2q: the wide 3x3 stride-2 conv of a yolo26m engine layer on the engine's P8 buffers, in place. The shape is
 * a set of macros (inst_s2q_params.h, generated per layer; defaults below = layer 21, model.5.part0: 512 -> 256
 * channels, 80x80 -> 40x40):
 *   S2Q_CB  input planes (Cin / 8)            S2Q_HO / S2Q_WO  output rows / px (the input is 2 HO x 2 WO)
 *   S2Q_HI  input padded rows (H + 2)         S2Q_RPI  input row bytes = roundup8(W + 2) * 8
 *   S2Q_RPO output row bytes = roundup8(WO + 2) * 8   S2Q_PLI / S2Q_PLO plane strides
 *   S2Q_XBASE / S2Q_ZBASE  positions of the input / output interiors (the aie_layout pragmas take these literals)
 * Derived here: S2Q_OWB = 8 WO (interior bytes of an output plane row), S2Q_RPC = HO / 4 rows per core, S2Q_NT
 * 8-px tiles per row, S2Q_LASTL bytes stored by the last tile (32 for WO = 20), S2Q_KIN 64-B input vectors per row,
 * S2Q_WCOL weights per column = CB * 4608.
 *   x: [HI rows][CB planes x RPI]. Block of an output row = 3 padded rows of one channel block (3 RPI bytes).
 *   z: [HO rows][32 planes x OWB]: the layer writes planes 0..31 (interior px 1..WO at byte 8 of each row).
 *   S2Q_G (default 1): input channel blocks per weight block. G > 1: a weight block is ONE output plane x G channel
 *      blocks (G x 576 B, stream order [group][plane][g][tap][64]); the plane's tile accumulators (groups of 5 or 3
 *      tiles) stay in registers across the group and one weight vector read feeds the group's VMACs of a tap. Why:
 *      the stamps of G = 1 on layer 21 (S2Q_STAMP) show the core never waits for the weights (0.8 % of the time);
 *      82 % is the MAC pass at 2.35 cycles per VMAC, 38 % of it accumulator load / store per channel block.
 *   S2Q_XP / S2Q_GH (G form, one tile group per row): XP input blocks of the next group split ahead under the MAC
 *      pass; a plane's accumulators live across GH weight blocks (see the knob comments below).
 *   S2Q_ODT=1 (plain G form, G 2, rows of 10 tiles; default 0): the odd-px rows are kept at their used length (64 NT
 *      bytes, not EVB) and as one static per channel block, so the linker can place them in the holes of the data
 *      memory (layer 11: the 80-px row's partial sums are 20 KB; G 2 with one od array was 832 B short).
 *   S2Q_RPP=1 (pass form, G 1 or 2, rows of 3 tiles; default 0): every weight block serves ALL the core's output rows.
 *      x block = one channel block x (2 RPC + 1) padded rows, loaded once per image; a weight block = one output
 *      plane x G channel blocks, loaded once per image (the row form replays the column's weights per output row:
 *      RPC x 4608 CB bytes per image, the layer time of the 20-px layers at 7.8 B per cycle); partial sums per
 *      (plane, row, tile); two rows share a weight vector read (six accumulator chains), an odd last row runs alone.
 *      The rows are requantized and stored (one block per row, as in the row form) after the last channel group.
 *   S2Q_STAMP=n: klog cycle totals of invocation n of every core (TOT, XW x wait, SPL even / odd split, WW w wait, MAC,
 *      RQ requantize + table + commit, ZW z wait); the test needs AIE_KERNEL_CONFIG_TRACE in its aie_debug_level.
 *   S2Q_STAMPO=n: the same totals without klog, plus GAP = the go-lock idle since the previous invocation ended:
 *      8 words (TOT GAP XW SPL WW MAC RQ ZW) written over the first 32 output bytes of the core in invocation n + 1
 *      (GOLDEN fails by design in that image); the test prints them.
 *   w: [4 columns][CB][4608 B]: each column's weights, kept in the MemTile across the images of a launch group
 *      (one copy per column; the row loop replays the same blocks). S2Q_WREPL=1 selects the earlier form: the
 *      weights replicated per output row ([4 columns][RPC][CB][4608 B], streamed from DDR for every row).
 * Core (pm, pn): output rows RPC pn + r (r < RPC), output planes 8 pm .. 8 pm + 7 (64 output channels).
 * Per output row: for cb < CB the core loads its 3-row block, splits each row into even px (ev) and odd px (od),
 * releases it, takes the weight chunk cb (8 output planes x 9 taps x 8 x 8 B, as two 2304-B halves of 4 planes)
 * and MACs it into 8 x NT accumulators (8 px x 8 channels each, int32). The four planes of a half are computed
 * together (s2g_grp4): four independent accumulator chains per pixel tile, sharing the ev / od operand loads.
 * Default (s2g_grp8): two pixel tiles per step with eight accumulators (4 planes x 2 tiles), so consecutive VMACs never
 * share an accumulator; an odd tile count ends with one tile (s2g_grp4_tail). S2Q_GRP4=1 selects four accumulator
 * chains per tile (s2g_grp4); S2Q_SERIAL=1 selects one accumulator chain per (plane, tile) in plain loops.
 * After cb = CB - 1 the accumulators are requantized into the output row block, then SiLU in place. The last tile of
 * a row of W % 8 px (32 B for W = 20) stores only its real px; the other lanes are computed and dropped (the mmul
 * rows are independent).
 * Tile t of output px 8t .. 8t + 7 and tap dx: dx = 0 -> ev[8t + i], dx = 1 -> od[8t + i], dx = 2 -> ev[8t + i + 1].
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "inst_s2q_params.h" // S2Q_* geometry (layer 21 by default), S2Q_S, S2Q_S1, S2Q_PSZ, inst_s2q_p[4][S2Q_PSZ]

#if defined(S2Q_STAMPO) && !defined(S2Q_STAMP) /* S2Q_STAMPO=n: the totals of S2Q_STAMP=n without klog (see the kernel head) */
#define S2Q_STAMP S2Q_STAMPO
#endif
#if defined(__chess__) && defined(S2Q_STAMP) /* a timer read in its own call is not moved across a lock acquire (skill aiecoretimerlock) */
__attribute__((noinline)) static unsigned s2q_cyc() { return (unsigned)aie::tile::current().cycles(); }
#endif
#if defined(__chess__) || defined(AIE_API_X86EMU_H)
#include "requant.h"  // aiednn micro-kernel: exact requantize (src/aiednn/micro); aie:: is only visible here
typedef aie::mmul<8, 8, 8, int8_t, int8_t> S2GMM;
#define S2G_BIAS(s, ob) { const aie::vector<int32_t, 8> b8 = aie::load_v<8>(Bv + 8 * (ob)); const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8); const aie::vector<int32_t, 32> b32 = aie::concat(b16, b16); (s).from_vector(aie::concat(b32, b32), 0); }
#define S2G_MAC4(a, off) m0.mac(a, aie::load_v<64>(wd + (off))); m1.mac(a, aie::load_v<64>(wd + 576 + (off))); m2.mac(a, aie::load_v<64>(wd + 1152 + (off))); m3.mac(a, aie::load_v<64>(wd + 1728 + (off)));
/* four output planes ob0 .. ob0 + 3 of one channel block, pixel tiles 0..nt-1: four independent accumulator chains per
   tile, the ev / od / shifted loads shared by the four planes. bias != 0 starts from the bias (channel block 0). */
__attribute__((always_inline)) static void s2g_grp4(const int8_t *ev, const int8_t *od, int evb, const int8_t *wb, const int32_t *Bv, int32_t *accs, int ob0, int nt, int bias) {
    for (int t = 0; t < nt; t++) {
        aie::accum<acc32, 64> s0, s1, s2, s3;
        if (bias) {
            S2G_BIAS(s0, ob0 + 0);
            S2G_BIAS(s1, ob0 + 1);
            S2G_BIAS(s2, ob0 + 2);
            S2G_BIAS(s3, ob0 + 3);
        } else {
            s0.from_vector(aie::load_v<64>(accs + ((ob0 + 0) * nt + t) * 64), 0);
            s1.from_vector(aie::load_v<64>(accs + ((ob0 + 1) * nt + t) * 64), 0);
            s2.from_vector(aie::load_v<64>(accs + ((ob0 + 2) * nt + t) * 64), 0);
            s3.from_vector(aie::load_v<64>(accs + ((ob0 + 3) * nt + t) * 64), 0);
        }
        S2GMM m0(s0), m1(s1), m2(s2), m3(s3);
        for (int dy = 0; dy < 3; dy++) {
            const aie::vector<int8_t, 64> a0 = aie::load_v<64>(ev + dy * evb + 64 * t);
            const aie::vector<int8_t, 64> a1 = aie::load_v<64>(od + dy * evb + 64 * t);
            const aie::vector<int8_t, 64> a2 = aie::shuffle_down_fill(a0, aie::load_v<64>(ev + dy * evb + 64 * (t + 1)), 8);
            const int8_t *wd = wb + (3 * dy) * 64;
            S2G_MAC4(a0, 0);
            S2G_MAC4(a1, 64);
            S2G_MAC4(a2, 128);
        }
        aie::store_v(accs + ((ob0 + 0) * nt + t) * 64, m0.to_accum().to_vector<int32_t>(0));
        aie::store_v(accs + ((ob0 + 1) * nt + t) * 64, m1.to_accum().to_vector<int32_t>(0));
        aie::store_v(accs + ((ob0 + 2) * nt + t) * 64, m2.to_accum().to_vector<int32_t>(0));
        aie::store_v(accs + ((ob0 + 3) * nt + t) * 64, m3.to_accum().to_vector<int32_t>(0));
    }
}
__attribute__((always_inline)) static void s2g_grp4_tail(const int8_t *ev, const int8_t *od, int evb, const int8_t *wb, const int32_t *Bv, int32_t *accs, int ob0, int nt, int bias, int t) {
    aie::accum<acc32, 64> s0, s1, s2, s3;
    if (bias) {
        S2G_BIAS(s0, ob0 + 0); S2G_BIAS(s1, ob0 + 1); S2G_BIAS(s2, ob0 + 2); S2G_BIAS(s3, ob0 + 3);
    } else {
        s0.from_vector(aie::load_v<64>(accs + ((ob0 + 0) * nt + t) * 64), 0);
        s1.from_vector(aie::load_v<64>(accs + ((ob0 + 1) * nt + t) * 64), 0);
        s2.from_vector(aie::load_v<64>(accs + ((ob0 + 2) * nt + t) * 64), 0);
        s3.from_vector(aie::load_v<64>(accs + ((ob0 + 3) * nt + t) * 64), 0);
    }
    S2GMM m0(s0), m1(s1), m2(s2), m3(s3);
    for (int dy = 0; dy < 3; dy++) {
        const aie::vector<int8_t, 64> a0 = aie::load_v<64>(ev + dy * evb + 64 * t);
        const aie::vector<int8_t, 64> a1 = aie::load_v<64>(od + dy * evb + 64 * t);
        const aie::vector<int8_t, 64> a2 = aie::shuffle_down_fill(a0, aie::load_v<64>(ev + dy * evb + 64 * (t + 1)), 8);
        const int8_t *wd = wb + (3 * dy) * 64;
        S2G_MAC4(a0, 0);
        S2G_MAC4(a1, 64);
        S2G_MAC4(a2, 128);
    }
    aie::store_v(accs + ((ob0 + 0) * nt + t) * 64, m0.to_accum().to_vector<int32_t>(0));
    aie::store_v(accs + ((ob0 + 1) * nt + t) * 64, m1.to_accum().to_vector<int32_t>(0));
    aie::store_v(accs + ((ob0 + 2) * nt + t) * 64, m2.to_accum().to_vector<int32_t>(0));
    aie::store_v(accs + ((ob0 + 3) * nt + t) * 64, m3.to_accum().to_vector<int32_t>(0));
}
/* default: two pixel tiles t, t+1 per step, eight accumulators (4 planes x 2 tiles); consecutive VMACs never
   share an accumulator, and each weight vector feeds the two tiles' VMACs from one load. nt odd: last tile alone. */
#define S2G_MAC8(a, b, off) m0.mac(a, aie::load_v<64>(wd + (off))); n0.mac(b, aie::load_v<64>(wd + (off))); m1.mac(a, aie::load_v<64>(wd + 576 + (off))); n1.mac(b, aie::load_v<64>(wd + 576 + (off))); m2.mac(a, aie::load_v<64>(wd + 1152 + (off))); n2.mac(b, aie::load_v<64>(wd + 1152 + (off))); m3.mac(a, aie::load_v<64>(wd + 1728 + (off))); n3.mac(b, aie::load_v<64>(wd + 1728 + (off)));
__attribute__((always_inline)) static void s2g_grp8(const int8_t *ev, const int8_t *od, int evb, const int8_t *wb, const int32_t *Bv, int32_t *accs, int ob0, int nt, int bias) {
    int t = 0;
    for (; t + 1 < nt; t += 2) {
        aie::accum<acc32, 64> s0, s1, s2, s3, u0, u1, u2, u3;
        if (bias) {
            S2G_BIAS(s0, ob0 + 0); S2G_BIAS(s1, ob0 + 1); S2G_BIAS(s2, ob0 + 2); S2G_BIAS(s3, ob0 + 3);
            S2G_BIAS(u0, ob0 + 0); S2G_BIAS(u1, ob0 + 1); S2G_BIAS(u2, ob0 + 2); S2G_BIAS(u3, ob0 + 3);
        } else {
            s0.from_vector(aie::load_v<64>(accs + ((ob0 + 0) * nt + t) * 64), 0);
            s1.from_vector(aie::load_v<64>(accs + ((ob0 + 1) * nt + t) * 64), 0);
            s2.from_vector(aie::load_v<64>(accs + ((ob0 + 2) * nt + t) * 64), 0);
            s3.from_vector(aie::load_v<64>(accs + ((ob0 + 3) * nt + t) * 64), 0);
            u0.from_vector(aie::load_v<64>(accs + ((ob0 + 0) * nt + t + 1) * 64), 0);
            u1.from_vector(aie::load_v<64>(accs + ((ob0 + 1) * nt + t + 1) * 64), 0);
            u2.from_vector(aie::load_v<64>(accs + ((ob0 + 2) * nt + t + 1) * 64), 0);
            u3.from_vector(aie::load_v<64>(accs + ((ob0 + 3) * nt + t + 1) * 64), 0);
        }
        S2GMM m0(s0), m1(s1), m2(s2), m3(s3), n0(u0), n1(u1), n2(u2), n3(u3);
        for (int dy = 0; dy < 3; dy++) {
            const aie::vector<int8_t, 64> a0 = aie::load_v<64>(ev + dy * evb + 64 * t);
            const aie::vector<int8_t, 64> a1 = aie::load_v<64>(od + dy * evb + 64 * t);
            const aie::vector<int8_t, 64> a2 = aie::shuffle_down_fill(a0, aie::load_v<64>(ev + dy * evb + 64 * (t + 1)), 8);
            const aie::vector<int8_t, 64> b0 = aie::load_v<64>(ev + dy * evb + 64 * (t + 1));
            const aie::vector<int8_t, 64> b1 = aie::load_v<64>(od + dy * evb + 64 * (t + 1));
            const aie::vector<int8_t, 64> b2 = aie::shuffle_down_fill(b0, aie::load_v<64>(ev + dy * evb + 64 * (t + 2)), 8);
            const int8_t *wd = wb + (3 * dy) * 64;
            S2G_MAC8(a0, b0, 0);
            S2G_MAC8(a1, b1, 64);
            S2G_MAC8(a2, b2, 128);
        }
        aie::store_v(accs + ((ob0 + 0) * nt + t) * 64, m0.to_accum().to_vector<int32_t>(0));
        aie::store_v(accs + ((ob0 + 1) * nt + t) * 64, m1.to_accum().to_vector<int32_t>(0));
        aie::store_v(accs + ((ob0 + 2) * nt + t) * 64, m2.to_accum().to_vector<int32_t>(0));
        aie::store_v(accs + ((ob0 + 3) * nt + t) * 64, m3.to_accum().to_vector<int32_t>(0));
        aie::store_v(accs + ((ob0 + 0) * nt + t + 1) * 64, n0.to_accum().to_vector<int32_t>(0));
        aie::store_v(accs + ((ob0 + 1) * nt + t + 1) * 64, n1.to_accum().to_vector<int32_t>(0));
        aie::store_v(accs + ((ob0 + 2) * nt + t + 1) * 64, n2.to_accum().to_vector<int32_t>(0));
        aie::store_v(accs + ((ob0 + 3) * nt + t + 1) * 64, n3.to_accum().to_vector<int32_t>(0));
    }
    if (t < nt) s2g_grp4_tail(ev, od, evb, wb, Bv, accs, ob0, nt, bias, t);
}
#if defined(S2Q_G) && S2Q_G > 1
/* S2Q_G form: one weight block = ONE output plane x G input channel blocks ([g][9 taps][64], G x 576 B). The plane's
   tile accumulators (a group of 5 or 3 tiles) stay in registers across the G blocks: 9 G VMACs each between their
   load and store, and one weight vector read feeds the group's VMACs of a tap. ev / od hold the split rows of the G
   input blocks ([g][dy][evb]); tile t, tap dx: dx 0 -> ev[8t + i], 1 -> od[8t + i], 2 -> ev[8t + i + 1]. */
#define S2G_ACC_LD(s, ob, t) (s).from_vector(aie::load_v<64>(accs + ((ob) * nt + (t)) * 64), 0)
#define S2G_ACC_ST(m, ob, t) aie::store_v(accs + ((ob) * nt + (t)) * 64, (m).to_accum().to_vector<int32_t>(0))
__attribute__((always_inline)) static void s2p_grp5(const int8_t *ev, const int8_t *od, int evb, const int8_t *wb, const int32_t *Bv, int32_t *accs, int ob, int nt, int tg, int bias, int ng) {
    aie::accum<acc32, 64> s0, s1, s2, s3, s4;
    if (bias) {
        S2G_BIAS(s0, ob); S2G_BIAS(s1, ob); S2G_BIAS(s2, ob); S2G_BIAS(s3, ob); S2G_BIAS(s4, ob);
    } else {
        S2G_ACC_LD(s0, ob, tg + 0); S2G_ACC_LD(s1, ob, tg + 1); S2G_ACC_LD(s2, ob, tg + 2); S2G_ACC_LD(s3, ob, tg + 3); S2G_ACC_LD(s4, ob, tg + 4);
    }
    S2GMM m0(s0), m1(s1), m2(s2), m3(s3), m4(s4);
    for (int g = 0; g < ng; g++)
        for (int dy = 0; dy < 3; dy++) {
            const int8_t *e = ev + (3 * g + dy) * evb + 64 * tg;
            const int8_t *o = od + (3 * g + dy) * evb + 64 * tg;
            const int8_t *wd = wb + g * 576 + (3 * dy) * 64;
            const aie::vector<int8_t, 64> E0 = aie::load_v<64>(e + 0), E1 = aie::load_v<64>(e + 64), E2 = aie::load_v<64>(e + 128), E3 = aie::load_v<64>(e + 192), E4 = aie::load_v<64>(e + 256), E5 = aie::load_v<64>(e + 320);
            const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wd);
            m0.mac(E0, w0); m1.mac(E1, w0); m2.mac(E2, w0); m3.mac(E3, w0); m4.mac(E4, w0);
            const aie::vector<int8_t, 64> w1 = aie::load_v<64>(wd + 64);
            m0.mac(aie::load_v<64>(o + 0), w1); m1.mac(aie::load_v<64>(o + 64), w1); m2.mac(aie::load_v<64>(o + 128), w1); m3.mac(aie::load_v<64>(o + 192), w1); m4.mac(aie::load_v<64>(o + 256), w1);
            const aie::vector<int8_t, 64> w2 = aie::load_v<64>(wd + 128);
            m0.mac(aie::shuffle_down_fill(E0, E1, 8), w2); m1.mac(aie::shuffle_down_fill(E1, E2, 8), w2); m2.mac(aie::shuffle_down_fill(E2, E3, 8), w2); m3.mac(aie::shuffle_down_fill(E3, E4, 8), w2); m4.mac(aie::shuffle_down_fill(E4, E5, 8), w2);
        }
    S2G_ACC_ST(m0, ob, tg + 0); S2G_ACC_ST(m1, ob, tg + 1); S2G_ACC_ST(m2, ob, tg + 2); S2G_ACC_ST(m3, ob, tg + 3); S2G_ACC_ST(m4, ob, tg + 4);
}
#if defined(S2Q_ODT) && S2Q_ODT
/* S2Q_ODT: s2p_grp5 for two channel blocks whose odd-px rows are separate statics od0 / od1 of row pitch odb */
__attribute__((always_inline)) static void s2p_grp5s(const int8_t *ev, const int8_t *od0, const int8_t *od1, int evb, int odb, const int8_t *wb, const int32_t *Bv, int32_t *accs, int ob, int nt, int tg, int bias) {
    aie::accum<acc32, 64> s0, s1, s2, s3, s4;
    if (bias) {
        S2G_BIAS(s0, ob); S2G_BIAS(s1, ob); S2G_BIAS(s2, ob); S2G_BIAS(s3, ob); S2G_BIAS(s4, ob);
    } else {
        S2G_ACC_LD(s0, ob, tg + 0); S2G_ACC_LD(s1, ob, tg + 1); S2G_ACC_LD(s2, ob, tg + 2); S2G_ACC_LD(s3, ob, tg + 3); S2G_ACC_LD(s4, ob, tg + 4);
    }
    S2GMM m0(s0), m1(s1), m2(s2), m3(s3), m4(s4);
    for (int g = 0; g < 2; g++)
        for (int dy = 0; dy < 3; dy++) {
            const int8_t *e = ev + (3 * g + dy) * evb + 64 * tg;
            const int8_t *o = (g ? od1 : od0) + dy * odb + 64 * tg;
            const int8_t *wd = wb + g * 576 + (3 * dy) * 64;
            const aie::vector<int8_t, 64> E0 = aie::load_v<64>(e + 0), E1 = aie::load_v<64>(e + 64), E2 = aie::load_v<64>(e + 128), E3 = aie::load_v<64>(e + 192), E4 = aie::load_v<64>(e + 256), E5 = aie::load_v<64>(e + 320);
            const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wd);
            m0.mac(E0, w0); m1.mac(E1, w0); m2.mac(E2, w0); m3.mac(E3, w0); m4.mac(E4, w0);
            const aie::vector<int8_t, 64> w1 = aie::load_v<64>(wd + 64);
            m0.mac(aie::load_v<64>(o + 0), w1); m1.mac(aie::load_v<64>(o + 64), w1); m2.mac(aie::load_v<64>(o + 128), w1); m3.mac(aie::load_v<64>(o + 192), w1); m4.mac(aie::load_v<64>(o + 256), w1);
            const aie::vector<int8_t, 64> w2 = aie::load_v<64>(wd + 128);
            m0.mac(aie::shuffle_down_fill(E0, E1, 8), w2); m1.mac(aie::shuffle_down_fill(E1, E2, 8), w2); m2.mac(aie::shuffle_down_fill(E2, E3, 8), w2); m3.mac(aie::shuffle_down_fill(E3, E4, 8), w2); m4.mac(aie::shuffle_down_fill(E4, E5, 8), w2);
        }
    S2G_ACC_ST(m0, ob, tg + 0); S2G_ACC_ST(m1, ob, tg + 1); S2G_ACC_ST(m2, ob, tg + 2); S2G_ACC_ST(m3, ob, tg + 3); S2G_ACC_ST(m4, ob, tg + 4);
}
#endif
__attribute__((always_inline)) static void s2p_grp3(const int8_t *ev, const int8_t *od, int evb, const int8_t *wb, const int32_t *Bv, int32_t *accs, int ob, int nt, int tg, int bias, int ng) {
    aie::accum<acc32, 64> s0, s1, s2;
    if (bias) {
        S2G_BIAS(s0, ob); S2G_BIAS(s1, ob); S2G_BIAS(s2, ob);
    } else {
        S2G_ACC_LD(s0, ob, tg + 0); S2G_ACC_LD(s1, ob, tg + 1); S2G_ACC_LD(s2, ob, tg + 2);
    }
    S2GMM m0(s0), m1(s1), m2(s2);
    for (int g = 0; g < ng; g++)
        for (int dy = 0; dy < 3; dy++) {
            const int8_t *e = ev + (3 * g + dy) * evb + 64 * tg;
            const int8_t *o = od + (3 * g + dy) * evb + 64 * tg;
            const int8_t *wd = wb + g * 576 + (3 * dy) * 64;
            const aie::vector<int8_t, 64> E0 = aie::load_v<64>(e + 0), E1 = aie::load_v<64>(e + 64), E2 = aie::load_v<64>(e + 128), E3 = aie::load_v<64>(e + 192);
            const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wd);
            m0.mac(E0, w0); m1.mac(E1, w0); m2.mac(E2, w0);
            const aie::vector<int8_t, 64> w1 = aie::load_v<64>(wd + 64);
            m0.mac(aie::load_v<64>(o + 0), w1); m1.mac(aie::load_v<64>(o + 64), w1); m2.mac(aie::load_v<64>(o + 128), w1);
            const aie::vector<int8_t, 64> w2 = aie::load_v<64>(wd + 128);
            m0.mac(aie::shuffle_down_fill(E0, E1, 8), w2); m1.mac(aie::shuffle_down_fill(E1, E2, 8), w2); m2.mac(aie::shuffle_down_fill(E2, E3, 8), w2);
        }
    S2G_ACC_ST(m0, ob, tg + 0); S2G_ACC_ST(m1, ob, tg + 1); S2G_ACC_ST(m2, ob, tg + 2);
}
/* S2Q_XP form (one tile group per row: NT = 5 or 3): the MAC pass of ONE weight block (ng channel blocks, the q0-th ..
   of the group) into accumulators m0.. that the kernel keeps in registers across the GH weight blocks of the plane.
   S2P_EV(q) / S2P_OD(q): the split rows of the group's q-th channel block (a ring entry). */
#define S2P_MAC5(q0, wbp, ng) \
    for (int g = 0; g < (ng); g++) { \
        const int8_t *eg = S2P_EV((q0) + g); \
        const int8_t *og = S2P_OD((q0) + g); \
        for (int dy = 0; dy < 3; dy++) { \
            const int8_t *e = eg + dy * S2Q_EVB; \
            const int8_t *o = og + dy * S2Q_EVB; \
            const int8_t *wd = (wbp) + g * 576 + (3 * dy) * 64; \
            const aie::vector<int8_t, 64> E0 = aie::load_v<64>(e + 0), E1 = aie::load_v<64>(e + 64), E2 = aie::load_v<64>(e + 128), E3 = aie::load_v<64>(e + 192), E4 = aie::load_v<64>(e + 256), E5 = aie::load_v<64>(e + 320); \
            const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wd); \
            m0.mac(E0, w0); m1.mac(E1, w0); m2.mac(E2, w0); m3.mac(E3, w0); m4.mac(E4, w0); \
            const aie::vector<int8_t, 64> w1 = aie::load_v<64>(wd + 64); \
            m0.mac(aie::load_v<64>(o + 0), w1); m1.mac(aie::load_v<64>(o + 64), w1); m2.mac(aie::load_v<64>(o + 128), w1); m3.mac(aie::load_v<64>(o + 192), w1); m4.mac(aie::load_v<64>(o + 256), w1); \
            const aie::vector<int8_t, 64> w2 = aie::load_v<64>(wd + 128); \
            m0.mac(aie::shuffle_down_fill(E0, E1, 8), w2); m1.mac(aie::shuffle_down_fill(E1, E2, 8), w2); m2.mac(aie::shuffle_down_fill(E2, E3, 8), w2); m3.mac(aie::shuffle_down_fill(E3, E4, 8), w2); m4.mac(aie::shuffle_down_fill(E4, E5, 8), w2); \
        } \
    }
#define S2P_MAC3(q0, wbp, ng) \
    for (int g = 0; g < (ng); g++) { \
        const int8_t *eg = S2P_EV((q0) + g); \
        const int8_t *og = S2P_OD((q0) + g); \
        for (int dy = 0; dy < 3; dy++) { \
            const int8_t *e = eg + dy * S2Q_EVB; \
            const int8_t *o = og + dy * S2Q_EVB; \
            const int8_t *wd = (wbp) + g * 576 + (3 * dy) * 64; \
            const aie::vector<int8_t, 64> E0 = aie::load_v<64>(e + 0), E1 = aie::load_v<64>(e + 64), E2 = aie::load_v<64>(e + 128), E3 = aie::load_v<64>(e + 192); \
            const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wd); \
            m0.mac(E0, w0); m1.mac(E1, w0); m2.mac(E2, w0); \
            const aie::vector<int8_t, 64> w1 = aie::load_v<64>(wd + 64); \
            m0.mac(aie::load_v<64>(o + 0), w1); m1.mac(aie::load_v<64>(o + 64), w1); m2.mac(aie::load_v<64>(o + 128), w1); \
            const aie::vector<int8_t, 64> w2 = aie::load_v<64>(wd + 128); \
            m0.mac(aie::shuffle_down_fill(E0, E1, 8), w2); m1.mac(aie::shuffle_down_fill(E1, E2, 8), w2); m2.mac(aie::shuffle_down_fill(E2, E3, 8), w2); \
        } \
    }
#endif
#endif
#if (defined(__chess__) || defined(AIE_API_X86EMU_H)) && defined(S2Q_RPP) && S2Q_RPP
/* S2Q_RPP: output rows r0, r0 + 1 of plane ob, three tiles each, over ng channel blocks: six accumulator chains, one
   weight vector read per tap. e0 / o0 (e1 / o1): the split rows of channel block 0 (1) at input row 2 r0 (row pitch
   evb / odb); row r0 + 1 starts two input rows further. aA / aB: the rows' partial sums ([3 tiles][64]). */
__attribute__((always_inline)) static void s2r_pair(const int8_t *e0, const int8_t *e1, const int8_t *o0, const int8_t *o1, int evb, int odb, const int8_t *wb, const int32_t *Bv, int32_t *aA, int32_t *aB, int ob, int bias, int ng) {
    aie::accum<acc32, 64> s0, s1, s2, s3, s4, s5;
    if (bias) {
        S2G_BIAS(s0, ob); S2G_BIAS(s1, ob); S2G_BIAS(s2, ob); S2G_BIAS(s3, ob); S2G_BIAS(s4, ob); S2G_BIAS(s5, ob);
    } else {
        s0.from_vector(aie::load_v<64>(aA), 0); s1.from_vector(aie::load_v<64>(aA + 64), 0); s2.from_vector(aie::load_v<64>(aA + 128), 0);
        s3.from_vector(aie::load_v<64>(aB), 0); s4.from_vector(aie::load_v<64>(aB + 64), 0); s5.from_vector(aie::load_v<64>(aB + 128), 0);
    }
    S2GMM m0(s0), m1(s1), m2(s2), m3(s3), m4(s4), m5(s5);
    for (int g = 0; g < ng; g++) {
        const int8_t *eg = g ? e1 : e0;
        const int8_t *og = g ? o1 : o0;
        for (int dy = 0; dy < 3; dy++) {
            const int8_t *ea = eg + dy * evb, *eb = eg + (dy + 2) * evb;
            const int8_t *oa = og + dy * odb, *ob2 = og + (dy + 2) * odb;
            const int8_t *wd = wb + g * 576 + (3 * dy) * 64;
            const aie::vector<int8_t, 64> A0 = aie::load_v<64>(ea), A1 = aie::load_v<64>(ea + 64), A2 = aie::load_v<64>(ea + 128), A3 = aie::load_v<64>(ea + 192);
            const aie::vector<int8_t, 64> B0 = aie::load_v<64>(eb), B1 = aie::load_v<64>(eb + 64), B2 = aie::load_v<64>(eb + 128), B3 = aie::load_v<64>(eb + 192);
            const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wd);
            m0.mac(A0, w0); m1.mac(A1, w0); m2.mac(A2, w0); m3.mac(B0, w0); m4.mac(B1, w0); m5.mac(B2, w0);
            const aie::vector<int8_t, 64> w1 = aie::load_v<64>(wd + 64);
            m0.mac(aie::load_v<64>(oa), w1); m1.mac(aie::load_v<64>(oa + 64), w1); m2.mac(aie::load_v<64>(oa + 128), w1);
            m3.mac(aie::load_v<64>(ob2), w1); m4.mac(aie::load_v<64>(ob2 + 64), w1); m5.mac(aie::load_v<64>(ob2 + 128), w1);
            const aie::vector<int8_t, 64> w2 = aie::load_v<64>(wd + 128);
            m0.mac(aie::shuffle_down_fill(A0, A1, 8), w2); m1.mac(aie::shuffle_down_fill(A1, A2, 8), w2); m2.mac(aie::shuffle_down_fill(A2, A3, 8), w2);
            m3.mac(aie::shuffle_down_fill(B0, B1, 8), w2); m4.mac(aie::shuffle_down_fill(B1, B2, 8), w2); m5.mac(aie::shuffle_down_fill(B2, B3, 8), w2);
        }
    }
    aie::store_v(aA, m0.to_accum().to_vector<int32_t>(0)); aie::store_v(aA + 64, m1.to_accum().to_vector<int32_t>(0)); aie::store_v(aA + 128, m2.to_accum().to_vector<int32_t>(0));
    aie::store_v(aB, m3.to_accum().to_vector<int32_t>(0)); aie::store_v(aB + 64, m4.to_accum().to_vector<int32_t>(0)); aie::store_v(aB + 128, m5.to_accum().to_vector<int32_t>(0));
}
/* S2Q_RPP: one output row (the odd last row of the core), three accumulator chains */
__attribute__((always_inline)) static void s2r_one(const int8_t *e0, const int8_t *e1, const int8_t *o0, const int8_t *o1, int evb, int odb, const int8_t *wb, const int32_t *Bv, int32_t *aA, int ob, int bias, int ng) {
    aie::accum<acc32, 64> s0, s1, s2;
    if (bias) {
        S2G_BIAS(s0, ob); S2G_BIAS(s1, ob); S2G_BIAS(s2, ob);
    } else {
        s0.from_vector(aie::load_v<64>(aA), 0); s1.from_vector(aie::load_v<64>(aA + 64), 0); s2.from_vector(aie::load_v<64>(aA + 128), 0);
    }
    S2GMM m0(s0), m1(s1), m2(s2);
    for (int g = 0; g < ng; g++) {
        const int8_t *eg = g ? e1 : e0;
        const int8_t *og = g ? o1 : o0;
        for (int dy = 0; dy < 3; dy++) {
            const int8_t *ea = eg + dy * evb;
            const int8_t *oa = og + dy * odb;
            const int8_t *wd = wb + g * 576 + (3 * dy) * 64;
            const aie::vector<int8_t, 64> A0 = aie::load_v<64>(ea), A1 = aie::load_v<64>(ea + 64), A2 = aie::load_v<64>(ea + 128), A3 = aie::load_v<64>(ea + 192);
            const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wd);
            m0.mac(A0, w0); m1.mac(A1, w0); m2.mac(A2, w0);
            const aie::vector<int8_t, 64> w1 = aie::load_v<64>(wd + 64);
            m0.mac(aie::load_v<64>(oa), w1); m1.mac(aie::load_v<64>(oa + 64), w1); m2.mac(aie::load_v<64>(oa + 128), w1);
            const aie::vector<int8_t, 64> w2 = aie::load_v<64>(wd + 128);
            m0.mac(aie::shuffle_down_fill(A0, A1, 8), w2); m1.mac(aie::shuffle_down_fill(A1, A2, 8), w2); m2.mac(aie::shuffle_down_fill(A2, A3, 8), w2);
        }
    }
    aie::store_v(aA, m0.to_accum().to_vector<int32_t>(0)); aie::store_v(aA + 64, m1.to_accum().to_vector<int32_t>(0)); aie::store_v(aA + 128, m2.to_accum().to_vector<int32_t>(0));
}
#endif
/* S2Q_LUTB=2 (opt-in, the output is the same): the SiLU table's second array at DMb 0x7F400 (memory bank 3, the free
 * 1 KB under the klog area; never together with klog) and the first alone on the stack. The lookup reads both arrays
 * in one cycle: 0.52 cycle per byte in two 16 KB banks, 0.71 in one (aiehlc_lut8 L on the stack; skill
 * aielutbankconflict). The stack need falls by 1 KB. A link whose buffers or statics hold 0x7F400 fails loudly. */
#if defined(__chess__) && defined(S2Q_LUTB)
#if S2Q_LUTB
static int16_t chess_storage(DMb : 0x7F400) s2q_lutcd[512];
#endif
#endif
// AIEHLC_KERNEL_PROLOGUE_END

/* defaults = layer 21 (used when the params header of the build has no geometry) */
#ifndef S2Q_CB
#define S2Q_CB 64
#endif
#ifndef S2Q_HO
#define S2Q_HO 40
#endif
#ifndef S2Q_WO
#define S2Q_WO 40
#endif
#ifndef S2Q_HI
#define S2Q_HI 82
#endif
#ifndef S2Q_RPI
#define S2Q_RPI 704
#endif
#ifndef S2Q_RPO
#define S2Q_RPO 384
#endif
#ifndef S2Q_OWB
#define S2Q_OWB 320
#endif
#ifndef S2Q_PLI
#define S2Q_PLI 57728
#endif
#ifndef S2Q_PLO
#define S2Q_PLO 16128
#endif
#ifndef S2Q_XBASE
#define S2Q_XBASE 3694592
#endif
#ifndef S2Q_ZBASE
#define S2Q_ZBASE 392
#endif
#define S2Q_RPC (S2Q_HO / 4)
#define S2Q_NT ((S2Q_WO + 7) / 8)
#define S2Q_LASTL (S2Q_OWB - 64 * (S2Q_NT - 1))
#define S2Q_KIN (S2Q_RPI / 64)
#define S2Q_EVB ((32 * S2Q_KIN > 64 * (S2Q_NT + 1)) ? 32 * S2Q_KIN : 64 * (S2Q_NT + 1))
#define S2Q_WCOL (S2Q_CB * 4608)
#define S2Q_ACT 1
#ifndef S2Q_G /* input channel blocks per weight block (1 = one block of 2304 B per half; G: G x 2304 B, the accumulators live across G blocks) */
#define S2Q_G 1
#endif
/* S2Q_XP (G form, default 0): input channel blocks of the NEXT group split ahead, one after each of the first XP planes
   of the current group's MAC pass (ev / od are a ring of G x GH + XP entries). The G form splits a group's blocks in a
   burst while the DMA holds two: the others were waited for (stamps, layer 21 G 4: 45.5k of 530k cycles). Deeper or
   wider input blocks are refused by the planner ({.depth = 4}: "its core buffers cannot hold its copy (4 slots ..)";
   two channel blocks per block: "the walk needs 5 address dimensions (a shim BD has 3)").
   S2Q_GH (with XP, default 1): weight blocks per accumulator group: a plane's accumulators stay in registers across GH
   weight blocks of G channel blocks (G 4 x GH 2 = the MAC pass of G 8 on 2304-B blocks; a 4608-B block is refused:
   "its core buffers (8192 B) cannot hold its copy (2 slots of 4608 B)"). Stream order [group][plane][h][g][tap]. */
#ifndef S2Q_XP
#define S2Q_XP 0
#endif
#ifndef S2Q_GH
#define S2Q_GH 1
#endif
#if S2Q_XP > 0
#define S2Q_GG (S2Q_G * S2Q_GH)
#define S2Q_RING (S2Q_GG + S2Q_XP)
#else
#define S2Q_GG S2Q_G
#define S2Q_RING S2Q_G
#endif
#if (S2Q_XP > 0 || S2Q_GH > 1) && (S2Q_G < 2 || S2Q_XP < 1 || S2Q_XP > 7 || S2Q_CB % (S2Q_G * S2Q_GH) != 0 || (S2Q_NT != 5 && S2Q_NT != 3))
#error "S2Q_XP / S2Q_GH need the G form, 1 <= XP <= 7, G x GH dividing S2Q_CB and one tile group per row (5 or 3 tiles)"
#endif
#if S2Q_G > 1 && (S2Q_CB % S2Q_G != 0 || defined(S2Q_SERIAL) || defined(S2Q_GRP4) || defined(S2Q_WREPL) || (S2Q_NT % 5 != 0 && S2Q_NT % 3 != 0))
#error "S2Q_G must divide S2Q_CB; the weights are held once; the tiles of a row split into groups of 5 or 3"
#endif
#ifndef S2Q_ODT
#define S2Q_ODT 0
#endif
#define S2Q_ODB (64 * S2Q_NT)
#if S2Q_ODT && (S2Q_G != 2 || S2Q_XP > 0 || S2Q_NT % 5 != 0 || 2 * S2Q_NT > S2Q_KIN)
#error "S2Q_ODT needs the plain G form with G 2 and rows of 5-tile groups"
#endif
#ifndef S2Q_RPP
#define S2Q_RPP 0
#endif
#define S2R_NI (2 * S2Q_RPC + 1)
/* One kernel function per form since 2026-12-08 (no function over 200 lines): the four files share everything above
   their __global__ function; inside it the S2Q_RPP / S2Q_XP / S2Q_G form conditionals are resolved. */
#if S2Q_XP < 1 || S2Q_RPP
#error "this file is the XP form (S2Q_XP > 0): the others are inst_s2q_kernel.cc / inst_s2qg_kernel.cc / inst_s2qp_kernel.cc"
#endif
#if S2Q_RPP && (S2Q_G > 2 || S2Q_XP > 0 || S2Q_GH > 1 || S2Q_ODT || S2Q_NT != 3 || 32 * S2Q_KIN > S2Q_ODB || defined(S2Q_WREPL) || defined(S2Q_SERIAL) || defined(S2Q_GRP4))
#error "S2Q_RPP needs G 1 or 2 without XP / GH / ODT, rows of 3 tiles and the weights held once"
#endif
/* weights: default = one copy per column, kept in the MemTile (S2Q_WR = 1, the row loop uses offset 0);
   S2Q_WREPL = the earlier replicated stream (one copy per output row, S2Q_WR = RPC, offset r * WCOL) */
#ifdef S2Q_WREPL
#define S2Q_WR S2Q_RPC
#define S2Q_WOFF(r) ((r) * S2Q_WCOL)
#define S2Q_OPTS_W {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 2, .align = 64}
#else
/* S2Q_WD (default 2): core slots for the weight blocks (3 x 2304 B fit the 8192 B the planner gives the port).
   Keep this group decidable for aiehlc's text conditionals: an `#elif defined(S2Q_WD) && S2Q_WD == 3` here was
   undecidable with S2Q_WD unset, the whole group stayed in the text and the host took the FIRST S2Q_WR (the
   replicated 5 x weight tensor): GOLDEN PASS, 12 us per image slower (the launch synced 5.9 MB instead of 1.2). */
#ifndef S2Q_WD
#define S2Q_WD 2
#endif
#define S2Q_WR 1
#define S2Q_WOFF(r) 0
#define S2Q_OPTS_W {.depth = S2Q_WD, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64}
#endif
#define S2Q_OPTS_X {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 2, .align = 64}
#define S2Q_OPTS_Z {.depth = 2, .align = 64}
#if (S2Q_OWB % 64) == 0
#define S2Q_ST64(d, v) aie::store_v((d), (v))
#else
#define S2Q_ST64(d, v) aie::store_unaligned_v((d), (v), 32)
#endif

/* the buffer positions are literals (the aie_layout pragma takes literals only); the test checks them */
#pragma aie_layout(x, S2Q_XBASE, S2Q_HI:S2Q_RPI, S2Q_CB:S2Q_PLI, S2Q_RPI:1)
#pragma aie_layout(z, S2Q_ZBASE, S2Q_HO:S2Q_RPO, 32:S2Q_PLO, S2Q_OWB:1)

__global__ void s2q_layer(aie::port<input_window_int8 *, aie::shape<S2Q_HI, S2Q_CB * S2Q_RPI>> x,
                          aie::port<input_window_int8 *, aie::shape<4, S2Q_WR * S2Q_WCOL>> w,
                          aie::port<output_window_int8 *, aie::shape<S2Q_HO, 32 * S2Q_OWB>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> S2QMM;
    const int8_t *pp = (const int8_t *)inst_s2q_p + pm * S2Q_PSZ;
    const int32_t *Bv = (const int32_t *)pp;                   /* bias of the 64 output channels of the column */
    const int16_t *Mv = (const int16_t *)(pp + 256);           /* multiplier of the 64 channels */
#if defined(S2Q_LUTB) && defined(__chess__) && S2Q_LUTB
    alignas(64) int16_t s2q_lutab[512];
    aiehlc_lut8_set_at(s2q_lutab, s2q_lutcd, pp + 384);
#define S2Q_LUT_APPLY(d, n) aiehlc_lut8_apply_at(s2q_lutab, s2q_lutcd, d, n)
#else
    aiehlc_lut8 L;
    aiehlc_lut8_set(L, pp + 384);
#define S2Q_LUT_APPLY(d, n) aiehlc_lut8_apply(L, d, n)
#endif
    alignas(64) static int32_t accs[8][S2Q_NT][64];           /* partial sums: 8 planes x NT px tiles of the output row */
    alignas(64) static int8_t ev[S2Q_RING][3][S2Q_EVB];       /* channel block g of the group, input row dy: even px 2i at entry i */
    alignas(64) static int8_t od[S2Q_RING][3][S2Q_EVB];       /* the same, odd px 2i + 1 at entry i */
#ifdef S2Q_STAMP /* probe: klog cycle totals of invocation S2Q_STAMP of every core (x wait, split, w wait, MAC, requant + table, z wait) */
    static int st_inv = 0;
    unsigned st_xw = 0, st_sp = 0, st_ww = 0, st_mac = 0, st_rq = 0, st_zw = 0;
#ifdef __chess__
#define S2Q_NOW() s2q_cyc()
#else
#define S2Q_NOW() ((unsigned)aie::tile::current().cycles())
#endif
#ifdef S2Q_STAMPO
    static unsigned st_keep[8], st_out;
    const unsigned st_gap = S2Q_NOW() - st_out; /* go-lock idle since the previous invocation ended */
#endif
    const unsigned st_in = S2Q_NOW();
#endif
    int xh = 0, xa = 0; /* ring entry of the current group's first block; its blocks split so far */
    int xr = 0, xc = 0; /* the next input block to load: output row xr of the core, channel block xc */
#define S2P_RI(q) ((xh + (q)) >= S2Q_RING ? (xh + (q)) - S2Q_RING : (xh + (q)))
#define S2P_EV(q) (&ev[S2P_RI(q)][0][0])
#define S2P_OD(q) (&od[S2P_RI(q)][0][0])
    /* weight stream of the column: per output row CB channel blocks of 4608 B (8 output planes x 9 taps x 64 B), read
       as two 2304-B halves (4 planes each) per channel block. */
    for (int r = 0; r < S2Q_RPC; r++) {
#ifdef S2Q_STAMP
        const unsigned st_z0 = S2Q_NOW();
#endif
        int8_t *o = aie::store_buffer(z, {S2Q_RPC * pn + r, 8 * S2Q_OWB * pm}, {1, 8 * S2Q_OWB}, S2Q_OPTS_Z);
#ifdef S2Q_STAMP
        st_zw += S2Q_NOW() - st_z0;
#endif
        /* XP form: per group, plane ob = [split n input blocks][MAC the plane's GH weight blocks]. n = the group's blocks
           not split ahead (ob 0), then one block of the next group after each of the first XP planes. The input blocks
           are loaded in tensor order (row, channel block) through the one call below, whatever group they belong to. */
        for (int cg = 0; cg < S2Q_CB / S2Q_GG; cg++) {
            int xn = 0; /* blocks of the next group split so far */
            for (int ob = 0; ob < 8; ob++) {
                const int np = ob == 0 ? S2Q_GG - xa : ((xn < S2Q_XP && xr < S2Q_RPC) ? 1 : 0);
                for (int i = 0; i < np; i++) {
                    int q = xh + (ob == 0 ? xa : S2Q_GG + xn);
                    if (q >= S2Q_RING)
                        q -= S2Q_RING;
                    if (q >= S2Q_RING)
                        q -= S2Q_RING;
                    if (ob == 0)
                        xa++;
                    else
                        xn++;
#ifdef S2Q_STAMP
                    const unsigned st_x0 = S2Q_NOW();
#endif
                    const int8_t *xb = aie::load_buffer(x, {2 * S2Q_RPC * pn + 2 * xr, xc * S2Q_RPI}, {3, S2Q_RPI}, S2Q_OPTS_X);
#ifdef S2Q_STAMP
                    const unsigned st_x1 = S2Q_NOW();
                    st_xw += st_x1 - st_x0;
#endif
                    for (int dy = 0; dy < 3; dy++)
                        for (int k = 0; k < S2Q_KIN; k++) {
                            const aie::vector<int8_t, 64> v = aie::load_v<64>(xb + dy * S2Q_RPI + 64 * k);
                            aie::store_v(ev[q][dy] + 32 * k, aie::filter_even(v, 8));
                            aie::store_v(od[q][dy] + 32 * k, aie::filter_odd(v, 8));
                        }
                    aie::release(x);
                    if (++xc == S2Q_CB) {
                        xc = 0;
                        xr++;
                    }
#ifdef S2Q_STAMP
                    st_sp += S2Q_NOW() - st_x1;
#endif
                }
#ifdef S2Q_STAMP
                const unsigned st_m0 = S2Q_NOW();
                unsigned st_wl = 0;
#endif
                int32_t *ap = &accs[ob][0][0];
                const aie::vector<int32_t, 8> b8 = aie::load_v<8>(Bv + 8 * ob);
                const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8);
                const aie::vector<int32_t, 32> b32 = aie::concat(b16, b16);
                const aie::vector<int32_t, 64> b64 = aie::concat(b32, b32);
#if S2Q_NT == 5
                aie::accum<acc32, 64> s0, s1, s2, s3, s4;
                if (cg == 0) {
                    s0.from_vector(b64, 0); s1.from_vector(b64, 0); s2.from_vector(b64, 0); s3.from_vector(b64, 0); s4.from_vector(b64, 0);
                } else {
                    s0.from_vector(aie::load_v<64>(ap), 0); s1.from_vector(aie::load_v<64>(ap + 64), 0); s2.from_vector(aie::load_v<64>(ap + 128), 0);
                    s3.from_vector(aie::load_v<64>(ap + 192), 0); s4.from_vector(aie::load_v<64>(ap + 256), 0);
                }
                S2QMM m0(s0), m1(s1), m2(s2), m3(s3), m4(s4);
#else
                aie::accum<acc32, 64> s0, s1, s2;
                if (cg == 0) {
                    s0.from_vector(b64, 0); s1.from_vector(b64, 0); s2.from_vector(b64, 0);
                } else {
                    s0.from_vector(aie::load_v<64>(ap), 0); s1.from_vector(aie::load_v<64>(ap + 64), 0); s2.from_vector(aie::load_v<64>(ap + 128), 0);
                }
                S2QMM m0(s0), m1(s1), m2(s2);
#endif
                for (int h = 0; h < S2Q_GH; h++) {
#ifdef S2Q_STAMP
                    const unsigned st_w0 = S2Q_NOW();
#endif
                    const int8_t *wb = aie::load_buffer(w, {pm, ((8 * cg + ob) * S2Q_GH + h) * (S2Q_G * 576)}, {1, S2Q_G * 576}, S2Q_OPTS_W);
#ifdef S2Q_STAMP
                    st_wl += S2Q_NOW() - st_w0;
#endif
#if S2Q_NT == 5
                    S2P_MAC5(h * S2Q_G, wb, S2Q_G)
#else
                    S2P_MAC3(h * S2Q_G, wb, S2Q_G)
#endif
                    aie::release(w);
                }
                aie::store_v(ap, m0.to_accum().to_vector<int32_t>(0));
                aie::store_v(ap + 64, m1.to_accum().to_vector<int32_t>(0));
                aie::store_v(ap + 128, m2.to_accum().to_vector<int32_t>(0));
#if S2Q_NT == 5
                aie::store_v(ap + 192, m3.to_accum().to_vector<int32_t>(0));
                aie::store_v(ap + 256, m4.to_accum().to_vector<int32_t>(0));
#endif
#ifdef S2Q_STAMP
                st_ww += st_wl;
                st_mac += S2Q_NOW() - st_m0 - st_wl;
#endif
            }
            xh += S2Q_GG; /* the next group's entries follow in the ring; xn of them are split already */
            if (xh >= S2Q_RING)
                xh -= S2Q_RING;
            xa = xn;
        }
#ifdef S2Q_STAMP
        const unsigned st_q0 = S2Q_NOW();
#endif
        /* requantize the row (8 planes x WO px) into its output block, then SiLU in place */
        for (int ob = 0; ob < 8; ob++) {
            const aie::vector<int16_t, 8> m8 = aie::load_v<8>(Mv + 8 * ob); /* multiplier pattern of plane ob */
            const aie::vector<int16_t, 16> m16 = aie::concat(m8, m8);
            const aie::vector<int16_t, 32> m32 = aie::concat(m16, m16);
            const aie::vector<int16_t, 64> mv = aie::concat(m32, m32);
            for (int t = 0; t < S2Q_NT; t++) {
                aie::accum<acc32, 64> s;
                s.from_vector(aie::load_v<64>(accs[ob][t]), 0);
                const aie::vector<int8_t, 64> q = aiednn::micro::requant_s8_64<S2Q_S, S2Q_S1>(s, mv);
                int8_t *dst = o + S2Q_OWB * ob + 64 * t;
                if (t < S2Q_NT - 1 || S2Q_LASTL == 64)
                    S2Q_ST64(dst, q);
                else
                    aie::store_unaligned_v(dst, q.extract<32>(0), 32); /* the last tile: its W % 8 px only */
            }
        }
        if (S2Q_ACT)
            S2Q_LUT_APPLY(o, 8 * S2Q_OWB / 32); /* SiLU table in place: the 8 planes of the block */
#ifdef S2Q_STAMPO
        if (st_inv == S2Q_STAMPO + 1 && r == 0) /* the totals kept by the previous invocation, over the block's first 32 bytes */
            for (int i = 0; i < 32; i++)
                o[i] = ((const int8_t *)st_keep)[i];
#endif
        aie::commit(z);
#ifdef S2Q_STAMP
        st_rq += S2Q_NOW() - st_q0;
#endif
    }
#ifdef S2Q_STAMPO
    if (st_inv++ == S2Q_STAMPO) {
        st_keep[0] = S2Q_NOW() - st_in, st_keep[1] = st_gap, st_keep[2] = st_xw, st_keep[3] = st_sp;
        st_keep[4] = st_ww, st_keep[5] = st_mac, st_keep[6] = st_rq, st_keep[7] = st_zw;
    }
    st_out = S2Q_NOW();
#elif defined(S2Q_STAMP)
    if (st_inv++ == S2Q_STAMP) {
        klog("TOT ", (int)(S2Q_NOW() - st_in));
        klog("XW  ", (int)st_xw);
        klog("SPL ", (int)st_sp);
        klog("WW  ", (int)st_ww);
        klog("MAC ", (int)st_mac);
        klog("RQ  ", (int)st_rq);
        klog("ZW  ", (int)st_zw);
    }
#endif
}
