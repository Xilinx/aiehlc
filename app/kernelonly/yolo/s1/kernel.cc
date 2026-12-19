/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * S1 (yolo26m_dataflow_engine.md): two real yolo26m 3x3 layers on two
 * neighbouring cores, rows handed over in shared data memory -- no DMA and no
 * host between the layers. Role from S1_HDR[0]: A = model.2.m.0.m.0.cv1,
 * B = cv2 + the fused residual add (addend = A's input). The MAC / requantize /
 * LUT code is the yolo engine's (eng/kernel.cc), so the arithmetic is the same.
 ******************************************************************************/
#include <stdint.h>
#include <adf.h>
#include <aie_api/aie.hpp>
#include "s1_layout.h"
#include "s1_params.h"
// kernel_decl s1

typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM;
typedef aie::accum<acc32, 64> Acc;
typedef aie::lut<4, int8_t, int8_t> Lut;
typedef aie::parallel_lookup<int8_t, Lut, aie::lut_oor_policy::truncate> Lookup;

#define PTR(a) ((int8_t *)(uintptr_t)(a))
#define WEST(a) ((int8_t *)(uintptr_t)((a) - 0x20000u)) /* A's 0x7xxxx through B's west window */
#define LD64(p) aie::load_v<64>(p)
#define OWN_LK 48
#define WEST_LK 16
#define NCB (S1_C / 8)
#define BLKP (S1_WST * 8)    /* bytes per channel block of a padded row */
#define BLK (S1_W * 8)       /* ... of an aligned row */
#define ROWB (NCB * BLKP)    /* padded row */
#define OUTB (NCB * BLK)     /* aligned row */
#define MB (S1_W / 8)        /* px blocks per row */
#define PASSB (128 + 9 * NCB * 128)

static volatile int32_t *const hdr = (volatile int32_t *)(uintptr_t)S1_HDR;
static int16_t *const lut_ab = (int16_t *)(uintptr_t)S1_LUTAB;
static int16_t *const lut_cd = (int16_t *)(uintptr_t)S1_LUTCD;

struct Ep {
    aie::vector<int16_t, 32> m[2];
    Acc bias[2];
};
static Ep g_ep;

static void load_pass(const int8_t *wb) { // a pass opens with {B int32[16], M int16[16]}
    const int32_t *B = (const int32_t *)wb;
    const int16_t *M = (const int16_t *)(wb + 64);
    for (int nb = 0; nb < 2; nb++) {
        const aie::vector<int32_t, 8> b = aie::load_v<8>(B + nb * 8);
        const aie::vector<int32_t, 32> b4 = aie::concat(b, b, b, b);
        const aie::vector<int16_t, 8> m = aie::load_v<8>(M + nb * 8);
        g_ep.bias[nb].from_vector(aie::concat(b4, b4), 0);
        g_ep.m[nb] = aie::concat(m, m, m, m);
    }
}

static inline void req64(const Acc &c, int nb, int8_t *dst, int shift) {
    for (int h = 0; h < 2; h++) {
        const aie::vector<int32_t, 32> x = c.template extract<32>(h).template to_vector<int32_t>(0);
        aie::store_v(dst + h * 32, aie::mul(x, g_ep.m[nb]).template to_vector<int8_t>(shift));
    }
}

// 3x3 s1 over one px pair (output px 8j .. 8j + 15): rows[kh] points at padded px 8j, the
// data starting at padded px 8, so output px q reads padded px q + 7 .. q + 9 -- 4 aligned
// loads (L0..L3) and 4 shuffles per (kh, kc).
static inline void k3s1_pair(const int8_t *const *rows, const int8_t *wb, int ncb, int bs, MM &cA0, MM &cA1, MM &cB0,
                             MM &cB1) {
    const int n = 3 * ncb;
    for (int i = 0, kh = 0, kc = 0; i < n; i++)
        chess_prepare_for_pipelining chess_loop_range(3, ) {
            const int8_t *seg = rows[kh] + kc * bs;
            const aie::vector<int8_t, 64> l0 = LD64(seg), l1 = LD64(seg + 64), l2 = LD64(seg + 128),
                                          l3 = LD64(seg + 192);
            const aie::vector<int8_t, 64> a[3] = {aie::shuffle_down_fill(l0, l1, 56), l1,
                                                  aie::shuffle_down_fill(l1, l2, 8)};
            const aie::vector<int8_t, 64> b[3] = {aie::shuffle_down_fill(l1, l2, 56), l2,
                                                  aie::shuffle_down_fill(l2, l3, 8)};
            const int8_t *bk = wb + (kh * 3 * ncb + kc) * 128;
            for (int kw = 0; kw < 3; kw++)
                chess_unroll_loop() {
                    const int8_t *w = bk + kw * ncb * 128;
                    const aie::vector<int8_t, 64> b0 = LD64(w), b1 = LD64(w + 64);
                    cA0.mac(a[kw], b0);
                    cA1.mac(a[kw], b1);
                    cB0.mac(b[kw], b0);
                    cB1.mac(b[kw], b1);
                }
            if (++kc == ncb) {
                kc = 0;
                kh++;
            }
        }
}

// k3s1_pair with one 32-byte SiLU LUT piece per loop step on the previous row (in place):
// the lookup's loads / shuffles can issue alongside the VMACs (probe P1). lp walks the
// pieces; past lend it points at a scratch piece (so the step count need not match).
static inline __attribute__((always_inline)) void k3s1_pair_lut(const int8_t *const *rows, const int8_t *wb, int ncb,
                                                               int bs, MM &cA0, MM &cA1, MM &cB0, MM &cB1,
                                                               Lookup &lk, int8_t *&lp, int8_t *lend, int8_t *scr) {
    const int n = 3 * ncb;
    for (int i = 0, kh = 0, kc = 0; i < n; i++)
        chess_prepare_for_pipelining chess_loop_range(3, ) {
            int8_t *q = lp < lend ? lp : scr;
            const aie::vector<int8_t, 32> lv = lk.fetch(aie::load_v<32>(q));
            const int8_t *seg = rows[kh] + kc * bs;
            const aie::vector<int8_t, 64> l0 = LD64(seg), l1 = LD64(seg + 64), l2 = LD64(seg + 128),
                                          l3 = LD64(seg + 192);
            const aie::vector<int8_t, 64> a[3] = {aie::shuffle_down_fill(l0, l1, 56), l1,
                                                  aie::shuffle_down_fill(l1, l2, 8)};
            const aie::vector<int8_t, 64> b[3] = {aie::shuffle_down_fill(l1, l2, 56), l2,
                                                  aie::shuffle_down_fill(l2, l3, 8)};
            const int8_t *bk = wb + (kh * 3 * ncb + kc) * 128;
            for (int kw = 0; kw < 3; kw++)
                chess_unroll_loop() {
                    const int8_t *w = bk + kw * ncb * 128;
                    const aie::vector<int8_t, 64> b0 = LD64(w), b1 = LD64(w + 64);
                    cA0.mac(a[kw], b0);
                    cA1.mac(a[kw], b1);
                    cB0.mac(b[kw], b0);
                    cB1.mac(b[kw], b1);
                }
            aie::store_v(q, lv);
            lp += 32;
            if (++kc == ncb) {
                kc = 0;
                kh++;
            }
        }
}

// conv_row (A's) + the SiLU LUT of the whole previous padded row prev (ROWB bytes, borders
// included -- the caller restores them) spread over the MAC loop.
__attribute__((noinline)) static void conv_row_lut(const int8_t *r0, const int8_t *r1, const int8_t *r2, int8_t *dst,
                                                   int shift, int8_t *prev, int8_t *scr) {
    const Lut lut(256, (const int8_t *)lut_ab, (const int8_t *)lut_cd);
    Lookup lk(lut, 0, 128);
    const int8_t *rows[3] = {r0, r1, r2};
    int8_t *lp = prev, *lend = prev + ROWB;
    for (int p = 0; p < NCB / 2; p++) {
        const int8_t *w = PTR(S1_WGT) + p * PASSB;
        load_pass(w);
        for (int j = 0; j < MB; j += 2) {
            MM c00(g_ep.bias[0]), c01(g_ep.bias[1]), c10(g_ep.bias[0]), c11(g_ep.bias[1]);
            const int8_t *rw[3] = {rows[0] + j * 64, rows[1] + j * 64, rows[2] + j * 64};
            k3s1_pair_lut(rw, w + 128, NCB, BLKP, c00, c01, c10, c11, lk, lp, lend, scr);
            int8_t *o0 = dst + (p * 2) * BLKP + j * 64;
            req64(c00.to_accum(), 0, o0, shift);
            req64(c10.to_accum(), 0, o0 + 64, shift);
            req64(c01.to_accum(), 1, o0 + BLKP, shift);
            req64(c11.to_accum(), 1, o0 + BLKP + 64, shift);
        }
    }
}

// One output row: 3 padded input rows -> requantized p. dst: block cb at dst + cb * dstride
// (A: an OUT slot at px 8, stride BLKP; B: an aligned output row, stride BLK).
__attribute__((noinline)) static void conv_row(const int8_t *r0, const int8_t *r1, const int8_t *r2, int8_t *dst,
                                               int dstride, int shift) {
    const int8_t *rows[3] = {r0, r1, r2};
    for (int p = 0; p < NCB / 2; p++) {
        const int8_t *w = PTR(S1_WGT) + p * PASSB;
        load_pass(w);
        for (int j = 0; j < MB; j += 2) {
            MM c00(g_ep.bias[0]), c01(g_ep.bias[1]), c10(g_ep.bias[0]), c11(g_ep.bias[1]);
            const int8_t *rw[3] = {rows[0] + j * 64, rows[1] + j * 64, rows[2] + j * 64};
            k3s1_pair(rw, w + 128, NCB, BLKP, c00, c01, c10, c11);
            int8_t *o0 = dst + (p * 2) * dstride + j * 64;
            req64(c00.to_accum(), 0, o0, shift);
            req64(c10.to_accum(), 0, o0 + 64, shift);
            req64(c01.to_accum(), 1, o0 + dstride, shift);
            req64(c11.to_accum(), 1, o0 + dstride + 64, shift);
        }
    }
}

static void lut_build() { // LUT[256] (key -128..127) -> the 4-parallel layout (eng read_head)
    const int8_t *l = PTR(S1_LUTRAW);
    for (int j = 0; j < 16; j++) {
        const aie::vector<int16_t, 16> v = aie::unpack(aie::load_v<16>(l + 16 * j));
        aie::store_v(lut_ab + 32 * j, v);
        aie::store_v(lut_ab + 32 * j + 16, v);
        aie::store_v(lut_cd + 32 * j, v);
        aie::store_v(lut_cd + 32 * j + 16, v);
    }
}

// SiLU in place over n32 32-byte pieces; with res: + the fused add (eng post_block).
// The lookup is built here, next to its fetches (it must not cross a non-inlined call).
__attribute__((noinline)) static void post(int8_t *__restrict d, const int8_t *__restrict res, int n32) {
    const Lut lut(256, (const int8_t *)lut_ab, (const int8_t *)lut_cd);
    Lookup lk(lut, 0, 128);
    if (!res) {
        for (int i = 0; i < n32; i += 4)
            chess_prepare_for_pipelining chess_loop_range(1, ) {
                const aie::vector<int8_t, 32> v0 = lk.fetch(aie::load_v<32>(d + i * 32));
                const aie::vector<int8_t, 32> v1 = lk.fetch(aie::load_v<32>(d + i * 32 + 32));
                const aie::vector<int8_t, 32> v2 = lk.fetch(aie::load_v<32>(d + i * 32 + 64));
                const aie::vector<int8_t, 32> v3 = lk.fetch(aie::load_v<32>(d + i * 32 + 96));
                aie::store_v(d + i * 32, v0);
                aie::store_v(d + i * 32 + 32, v1);
                aie::store_v(d + i * 32 + 64, v2);
                aie::store_v(d + i * 32 + 96, v3);
            }
        return;
    }
    const aie::vector<int16_t, 32> av = aie::broadcast<int16_t, 32>((int16_t)S1_AV);
    const aie::vector<int16_t, 32> aa = aie::broadcast<int16_t, 32>((int16_t)S1_AA);
    const aie::vector<int32_t, 32> ac = aie::broadcast<int32_t, 32>((int32_t)S1_AC);
    for (int i = 0; i < n32; i += 2)
        chess_prepare_for_pipelining chess_loop_range(1, ) {
            aie::vector<int8_t, 32> v0 = lk.fetch(aie::load_v<32>(d + i * 32));
            aie::vector<int8_t, 32> v1 = lk.fetch(aie::load_v<32>(d + i * 32 + 32));
            aie::accum<acc32, 32> r0, r1;
            r0.from_vector(ac, 0);
            r1.from_vector(ac, 0);
            r0 = aie::mac(r0, aie::unpack(v0), av);
            r1 = aie::mac(r1, aie::unpack(v1), av);
            r0 = aie::mac(r0, aie::unpack(aie::load_v<32>(res + i * 32)), aa);
            r1 = aie::mac(r1, aie::unpack(aie::load_v<32>(res + i * 32 + 32)), aa);
            aie::store_v(d + i * 32, r0.template to_vector<int8_t>(S1_ASH));
            aie::store_v(d + i * 32 + 32, r1.template to_vector<int8_t>(S1_ASH));
        }
}

static inline unsigned long long cyc() { return aie::tile::current().cycles(); }

static void restore_borders(int8_t *row) { // after a whole-row LUT: the 8-px borders back to the zero point
    const aie::vector<int8_t, 64> zv = aie::broadcast<int8_t, 64>((int8_t)S1_ZB);
    for (int cb = 0; cb < NCB; cb++) {
        aie::store_v(row + cb * BLKP, zv);
        aie::store_v(row + cb * BLKP + BLKP - 64, zv);
    }
}

alignas(64) static int8_t g_scr[64];

#ifndef S1_FUSED_LUT
#define S1_FUSED_LUT 0 /* 1: LUT spread over the next row's MAC loop -- measured slower and wrong, see the plan doc */
#endif
static void run_a() {
    for (int k = 0; k < S1_NOUT; k++)
        restore_borders(PTR(S1_OUT) + k * ROWB);
    unsigned long long busy = 0, t_mac = 0, t_lut = 0, t_start = cyc();
    int have = 0; // input rows (stream index) acquired
    for (int r = 0; r < S1_H; r++) {
        const int need = r + 3; // stream rows r .. r + 2 = input rows r - 1 .. r + 1
        if (need > have) {
            acquire_greater_equal(OWN_LK + S1_LK_IN_FULL, need - have);
            have = need;
        }
        acquire_greater_equal(OWN_LK + S1_LK_OUT_EMPTY, 1);
        int8_t *row = PTR(S1_OUT) + (r % S1_NOUT) * ROWB;
        const int8_t *in0 = PTR(S1_IN) + (r % S1_NIN) * ROWB, *in1 = PTR(S1_IN) + ((r + 1) % S1_NIN) * ROWB,
                     *in2 = PTR(S1_IN) + ((r + 2) % S1_NIN) * ROWB;
        const unsigned long long t0 = cyc();
#if S1_FUSED_LUT
        int8_t *prev = r ? PTR(S1_OUT) + ((r - 1) % S1_NOUT) * ROWB : g_scr;
        conv_row_lut(in0, in1, in2, row + 64, S1_SA, prev, g_scr);
        const unsigned long long t1 = cyc();
        if (r) { // row r - 1 is final now
            restore_borders(prev);
            chess_memory_fence();
            release(OWN_LK + S1_LK_OUT_FULL, 1);
        }
        const unsigned long long t2 = cyc();
#else
        conv_row(in0, in1, in2, row + 64, BLKP, S1_SA);
        const unsigned long long t1 = cyc();
        for (int cb = 0; cb < NCB; cb++)
            post(row + 64 + cb * BLKP, 0, BLK / 32);
        const unsigned long long t2 = cyc();
        chess_memory_fence();
        release(OWN_LK + S1_LK_OUT_FULL, 1);
#endif
        busy += t2 - t0;
        t_mac += t1 - t0;
        t_lut += t2 - t1;
        if (r == 0)
            release(OWN_LK + S1_LK_IN_EMPTY, 1); // the top border row: B never reads it
    }
#if S1_FUSED_LUT
    { // the last row's LUT alone
        int8_t *row = PTR(S1_OUT) + ((S1_H - 1) % S1_NOUT) * ROWB + 64;
        for (int cb = 0; cb < NCB; cb++)
            post(row + cb * BLKP, 0, BLK / 32);
        chess_memory_fence();
        release(OWN_LK + S1_LK_OUT_FULL, 1);
    }
#endif
    release(OWN_LK + S1_LK_IN_EMPTY, 1); // the bottom border row
    hdr[2] = (int32_t)(cyc() - t_start);
    hdr[3] = (int32_t)busy;
    hdr[4] = (int32_t)t_mac;
    hdr[5] = (int32_t)t_lut;
}

static void run_b() {
    int8_t *zrow = PTR(S1_ZROW);
    const aie::vector<int8_t, 64> zv = aie::broadcast<int8_t, 64>((int8_t)S1_ZB);
    for (int i = 0; i < ROWB; i += 64)
        aie::store_v(zrow + i, zv);
    unsigned long long busy = 0, t_start = cyc();
    int have = 0; // A's output rows acquired
    for (int oh = 0; oh < S1_H; oh++) {
        const int need = oh + 2 < S1_H ? oh + 2 : S1_H;
        if (need > have) {
            acquire_greater_equal(WEST_LK + S1_LK_OUT_FULL, need - have);
            have = need;
        }
        const int8_t *r0 = oh == 0 ? zrow : WEST(S1_OUT) + ((oh - 1) % S1_NOUT) * ROWB;
        const int8_t *r1 = WEST(S1_OUT) + (oh % S1_NOUT) * ROWB;
        const int8_t *r2 = oh == S1_H - 1 ? zrow : WEST(S1_OUT) + ((oh + 1) % S1_NOUT) * ROWB;
        const int8_t *add = WEST(S1_IN) + ((oh + 1) % S1_NIN) * ROWB + 64; // c7 row oh = stream row oh + 1
        acquire_greater_equal(OWN_LK + S1_LK_O_EMPTY, 1);
        int8_t *dst = PTR(S1_O) + (oh % S1_NO) * OUTB;
        const unsigned long long t0 = cyc();
        conv_row(r0, r1, r2, dst, BLK, S1_SB);
        for (int cb = 0; cb < NCB; cb++)
            post(dst + cb * BLK, add + cb * BLKP, BLK / 32);
        busy += cyc() - t0;
        chess_memory_fence();
        release(WEST_LK + S1_LK_IN_EMPTY, 1); // the addend row is consumed
        release(OWN_LK + S1_LK_O_FULL, 1);
        if (oh >= 1)
            release(WEST_LK + S1_LK_OUT_EMPTY, 1); // A's row oh - 1: no later B row reads it
    }
    release(WEST_LK + S1_LK_OUT_EMPTY, 1); // row H - 1
    hdr[2] = (int32_t)(cyc() - t_start);
    hdr[3] = (int32_t)busy;
}

int32_t main() {
    aie::set_rounding(aie::rounding_mode::positive_inf); // yolo_quant: round half up, saturate
    aie::set_saturation(aie::saturation_mode::saturate);
    lut_build();
    if (hdr[0] == 0)
        run_a();
    else
        run_b();
    hdr[1] = S1_MAGIC;
    return 0;
}
