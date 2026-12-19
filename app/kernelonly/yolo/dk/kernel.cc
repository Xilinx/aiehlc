/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * dk -- dataflow-engine core program (yolo26m_dataflow_engine.md, dk_desc.h): one ELF
 * for every core; the descriptor says which rows to wait for, which convs to run
 * (1x1 with up to 2 concatenated sources, 3x3 s1, fused residual add, SiLU LUT),
 * what to forward and whom to notify. Rows are 160 px; a padded row block is
 * [8 border | 160 data | 8 border] px x 8 ch, data 64-B aligned at +64.
 * MAC / requantize / LUT code: the yolo engine's (eng/kernel.cc, via s1/s3a).
 ******************************************************************************/
#include <stdint.h>
#include <adf.h>
#include <aie_api/aie.hpp>
#include "dk_desc.h"
// kernel_decl dk

typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM;
typedef aie::accum<acc32, 64> Acc;
typedef aie::lut<4, int8_t, int8_t> Lut;
typedef aie::parallel_lookup<int8_t, Lut, aie::lut_oor_policy::truncate> Lookup;

#define PTR(a) ((int8_t *)(uintptr_t)(a))
#define LD64(p) aie::load_v<64>(p)
#define DK_W (D->W ? D->W : 160) /* px per row unit: 160, or 80 for half rows */
#define MB (DK_W / 8)
#define BLK (DK_W * 8)

static volatile dk_desc *const D = (volatile dk_desc *)(uintptr_t)DK_DESC;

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

// shift word: S | (S1 + 1) << 8. Two stage (S1 >= 0): sat16((acc + B) >> S1) x M (int16 x int16)
// >> (S - S1) -- the layer engine's req64 (yolo_quant REQ16); else one stage int32 x M >> S.
static inline void req64(const Acc &c, int nb, int8_t *dst, int shift) {
    const int s = shift & 0xff, s1 = (shift >> 8) - 1;
    if (s1 >= 0) {
        for (int h = 0; h < 2; h++) {
            const aie::vector<int16_t, 32> t = c.template extract<32>(h).template to_vector<int16_t>(s1);
            aie::store_v(dst + h * 32, aie::mul(t, g_ep.m[nb]).template to_vector<int8_t>(s - s1));
        }
        return;
    }
    for (int h = 0; h < 2; h++) {
        const aie::vector<int32_t, 32> x = c.template extract<32>(h).template to_vector<int32_t>(0);
        aie::store_v(dst + h * 32, aie::mul(x, g_ep.m[nb]).template to_vector<int8_t>(s));
    }
}

static inline void k1_pair(const int8_t *row, const int8_t *wb, int ncb, int bs, MM &c00, MM &c01, MM &c10, MM &c11) {
    for (int kc = 0; kc < ncb; kc++)
        chess_prepare_for_pipelining chess_loop_range(1, ) {
            const int8_t *a = row + kc * bs, *b = wb + kc * 128;
            const aie::vector<int8_t, 64> a0 = LD64(a), a1 = LD64(a + 64), b0 = LD64(b), b1 = LD64(b + 64);
            c00.mac(a0, b0);
            c01.mac(a0, b1);
            c10.mac(a1, b0);
            c11.mac(a1, b1);
        }
}

// 3x3 s1 over output px 8j .. 8j + 15; rows[kh] at the block's padded px 8j (data from px 8).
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

