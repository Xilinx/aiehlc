/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * S3a (yolo26m_dataflow_engine.md): four yolo26m 3x3 layers (model.2.m.0's two
 * bottlenecks) on the four cores of a mesh row, each reading its west neighbour's
 * rows in shared memory (s3a_layout.h). Role from S3_HDR[0]. MAC / requantize / LUT
 * code: s1/kernel.cc (= the yolo engine's).
 ******************************************************************************/
#include <stdint.h>
#include <adf.h>
#include <aie_api/aie.hpp>
#include "s3a_layout.h"
#include "s3a_params.h"
// kernel_decl s3a

typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM;
typedef aie::accum<acc32, 64> Acc;
typedef aie::lut<4, int8_t, int8_t> Lut;
typedef aie::parallel_lookup<int8_t, Lut, aie::lut_oor_policy::truncate> Lookup;

#define PTR(a) ((int8_t *)(uintptr_t)(a))
#define WEST(a) ((int8_t *)(uintptr_t)((a) - 0x20000u)) /* A's 0x7xxxx through B's west window */
#define LD64(p) aie::load_v<64>(p)
#define OWN_LK 48
#define WEST_LK 16
#define NCB (S3_C / 8)
#define BLKP (S3_WST * 8)    /* bytes per channel block of a padded row */
#define BLK (S3_W * 8)       /* ... of an aligned row */
#define ROWB (NCB * BLKP)    /* padded row */
#define OUTB (NCB * BLK)     /* aligned row */
#define MB (S3_W / 8)        /* px blocks per row */
#define PASSB (128 + 9 * NCB * 128)

static volatile int32_t *const hdr = (volatile int32_t *)(uintptr_t)S3_HDR;
static int16_t *const lut_ab = (int16_t *)(uintptr_t)S3_LUTAB;
static int16_t *const lut_cd = (int16_t *)(uintptr_t)S3_LUTCD;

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
static inline void k3s3_pair(const int8_t *const *rows, const int8_t *wb, int ncb, int bs, MM &cA0, MM &cA1, MM &cB0,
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

// One output row: 3 padded input rows -> requantized p. dst: block cb at dst + cb * dstride
// (A: an OUT slot at px 8, stride BLKP; B: an aligned output row, stride BLK).
__attribute__((noinline)) static void conv_row(const int8_t *r0, const int8_t *r1, const int8_t *r2, int8_t *dst,
                                               int dstride, int shift) {
    const int8_t *rows[3] = {r0, r1, r2};
    for (int p = 0; p < NCB / 2; p++) {
        const int8_t *w = PTR(S3_WGT) + p * PASSB;
        load_pass(w);
        for (int j = 0; j < MB; j += 2) {
            MM c00(g_ep.bias[0]), c01(g_ep.bias[1]), c10(g_ep.bias[0]), c11(g_ep.bias[1]);
            const int8_t *rw[3] = {rows[0] + j * 64, rows[1] + j * 64, rows[2] + j * 64};
            k3s3_pair(rw, w + 128, NCB, BLKP, c00, c01, c10, c11);
            int8_t *o0 = dst + (p * 2) * dstride + j * 64;
            req64(c00.to_accum(), 0, o0, shift);
            req64(c10.to_accum(), 0, o0 + 64, shift);
            req64(c01.to_accum(), 1, o0 + dstride, shift);
            req64(c11.to_accum(), 1, o0 + dstride + 64, shift);
        }
    }
}

static void lut_build() { // LUT[256] (key -128..127) -> the 4-parallel layout (eng read_head)
    const int8_t *l = PTR(S3_LUTRAW);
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
__attribute__((noinline)) static void post(int8_t *__restrict d, const int8_t *__restrict res, int n32, int av_,
                                           int aa_, int ac_, int ash) {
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
    const aie::vector<int16_t, 32> av = aie::broadcast<int16_t, 32>((int16_t)av_);
    const aie::vector<int16_t, 32> aa = aie::broadcast<int16_t, 32>((int16_t)aa_);
    const aie::vector<int32_t, 32> ac = aie::broadcast<int32_t, 32>((int32_t)ac_);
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
            aie::store_v(d + i * 32, r0.template to_vector<int8_t>(ash));
            aie::store_v(d + i * 32 + 32, r1.template to_vector<int8_t>(ash));
        }
}

static inline unsigned long long cyc() { return aie::tile::current().cycles(); }


static void borders(int8_t *row, int8_t z) { // the 8-px zero-point borders of a padded row
    const aie::vector<int8_t, 64> zv = aie::broadcast<int8_t, 64>(z);
    for (int cb = 0; cb < NCB; cb++) {
        aie::store_v(row + cb * BLKP, zv);
        aie::store_v(row + cb * BLKP + BLKP - 64, zv);
    }
}
static void fill(int8_t *p, int n, int8_t z) {
    const aie::vector<int8_t, 64> zv = aie::broadcast<int8_t, 64>(z);
    for (int i = 0; i < n; i += 64)
        aie::store_v(p + i, zv);
}
static void copy_rows(const int8_t *__restrict s, int sstride, int8_t *__restrict d, int dstride) { // NCB blocks of BLK
    for (int cb = 0; cb < NCB; cb++)
        for (int i = 0; i < BLK; i += 128)
            chess_prepare_for_pipelining {
                const aie::vector<int8_t, 64> a = LD64(s + cb * sstride + i), b = LD64(s + cb * sstride + i + 64);
                aie::store_v(d + cb * dstride + i, a);
                aie::store_v(d + cb * dstride + i + 64, b);
            }
}

struct Stats {
    unsigned long long busy = 0, conv = 0, post = 0, start = 0;
};
static Stats g_st;

// Rows of the west neighbour (or own IN ring) needed for output row oh: the caller
// acquired them. Computes one row into dst (block stride dstride) and its post pass.
static void one_row(const int8_t *r0, const int8_t *r1, const int8_t *r2, int8_t *dst, int dstride, int shift,
                    const int8_t *add, int astride, int av, int aa, int ac, int ash) {
    const unsigned long long t0 = cyc();
    conv_row(r0, r1, r2, dst, dstride, shift);
    const unsigned long long t1 = cyc();
    for (int cb = 0; cb < NCB; cb++)
        post(dst + cb * dstride, add ? add + cb * astride : 0, BLK / 32, av, aa, ac, ash);
    const unsigned long long t2 = cyc();
    g_st.conv += t1 - t0;
    g_st.post += t2 - t1;
    g_st.busy += t2 - t0;
}

static void role0() { // L0: own IN ring -> OUT0
    for (int k = 0; k < S3_NOUT; k++)
        borders(PTR(S3_OUT0) + k * ROWB, (int8_t)S3_Z1);
    int have = 0;
    for (int r = 0; r < S3_H; r++) {
        if (r + 3 > have) {
            acquire_greater_equal(OWN_LK + S3_LK_IN_FULL, r + 3 - have);
            have = r + 3;
        }
        acquire_greater_equal(OWN_LK + S3_LK_OUT_EMPTY, 1);
        one_row(PTR(S3_IN) + (r % S3_NIN) * ROWB, PTR(S3_IN) + ((r + 1) % S3_NIN) * ROWB,
                PTR(S3_IN) + ((r + 2) % S3_NIN) * ROWB, PTR(S3_OUT0) + (r % S3_NOUT) * ROWB + 64, BLKP, S3_S0, 0, 0,
                0, 0, 0, 0);
        chess_memory_fence();
        release(OWN_LK + S3_LK_OUT_FULL, 1);
        if (r == 0)
            release(OWN_LK + S3_LK_IN_EMPTY, 1); // top border row
    }
    release(OWN_LK + S3_LK_IN_EMPTY, 1); // bottom border row
}

// A consumer of the west neighbour's OUT ring (wbase, slot bytes wslot): rows up to oh + 1.
#define WROW(base, slot, i) (WEST(base) + ((i) % S3_NOUT) * (slot))

static void role1() { // L1 + add(L0 input): core 0 OUT0 (+ core 0 IN) -> OUT1
    for (int k = 0; k < S3_NOUT; k++)
        borders(PTR(S3_OUT1) + k * ROWB, (int8_t)S3_Z2);
    fill(PTR(S3_ZROW1), ROWB, (int8_t)S3_Z1);
    int have = 0;
    for (int oh = 0; oh < S3_H; oh++) {
        const int need = oh + 2 < S3_H ? oh + 2 : S3_H;
        if (need > have) {
            acquire_greater_equal(WEST_LK + S3_LK_OUT_FULL, need - have);
            have = need;
        }
        acquire_greater_equal(OWN_LK + S3_LK_OUT_EMPTY, 1);
        const int8_t *add = WEST(S3_IN) + ((oh + 1) % S3_NIN) * ROWB + 64; // L0 input row oh
        one_row(oh ? WROW(S3_OUT0, ROWB, oh - 1) : PTR(S3_ZROW1), WROW(S3_OUT0, ROWB, oh),
                oh < S3_H - 1 ? WROW(S3_OUT0, ROWB, oh + 1) : PTR(S3_ZROW1),
                PTR(S3_OUT1) + (oh % S3_NOUT) * ROWB + 64, BLKP, S3_S1, add, BLKP, S3_AV1, S3_AA1, S3_AC1, S3_ASH1);
        chess_memory_fence();
        release(WEST_LK + S3_LK_IN_EMPTY, 1);
        release(OWN_LK + S3_LK_OUT_FULL, 1);
        if (oh)
            release(WEST_LK + S3_LK_OUT_EMPTY, 1);
    }
    release(WEST_LK + S3_LK_OUT_EMPTY, 1);
}

static void role2() { // L2: core 1 OUT1 -> OUT2 slots [L2 padded | L1 aligned copy]
    for (int k = 0; k < S3_NOUT; k++)
        borders(PTR(S3_OUT2) + k * S3_SLOT2, (int8_t)S3_Z3);
    fill(PTR(S3_ZROW2), ROWB, (int8_t)S3_Z2);
    int have = 0;
    for (int oh = 0; oh < S3_H; oh++) {
        const int need = oh + 2 < S3_H ? oh + 2 : S3_H;
        if (need > have) {
            acquire_greater_equal(WEST_LK + S3_LK_OUT_FULL, need - have);
            have = need;
        }
        acquire_greater_equal(OWN_LK + S3_LK_OUT_EMPTY, 1);
        int8_t *slot = PTR(S3_OUT2) + (oh % S3_NOUT) * S3_SLOT2;
        copy_rows(WROW(S3_OUT1, ROWB, oh) + 64, BLKP, slot + ROWB, BLK); // L3's addend rides along
        one_row(oh ? WROW(S3_OUT1, ROWB, oh - 1) : PTR(S3_ZROW2), WROW(S3_OUT1, ROWB, oh),
                oh < S3_H - 1 ? WROW(S3_OUT1, ROWB, oh + 1) : PTR(S3_ZROW2), slot + 64, BLKP, S3_S2, 0, 0, 0, 0, 0,
                0);
        chess_memory_fence();
        release(OWN_LK + S3_LK_OUT_FULL, 1);
        if (oh)
            release(WEST_LK + S3_LK_OUT_EMPTY, 1);
    }
    release(WEST_LK + S3_LK_OUT_EMPTY, 1);
}

static void role3() { // L3 + add(L1): core 2 OUT2 -> O ring (shim)
    fill(PTR(S3_ZROW3), ROWB, (int8_t)S3_Z3);
    int have = 0;
    for (int oh = 0; oh < S3_H; oh++) {
        const int need = oh + 2 < S3_H ? oh + 2 : S3_H;
        if (need > have) {
            acquire_greater_equal(WEST_LK + S3_LK_OUT_FULL, need - have);
            have = need;
        }
        acquire_greater_equal(OWN_LK + S3_LK_O_EMPTY, 1);
        one_row(oh ? WROW(S3_OUT2, S3_SLOT2, oh - 1) : PTR(S3_ZROW3), WROW(S3_OUT2, S3_SLOT2, oh),
                oh < S3_H - 1 ? WROW(S3_OUT2, S3_SLOT2, oh + 1) : PTR(S3_ZROW3), PTR(S3_O) + (oh % S3_NO) * OUTB, BLK,
                S3_S3, WROW(S3_OUT2, S3_SLOT2, oh) + ROWB, BLK, S3_AV3, S3_AA3, S3_AC3, S3_ASH3);
        chess_memory_fence();
        release(OWN_LK + S3_LK_O_FULL, 1);
        if (oh)
            release(WEST_LK + S3_LK_OUT_EMPTY, 1);
    }
    release(WEST_LK + S3_LK_OUT_EMPTY, 1);
}

int32_t main() {
    aie::set_rounding(aie::rounding_mode::positive_inf); // yolo_quant: round half up, saturate
    aie::set_saturation(aie::saturation_mode::saturate);
    lut_build();
    g_st.start = cyc();
    const int role = hdr[0];
    if (role == 0)
        role0();
    else if (role == 1)
        role1();
    else if (role == 2)
        role2();
    else
        role3();
    hdr[2] = (int32_t)(cyc() - g_st.start);
    hdr[3] = (int32_t)g_st.busy;
    hdr[4] = (int32_t)g_st.conv;
    hdr[5] = (int32_t)g_st.post;
    hdr[1] = S3_MAGIC;
    return 0;
}
