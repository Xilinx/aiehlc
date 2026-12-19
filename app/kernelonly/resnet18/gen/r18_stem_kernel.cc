/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * r18_stem: the ResNet-18 stem as ONE member of the generated-kernel flow (stage S2R, layers 0 + 1 of net_r18.py):
 *   conv1 7x7 stride 2 pad 3, 3 -> 64 channels, 224 -> 112 px, TVM (q31) requantize + ReLU, then
 *   max pool 3x3 stride 2 pad 1, 112 -> 56 px, fused: the 112-px tensor never leaves the core.
 * The compute is the one of src/aietensorop/conv2dstem/conv2dstem_new.cc (kernel-only block-load model): the input
 * is HWC at 4 bytes per px, so the 7 taps x 4 channels of one output px are 28 contiguous bytes and stride 2 moves
 * 8 bytes per output px: an aie::mmul<8,8,8> A tile (8 output px x 8 K lanes) is 64 CONTIGUOUS bytes of an input
 * row, and the filter is packed by the host as B tiles (inst_w of r18_stem_gen_data.py). What differs from
 * conv2dstem_new.cc is the data movement, which is the one of this flow's members (inst_s0_kernel.cc): dataflow-plan
 * streams, the tensors read and written in place (#pragma aie_layout), a launch group of N images, and the output
 * stored as int8 = uint8 - 128 in the P8 image the next member (the 3x3 layers at 56 px) reads.
 *
 *   x  the staged image, one image = [232 rows][232 px][4]: px 2 .. 231 of rows 0 .. 229 are TVM's zero-point padded
 *      [230][230][3] input (channel 3 unused), px 0 / 1 and rows 230 / 231 are margin (any value; the zero point).
 *      Logical [232 rows][928 B]; the layout names it [2][116 rows][928 B] because a 2-dim input BD gets no image
 *      iteration in a launch group (inst_s0_kernel.cc, INST_S0_XSPLIT).
 *   w  [4 pn][3584 B]: the 16 filters of mesh index pn, [7 kh][4 kb][2 planes][64]; held for the whole launch.
 *   z  the P8 output, one image = [8 planes][58 rows][64 px][8 ch] with the -128 border (written once by the host;
 *      the kernel writes interiors only). Logical row 2 * 56 * pn + 2 * r + p = plane 2 pn + p, pooled row r.
 *
 * Core (pm, pn): conv columns 28 pm - 1 .. 28 pm + 27 (29: one halo column on the left for the pool) of every conv
 * row, output planes 2 pn, 2 pn + 1 (16 channels); pooled columns 14 pm .. 14 pm + 13 of every pooled row.
 *   input window  64 px (256 B) from staged px 56 pm: conv column j (0 .. 28) of the core starts at byte 8 j.
 *   row band      8 slots of 256 B (slot = input row & 7); conv row y reads input rows 2y .. 2y + 6. Rows arrive in
 *                 pairs: 4 pairs before the loop, pair y + 4 after conv row y (116 pairs = the 232 staged rows).
 *   MAC           4 M blocks of 8 columns at j = 0, 8 and 13, 21 (columns 13 .. 15 are computed twice, equal values),
 *                 two adjacent blocks at a time x 2 planes = 4 accumulators, 7 kh x 4 K blocks. K block 3 holds tap
 *                 6 and 4 zero lanes.
 *   pool          on the int32 sums, BEFORE the requantize (it is monotonic per channel, so the result is the same
 *                 and only the pooled px are requantized). TVM's pool pad (uint8 0) is a sum below every real one:
 *                 core pm = 0 sets its halo column to it, the row above pooled row 0 holds it. Per pooled row r:
 *                 vertical max over conv rows 2r - 1, 2r, 2r + 1 (three kept conv rows), then the horizontal
 *                 3-max at stride 2.
 *   requantize    src/aiednn/micro/requant_q31.h (exact TVM form) of the pooled px, stored value - 128, straight
 *                 into the output block.
 *   output        ONE block per core and image (R18S_YB 56): [56 rows][2 planes][112 B].
 * R18S_TAP(y, p, row): emulation hook (r18_stem_emu.py), sees the 28 conv columns of plane 2 pn + p of conv row y
 * before the pool, so the conv stage alone is compared with TVM's call 1. Not defined in a board build.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "inst_params.h" // inst_p[4][R18S_D_PSZ]: per pn int32 bias[16], then two requant_q31.h records
#if defined(__chess__) || defined(AIE_API_X86EMU_H)
#include "requant_q31.h" // aiednn micro-kernel: exact TVM requantize (src/aiednn/micro); aie:: is only visible here
#endif

/* pooled rows per output block. 56 = ONE block per core and image: the image group then runs on the shim BDs' own
   image iteration (no host pump per image: with 14 blocks of 4 rows the cores idled 16-25 k cycles per image at the
   go lock, stamps of 2026-12-08), and the group is capped at 60 images (the go lock, net_r18_stem.group_cap) */
#ifndef R18S_YB
#define R18S_YB 56
#endif
#ifndef R18S_DEPTH
#define R18S_DEPTH 2
#endif
#ifndef R18S_RING
#define R18S_RING 2
#endif
#define R18S_HC 112              /* conv output rows = columns */
#define R18S_HO 56               /* pooled rows = columns */
#define R18S_OPC 2               /* output planes per core */
#define R18S_WINB 256            /* input window bytes per row: 64 px x 4 B */
#define R18S_XR 232              /* staged rows */
#define R18S_XB 928              /* staged row bytes: 232 px x 4 B */
#define R18S_WR 4
#define R18S_WB 3584             /* 7 kh x 4 kb x 2 planes x 64 B */
#define R18S_ZR 448              /* 8 planes x 56 rows */
#define R18S_ZB 448              /* 56 px x 8 ch */
#define R18S_OPXB 112            /* output bytes per plane row per core: 14 px x 8 ch */
#define R18S_PSZ 384

#if R18S_HO % R18S_YB != 0 || R18S_D_PSZ != R18S_PSZ || R18S_D_HO != R18S_HO || R18S_D_CO != 64
#error "r18_stem_kernel.cc: geometry not covered: check R18S_YB and inst_params.h"
#endif

/* R18S_STAMPO=n (probe; GOLDEN fails by design in one image): the cycle totals of invocation n, ten words -- TOT,
   GAP (go-lock idle since the previous invocation ended), XLD (waits for an input row pair), CPY (row copies +
   release), MAC (the two r18s_grp2 MAC loops), REQ (their requantize + store), POOL, ZST (waits for an output
   block), ZCM (commits), OTH -- written over the first 40 output bytes of the core's first block in invocation
   n + 1; r18_stem_test.cc prints them. The timer is read in a noinline call (skill genkernelspeedup). */
#if defined(R18S_STAMPO) && defined(__chess__)
__attribute__((noinline)) static unsigned r18s_cyc() { return (unsigned)aie::tile::current().cycles(); }
static unsigned r18s_st[10], r18s_keep[10], r18s_tp, r18s_out;
static int r18s_inv;
#define R18S_T(k)                                                                                            \
    {                                                                                                        \
        const unsigned r18s_now = r18s_cyc();                                                                \
        r18s_st[k] += r18s_now - r18s_tp, r18s_tp = r18s_now;                                                \
    }
#else
#define R18S_T(k)
#endif

#if defined(__chess__) || defined(AIE_API_X86EMU_H) /* not in the host front end's parse */
typedef aie::mmul<8, 8, 8, int8_t, int8_t> R18S_MM;

/* one input row of the window (256 B; the port buffer is 64-B aligned: R18S_OPTS_X) into its band slot */
static inline void r18s_copy_row(const int8_t *s, int8_t *d) {
    for (int k = 0; k < R18S_WINB / 64; k++)
        aie::store_v(d + 64 * k, aie::load_v<64>(s + 64 * k));
}

/* Two ADJACENT M blocks (conv columns ja .. ja + 7 and ja + 8 .. ja + 15) x two planes of one conv row: 4 accumulators
   over 7 kh x 4 K blocks; every A tile and every B tile feeds 2 MACs. rows[kh] = the band slot of input row 2y + kh;
   wk = the core's filter. Per kh the 24 columns' bytes are three 64-byte loads; the A tile of K block kp is those
   bytes shifted down by 8 kp (the form of resnetengine's stem_pair: the kh loop pipelines with 16 MACs per
   iteration; the first form loaded every tile on its own in a kb loop of 4 and ran 2.5 cycles per MAC, stamps of
   2026-12-08). The int32 sums (bias included) go to c0 / c1 (plane rows, 8 int32 per column): the requantize comes after the pool. A function of its own
   (noinline): inlined into the row loop the accumulators are copied around the K loop (skill macloopnoinline). */
__attribute__((noinline)) static void r18s_grp2(const int8_t *const *rows, int ja, const int8_t *wk,
                                                const int32_t *bp0, const int32_t *bp1, int32_t *c0, int32_t *c1) {
    const int jb = ja + 8;
    aie::accum<acc32, 64> b0, b1;
    {
        aie::accum<acc32, 32> h;
        h.from_vector(aie::load_v<32>(bp0), 0);
        b0.insert(0, h);
        b0.insert(1, h);
        h.from_vector(aie::load_v<32>(bp1), 0);
        b1.insert(0, h);
        b1.insert(1, h);
    }
    R18S_MM cA0(b0), cA1(b1), cB0(b0), cB1(b1);
    for (int kh = 0; kh < 7; kh++)
        chess_prepare_for_pipelining {
            const int8_t *seg = rows[kh] + 8 * ja;
            const aie::vector<int8_t, 64> v0 = aie::load_unaligned_v<64>(seg, 8), v1 = aie::load_unaligned_v<64>(seg + 64, 8);
            const aie::vector<int8_t, 64> v2 = aie::load_unaligned_v<64>(seg + 128, 8);
            const int8_t *bk = wk + kh * 4 * 128;
            for (int kp = 0; kp < 4; kp++)
                chess_unroll_loop() {
                    const aie::vector<int8_t, 64> w0 = aie::load_v<64>(bk + kp * 128), w1 = aie::load_v<64>(bk + kp * 128 + 64);
                    const aie::vector<int8_t, 64> a = aie::shuffle_down_fill(v0, v1, kp * 8);
                    const aie::vector<int8_t, 64> b = aie::shuffle_down_fill(v1, v2, kp * 8);
                    cA0.mac(a, w0);
                    cA1.mac(a, w1);
                    cB0.mac(b, w0);
                    cB1.mac(b, w1);
                }
        }
    const aie::accum<acc32, 64> rA0 = cA0.to_accum(), rA1 = cA1.to_accum(), rB0 = cB0.to_accum(), rB1 = cB1.to_accum();
    R18S_T(4)
    for (int h = 0; h < 2; h++)
        chess_unroll_loop() { /* lane i of a 32-lane half is (column i / 8, channel i % 8); a column is 8 int32 */
            aie::store_unaligned_v(c0 + 8 * ja + 32 * h, rA0.extract<32>(h).to_vector<int32_t>(0), 8);
            aie::store_unaligned_v(c1 + 8 * ja + 32 * h, rA1.extract<32>(h).to_vector<int32_t>(0), 8);
            aie::store_unaligned_v(c0 + 8 * jb + 32 * h, rB0.extract<32>(h).to_vector<int32_t>(0), 8);
            aie::store_unaligned_v(c1 + 8 * jb + 32 * h, rB1.extract<32>(h).to_vector<int32_t>(0), 8);
        }
    R18S_T(5)
}

/* The four M blocks of one conv row in ONE call (columns 0 .. 15 and 13 .. 28) x two planes: 8 accumulators, every
   B tile feeds 4 MACs and the call's fill / drain is paid once per row (two r18s_grp2 calls: ~190 cycles for 112
   MACs each). Columns 13 .. 15 are computed twice (equal values; the second block is stored last). */
__attribute__((noinline)) static void r18s_grp4(const int8_t *const *rows, const int8_t *wk, const int32_t *bp0,
                                                const int32_t *bp1, int32_t *c0, int32_t *c1) {
    aie::accum<acc32, 64> b0, b1;
    {
        aie::accum<acc32, 32> h;
        h.from_vector(aie::load_v<32>(bp0), 0);
        b0.insert(0, h);
        b0.insert(1, h);
        h.from_vector(aie::load_v<32>(bp1), 0);
        b1.insert(0, h);
        b1.insert(1, h);
    }
    R18S_MM cA0(b0), cA1(b1), cB0(b0), cB1(b1), cC0(b0), cC1(b1), cD0(b0), cD1(b1);
    for (int kh = 0; kh < 7; kh++)
        chess_prepare_for_pipelining {
            const int8_t *seg = rows[kh];
            const aie::vector<int8_t, 64> v0 = aie::load_v<64>(seg), v1 = aie::load_v<64>(seg + 64);
            const aie::vector<int8_t, 64> v2 = aie::load_v<64>(seg + 128);
            const aie::vector<int8_t, 64> u0 = aie::load_unaligned_v<64>(seg + 104, 8),
                                          u1 = aie::load_unaligned_v<64>(seg + 168, 8);
            const aie::vector<int8_t, 64> u2 = aie::load_unaligned_v<64>(seg + 232, 8);
            const int8_t *bk = wk + kh * 4 * 128;
            for (int kp = 0; kp < 4; kp++)
                chess_unroll_loop() {
                    const aie::vector<int8_t, 64> w0 = aie::load_v<64>(bk + kp * 128),
                                                  w1 = aie::load_v<64>(bk + kp * 128 + 64);
                    const aie::vector<int8_t, 64> a = aie::shuffle_down_fill(v0, v1, kp * 8);
                    const aie::vector<int8_t, 64> b = aie::shuffle_down_fill(v1, v2, kp * 8);
                    const aie::vector<int8_t, 64> c = aie::shuffle_down_fill(u0, u1, kp * 8);
                    const aie::vector<int8_t, 64> d = aie::shuffle_down_fill(u1, u2, kp * 8);
                    cA0.mac(a, w0);
                    cA1.mac(a, w1);
                    cB0.mac(b, w0);
                    cB1.mac(b, w1);
                    cC0.mac(c, w0);
                    cC1.mac(c, w1);
                    cD0.mac(d, w0);
                    cD1.mac(d, w1);
                }
        }
#define R18S_ST4(ACC, C, J)                                                                                            \
    {                                                                                                                  \
        const aie::accum<acc32, 64> r = (ACC).to_accum();                                                              \
        aie::store_unaligned_v((C) + 8 * (J), r.extract<32>(0).to_vector<int32_t>(0), 8);                              \
        aie::store_unaligned_v((C) + 8 * (J) + 32, r.extract<32>(1).to_vector<int32_t>(0), 8);                         \
    }
    R18S_ST4(cA0, c0, 0)
    R18S_ST4(cA1, c1, 0)
    R18S_ST4(cB0, c0, 8)
    R18S_ST4(cB1, c1, 8)
    R18S_ST4(cC0, c0, 13)
    R18S_ST4(cC1, c1, 13)
    R18S_ST4(cD0, c0, 21)
    R18S_ST4(cD1, c1, 21)
}

/* The pool's pad as an int32 sum: below every real sum (|sum| < 2^26), so it never wins a max that has a real
   operand, and every pooled px has one (its centre). */
#define R18S_NEG (-(1 << 30))
/* One pooled row of a plane from its three conv rows a, b, c of int32 sums (29 columns x 8 int32, 64-B aligned),
   BEFORE the requantize: the requantize of a channel is monotonic (multiplier > 0, one rounding, clamp), so
   requant(max(..)) = max(requant(..)) exactly, and the pooled row needs a quarter of the conv rows' requantizes
   (the first form requantized every conv px: 84 k of 157 k cycles per image, stamps of 2026-12-08).
   Vertical max first (15 steps of 16 lanes), then per step of four pooled columns c0 .. c0 + 3 the horizontal max
   of conv columns 2j, 2j + 1, 2j + 2 on 16-lane halves (two conv columns each), one requantize of 32 lanes, stored
   into the output block row d (112 B; the last step overlaps). pad0: the core's column 0 is the pool's pad.
   v: 256 int32 scratch, 64-B aligned. */
__attribute__((noinline)) static void r18s_pool(const int32_t *__restrict a, const int32_t *__restrict b,
                                                const int32_t *__restrict c, int32_t *__restrict v,
                                                int8_t *__restrict d, int pad0, const aiednn::micro::q31_regs &qk) {
    for (int k = 0; k < 8; k++)
        chess_prepare_for_pipelining chess_loop_range(8, 8) {
            aie::store_v(v + 32 * k, aie::max(aie::max(aie::load_v<32>(a + 32 * k), aie::load_v<32>(b + 32 * k)),
                                              aie::load_v<32>(c + 32 * k)));
        }
    if (pad0)
        aie::store_v(v, aie::broadcast<int32_t, 8>(R18S_NEG));
    /* per step of four pooled columns c0 .. c0 + 3: the 3-max of every conv column j = 2 c0 .. 2 c0 + 7 over j, j + 1,
       j + 2 (three loads one column apart, no shuffles), then the even columns (one filter) */
    for (int k = 0; k < 4; k++)
        chess_unroll_loop() {
            /* first pooled column of the step: 0, 4, 8, 10 (computed, not a table: skill r18chainlayout) */
            const int c0 = k < 3 ? 4 * k : 10;
            const int32_t *s = v + 16 * c0; /* conv column 2 c0 */
            const aie::vector<int32_t, 32> m0 =
                aie::max(aie::max(aie::load_v<32>(s), aie::load_unaligned_v<32>(s + 8, 8)), aie::load_v<32>(s + 16));
            const aie::vector<int32_t, 32> m1 = aie::max(
                aie::max(aie::load_v<32>(s + 32), aie::load_unaligned_v<32>(s + 40, 8)), aie::load_v<32>(s + 48));
            aie::accum<acc32, 32> m;
            m.from_vector(aie::filter_even(aie::concat(m0, m1), 8), 0);
            aie::store_unaligned_v(d + 8 * c0, aiednn::micro::requant_q31_s8_32(m, qk), 8);
        }
}
#endif
// AIEHLC_KERNEL_PROLOGUE_END

/* x: element offset 0 = row 0, px 0 of the staged image; [2 halves][116 rows][928 B] (3 dims: see the file text) */
#pragma aie_layout(x, 0, 2:107648, 116:928, 928:1)
/* z: element offset 520 = row 1, px 1 of plane 0 (pitch 512, plane 29696); logical [4 pn][56 rows][2 planes][448 B] */
#pragma aie_layout(z, 520, 4:59392, 56:512, 2:29696, 448:1)

#define R18S_OPTS_X {.depth = R18S_DEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = R18S_RING, .align = 64}
#define R18S_OPTS_W {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 1, .align = 64}
#define R18S_OPTS_Z {.depth = 2, .align = 64}

__global__ void r18_stem_layer(aie::port<input_window_int8 *, aie::shape<R18S_XR, R18S_XB>> x,
                               aie::port<input_window_int8 *, aie::shape<R18S_WR, R18S_WB>> w,
                               aie::port<output_window_int8 *, aie::shape<R18S_ZR, R18S_ZB>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
#if defined(R18S_STAMPO) && defined(__chess__)
    r18s_tp = r18s_cyc();
    const unsigned r18s_t0 = r18s_tp;
    for (int i = 0; i < 10; i++)
        r18s_st[i] = 0;
    r18s_st[1] = r18s_tp - r18s_out;
#endif
    aie::set_rounding(aie::rounding_mode::floor); /* requant_q31.h: every rounding constant is explicit */
    aie::set_saturation(aie::saturation_mode::saturate);
    /* the core's 16 filters, held for the whole launch */
    const int8_t *wk = aie::load_buffer(w, {pn, 0}, {1, R18S_WB}, R18S_OPTS_W);
    const int8_t *pp = (const int8_t *)inst_p + pn * R18S_PSZ;
    alignas(64) static int32_t bpat[R18S_OPC][32];
    aiednn::micro::q31_regs qk[R18S_OPC];
    for (int p = 0; p < R18S_OPC; p++) {
        for (int i = 0; i < 32; i++)
            bpat[p][i] = ((const int32_t *)pp)[p * 8 + (i & 7)];
        qk[p] = aiednn::micro::q31_load(pp + 64 + p * AIEDNN_Q31_REC);
    }
    alignas(64) static int8_t band[8 * R18S_WINB + 64]; /* 8 input rows of the core's window (+ the last tile's overread) */
    alignas(64) static int32_t crow[3][R18S_OPC][256];  /* three conv rows per plane: 29 columns x 8 int32 sums each */
    alignas(64) static int32_t vrow[256];               /* their vertical max (r18s_pool) */
    /* cr0 / cr1 / cr2 = conv rows y - 2, y - 1, y (rotated per row; no modulo index). Row -1 is the pool's pad. */
    int32_t (*cr0)[256] = crow[1], (*cr1)[256] = crow[2], (*cr2)[256] = crow[0];
    for (int p = 0; p < R18S_OPC; p++)
        for (int k = 0; k < 16; k++)
            aie::store_v(cr2[p] + 16 * k, aie::broadcast<int32_t, 16>(R18S_NEG));
    for (int k = 0; k < 4; k++) { /* input rows 0 .. 7 */
        const int8_t *win = aie::load_buffer(x, {2 * k, 4 * 56 * pm}, {2, R18S_WINB}, R18S_OPTS_X);
        r18s_copy_row(win, band + (2 * k) * R18S_WINB);
        r18s_copy_row(win + R18S_WINB, band + (2 * k + 1) * R18S_WINB);
        aie::release(x);
    }
    int8_t *o = nullptr;
    for (int y = 0; y < R18S_HC; y++) { /* conv row y: input rows 2y .. 2y + 6 */
        const int r = y >> 1, rl = r % R18S_YB;
        if ((y & 1) == 0 && rl == 0) {
            R18S_T(9)
            o = aie::store_buffer(z, {R18S_OPC * R18S_HO * pn + R18S_OPC * r, R18S_OPXB * pm},
                                  {R18S_YB * R18S_OPC, R18S_OPXB}, R18S_OPTS_Z);
            R18S_T(7)
        }
        const int8_t *rows[7];
        for (int kh = 0; kh < 7; kh++)
            rows[kh] = band + ((2 * y + kh) & 7) * R18S_WINB;
        R18S_T(9)
        { /* the oldest conv row's slot takes row y */
            int32_t (*const t)[256] = cr0;
            cr0 = cr1, cr1 = cr2, cr2 = t;
        }
        r18s_grp4(rows, wk, bpat[0], bpat[1], cr2[0],
                  cr2[1]); /* columns 0 .. 15 and 13 .. 28 (13 .. 15 twice, equal) */
        { /* input rows 2y + 8, 2y + 9 take the slots of rows 2y, 2y + 1 (the last pair is the staged margin) */
            const int8_t *win = aie::load_buffer(x, {2 * y + 8, 4 * 56 * pm}, {2, R18S_WINB}, R18S_OPTS_X);
            R18S_T(2)
            r18s_copy_row(win, band + ((2 * y) & 7) * R18S_WINB);
            r18s_copy_row(win + R18S_WINB, band + ((2 * y + 1) & 7) * R18S_WINB);
            aie::release(x);
            R18S_T(3)
        }
#ifdef R18S_TAP /* emulation only: the conv row requantized, as TVM's call 1 gives it */
        for (int p = 0; p < R18S_OPC; p++) {
            alignas(64) int8_t tap[256];
            for (int k = 0; k < 8; k++) {
                aie::accum<acc32, 32> m;
                m.from_vector(aie::load_v<32>(cr2[p] + 32 * k), 0);
                aie::store_v(tap + 32 * k, aiednn::micro::requant_q31_s8_32(m, qk[p]));
            }
            R18S_TAP(y, p, tap + 8)
        }
#endif
        if (y & 1) /* pooled row r = conv rows 2r - 1, 2r, 2r + 1 */
            for (int p = 0; p < R18S_OPC; p++)
                r18s_pool(cr0[p], cr1[p], cr2[p], vrow, o + (rl * R18S_OPC + p) * R18S_OPXB, pm == 0, qk[p]);
        R18S_T(6)
        if ((y & 1) && rl == R18S_YB - 1) {
#if defined(R18S_STAMPO) && defined(__chess__)
            if (r18s_inv == R18S_STAMPO + 1 && r == R18S_YB - 1) /* the core's first block: the kept stamps */
                for (int i = 0; i < 40; i++)
                    o[i] = ((const int8_t *)r18s_keep)[i];
#endif
            aie::commit(z);
            R18S_T(8)
        }
    }
#if defined(R18S_STAMPO) && defined(__chess__)
    r18s_out = r18s_cyc();
    r18s_st[0] = r18s_out - r18s_t0;
    if (r18s_inv++ == R18S_STAMPO)
        for (int i = 0; i < 10; i++)
            r18s_keep[i] = r18s_st[i];
#endif
    aie::release(w);
}
