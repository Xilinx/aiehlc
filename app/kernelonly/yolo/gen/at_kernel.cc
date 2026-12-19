/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * at: YOLO engine layer 51 (at78), the attention of 4 heads over 20 x 20 = 400 tokens, kernel-only.
 * Mesh 4 x 4: pm = head (kd 32, hd 64), pn = query share (100 tokens). Core (pm, pn) computes the output
 * tile 4 pm + pn = 8 channel blocks x 100 tokens x 8 lanes = 6400 B (tile-major, #pragma output_tile_major).
 *
 * Memory: the core needs K^T and V of all 400 keys (38.4 KB) for every query share. V (25.6 KB) is copied
 * into the core stack (the stack limit is 32 KB: V, the e' strip, the LUT is a prologue global, sums and scratch
 * fit, 31.7 KB). The kv port (per head, broadcast to the head's cores) streams V as four 6400 B windows, then
 * holds K^T blocks 0, 1 and then 2, 3 as two more 6400 B windows (every window of a port has one size; at most
 * two are held; they are released in acquisition order). The q port (per core) holds the core's Q slice.
 * The output tile is one port block of 3200 B per half: block 2 t (channel blocks 0..3) is written in place,
 * block 2 t + 1 (4..7) is built in core memory and stored after block 2 t is committed (two held windows of one
 * port alias each other, and a 6400 B block needs a shim wrap of 1600 words, above the 1023 limit).
 * Host layout (at_test.cc): kv per head = [V 0..7 (3200 B each)][K^T 0..3 (3200 B each)] = 38400 B;
 *   q per core = [Q 4 x 800 B] = 3200 B. The plan arranges both (aiehlc_plan_arrange, arg 0 = kv, arg 1 = q).
 * K^T block of K channel block b: [jb 50][8 c][8 j] (the mmul B tiles, B[c][j] = K[8 jb + j][8 b + c]).
 * All steps follow attncore/attn_core.h (checked on x86 against the npz output by at_gen_data.py).
 * Helpers as functions are not visible to the kernel trace, so every step is written in the body.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "at_params.h" // AT_ME, AT_SE, AT_DMAX, AT_MG, AT_SG, at_lut[256] (layer constants)
// the exp table lives outside the core stack (the stack holds V and the second output half)
aiehlc_lut8 at_lutobj;
// AIEHLC_KERNEL_PROLOGUE_END

#define AT_NQ 100      /* query tokens per core */
#define AT_NJ 50       /* key tiles of 8 tokens (400 keys) */
#define AT_NJ4 52      /* strip pieces (32 B), padded to a multiple of 4 for the LUT */
#define AT_KBLK 3200   /* one 8-channel block over 400 tokens: [400][8] / K^T block */
#define AT_QB 800      /* one Q block of the core's 100 tokens: [100][8] */
#define AT_WIN 6400    /* kv port window: one size for the whole port (two V blocks, or two K^T blocks) */
#define OPTS_KV {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 1}
#define AT_OUT 6400    /* output tile: 8 blocks x [100][8] */

__global__ void layer_at(aie::port<input_window_int8 *, aie::shape<4, 6 * AT_WIN>> kv,
                         aie::port<input_window_int8 *, aie::shape<4, 4, AT_QB * 4>> q,
                         aie::port<output_window_int8 *, aie::shape<32, AT_OUT / 2>> z) {
    typedef aie::mmul<4, 8, 8, int8_t, int8_t> AT_MA;
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);

    /* port q (this core): the Q slice, held for the launch */
    const int8_t *qw = aie::load_buffer(q, {pm, pn, 0}, {1, 1, 4 * AT_QB});
    /* port kv (this head): V blocks 0..7 as four windows, streamed and copied into core memory */
    alignas(64) int8_t vh[8 * AT_KBLK];
    alignas(32) int32_t vs[64];
    for (int k = 0; k < 4; k++) {
        const int8_t *vp = aie::load_buffer(kv, {pm, k * AT_WIN}, {1, AT_WIN}, OPTS_KV);
        for (int i = 0; i < AT_WIN; i += 64)
            aie::store_unaligned_v(vh + k * AT_WIN + i, aie::load_unaligned_v<64>(vp + i, 32), 32);
        aie::release(kv);
    }
    /* port kv: K^T blocks 0, 1 and then 2, 3, as two held windows (the last windows of the head port) */
    const int8_t *kq = aie::load_buffer(kv, {pm, 4 * AT_WIN}, {1, AT_WIN}, OPTS_KV);
    const int8_t *kh = aie::load_buffer(kv, {pm, 5 * AT_WIN}, {1, AT_WIN}, OPTS_KV);
#define AT_KT(b, jb) \
    ((b) == 0 ? kq + (jb) * 64 : (b) == 1 ? kq + AT_KBLK + (jb) * 64 : (b) == 2 ? kh + (jb) * 64 : kh + AT_KBLK + (jb) * 64)

    alignas(64) int8_t strip[AT_NJ4 * 32];
    alignas(64) int32_t scr[64];
    aiehlc_lut8_set(at_lutobj, at_lut);
    for (int i = 0; i < 64; i++)
        strip[AT_NJ * 32 + i] = 0; /* the LUT pieces 50, 51 are never written by the scores */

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

    /* the output tile (written in place) */
    /* the output tile, two 3200 B store blocks (a 6400 B block would need a shim wrap of 1600 words, above the
       1023 limit): block 2 t = channel blocks 0..3, written in place during the query loop; block 2 t + 1 =
       channel blocks 4..7, built in core memory and stored after the first block is committed. Two held windows
       of one port alias each other (measured), so the blocks are never held together. */
    int8_t *o = aie::store_buffer(z, {2 * (4 * pm + pn), 0}, {1, AT_OUT / 2});
    alignas(64) int8_t oh1[AT_OUT / 2];

    for (int ib = 0; ib < AT_NQ / 4; ib++) {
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

        /* pass 2: dd = min(rowmax - S, Dmax); idx = min(rsr(dd Me, Se), 255); strip = idx - 128 (int8).
           min(a, b) = a - max(a - b, 0) (the emulated API has no min); pack = a multiply by 1 narrowed */
        for (int jb = 0; jb < AT_NJ; jb++) {
            AT_MA m;
            m.mul(q0, aie::load_unaligned_v<64>(AT_KT(0, jb), 32));
            m.mac(q1, aie::load_unaligned_v<64>(AT_KT(1, jb), 32));
            m.mac(q2, aie::load_unaligned_v<64>(AT_KT(2, jb), 32));
            m.mac(q3, aie::load_unaligned_v<64>(AT_KT(3, jb), 32));
            const aie::vector<int32_t, 32> sc = m.template to_vector<int32_t>(0);
            const aie::vector<int32_t, 32> dd0 = aie::sub(rowmax, sc);
            const aie::vector<int32_t, 32> dd = aie::sub(dd0, aie::max(aie::sub(dd0, vdmax), zero32));
            aie::accum<acc32, 32> a;
            a.from_vector(dd, 0);
            const aie::vector<int16_t, 32> d16 = a.template to_vector<int16_t>(0);
            const aie::vector<int16_t, 32> p16 = aie::mul(d16, me16).template to_vector<int16_t>(AT_SE);
            const aie::vector<int16_t, 32> ix = aie::sub(p16, aie::max(aie::sub(p16, c255), zero16));
            const aie::vector<int16_t, 32> pk = aie::sub(ix, c128);
            aie::store_unaligned_v(strip + jb * 32, aie::mul(pk, one16).template to_vector<int8_t>(0), 32);
        }
            /* stage 3: e' = LUT(strip) in place */
        aiehlc_lut8_apply(at_lutobj, strip, AT_NJ4);


        /* stage 4: den = sum_j e' (the +128 N is added below); r = 2^30 / den per token */
        AT_MA den;
        den.mul(aie::load_v<32>(strip), ones);
        for (int jb = 1; jb < AT_NJ; jb++)
            den.mac(aie::load_v<32>(strip + jb * 32), ones);
        aie::store_v(scr, den.template to_vector<int32_t>(0));
        int32_t r[4];
        for (int i = 0; i < 4; i++)
            r[i] = (int32_t)((1u << 30) / (uint32_t)(scr[i * 8] + 128 * 400));
        const aie::vector<int32_t, 32> rv =
            aie::concat(aie::broadcast<int32_t, 8>(r[0]), aie::broadcast<int32_t, 8>(r[1]),
                        aie::broadcast<int32_t, 8>(r[2]), aie::broadcast<int32_t, 8>(r[3]));

        /* stage 5: per V block: num = e' V + 128 sum v; w = sat16(sat32(rsr(num r, 22))); out = sat8(rsr(w Mg, Sg + 8)) */
        for (int vb = 0; vb < 8; vb++) {
            AT_MA nm;
            nm.mul(aie::load_v<32>(strip), aie::load_unaligned_v<64>(vh + vb * AT_KBLK, 32));
            for (int jb = 1; jb < AT_NJ; jb++)
                nm.mac(aie::load_v<32>(strip + jb * 32), aie::load_unaligned_v<64>(vh + vb * AT_KBLK + jb * 64, 32));
            const aie::vector<int32_t, 8> vsv = aie::load_v<8>(vs + vb * 8);
            const aie::vector<int32_t, 32> num =
                aie::add(nm.template to_vector<int32_t>(0), aie::concat(vsv, vsv, vsv, vsv));
#if defined(__chess__)
            const aie::accum<acc64, 32> pr = aie::mul<acc64>(num, rv);
#else
            const auto pr = aie::mul(num, rv);
#endif
            aie::accum<acc32, 32> wa;
            wa.from_vector(pr.template to_vector<int32_t>(30 - 8), 0);
            const aie::vector<int16_t, 32> w16 = wa.template to_vector<int16_t>(0);
            /* out = sat8(rsr(w Mg, Sg + 8)): the shift to int16 (as p16 above), then the saturating narrow to int8 */
            const aie::vector<int16_t, 32> o16 = aie::mul(w16, mg16).template to_vector<int16_t>(AT_SG + 8);
            const aie::vector<int8_t, 32> ov = aie::mul(o16, one16).template to_vector<int8_t>(0);
            if (vb < 4)
                aie::store_unaligned_v(o + vb * AT_QB + ib * 32, ov, 32);
            else
                aie::store_unaligned_v(oh1 + (vb - 4) * AT_QB + ib * 32, ov, 32);
        }
    }
    aie::commit(z); /* block 2 t */
    int8_t *o1 = aie::store_buffer(z, {2 * (4 * pm + pn) + 1, 0}, {1, AT_OUT / 2});
    for (int i = 0; i < AT_OUT / 2; i += 32)
        aie::store_unaligned_v(o1 + i, aie::load_unaligned_v<32>(oh1 + i, 32), 32);
    aie::commit(z); /* block 2 t + 1 */
    aie::release(q);
    aie::release(kv); /* FIFO: K^T blocks 0, 1, then 2, 3 */
    aie::release(kv);
}
