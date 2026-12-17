/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * magika standard_v3_3 (Google's file-type model) on the AIE, kernel-only model, on an
 * MK_MR x MK_MC mesh (build with --define MK_MR=.. --define MK_MC=..: 2x4, 4x4, 4x8; see
 * build_mesh.sh). README.md in this directory.
 *
 * The host sends each file's 2048 byte ids (as uint16 table-row offsets). Each core runs the prefix and the
 * conv from them:
 *   prefix  byte -> resident table row Tq[v][64] (embedding + bias + GELU, int8) -> LayerNorm_0
 *           statistics over the 512 positions (sums of Tq and Tq^2, integer rsqrt) -> affine
 *           (gamma / beta per position) -> int8 activations, generated per round of 16 output
 *           positions right before the mmul (a file's 128 KB activation does not fit a core);
 *   conv    conv[p, o] = sum_{t<5, c<256} x_q[p + t, c] * W_q[o, c, t] (int8 x int8 -> int32) with
 *           aie::mmul<8, 8, 8>, fused with the max-pool: per file and output channel the core
 *           keeps the max and the min of the accumulator. The host turns them into
 *           max_p GELU(conv + b) exactly (GELU is quasi-convex, see magika_host.h).
 *
 * Mapping. Mesh column pn owns 512 / MK_MC output channels as MK_NS slabs of 16 (20 KB of int8
 * weights each: a slab, the 20 KB table and the round buffer are what fit in a core's 64 KB).
 * Mesh row pm owns 512 / MK_MR of the output positions of EVERY file (the last row stops at 507).
 * Per core and file: compute the LayerNorm statistics once, then for each slab (weights loaded
 * once per file, one buffer) generate and convolve MK_RPF rounds of 16 positions.
 *   - "wb", column broadcast: per file MK_NS blocks = a weight slab + the file's ids block, back
 *     to back in DDR (the host replicates the weights per file slot), so ONE shim BD walks them;
 *   - "tb", the table (Tq, G, B, E, rsqrt knots), resident, loaded once per launch;
 *   - "yc", one MK_OB-byte block per file: [slab][16 max | 16 min] int32 + cycle stamps. The host
 *     takes the max (min) over the MK_MR mesh rows.
 ******************************************************************************/
#pragma output_tile_major
// Launch cost: the same control-plane set as src/aiednn/gemm/ctrlpkt_aot_pragmas.h and
// src/aietensorop/conv2dstem/conv2dstem.cc (see their comments):
//   KERNELCONFIGOFFLOAD             cores program their own DMA BDs / locks (no host config-bus writes)
//   control_plan_op_control_packet  kernel ELF load + core enable over control packets
//   CONTROL_PLAN_GROUP_REG_WRITE    lock inits as group writes
//   control_plan_shim_bd_ctrl       shim BDs / channel enable / start queue over control packets
//   control_plan_dedicated_shim     fail the build instead of falling back to MMIO (needs the spare
//                                   west column: partition {2,6} = 5 columns for the 4-column mesh)
//   control_packet_mode(aot)        payloads precomputed at build time (MK_AOT 0 to measure without)
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma KERNELCONFIGOFFLOAD
#pragma control_plan_op_control_packet
#pragma CONTROL_PLAN_GROUP_REG_WRITE
#pragma control_plan_dedicated_shim
#pragma control_plan_shim_bd_ctrl
#pragma control_packet_mode(aot)
#include "magika_host.h"

// Mesh: --define MK_MR=<rows> --define MK_MC=<cols> (the kernel gets them from the build; these
// defaults are for the host side and the documentation).
#ifndef MK_MR
#define MK_MR 2
#endif
#ifndef MK_MC
#define MK_MC 4
#endif
// MK_NF: files per launch, two per output block (output rounds per core = MK_NF / 2 <= 64; input blocks per core
// MK_NF x (MK_NS + 1) <= 1023 for the single shim BD walk); MK_WSL: weight slab bytes
// [2 nb][32 cb][5 t][8 k][8 n]; MK_WS: "wb" block = a weight slab, or a file's ids block (its 2048 tokens, 256 =
// padding, as uint16 Tq row offsets token x 64, + 32 padding tokens for positions 512..519);
// MK_TB: table = Tq[257][64] int8 | G, Bh, Bl [520] int16 (B = 16384 Bh + Bl) | E int32 (+ pad) | rsqrt knots[193]
//        (20416 B) + the core's scratch (round buffer, per-file constants): the resident window doubles as its memory;
// MK_NS: 16-channel slabs per core; MK_RPF: rounds of 16 output positions per core and file;
// MK_OB: output block per file pair and core: int32 [2 files][MK_NS][16 max | 16 min] + 8 stamps.
#define MK_NF (144 - 4 * MK_NS)
#define MK_WSL 20480
#define MK_WS 20480
#define MK_TB 28096
#define MK_NS (32 / MK_MC)
#define MK_RPF (32 / MK_MR)
#define MK_OB (MK_NS * 256 + 32)

__global__ void
magika_conv(aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<MK_MC * MK_NF *(MK_NS + 1), MK_WS>> wb,
            aie::port<input_window_int8 *, aie::IFM, aie::shape<1, MK_TB>> tb,
            aie::port<output_window_int8 *, aie::OFM, aie::shape<MK_MR * MK_NF / 2, MK_MC * MK_OB>> yc) {
    const int pm = aie::program_id(0); // mesh row: which positions
    const int pn = aie::program_id(1); // mesh col: which 512 / MK_MC output channels
    const int8_t *tbl = aie::load_buffer(tb, {0, 0}, {1, MK_TB}, {.resident = true});
#if defined(__chess__)
    using MM = aie::mmul<8, 8, 8, int8_t, int8_t>;
    aie::set_rounding(aie::rounding_mode::positive_inf); // srs = round half up, as the reference
    aie::set_saturation(aie::saturation_mode::saturate);
    const aie::accum<acc32, 64> zero = aie::zeros<acc32, 64>();
    const unsigned long long t0 = aie::tile::current().cycles();
    // Scratch at the end of the resident table window (core statics do not fit next to the port buffers):
    int8_t *const g_rb = (int8_t *)tbl + 20416;              // one round: [row group 3][cb 32][8 rows x 8 channels]
    int32_t *const g_N = (int32_t *)((int8_t *)tbl + 26560); // per channel: -MRp = -round(round(S1 / 4) R16 / 128)
    int16_t *const g_R =
        (int16_t *)((int8_t *)tbl + 27584); // per channel: round(R / 2^k), R ~ 2^28 / sqrt(512 S2 - S1^2 + E)
    int32_t *const g_S = (int32_t *)g_rb;   // S1[256] | S2[256] (before the rounds use g_rb)
    const int8_t *Tq = tbl;
    const int16_t *Gp = (const int16_t *)(tbl + 257 * 64);
    const int16_t *Bhp = (const int16_t *)(tbl + 257 * 64 + 1040);
    const int16_t *Blp = (const int16_t *)(tbl + 257 * 64 + 2080);
    const unsigned E = (unsigned)((const int32_t *)(tbl + 257 * 64 + 3120))[0];
    const unsigned *rstab = (const unsigned *)(tbl + 257 * 64 + 3120 + 64);
    const int row0 = pm * (512 / MK_MR);
#endif
    for (int fp = 0; fp < MK_NF / 2; fp++) { // one output block per file pair
        int8_t *const yb = aie::store_buffer(yc, {pm * MK_NF / 2 + fp, pn * MK_OB}, {1, MK_OB});
        for (int h = 0; h < 2; h++) {
            const int f = 2 * fp + h;
            int8_t *const y = yb + h * MK_NS * 128;
#if defined(__chess__)
        unsigned long long c_gen = 0, c_conv = 0, c_stats = 0, c_ids = 0, c_mac = 0, c_rsq = 0;
        int zsh = 9;
        alignas(64) static uint16_t g_toff[2048 + 32]; // per token: its Tq row offset (+ 32 padding tokens)
#endif
        { // this file's ids block: token -> Tq row offset (once per file), LayerNorm_0 statistics
            const int8_t *idb = aie::load_buffer(wb, {(pn * MK_NF + f) * (MK_NS + 1), 0}, {1, MK_WS}, {.depth = 1});
#if defined(__chess__)
            const unsigned long long c_s0 = aie::tile::current().cycles();
            for (int i = 0; i < 2 * (2048 + 32); i += 64) // the host sends the tokens as Tq row offsets: copy them
                chess_prepare_for_pipelining { aie::store_v((int8_t *)g_toff + i, aie::load_v<64>(idb + i)); }
#else
            (void)aie::load_unaligned_v<64>(idb + 2 * (2048 + 32) - 64, 32);
#endif
            aie::release(wb);
#if defined(__chess__)
            c_ids = aie::tile::current().cycles() - c_s0;
            { // ---- LayerNorm_0 statistics: channel c = 64 j + d over the 512 positions ----
                const aie::vector<int8_t, 64> one = aie::broadcast<int8_t, 64>(1);
                for (int jp = 0; jp < 4; jp += 2) {
                    aie::accum<acc32, 64> a10 = zero, a20 = zero, a11 = zero, a21 = zero;
                    for (int p = 0; p < 512; p++)
                        chess_prepare_for_pipelining chess_loop_range(512, 512) {
                            const aie::vector<int8_t, 64> t0v = aie::load_v<64>(Tq + g_toff[4 * p + jp]);
                            const aie::vector<int8_t, 64> t1v = aie::load_v<64>(Tq + g_toff[4 * p + jp + 1]);
                            a10 = aie::mac(a10, t0v, one);
                            a20 = aie::mac(a20, t0v, t0v);
                            a11 = aie::mac(a11, t1v, one);
                            a21 = aie::mac(a21, t1v, t1v);
                        }
                    aie::store_v(g_S + jp * 64, a10.to_vector<int32_t>(0));
                    aie::store_v(g_S + 256 + jp * 64, a20.to_vector<int32_t>(0));
                    aie::store_v(g_S + (jp + 1) * 64, a11.to_vector<int32_t>(0));
                    aie::store_v(g_S + 256 + (jp + 1) * 64, a21.to_vector<int32_t>(0));
                }
                c_mac = aie::tile::current().cycles() - c_s0;
                // Per channel, 32 lanes at a time (magika_ref.py rsqrt_fixed, all srs round half up):
                //   M = (S1 + 2) >> 2, W = round((512 S2 - S1^2 + E) / 2) normalised into [2^29, 2^31) by 4^s,
                //   x = W >> 15, Y = guess(x) + 2 Newton steps ~ 2^23 / sqrt(x), R = round(Y 2^s / 8) ~ 2^28 / sqrt(..)
                int32_t *const g_M32 = g_S + 768, *const g_R32 = g_S + 512;
                aie::vector<int32_t, 32> vmax = aie::zeros<int32_t, 32>();
                aie::accum<acc64, 32> aE;
                aE.from_vector(aie::broadcast<int32_t, 32>((int)E), 0);
                for (int c = 0; c < 256; c += 32) {
                    const aie::vector<int32_t, 32> S1 = aie::load_v<32>(g_S + c), S2 = aie::load_v<32>(g_S + 256 + c);
                    aie::store_v(g_M32 + c, aie::downshift(aie::add(S1, 2), 2));
                    aie::accum<acc64, 32> a;
                    a.from_vector(S2, 9);
                    a = aie::add(aie::msc(a, S1, S1), aE);
                    aie::vector<int32_t, 32> W = a.to_vector<int32_t>(1), p = aie::broadcast<int32_t, 32>(1); // p = 2^s
                    {
                        const auto m = aie::lt(W, 1 << 15);
                        W = aie::select(W, aie::upshift(W, 16), m), p = aie::select(p, aie::upshift(p, 8), m);
                    }
                    {
                        const auto m = aie::lt(W, 1 << 23);
                        W = aie::select(W, aie::upshift(W, 8), m), p = aie::select(p, aie::upshift(p, 4), m);
                    }
                    {
                        const auto m = aie::lt(W, 1 << 27);
                        W = aie::select(W, aie::upshift(W, 4), m), p = aie::select(p, aie::upshift(p, 2), m);
                    }
                    {
                        const auto m = aie::lt(W, 1 << 29);
                        W = aie::select(W, aie::upshift(W, 2), m), p = aie::select(p, aie::upshift(p, 1), m);
                    }
                    const aie::vector<int32_t, 32> x = aie::downshift(W, 15);
                    const aie::vector<int32_t, 32> g1 = aie::sub(
                        aie::broadcast<int32_t, 32>(65536),
                        aie::mul(aie::sub(x, 16384), aie::broadcast<int32_t, 32>(19195)).to_vector<int32_t>(14));
                    const aie::vector<int32_t, 32> g2 = aie::sub(
                        aie::broadcast<int32_t, 32>(46341),
                        aie::mul(aie::sub(x, 32768), aie::broadcast<int32_t, 32>(13573)).to_vector<int32_t>(15));
                    aie::vector<int32_t, 32> Y = aie::select(g2, g1, aie::lt(x, 32768));
                    for (int it = 0; it < 2; it++) {
                        const aie::vector<int32_t, 32> t = aie::mul(x, Y).to_vector<int32_t>(16);
                        const aie::vector<int32_t, 32> u = aie::mul(t, Y).to_vector<int32_t>(14);
                        Y = aie::mul(Y, aie::sub(aie::broadcast<int32_t, 32>(196608), u)).to_vector<int32_t>(17);
                    }
                    const aie::vector<int32_t, 32> R = aie::mul(Y, p).to_vector<int32_t>(3);
                    aie::store_v(g_R32 + c, R);
                    vmax = aie::max(vmax, R);
                }
                const int Rmax = aie::reduce_max(vmax);
                int kk = 0; // per-file shift: int16 multipliers R16 = round(R / 2^kk)
                while (((Rmax + ((1 << kk) >> 1)) >> kk) > 32767)
                    kk++;
                c_rsq = aie::tile::current().cycles() - c_s0;
                for (int c = 0; c < 256; c += 32) {
                    aie::accum<acc64, 32> r;
                    r.from_vector(aie::load_v<32>(g_R32 + c), 0);
                    const aie::vector<int32_t, 32> r16 = r.to_vector<int32_t>(kk);
                    aie::store_v(g_R + c, r.to_vector<int16_t>(kk));
                    // -MRp = -round(M R16 / 128)
                    aie::store_v(g_N + c, aie::neg(aie::mul(aie::load_v<32>(g_M32 + c), r16).to_vector<int32_t>(7)));
                }
                zsh = 9 - kk; // z = sat16((t R16 - MRp + 2^(zsh - 1)) >> zsh)
            }
            c_stats = aie::tile::current().cycles() - c_s0;
#endif
        }
#if defined(__chess__)
        // generate one round (positions s0 .. s0 + 23) into g_rb
        auto gen_round = [&](const int s0) {
            // ---- generate the round: rows (positions) s0 .. s0 + 23 (20 used), 256 channels ----
            // per (row group, channel group j): 8 rows (positions) of 64 channels,
            // z = sat16((t R16 - MRp) >> (9 - k)), x = sat8((z G[p] + B[p]) >> 20) (B as 16384 Bh + Bl: exact),
            // then an in-register 8 x 8 transpose of 8-byte blocks into the mmul A tiles.
            for (int q = 0; q < 12; q++)
                chess_prepare_for_pipelining chess_loop_range(12, 12) {
                    const int j = q & 3, pb = s0 + 8 * (q >> 2); // channel group j, rows pb .. pb + 7
                    aie::accum<acc32, 64> Nj; // -MRp of the 64 channels, the accumulator start of every row
                    Nj.from_vector(aie::load_v<64>(g_N + j * 64), 0);
                    const aie::vector<int16_t, 64> Rj = aie::load_v<64>(g_R + j * 64);
                    const aie::vector<int16_t, 64> c1 = aie::broadcast<int16_t, 64>(1);
                    const aie::vector<int16_t, 64> c16k = aie::broadcast<int16_t, 64>(16384);
                    aie::vector<int8_t, 64> row[8];
                    const uint16_t *tp = g_toff + 4 * pb + j; // positions pb .. pb + 7 (<= 515: tables padded to 520)
                    const int16_t *gp = Gp + pb, *bhp = Bhp + pb, *blp = Blp + pb;
                    for (int i = 0; i < 8; i++)
                        chess_unroll_loop() {
                            const aie::vector<int8_t, 64> t8 = aie::load_v<64>(Tq + tp[4 * i]);
                            const aie::vector<int16_t, 64> z = aie::mac(Nj, t8, Rj).to_vector<int16_t>(zsh);
                            aie::accum<acc32, 64> ax = aie::mul(z, gp[i]);
                            ax = aie::mac(ax, c16k, bhp[i]);
                            ax = aie::mac(ax, c1, blp[i]);
                            row[i] = ax.to_vector<int8_t>(20);
                        }
                    // 8 x 8 transpose of 8-byte blocks (rows fed in bit-reversed order): tile k = rows 0..7 of
                    // channels 64 j + 8 k .. 64 j + 8 k + 7, stored at the tile's place in the round buffer.
                    const auto x0 = aie::interleave_zip(row[0], row[1], 8);
                    const auto x1 = aie::interleave_zip(row[4], row[5], 8);
                    const auto x2 = aie::interleave_zip(row[2], row[3], 8);
                    const auto x3 = aie::interleave_zip(row[6], row[7], 8);
                    const auto y00 = aie::interleave_zip(x0.first, x2.first, 16);
                    const auto y01 = aie::interleave_zip(x1.first, x3.first, 16);
                    const auto y10 = aie::interleave_zip(x0.second, x2.second, 16);
                    const auto y11 = aie::interleave_zip(x1.second, x3.second, 16);
                    const auto z0 = aie::interleave_zip(y00.first, y01.first, 32);
                    const auto z1 = aie::interleave_zip(y00.second, y01.second, 32);
                    const auto z2 = aie::interleave_zip(y10.first, y11.first, 32);
                    const auto z3 = aie::interleave_zip(y10.second, y11.second, 32);
                    int8_t *o = g_rb + q * 512; // = ((q >> 2) * 32 + 8 j) * 64: tiles of (row group, cb = 8 j + k)
                    aie::store_v(o + 0 * 64, z0.first);
                    aie::store_v(o + 1 * 64, z0.second);
                    aie::store_v(o + 2 * 64, z1.first);
                    aie::store_v(o + 3 * 64, z1.second);
                    aie::store_v(o + 4 * 64, z2.first);
                    aie::store_v(o + 5 * 64, z2.second);
                    aie::store_v(o + 6 * 64, z3.first);
                    aie::store_v(o + 7 * 64, z3.second);
                }
        };
#endif
        for (int s = 0; s < MK_NS; s++) {
            // 16 output channels as mmul B tiles [nb 2][cb 32][t 5][8 k][8 n] (host-packed)
            const int8_t *w =
                aie::load_buffer(wb, {(pn * MK_NF + f) * (MK_NS + 1) + 1 + s, 0}, {1, MK_WS}, {.depth = 1});
#if defined(__chess__)
            alignas(64) int32_t g_mx[2 * 64], g_mn[2 * 64]; // running max / min of the accumulator tiles (stack)
            for (int nb = 0; nb < 2; nb++) {
                aie::store_v(g_mx + nb * 64, aie::broadcast<int32_t, 64>(-2147483647 - 1));
                aie::store_v(g_mn + nb * 64, aie::broadcast<int32_t, 64>(2147483647));
            }
            for (int b = 0; b < MK_RPF; b++) {
                const int s0 = row0 + 16 * b < 492 ? row0 + 16 * b : 492; // last round of the last row: 492..507
                const unsigned long long c_g0 = aie::tile::current().cycles();
                if (b > 0 || s == 0) // round 0 of slabs 1.. was generated while this slab's weights streamed in
                    gen_round(s0);
                const unsigned long long c_g1 = aie::tile::current().cycles();
                c_gen += c_g1 - c_g0;
                // ---- conv: 16 positions x 16 channels x K 1280 ----
                {
                    MM c00(zero), c01(zero), c10(zero), c11(zero);
                    const int8_t *__restrict pb0 = w; // B tile (nb, cb, t) at ((nb * 32 + cb) * 5 + t) * 64
                    const int8_t *__restrict pb1 = w + 160 * 64;
                    const int8_t *__restrict pa = g_rb;
                    for (int cb = 0; cb < 32; cb++)
                        chess_prepare_for_pipelining chess_loop_range(32, 32) {
                            const aie::vector<int8_t, 64> r0 = aie::load_v<64>(pa);
                            const aie::vector<int8_t, 64> r1 = aie::load_v<64>(pa + 32 * 64);
                            const aie::vector<int8_t, 64> r2 = aie::load_v<64>(pa + 64 * 64);
                            for (int t = 0; t < 5; t++)
                                chess_unroll_loop() {
                                    const aie::vector<int8_t, 64> a0 = aie::shuffle_down_fill(r0, r1, 8 * t);
                                    const aie::vector<int8_t, 64> a1 = aie::shuffle_down_fill(r1, r2, 8 * t);
                                    const aie::vector<int8_t, 64> b0 = aie::load_v<64>(pb0 + t * 64);
                                    const aie::vector<int8_t, 64> b1 = aie::load_v<64>(pb1 + t * 64);
                                    c00.mac(a0, b0);
                                    c01.mac(a0, b1);
                                    c10.mac(a1, b0);
                                    c11.mac(a1, b1);
                                }
                            pa += 64;
                            pb0 += 5 * 64;
                            pb1 += 5 * 64;
                        }
                    const aie::vector<int32_t, 64> v00 = c00.to_vector<int32_t>(0), v10 = c10.to_vector<int32_t>(0);
                    const aie::vector<int32_t, 64> v01 = c01.to_vector<int32_t>(0), v11 = c11.to_vector<int32_t>(0);
                    aie::store_v(g_mx, aie::max(aie::load_v<64>(g_mx), aie::max(v00, v10)));
                    aie::store_v(g_mn, aie::min(aie::load_v<64>(g_mn), aie::min(v00, v10)));
                    aie::store_v(g_mx + 64, aie::max(aie::load_v<64>(g_mx + 64), aie::max(v01, v11)));
                    aie::store_v(g_mn + 64, aie::min(aie::load_v<64>(g_mn + 64), aie::min(v01, v11)));
                }
                c_conv += aie::tile::current().cycles() - c_g1;
            }
            int32_t *yo = (int32_t *)y + s * 32;
            for (int nb = 0; nb < 2; nb++) { // reduce the 8 rows (positions) of each 8x8 tile
                const aie::vector<int32_t, 64> vmx = aie::load_v<64>(g_mx + nb * 64),
                                               vmn = aie::load_v<64>(g_mn + nb * 64);
                const aie::vector<int32_t, 32> a32 = aie::max(vmx.extract<32>(0), vmx.extract<32>(1));
                const aie::vector<int32_t, 16> a16 = aie::max(a32.extract<16>(0), a32.extract<16>(1));
                aie::store_v(yo + nb * 8, aie::max(a16.extract<8>(0), a16.extract<8>(1)));
                const aie::vector<int32_t, 32> i32 = aie::min(vmn.extract<32>(0), vmn.extract<32>(1));
                const aie::vector<int32_t, 16> i16 = aie::min(i32.extract<16>(0), i32.extract<16>(1));
                aie::store_v(yo + 16 + nb * 8, aie::min(i16.extract<8>(0), i16.extract<8>(1)));
            }
#else
            // x86 trace: the operand reads (bounds-checked by the emulation), no compute.
            (void)aie::load_unaligned_v<64>(w + 319 * 64, 32);
            (void)aie::load_unaligned_v<64>(tbl + 256 * 64, 32);
#endif
            aie::release(wb);
#if defined(__chess__)
            if (s + 1 < MK_NS) { // overlap the next slab's DMA with its first round's generation
                const unsigned long long c_g0 = aie::tile::current().cycles();
                gen_round(row0);
                c_gen += aie::tile::current().cycles() - c_g0;
            }
#endif
        }
#if defined(__chess__)
        if (h == 1) {
            int32_t *yo = (int32_t *)yb + MK_NS * 64;
            const unsigned long long t1 = aie::tile::current().cycles();
            yo[0] = (int32_t)(t0 & 0xffffffffu);
            yo[1] = (int32_t)(t0 >> 32);
            yo[2] = (int32_t)(t1 & 0xffffffffu);
            yo[3] = (int32_t)(t1 >> 32);
            yo[4] = (int32_t)c_stats; // per-file phase cycles of this core (profiling)
            yo[5] = (int32_t)c_gen;
            yo[6] = (int32_t)c_conv;
            yo[7] = (int32_t)(c_mac | (c_rsq << 16)); // stats split (cycles from its start): after the sums, the rsqrt
        }
#else
        if (h == 1)
            for (int i = 0; i < MK_OB; i++)
                yb[i] = 0;
#endif
        }
        aie::commit(yc);
    }
    aie::release(tb);
}

// ---------------------------------------------------------------------------------------------
// Host
// ---------------------------------------------------------------------------------------------
#define MK_NCORE (MK_MR * MK_MC)
#define MK_WBYTES ((size_t)MK_MC * MK_NF * (MK_NS + 1) * MK_WS)
#define MK_YBYTES ((size_t)MK_MR * (MK_NF / 2) * MK_MC * MK_OB)
#ifndef MK_E2E_LAUNCHES
#define MK_E2E_LAUNCHES 40 // timed steady-state launches of the E2E pipeline (files cycle through the test set)
#endif

static void magika_launch(int8_t *Wb, int8_t *Tb, int8_t *Y) {
    // REQUIRED for the control-packet path on AIE2PS (see src/aietensorop/conv2dstem/conv2dstem_vec.cc): without it
    // the kernel ELF goes one access per BD + TLAST (~8.5 ms here) and control_plan_shim_bd_ctrl stays on MMIO.
    __Runtime_ctrl_high_throughput_enable(1);
    __Runtime_ctrl_pmap_enable(0);
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({2, 2 + MK_MC, 0, 6}, MK_MR, MK_MC); // col 2 = control spine
    magika_conv<<<mesh>>>(Wb, Tb, Y);
}

// One file's results in a Y buffer: core (pm, pn), file slot f (two files per output block).
static inline const int32_t *mk_yblk(const int8_t *Y, int pm, int pn, int f) {
    return (const int32_t *)(Y + ((size_t)(pm * MK_NF / 2 + f / 2) * MK_MC + pn) * MK_OB) + (f & 1) * MK_NS * 32;
}
// max / min over the mesh rows -> mm[0..511] max, mm[512..1023] min (channel = (pn * MK_NS + s) * 16 + n)
static void mk_combine(const int8_t *Y, int f, int32_t *mm) {
    for (int pn = 0; pn < MK_MC; pn++)
        for (int s = 0; s < MK_NS; s++) {
            int32_t *mx = mm + (pn * MK_NS + s) * 16, *mn = mm + MKH_NOUT + (pn * MK_NS + s) * 16;
            const int32_t *o = mk_yblk(Y, 0, pn, f) + s * 32;
#if defined(__aarch64__)
            int32x4_t a0 = vld1q_s32(o), a1 = vld1q_s32(o + 4), a2 = vld1q_s32(o + 8), a3 = vld1q_s32(o + 12);
            int32x4_t i0 = vld1q_s32(o + 16), i1 = vld1q_s32(o + 20), i2 = vld1q_s32(o + 24), i3 = vld1q_s32(o + 28);
            for (int pm = 1; pm < MK_MR; pm++) {
                const int32_t *q = mk_yblk(Y, pm, pn, f) + s * 32;
                a0 = vmaxq_s32(a0, vld1q_s32(q)), a1 = vmaxq_s32(a1, vld1q_s32(q + 4));
                a2 = vmaxq_s32(a2, vld1q_s32(q + 8)), a3 = vmaxq_s32(a3, vld1q_s32(q + 12));
                i0 = vminq_s32(i0, vld1q_s32(q + 16)), i1 = vminq_s32(i1, vld1q_s32(q + 20));
                i2 = vminq_s32(i2, vld1q_s32(q + 24)), i3 = vminq_s32(i3, vld1q_s32(q + 28));
            }
            vst1q_s32(mx, a0), vst1q_s32(mx + 4, a1), vst1q_s32(mx + 8, a2), vst1q_s32(mx + 12, a3);
            vst1q_s32(mn, i0), vst1q_s32(mn + 4, i1), vst1q_s32(mn + 8, i2), vst1q_s32(mn + 12, i3);
#else
            for (int n = 0; n < 16; n++) {
                mx[n] = o[n];
                mn[n] = o[16 + n];
                for (int pm = 1; pm < MK_MR; pm++) {
                    const int32_t *q = mk_yblk(Y, pm, pn, f) + s * 32;
                    mx[n] = q[n] > mx[n] ? q[n] : mx[n];
                    mn[n] = q[16 + n] < mn[n] ? q[16 + n] : mn[n];
                }
            }
#endif
        }
}
// Write file fi's ids block into file slot f's ids block of every mesh column.
static void mk_pack_slot(int8_t *Wb, int f, int fi) {
    for (int pn = 0; pn < MK_MC; pn++)
        mk_pack_ids(mkd_feat + fi * 2048, Wb + (size_t)(pn * MK_NF + f) * (MK_NS + 1) * MK_WS);
}
static unsigned long long mk_aie_cycles(const int8_t *Y, unsigned long long *cmin) { // slowest core of a launch
    unsigned long long cmax = 0, lo = ~0ull;
    for (int pm = 0; pm < MK_MR; pm++)
        for (int pn = 0; pn < MK_MC; pn++) {
            const int32_t *o = mk_yblk(Y, pm, pn, MK_NF - 2) + MK_NS * 64; // stamps of the last block
            const unsigned long long a = (unsigned)o[0] | ((unsigned long long)(unsigned)o[1] << 32);
            const unsigned long long b = (unsigned)o[2] | ((unsigned long long)(unsigned)o[3] << 32);
            cmax = b - a > cmax ? b - a : cmax;
            lo = b - a < lo ? b - a : lo;
        }
    if (cmin)
        *cmin = lo;
    return cmax;
}

// ---- E2E pipeline state: while launch k runs, the wait hook packs launch k+1's ids and runs launch k-1's tail ----
static struct {
    int8_t *Wb[2], *Y[2];
    int pack_buf, pack_base, pack_next; // pack: slots [pack_next, MK_NF) of buffer pack_buf, files from pack_base
    int tail_buf, tail_base, tail_next; // tail: slots [tail_next, MK_NF) of Y[tail_buf], files from tail_base
    long labels_ok, labels_n, maxmin_bad;
    double hook_calls;
} g_pipe;
static int32_t g_maxmin_ref[MKD_NFILES][2 * MKH_NOUT]; // the correctness pass's AIE output, to recheck the timed pass
static int mk_pipe_step(void) {                        // one file of host work; returns 1 when nothing is left
    if (g_pipe.pack_next < MK_NF) {
        mk_pack_slot(g_pipe.Wb[g_pipe.pack_buf], g_pipe.pack_next, (g_pipe.pack_base + g_pipe.pack_next) % MKD_NFILES);
        g_pipe.pack_next++;
        return 0;
    }
    if (g_pipe.tail_next < MK_NF) {
        static int32_t mm[2 * MKH_NOUT] __attribute__((aligned(64)));
        const int fi = (g_pipe.tail_base + g_pipe.tail_next) % MKD_NFILES;
        mk_combine(g_pipe.Y[g_pipe.tail_buf], g_pipe.tail_next, mm);
        float score;
        const int lab = mk_tail_fast(mm, &score);
        g_pipe.labels_ok += lab == mkd_ref_label[fi];
        g_pipe.labels_n++;
        g_pipe.maxmin_bad += memcmp(mm, g_maxmin_ref[fi], sizeof(mm)) != 0;
        g_pipe.tail_next++;
        return g_pipe.tail_next >= MK_NF && g_pipe.pack_next >= MK_NF;
    }
    return 1;
}
static XTime g_launch_t0;
static int mk_wait_hook(void *) {
    // The hook is also polled while the launch configures the array (ELF ack, shim BD batch): host work there would
    // delay the cores' start, so wait until the launch has been running for 0.2 ms.
    XTime now;
    XTime_GetTime(&now);
    if (mk_ms(g_launch_t0, now) < 0.2)
        return 0;
    g_pipe.hook_calls++;
    return mk_pipe_step();
}

int main() {
    printf("=== magika standard_v3_3 on the AIE %dx%d mesh (prefix + Conv1D from raw byte ids), %d files, %d per "
           "launch ===\n",
           MK_MR, MK_MC, MKD_NFILES, MK_NF);
    for (int b = 0; b < 2; b++) {
        g_pipe.Wb[b] = (int8_t *)__Runtime_alloc_uncached(MK_WBYTES);
        g_pipe.Y[b] = (int8_t *)__Runtime_alloc_uncached(MK_YBYTES);
    }
    int8_t *Tb = (int8_t *)__Runtime_alloc_uncached(MK_TB);
    static int8_t slab[MK_WSL], xq[MKH_NPOS * MKH_NCH];
    static int32_t mm[MKH_NOUT * 2] __attribute__((aligned(64))), ref[MKH_NOUT * 2];
    for (int pn = 0; pn < MK_MC; pn++) // weights, once, in every file slot of both buffers
        for (int s = 0; s < MK_NS; s++) {
            mk_pack_slab16(mkd_wq, pn * MK_NS + s, slab);
            for (int b = 0; b < 2; b++)
                for (int f = 0; f < MK_NF; f++)
                    memcpy(g_pipe.Wb[b] + ((size_t)(pn * MK_NF + f) * (MK_NS + 1) + 1 + s) * MK_WS, slab, MK_WSL);
        }
    mk_pack_table(Tb);
    mk_tail_init(MKD_SX);

    // ---- 1. correctness pass over the 286 files (not timed): AIE max/min vs the ARM reference, labels ----
    long exact_files = 0, exact_vals = 0, bad_vals = 0, py_bad = 0, lab_ref = 0, lab_q = 0, lab_slow = 0, n_done = 0;
    double tail_ms = 0, sum_aie_ms = 0;
    int nl = 0;
    for (int base = 0; base < MKD_NFILES; base += MK_NF, nl++) {
        for (int f = 0; f < MK_NF; f++)
            mk_pack_slot(g_pipe.Wb[0], f, base + f < MKD_NFILES ? base + f : 0);
        XTime t0, t1;
        XTime_GetTime(&t0);
        magika_launch(g_pipe.Wb[0], Tb, g_pipe.Y[0]);
        XTime_GetTime(&t1);
        unsigned long long cmin;
        const unsigned long long cmax = mk_aie_cycles(g_pipe.Y[0], &cmin);
        const int32_t *ph = mk_yblk(g_pipe.Y[0], 0, 0, MK_NF - 2) + MK_NS * 64;
        printf("[magika] check launch %d: wall %.3f ms, AIE core cycles max %llu min %llu; core(0,0) last file: stats "
               "%d (sums done at %d, rsqrt at %d), generate %d, conv %d cycles\n",
               nl, mk_ms(t0, t1), cmax, cmin, ph[4], ph[7] & 0xffff, (ph[7] >> 16) & 0xffff, ph[5], ph[6]);
        sum_aie_ms += cmax / 1.0e6;
        for (int f = 0; f < MK_NF && base + f < MKD_NFILES; f++) {
            const int fi = base + f;
            mk_combine(g_pipe.Y[0], f, mm);
            memcpy(g_maxmin_ref[fi], mm, sizeof(mm));
            XTime h0, h1;
            XTime_GetTime(&h0);
            float score;
            const int lab = mk_tail_fast(mm, &score);
            XTime_GetTime(&h1);
            tail_ms += mk_ms(h0, h1);
            float s2;
            lab_slow += mk_tail(mm, MKD_SX, &s2) == lab;
            int pyb = 0;
            for (int i = 0; i < 2 * MKH_NOUT; i++)
                pyb += mm[i] != mkd_q_maxmin[fi * 2 * MKH_NOUT + i];
            py_bad += pyb;
            mk_fx_prefix(mkd_feat + fi * 2048, xq);
            mk_ref_maxmin(xq, mkd_wq, ref);
            int bad = 0;
            for (int i = 0; i < 2 * MKH_NOUT; i++)
                bad += mm[i] != ref[i];
            if (bad && fi < 2)
                for (int g = 0; g < 32; g++) {
                    int e = 0;
                    for (int n = 0; n < 16; n++)
                        e += (mm[g * 16 + n] != ref[g * 16 + n]) + (mm[512 + g * 16 + n] != ref[512 + g * 16 + n]);
                    printf("[magika] debug file %d slab %d: %d/32 wrong, aie max[0] %d ref %d min[0] %d ref %d\n", fi,
                           g, e, (int)mm[g * 16], (int)ref[g * 16], (int)mm[512 + g * 16], (int)ref[512 + g * 16]);
                }
            exact_files += bad == 0;
            exact_vals += 2 * MKH_NOUT - bad;
            bad_vals += bad;
            lab_ref += lab == mkd_ref_label[fi];
            lab_q += lab == mkd_q_label[fi];
            n_done++;
            printf("[magika] file %d label %s score %.3f | fp32 %s fixed-emu %s | aie-vs-armref mismatches %d, "
                   "vs-python %d [%s]\n",
                   fi, mkd_labels[lab], score, mkd_labels[mkd_ref_label[fi]], mkd_labels[mkd_q_label[fi]], bad, pyb,
                   mkd_group[fi]);
        }
    }
    printf("[magika] RESULT mesh %dx%d bit-exact files %ld/%ld (values %ld ok, %ld bad) vs ARM reference (fixed-point "
           "prefix + int8 conv); vs python fixed-point emulation %ld differing values\n",
           MK_MR, MK_MC, exact_files, n_done, exact_vals, bad_vals, py_bad);
    printf("[magika] RESULT mesh %dx%d top-1 agreement: vs fp32 reference %ld/%ld, vs fixed-point emulation %ld/%ld "
           "(NEON tail vs scalar tail: %ld/%ld same label)\n",
           MK_MR, MK_MC, lab_ref, n_done, lab_q, n_done, lab_slow, n_done);

    // ---- 2. E2E: steady-state pipeline, everything on the clock (ids packing, launches, AIE, tail) ----
    // Launch k runs on Wb[k % 2] / Y[k % 2]; during its wait the hook packs launch k+1 and runs launch k-1's tail.
    const int L = MK_E2E_LAUNCHES;
    unsigned long long ph0[5] = {0, 0, 0, 0, 0};
    {
        unsigned int n[4];
        __Runtime_phase_cycles(ph0, n);
        __Runtime_wait_io_cycles(&ph0[4], &n[0]);
    }
    double e2e_aie_ms = 0, e2e_launch_ms = 0, sync_ms = 0;
    XTime T0, T1;
    XTime_GetTime(&T0);
    g_pipe.pack_buf = 0, g_pipe.pack_base = 0, g_pipe.pack_next = 0; // the first batch is packed up front
    g_pipe.tail_next = MK_NF;
    while (!mk_pipe_step()) {
    }
    for (int k = 0; k < L; k++) {
        g_pipe.pack_next = k + 1 < L ? 0 : MK_NF;
        g_pipe.pack_buf = (k + 1) & 1, g_pipe.pack_base = (k + 1) * MK_NF;
        g_pipe.tail_next = k > 0 ? 0 : MK_NF;
        g_pipe.tail_buf = (k - 1) & 1, g_pipe.tail_base = (k - 1) * MK_NF;
        __Runtime_set_wait_hook(mk_wait_hook, 0);
        XTime a0, a1;
        XTime_GetTime(&a0);
        g_launch_t0 = a0;
        magika_launch(g_pipe.Wb[k & 1], Tb, g_pipe.Y[k & 1]);
        XTime_GetTime(&a1);
        __Runtime_set_wait_hook(0, 0);
        e2e_launch_ms += mk_ms(a0, a1);
        e2e_aie_ms += mk_aie_cycles(g_pipe.Y[k & 1], 0) / 1.0e6;
        XTime_GetTime(&a0);
        while (!mk_pipe_step()) { // host work the launch did not hide
        }
        XTime_GetTime(&a1);
        sync_ms += mk_ms(a0, a1);
    }
    g_pipe.pack_next = MK_NF; // drain: the last launch's tail
    g_pipe.tail_next = 0, g_pipe.tail_buf = (L - 1) & 1, g_pipe.tail_base = (L - 1) * MK_NF;
    while (!mk_pipe_step()) {
    }
    XTime_GetTime(&T1);
    const double wall_ms = mk_ms(T0, T1);
    const long nfiles = (long)L * MK_NF;
    const double fps = nfiles / (wall_ms * 1e-3);
    const double mac_file = 508.0 * 512.0 * 1280.0, peak = MK_NCORE * 512.0 * 1.0e9;
    unsigned long long ph1[5] = {0, 0, 0, 0, 0};
    {
        unsigned int n[4];
        __Runtime_phase_cycles(ph1, n);
        __Runtime_wait_io_cycles(&ph1[4], &n[0]);
    }
    printf(
        "[magika] E2E mesh %dx%d: %d launches x %d files in %.3f ms; per file: AIE core %.4f ms, launch wall %.4f ms "
        "(launch overhead %.4f ms), host work not hidden %.4f ms; NEON tail %.4f ms/file (measured in the check "
        "pass); hook calls %.0f; timed-pass labels vs fp32 %ld/%ld, AIE max/min differing from the check pass %ld\n",
        MK_MR, MK_MC, L, MK_NF, wall_ms, e2e_aie_ms / nfiles, e2e_launch_ms / nfiles,
        (e2e_launch_ms - e2e_aie_ms) / nfiles, sync_ms / nfiles, tail_ms / n_done, g_pipe.hook_calls, g_pipe.labels_ok,
        g_pipe.labels_n, g_pipe.maxmin_bad);
    printf("[magika] PERF mesh %dx%d AIE core time %.4f ms/file -> %.3f TMAC/s = %.2f%% of the %d-core peak "
           "(%d x 512 MAC/cycle x 1.0 GHz; real 332922880 MAC/file, prefix ops not counted)\n",
           MK_MR, MK_MC, e2e_aie_ms / nfiles, mac_file / (e2e_aie_ms / nfiles * 1e-3) / 1e12,
           100.0 * mac_file / (e2e_aie_ms / nfiles * 1e-3) / peak, MK_NCORE, MK_NCORE);
    {
        const char *nm[5] = {"kload", "bdcfg", "coreen", "startio", "wait_io"};
        for (int i = 0; i < 5; i++)
            printf("[magika] PHASE %-7s %12.0f A78 PMU cycles/launch\n", nm[i], (double)(ph1[i] - ph0[i]) / L);
    }
    mk_print_launch_diag(nl + L);
    printf("[magika] E2E_GOAL mesh=%dx%d files/s=%.0f e2e_pct_%dx%d_peak=%.2f%% (wall incl. host pack+launch+AIE+tail, "
           "steady, %ld files)\n",
           MK_MR, MK_MC, fps, MK_MR, MK_MC, 100.0 * fps * mac_file / peak, nfiles);
    return 0;
}
