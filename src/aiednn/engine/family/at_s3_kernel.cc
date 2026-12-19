/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * at_s2: YOLO engine layer 51 (at78), the attention of 4 heads over 20 x 20 = 400 tokens, in place on the engine's
 * P8 buffers (the in-place form of at_s1_kernel.cc). The arithmetic is at_s1's (integer softmax, requantize); the
 * inputs are read from the P8 planes, the K^T blocks are made in core memory (an int8 transpose is not a DMA op).
 *
 * Mesh 4 x 4: pm = head (kd 32, hd 64), pn = query share (5 image rows = 100 tokens). Core (pm, pn) computes the
 * output planes 8 pm .. 8 pm + 7 (channels 64 pm .. 64 pm + 63), rows 5 pn .. 5 pn + 4.
 *
 * P8 buffer of one image: [plane][22 rows][24 px][8 ch], plane 4224 B, row 192 B. Interior element of plane p, row r,
 * px c, lane l at p * 4224 + (r + 1) * 192 + (c + 1) * 8 + l = p * 4224 + r * 192 + c * 8 + l + 200.
 *   kqk : input buffer (layer 50's output), logical [4 pm][2 kind][4 pl][400 tok][8 lanes] = 25600 B per head:
 *         kind 0 = Q planes 4 pm + pl, kind 1 = K planes 16 + 4 pm + pl (= Q plane + 16). Four windows of 6400 B
 *         (two planes each): Q 0,1 | Q 2,3 | K 0,1 | K 2,3. Per head broadcast to the head's cores.
 *   kvv : input buffer, logical [4 pm][8 planes x 400 tok x 8] = 25600 B per head; V planes 32 + 8 pm + vb.
 *         Four windows of 6400 B, per head broadcast.
 *   z   : output buffer, logical [20 rows][32 planes x 160 B] (the add2 form); the core stores the block rows 5 pn..+4 x
 *         planes 8 pm..+7 as one {5, 1280} block, row-major in core memory.
 * Each core takes its query rows (tokens 100 pn ..) of the Q planes out of kqk into qc. Two broadcast inputs
 * (kqk, kvv) and one output: no per-core input stream, no rider.
 * Core-side arithmetic as at_s1_kernel.cc. V is held in its window (no copy); K^T is made in place in the K window;
 * the core keeps its Q rows in static qc. Four-plane K block: kt[b] = window bytes b * 3200.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "at_params.h" // AT_ME, AT_SE, AT_DMAX, AT_MG, AT_SG, at_lut[256] (layer constants)
// the exp table lives outside the core stack
aiehlc_lut8 at_lutobj;
// AIEHLC_KERNEL_PROLOGUE_END

#define AT_NQ 100      /* query tokens per core */
#define AT_NJ 50       /* key tiles of 8 tokens (400 keys) */
#define AT_NJ4 52      /* strip pieces (32 B), padded to a multiple of 4 for the LUT */
#define AT_KBLK 3200   /* one 8-channel block over 400 tokens: [400][8] (V) / K^T block [50][8][8] */
#define AT_QB 800      /* one Q block of the core's 100 tokens: [100][8] */
#define AT_OUT 6400    /* output tile: 8 blocks x [100][8] */
/* the head's V (8 planes) is one window held for the launch; kqk: round 0 = Q (4 planes), round 1 = K (4 planes) */
#define OPTS_V {.depth = 1, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 1}
#define OPTS_K {.depth = 1, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 1}

/* element offsets: base = interior origin of plane 0 (200 = row 1, px 1); strides as the P8 buffer */
#pragma aie_layout(kqk, 200, 4:16896, 2:67584, 4:4224, 20:192, 20:8, 8:1)
#pragma aie_layout(kvv, 135368, 4:33792, 8:4224, 20:192, 20:8, 8:1)
#pragma aie_layout(z, 200, 20:192, 32:4224, 160:1)

__global__ void layer_at(aie::port<input_window_int8 *, aie::shape<4, 8 * AT_KBLK>> kqk,
                         aie::port<input_window_int8 *, aie::shape<4, 8 * AT_KBLK>> kvv,
                         aie::port<output_window_int8 *, aie::shape<20, 32 * 160>> z) {
    typedef aie::mmul<4, 8, 8, int8_t, int8_t> AT_MA;
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
#ifdef AT_PHASE /* timing probe: cycles per phase per invocation, klog from core (0,0) */
#ifndef AT_PHASE_INV
#define AT_PHASE_INV 1 /* the invocation whose phases are logged (N = 1: every launch) */
#endif
    const unsigned long long ph_t0 = aie::tile::current().cycles();
    unsigned long long ph_q = 0, ph_kt = 0, ph_vs = 0, ph_p1 = 0, ph_p2 = 0, ph_lut = 0, ph_den = 0, ph_pv = 0, ph_out = 0;
    unsigned long long c0 = 0, c1 = 0;
    static int ph_inv = 0;
    ph_inv++;
#define AT_CYC() aie::tile::current().cycles()
#define AT_T(x) x = AT_CYC()
#define AT_ACC(v, a, b) v += (b) - (a)
#else
#define AT_CYC() 0ULL
#define AT_T(x) (void)0
#define AT_ACC(v, a, b) (void)0
#endif

    /* round 0 of kqk: the Q planes of this head (4 pm .. +3); this core keeps its query rows (tokens 100 pn ..) */
    alignas(64) static int8_t qc[4 * AT_QB]; /* [4 planes][100 tokens][8] */
    AT_T(c0);
    {
        const int8_t *qw0 = aie::load_buffer(kqk, {pm, 0}, {1, 4 * AT_KBLK}, OPTS_K);
        for (int pl = 0; pl < 4; pl++)
            for (int i = 0; i < AT_QB; i += 32)
                aie::store_unaligned_v(qc + pl * AT_QB + i,
                                       aie::load_unaligned_v<32>(qw0 + pl * AT_KBLK + pn * AT_QB + i, 32), 32);
        aie::release(kqk);
    }
    AT_T(c1); AT_ACC(ph_q, c0, c1);
    const int8_t *qw = qc;
    /* round 1 of kqk: the K planes (16 + 4 pm .. +3), held for the launch. Transposed IN PLACE: K^T block b, tile jb
       (8 keys) is kt[b][jb][c][j] = K[8 jb + j][c], made from the 64-B tile of the window through a 64-B temporary
       (an int8 transpose is not a DMA operation). */
    int8_t *kt = (int8_t *)aie::load_buffer(kqk, {pm, 4 * AT_KBLK}, {1, 4 * AT_KBLK}, OPTS_K);
    AT_T(c0);
#ifdef AT3_KTV
    /* 8 x 8 byte transpose of each 64-B tile as three perfect shuffles: P[2k] = v[k], P[2k+1] = v[k+32] is one
       interleave_zip(lo, hi, 1) of the two 32-B halves, and P^3 maps index (j, c) to (c, j). */
    for (int b = 0; b < 4; b++)
        for (int jb = 0; jb < AT_NJ; jb++) {
            int8_t *tile = kt + b * AT_KBLK + jb * 64;
            aie::vector<int8_t, 64> v = aie::load_unaligned_v<64>(tile, 32);
            for (int st = 0; st < 3; st++) {
                const auto pz = aie::interleave_zip(v.template extract<32>(0), v.template extract<32>(1), 1);
                v = aie::concat(pz.first, pz.second);
            }
            aie::store_unaligned_v(tile, v.template extract<32>(0), 32);
            aie::store_unaligned_v(tile + 32, v.template extract<32>(1), 32);
        }
#else
    {
        alignas(32) int8_t tb[64];
        for (int b = 0; b < 4; b++)
            for (int jb = 0; jb < AT_NJ; jb++) {
                int8_t *tile = kt + b * AT_KBLK + jb * 64;
                for (int c = 0; c < 8; c++)
                    for (int j = 0; j < 8; j++)
                        tb[c * 8 + j] = tile[j * 8 + c];
                aie::store_unaligned_v(tile, aie::load_unaligned_v<32>(tb, 32), 32);
                aie::store_unaligned_v(tile + 32, aie::load_unaligned_v<32>(tb + 32, 32), 32);
            }
    }
#endif
    AT_T(c1); AT_ACC(ph_kt, c0, c1);
#define AT_KT(b, jb) (kt + (b) * AT_KBLK + (jb) * 64)
    /* the head's V (8 planes): one window, held for the launch (V block vb = vh + vb * 3200, [400][8]) */
    const int8_t *vh = aie::load_buffer(kvv, {pm, 0}, {1, 8 * AT_KBLK}, OPTS_V);

    alignas(64) int8_t strip[AT_NJ4 * 32];
    alignas(64) int32_t scr[64];
    alignas(32) int32_t vs[64];
    aiehlc_lut8_set(at_lutobj, at_lut);
    for (int i = 0; i < 64; i++)
        strip[AT_NJ * 32 + i] = 0; /* the LUT pieces 50, 51 are never written by the scores */

#if defined(__chess__) && defined(AT3_LUTFUSE)
    /* the LUT lookup written in the body (chess): the lut object is built once */
    typedef aie::lut<4, int8_t, int8_t> AtLut;
    typedef aie::parallel_lookup<int8_t, AtLut, aie::lut_oor_policy::truncate> AtLookup;
    const AtLut atlut(256, (const int8_t *)at_lutobj.ab, (const int8_t *)at_lutobj.cd);
    AtLookup atlk(atlut, 0, 128);
#endif
    const aie::vector<int8_t, 32> ones32 = aie::broadcast<int8_t, 32>(1);
    const aie::vector<int8_t, 64> ones = aie::broadcast<int8_t, 64>(1);
    const aie::vector<int32_t, 32> zero32 = aie::broadcast<int32_t, 32>(0);
    const aie::vector<int32_t, 32> vdmax = aie::broadcast<int32_t, 32>(AT_DMAX);
    const aie::vector<int16_t, 32> zero16 = aie::broadcast<int16_t, 32>(0);
    const aie::vector<int16_t, 32> c255 = aie::broadcast<int16_t, 32>(255);
    const aie::vector<int16_t, 32> c128 = aie::broadcast<int16_t, 32>(128);
    const aie::vector<int16_t, 32> me16 = aie::broadcast<int16_t, 32>((int16_t)AT_ME);
    const aie::vector<int16_t, 32> mg16 = aie::broadcast<int16_t, 32>((int16_t)AT_MG);
    const aie::vector<int16_t, 32> one16 = aie::broadcast<int16_t, 32>(1);

    /* 128 sum_j v per channel: ones as the A operand sums the 8 keys of each tile; upshift 7 by doubling */
    AT_T(c0);
    for (int vb = 0; vb < 8; vb++) {
        AT_MA sv;
        sv.mul(ones32, aie::load_unaligned_v<64>(vh + vb * AT_KBLK, 32));
        for (int jb = 1; jb < AT_NJ; jb++)
            sv.mac(ones32, aie::load_unaligned_v<64>(vh + vb * AT_KBLK + jb * 64, 32));
        aie::vector<int32_t, 32> s32 = sv.template to_vector<int32_t>(0);
        for (int k = 0; k < 7; k++)
            s32 = aie::add(s32, s32);
        aie::store_unaligned_v(vs + vb * 8, s32.template extract<8>(0), 8);
    }
    AT_T(c1); AT_ACC(ph_vs, c0, c1);

    /* the output tile (one block per core and image, written in place in the P8 layout of z) */
    /* the core's output in two blocks of rows 5 pn .. +4 x four planes (planes 8 pm .. +3 and +4 .. +7), row-major
       [row 5][plane 4][160 B]. Block 0 is written in place; block 1 is built in oh1 and stored after block 0 is
       committed (two held windows of one port alias each other). */
    int8_t *o = aie::store_buffer(z, {5 * pn, 8 * pm * 160}, {5, 4 * 160});
    alignas(64) static int8_t oh1[5 * 4 * 160];

    for (int ib = 0; ib < AT_NQ / 4; ib++) {
        AT_T(c0);
        const int8_t *qb = qw + ib * 32; /* 4 tokens x 8 channels of each Q block */
        const aie::vector<int8_t, 32> q0 = aie::load_unaligned_v<32>(qb, 32);
        const aie::vector<int8_t, 32> q1 = aie::load_unaligned_v<32>(qb + AT_QB, 32);
        const aie::vector<int8_t, 32> q2 = aie::load_unaligned_v<32>(qb + 2 * AT_QB, 32);
        const aie::vector<int8_t, 32> q3 = aie::load_unaligned_v<32>(qb + 3 * AT_QB, 32);

        /* pass 1: row max of S = Q K^T over all keys */
        aie::vector<int32_t, 32> mx = aie::broadcast<int32_t, 32>(-2147483647 - 1);
        for (int jb = 0; jb < AT_NJ; jb++) {
            AT_MA m;
            m.mul(q0, aie::load_unaligned_v<64>(AT_KT(0, jb), 32));
            m.mac(q1, aie::load_unaligned_v<64>(AT_KT(1, jb), 32));
            m.mac(q2, aie::load_unaligned_v<64>(AT_KT(2, jb), 32));
            m.mac(q3, aie::load_unaligned_v<64>(AT_KT(3, jb), 32));
            mx = aie::max(mx, m.template to_vector<int32_t>(0));
        }
        aie::store_v(scr, mx);
        for (int i = 0; i < 4; i++) {
            int32_t mrow = scr[i * 8];
            for (int j = 1; j < 8; j++)
                mrow = scr[i * 8 + j] > mrow ? scr[i * 8 + j] : mrow;
            for (int j = 0; j < 8; j++)
                scr[i * 8 + j] = mrow;
        }
        const aie::vector<int32_t, 32> rowmax = aie::load_v<32>(scr);

        AT_T(c1); AT_ACC(ph_p1, c0, c1);
        AT_T(c0);
        /* pass 2: dd = min(rowmax - S, Dmax); idx = min(rsr(dd Me, Se), 255); strip = idx - 128 (int8).
           min(a, b) = a - max(a - b, 0) (the emulated API has no min); pack = a multiply by 1 narrowed */
        for (int jb = 0; jb < AT_NJ; jb++) {
            AT_MA m;
            m.mul(q0, aie::load_unaligned_v<64>(AT_KT(0, jb), 32));
            m.mac(q1, aie::load_unaligned_v<64>(AT_KT(1, jb), 32));
            m.mac(q2, aie::load_unaligned_v<64>(AT_KT(2, jb), 32));
            m.mac(q3, aie::load_unaligned_v<64>(AT_KT(3, jb), 32));
            const aie::vector<int32_t, 32> sc = m.template to_vector<int32_t>(0);
#if defined(__chess__) && defined(AT3_MINPACK)
            const aie::vector<int32_t, 32> dd = aie::min(aie::sub(rowmax, sc), vdmax); /* chess: native min */
#else
            const aie::vector<int32_t, 32> dd0 = aie::sub(rowmax, sc);
            const aie::vector<int32_t, 32> dd = aie::sub(dd0, aie::max(aie::sub(dd0, vdmax), zero32));
#endif
            aie::accum<acc32, 32> a;
            a.from_vector(dd, 0);
            const aie::vector<int16_t, 32> d16 = a.template to_vector<int16_t>(0);
            const aie::vector<int16_t, 32> p16 = aie::mul(d16, me16).template to_vector<int16_t>(AT_SE);
#if defined(__chess__) && defined(AT3_MINPACK)
            const aie::vector<int16_t, 32> ix = aie::min(p16, c255);
            aie::store_unaligned_v(strip + jb * 32, aie::pack(aie::sub(ix, c128)), 32); /* values in [-128, 127] */
#else
            const aie::vector<int16_t, 32> ix = aie::sub(p16, aie::max(aie::sub(p16, c255), zero16));
            const aie::vector<int16_t, 32> pk = aie::sub(ix, c128);
            aie::store_unaligned_v(strip + jb * 32, aie::mul(pk, one16).template to_vector<int8_t>(0), 32);
#endif
        }
        AT_T(c1); AT_ACC(ph_p2, c0, c1);
        AT_T(c0);
        /* stage 3: e' = LUT(strip) in place */
#if defined(__chess__) && defined(AT3_LUTFUSE)
        for (int i = 0; i < AT_NJ4; i += 4)
            chess_prepare_for_pipelining chess_loop_range(1, ) {
                const aie::vector<int8_t, 32> v0 = atlk.fetch(aie::load_v<32>(strip + i * 32));
                const aie::vector<int8_t, 32> v1 = atlk.fetch(aie::load_v<32>(strip + i * 32 + 32));
                const aie::vector<int8_t, 32> v2 = atlk.fetch(aie::load_v<32>(strip + i * 32 + 64));
                const aie::vector<int8_t, 32> v3 = atlk.fetch(aie::load_v<32>(strip + i * 32 + 96));
                aie::store_v(strip + i * 32, v0);
                aie::store_v(strip + i * 32 + 32, v1);
                aie::store_v(strip + i * 32 + 64, v2);
                aie::store_v(strip + i * 32 + 96, v3);
            }
#else
        aiehlc_lut8_apply(at_lutobj, strip, AT_NJ4);
#endif
        AT_T(c1); AT_ACC(ph_lut, c0, c1);
        AT_T(c0);

        /* stage 4: den = sum_j e' (the +128 N is added below); r = 2^30 / den per token */
        AT_MA den;
        den.mul(aie::load_v<32>(strip), ones);
        for (int jb = 1; jb < AT_NJ; jb++)
            den.mac(aie::load_v<32>(strip + jb * 32), ones);
        aie::store_v(scr, den.template to_vector<int32_t>(0));
        AT_T(c1); AT_ACC(ph_den, c0, c1);
        int32_t r[4];
        for (int i = 0; i < 4; i++)
            r[i] = (int32_t)((1u << 30) / (uint32_t)(scr[i * 8] + 128 * 400));
        const aie::vector<int32_t, 32> rv =
            aie::concat(aie::broadcast<int32_t, 8>(r[0]), aie::broadcast<int32_t, 8>(r[1]),
                        aie::broadcast<int32_t, 8>(r[2]), aie::broadcast<int32_t, 8>(r[3]));

        /* stage 5: per V block: num = e' V + 128 sum v; w = sat16(sat32(rsr(num r, 22))); out = sat8(rsr(w Mg, Sg + 8)) */
        AT_T(c0);
#ifdef AT3_PV2
        /* two V blocks per pass with two independent accumulators (the MAC chain of one accumulator serialises) */
        alignas(64) static int32_t nbuf[8 * 32];
        for (int vp = 0; vp < 8; vp += 2) {
            AT_MA na, nb;
            const aie::vector<int8_t, 32> s0 = aie::load_v<32>(strip);
            na.mul(s0, aie::load_unaligned_v<64>(vh + vp * AT_KBLK, 32));
            nb.mul(s0, aie::load_unaligned_v<64>(vh + (vp + 1) * AT_KBLK, 32));
            for (int jb = 1; jb < AT_NJ; jb++) {
                const aie::vector<int8_t, 32> sj = aie::load_v<32>(strip + jb * 32);
                na.mac(sj, aie::load_unaligned_v<64>(vh + vp * AT_KBLK + jb * 64, 32));
                nb.mac(sj, aie::load_unaligned_v<64>(vh + (vp + 1) * AT_KBLK + jb * 64, 32));
            }
            aie::store_v(nbuf + vp * 32, na.template to_vector<int32_t>(0));
            aie::store_v(nbuf + (vp + 1) * 32, nb.template to_vector<int32_t>(0));
        }
#endif
        for (int vb = 0; vb < 8; vb++) {
#ifndef AT3_PV2
            AT_MA nm;
            nm.mul(aie::load_v<32>(strip), aie::load_unaligned_v<64>(vh + vb * AT_KBLK, 32));
            for (int jb = 1; jb < AT_NJ; jb++)
                nm.mac(aie::load_v<32>(strip + jb * 32), aie::load_unaligned_v<64>(vh + vb * AT_KBLK + jb * 64, 32));
#endif
            const aie::vector<int32_t, 8> vsv = aie::load_v<8>(vs + vb * 8);
#ifdef AT3_PV2
            const aie::vector<int32_t, 32> nmv = aie::load_v<32>(nbuf + vb * 32);
#else
            const aie::vector<int32_t, 32> nmv = nm.template to_vector<int32_t>(0);
#endif
            const aie::vector<int32_t, 32> num = aie::add(nmv, aie::concat(vsv, vsv, vsv, vsv));
            const auto pr = aie::mul(num, rv);
            aie::accum<acc32, 32> wa;
            wa.from_vector(pr.template to_vector<int32_t>(30 - 8), 0);
            const aie::vector<int16_t, 32> w16 = wa.template to_vector<int16_t>(0);
            /* out = sat8(rsr(w Mg, Sg + 8)): the shift to int16, then the saturating narrow to int8 */
            const aie::vector<int16_t, 32> o16 = aie::mul(w16, mg16).template to_vector<int16_t>(AT_SG + 8);
            const aie::vector<int8_t, 32> ov = aie::mul(o16, one16).template to_vector<int8_t>(0);
            /* token 4 ib + t: row ib / 5, px 4 (ib % 5) + t */
            int8_t *ob = vb < 4 ? o : oh1;
            aie::store_unaligned_v(ob + (ib / 5) * 640 + (ib % 5) * 32 + (vb & 3) * 160, ov, 32);
        }
        AT_T(c1); AT_ACC(ph_pv, c0, c1);
    }
    aie::commit(z); /* block 0: planes 8 pm .. +3 */
    AT_T(c0);
    int8_t *o1 = aie::store_buffer(z, {5 * pn, (8 * pm + 4) * 160}, {5, 4 * 160});
    for (int i = 0; i < 5 * 4 * 160; i += 32)
        aie::store_unaligned_v(o1 + i, aie::load_unaligned_v<32>(oh1 + i, 32), 32);
    aie::commit(z); /* block 1: planes 8 pm + 4 .. +7 */
    AT_T(c1); AT_ACC(ph_out, c0, c1);
#ifdef AT_PHASE
    const unsigned long long ph_tot = AT_CYC() - ph_t0;
    if (pm == 0 && pn == 0 && ph_inv == AT_PHASE_INV) {
        klog("PRE ", (int32_t)ph_q);
        klog("KT  ", (int32_t)ph_kt);
        klog("VS  ", (int32_t)ph_vs);
        klog("P1  ", (int32_t)ph_p1);
        klog("P2  ", (int32_t)ph_p2);
        klog("LUT ", (int32_t)ph_lut);
        klog("DEN ", (int32_t)ph_den);
        klog("PV  ", (int32_t)ph_pv);
        klog("OUT ", (int32_t)ph_out);
        klog("TOT ", (int32_t)ph_tot);
    }
#endif
    aie::release(kvv);
    aie::release(kqk);
}