// SiLU in place over n32 32-byte pieces; with res: + the fused add. The lookup is built
// here, next to its fetches (it must not cross a non-inlined call).
__attribute__((noinline)) static void post(int8_t *__restrict d, const int8_t *__restrict res, int n32,
                                           const int8_t *ab, const int8_t *cd, int av_, int aa_, int ac_, int ash) {
    const Lut lut(256, ab, cd);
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

static int g_have[DK_NIN], g_freed[DK_NIN];
static unsigned long long g_conv, g_post;

// data row y of input i (a zero-point row outside 0 .. H - 1 for 3x3 readers of core rows)
static const int8_t *in_row(int i, int y) {
    const int H = D->H, ro = D->in[i].row_off;
    if ((y < 0 || y >= H) && D->in[i].zrow)
        return PTR(D->in[i].zrow);
    return PTR(D->in[i].addr) + ((y + ro) % D->in[i].nslot) * D->in[i].slot;
}
static int8_t *out_slot(int o, int oh) { return PTR(D->out[o].addr) + (oh % D->out[o].nslot) * D->out[o].slot; }

__attribute__((noinline)) static void run_op(int k, int oh) {
    const int kk = D->op[k].k, npass = D->op[k].npass, shift = D->op[k].shift;
    int ncb = 0;
    for (int s = 0; s < DK_NSEG; s++)
        ncb += D->op[k].seg[s].ncb;
    const int passb = 128 + kk * kk * ncb * 128, ds = D->op[k].dst_stride;
    int8_t *dst = out_slot(D->op[k].out, oh) + D->op[k].dst_off;
    const int8_t *src0 = in_row(D->op[k].seg[0].in, oh) + D->op[k].seg[0].off;
    const int8_t *src1 = D->op[k].seg[1].ncb ? in_row(D->op[k].seg[1].in, oh) + D->op[k].seg[1].off : src0;
    const int bs0 = D->op[k].seg[0].stride, bs1 = D->op[k].seg[1].stride, n0 = D->op[k].seg[0].ncb,
              n1 = D->op[k].seg[1].ncb;
    const int8_t *r3[3];
    if (kk == 3)
        for (int kh = 0; kh < 3; kh++)
            r3[kh] = in_row(D->op[k].seg[0].in, oh - 1 + kh) + D->op[k].seg[0].off;
    const unsigned long long t0 = cyc();
    for (int p = 0; p < npass; p++) {
        const int8_t *w = PTR(D->op[k].wgt) + p * passb;
        load_pass(w);
        for (int j = 0; j < MB; j += 2) {
            MM c00(g_ep.bias[0]), c01(g_ep.bias[1]), c10(g_ep.bias[0]), c11(g_ep.bias[1]);
            if (kk == 1) {
                k1_pair(src0 + j * 64, w + 128, n0, bs0, c00, c01, c10, c11);
                if (n1)
                    k1_pair(src1 + j * 64, w + 128 + n0 * 128, n1, bs1, c00, c01, c10, c11);
            } else {
                const int8_t *rw[3] = {r3[0] + j * 64, r3[1] + j * 64, r3[2] + j * 64};
                k3s1_pair(rw, w + 128, n0, bs0, c00, c01, c10, c11);
            }
            int8_t *o0 = dst + (p * 2) * ds + j * 64;
            req64(c00.to_accum(), 0, o0, shift);
            req64(c10.to_accum(), 0, o0 + 64, shift);
            req64(c01.to_accum(), 1, o0 + ds, shift);
            req64(c11.to_accum(), 1, o0 + ds + 64, shift);
        }
    }
    const unsigned long long t1 = cyc();
    const int ai = D->op[k].add_in;
    const int8_t *add = ai >= 0 ? in_row(ai, oh) + D->op[k].add_off : 0;
    const int8_t *ab = PTR(D->op[k].lutab), *cd = PTR(D->op[k].lutcd);
    for (int b = 0; b < 2 * npass; b++)
        post(dst + b * ds, add ? add + b * D->op[k].add_stride : 0, BLK / 32, ab, cd, D->op[k].av, D->op[k].aa,
             D->op[k].ac, D->op[k].ash);
    g_conv += t1 - t0;
    g_post += cyc() - t1;
}

static void run_copy(int c, int oh) {
    const int8_t *s = in_row(D->copy[c].in, oh) + D->copy[c].src_off;
    int8_t *d = out_slot(D->copy[c].out, oh) + D->copy[c].dst_off;
    const int ss = D->copy[c].src_stride, dd = D->copy[c].dst_stride, n = D->copy[c].nblk;
    for (int b = 0; b < n; b++)
        for (int i = 0; i < BLK; i += 128)
            chess_prepare_for_pipelining {
                const aie::vector<int8_t, 64> x = LD64(s + b * ss + i), y = LD64(s + b * ss + i + 64);
                aie::store_v(d + b * dd + i, x);
                aie::store_v(d + b * dd + i + 64, y);
            }
}

static void borders() {
    for (int o = 0; o < D->nout; o++) {
        const aie::vector<int8_t, 64> zv = aie::broadcast<int8_t, 64>((int8_t)D->out[o].brd_z);
        for (int s = 0; s < D->out[o].nslot; s++)
            for (int b = 0; b < D->out[o].brd_n; b++) {
                int8_t *p = PTR(D->out[o].addr) + s * D->out[o].slot + D->out[o].brd_off + b * D->out[o].brd_stride;
                aie::store_v(p, zv);
                aie::store_v(p + D->out[o].brd_stride - 64, zv);
            }
    }
    // (zero-point rows, D->in[].zrow, are written by the host with the arena)
}

// LUT placement bench (gen_dk.py --plan lutbench): H = -n configs at DK_BENCH, each
// {ab, cd, data, cycles}: 8 post() calls over one 640 B block, cycles written back.
// Measured: ab / cd in one 16 KB bank 0.77 cycles/B, in two 0.52 (the data's bank does not
// matter); one vector per iteration (no cross-iteration pipelining) 1.10, 8 per iteration 0.55.
#define DK_BENCH 0x7F000u
static void lut_bench(int n) {
    volatile int32_t *cfg = (volatile int32_t *)(uintptr_t)DK_BENCH;
    for (int i = 0; i < n; i++) {
        const int8_t *ab = PTR(cfg[4 * i]), *cd = PTR(cfg[4 * i + 1]);
        int8_t *d = PTR(cfg[4 * i + 2]);
        const unsigned long long t0 = cyc();
        for (int r = 0; r < 8; r++)
            post(d, 0, 20, ab, cd, 0, 0, 0, 0);
        cfg[4 * i + 3] = (int32_t)(cyc() - t0);
    }
}

int32_t main() {
    aie::set_rounding(aie::rounding_mode::positive_inf); // yolo_quant: round half up, saturate
    aie::set_saturation(aie::saturation_mode::saturate);
    if (D->H < 0) {
        lut_bench(-D->H);
        D->done = DK_MAGIC;
        return 0;
    }
    borders();
    const int H = D->H;
    unsigned long long busy = 0;
    const unsigned long long t_start = cyc();
    for (int i = 0; i < D->nin; i++)
        g_have[i] = g_freed[i] = 0;
    for (int oh = 0; oh < H; oh++) {
        D->st[4] = oh; // progress, for a hang: the row and the step it waits in
        D->st[5] = 1;
        for (int i = 0; i < D->nin; i++) {
            const int lk = D->in[i].lk_full;
            if (lk < 0)
                continue;
            int need = (oh + D->in[i].halo < H - 1 ? oh + D->in[i].halo : H - 1) + 1 + D->in[i].row_off;
            if (need > D->in[i].rows_total)
                need = D->in[i].rows_total;
            if (need > g_have[i]) {
                acquire_greater_equal(lk, need - g_have[i]);
                g_have[i] = need;
            }
        }
        D->st[5] = 2;
        for (int o = 0; o < D->nout; o++)
            acquire_greater_equal(D->out[o].lk_empty, D->out[o].empty_val);
        D->st[5] = 3;
        const unsigned long long t0 = cyc();
        for (int c = 0; c < D->ncopy; c++)
            run_copy(c, oh);
        for (int k = 0; k < D->nop; k++)
            run_op(k, oh);
        busy += cyc() - t0;
        D->st[5] = 4;
        chess_memory_fence();
        for (int o = 0; o < D->nout; o++)
            for (int f = 0; f < D->out[o].nfull; f++)
                release(D->out[o].lk_full[f], 1);
        for (int i = 0; i < D->nin; i++) {
            const int lk = D->in[i].lk_empty;
            if (lk < 0)
                continue;
            int tgt = oh == H - 1 ? D->in[i].rows_total : D->in[i].row_off + oh + 1 - D->in[i].halo;
            if (tgt > g_freed[i]) {
                release(lk, tgt - g_freed[i]);
                g_freed[i] = tgt;
            }
        }
    }
    D->st[0] = (int32_t)(cyc() - t_start);
    D->st[1] = (int32_t)busy;
    D->st[2] = (int32_t)g_conv;
    D->st[3] = (int32_t)g_post;
    D->done = DK_MAGIC;
    return 0;
}
