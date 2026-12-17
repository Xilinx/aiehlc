/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * magika standard_v3_3, "method A" (MK_METHOD_A=1 in build_mesh.sh): the prefix as its OWN AIE pass.
 *   launch 1, magika_prefix: each core turns whole files' byte ids into the int8 activations, ONCE per file
 *            (the fixed-point prefix of magika_conv.cc, magika_ref.py prefix_fixed_q), written to DDR in exactly
 *            the round layout magika_conv_hp.cc reads: [file][round 32][cb 32][24 rows][8 channels];
 *   launch 2, magika_conv: the MK_PREFIX_HOST conv (magika_conv_hp.cc), reading those activations from DDR.
 * The A78s only pack the byte ids and run the tail. README.md in this directory.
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
#include "magika_smp.h"
// ================================================================================================================
// The A78 cores (the launching core + up to 6 workers, magika_smp.h) run the prefix (NEON, magika_ref.py
// prefix_host_q) straight into the AIE input rounds, and the tail. The AIE runs the conv of c442c8a3: each core holds
// ONE resident 32-channel weight slab per launch (column pn: slab MK_MC L + pn of launch L), so a batch of
// MK_MR x 31 files takes 16 / MK_MC launches that all re-read the same activation buffer. Mesh row pm takes 31 files:
// 31 x 32 rounds = 992 per core and launch, one shim BD walk.
// ================================================================================================================
#ifndef MK_MR
#define MK_MR 2
#endif
#ifndef MK_MC
#define MK_MC 4
#endif
#define MH_FR 31
#define MH_RB 6144
// MH_SC: output channels per core and launch (32; 16 when 512 / MK_MC < 32, i.e. 32 mesh columns)
#define MH_SC (32 - 16 * (MK_MC / 32))
#define MH_WS (MH_SC * 1280)
#define MH_OB (MH_SC * 8 + 32)
// MH_YCOL: the output gathers per mesh COLUMN (4 cores) instead of per row (MK_MC cores). A packet-switched gather
// takes a run of consecutive packet ids, one per core; with the control plane's id 16 reserved no run of 16 is
// left (4x16), so past 8 columns each column gathers its rows: y[pn][pm * 31 + f][MH_OB]
// (the port shape is read by a text evaluator that takes + - * / but no #if: MH_YCOL is 1 for 16 .. 47 columns)
#define MH_YCOL ((MK_MC / 16 + 1) / 2)
#define MH_YR (MH_YCOL * MK_MC + (1 - MH_YCOL) * MK_MR * MH_FR)
#define MH_YC (MH_YCOL * MK_MR * MH_FR * MH_OB + (1 - MH_YCOL) * MK_MC * MH_OB)
#if MK_MC >= 16
#define MH_YAT(pm, f, pn) {pn, ((pm) * MH_FR + (f)) * MH_OB}
#else
#define MH_YAT(pm, f, pn) {(pm) * MH_FR + (f), (pn) * MH_OB}
#endif

// ---- launch 1: the prefix pass ----
// MA_F files per core and launch (the output walk takes <= 64 blocks per core: 32 rounds per file);
// MA_IB: a file's ids block, its 2048 tokens + 32 padding tokens as uint16 Tq row offsets (token x 64);
// MA_TB: resident table Tq[257][64] | G, Bh, Bl [520] int16 | E | rsqrt knots (20416 B) + the core's scratch.
// ib: column broadcast, block (pn, f) = the ids of mesh column pn's MK_MR files f (row pm uses its own);
// xo: per mesh column, [pm][f][round 32][6144]: slot pn * MK_MR * MA_F + pm * MA_F + f of the activation buffer.
#ifndef MA_PREFIX_ONLY
#define MA_PREFIX_ONLY 0
#endif
#ifndef MA_F
#define MA_F (2 - (MK_MC / 16 + 1) / 2)
#endif
#define MA_IB 4160
#define MA_TB 26048 // 20416 + scratch: S1 | S2 | R32 | M32 (4 KB), -MRp (1 KB), R16 (512 B)
#define MA_NP (MK_MR * MK_MC * MA_F)
__global__ void
magika_prefix(aie::port<input_window_int8 *, aie::IFM, aie::shape<1, MA_TB>> tb,
              aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<MK_MC * MA_F, MK_MR * MA_IB>> ib,
              aie::port<output_window_int8 *, aie::OFM, aie::shape<MK_MC, MK_MR * MA_F * 32 * 6144>> xo) {
    const int pm = aie::program_id(0);
    const int pn = aie::program_id(1);
    const int8_t *tbl = aie::load_buffer(tb, {0, 0}, {1, MA_TB}, {.resident = true});
#if defined(__chess__)
    aie::set_rounding(aie::rounding_mode::positive_inf); // srs = round half up, as the reference
    aie::set_saturation(aie::saturation_mode::saturate);
    const aie::accum<acc32, 64> zero = aie::zeros<acc32, 64>();
    const unsigned long long t0 = aie::tile::current().cycles();
    int32_t *const g_S = (int32_t *)((int8_t *)tbl + 20416); // S1[256] | S2[256] | R32[256] | M32[256]
    int32_t *const g_N = (int32_t *)((int8_t *)tbl + 24512); // per channel: -MRp
    int16_t *const g_R = (int16_t *)((int8_t *)tbl + 25536); // per channel: R16
    const int8_t *Tq = tbl;
    const int16_t *Gp = (const int16_t *)(tbl + 257 * 64);
    const int16_t *Bhp = (const int16_t *)(tbl + 257 * 64 + 1040);
    const int16_t *Blp = (const int16_t *)(tbl + 257 * 64 + 2080);
    const unsigned E = (unsigned)((const int32_t *)(tbl + 257 * 64 + 3120))[0];
    const unsigned *rstab = (const unsigned *)(tbl + 257 * 64 + 3120 + 64);
    (void)rstab;
#endif
    for (int f = 0; f < MA_F; f++) {
        const int8_t *idb = aie::load_buffer(ib, {pn * MA_F + f, 0}, {1, MK_MR * MA_IB}, {.depth = 1});
#if defined(__chess__)
        const uint16_t *toff = (const uint16_t *)(idb + pm * MA_IB);
        int zsh = 9;
        { // ---- LayerNorm_0 statistics: channel c = 64 j + d over the 512 positions ----
            const aie::vector<int8_t, 64> one = aie::broadcast<int8_t, 64>(1);
            for (int jp = 0; jp < 4; jp += 2) {
                aie::accum<acc32, 64> a10 = zero, a20 = zero, a11 = zero, a21 = zero;
                for (int p = 0; p < 512; p++)
                    chess_prepare_for_pipelining chess_loop_range(512, 512) {
                        const aie::vector<int8_t, 64> t0v = aie::load_v<64>(Tq + toff[4 * p + jp]);
                        const aie::vector<int8_t, 64> t1v = aie::load_v<64>(Tq + toff[4 * p + jp + 1]);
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
                const aie::vector<int32_t, 32> g1 =
                    aie::sub(aie::broadcast<int32_t, 32>(65536),
                             aie::mul(aie::sub(x, 16384), aie::broadcast<int32_t, 32>(19195)).to_vector<int32_t>(14));
                const aie::vector<int32_t, 32> g2 =
                    aie::sub(aie::broadcast<int32_t, 32>(46341),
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

        auto gen_round = [&](const int s0, int8_t *const ry) {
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
                    const uint16_t *tp = toff + 4 * pb + j; // positions pb .. pb + 7 (<= 515: tables padded to 520)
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
                    // tile (row group q >> 2, cb = 8 j + k) at cb * 192 + (q >> 2) * 64: the conv's [cb][24 rows][8 ch]
                    int8_t *o = ry + (8 * j) * 192 + (q >> 2) * 64;
                    aie::store_v(o + 0 * 192, z0.first);
                    aie::store_v(o + 1 * 192, z0.second);
                    aie::store_v(o + 2 * 192, z1.first);
                    aie::store_v(o + 3 * 192, z1.second);
                    aie::store_v(o + 4 * 192, z2.first);
                    aie::store_v(o + 5 * 192, z2.second);
                    aie::store_v(o + 6 * 192, z3.first);
                    aie::store_v(o + 7 * 192, z3.second);
                }
        };
#endif
        for (int b = 0; b < 32; b++) {
            int8_t *y = aie::store_buffer(xo, {pn, ((pm * MA_F + f) * 32 + b) * 6144}, {1, 6144});
#if defined(__chess__)
            gen_round(16 * b < 492 ? 16 * b : 492, y);
            if (f == MA_F - 1 && b == 31) { // cycle stamps in cb 0, rows 20..23 (no conv output depends on them)
                const unsigned long long t1 = aie::tile::current().cycles();
                int32_t *st = (int32_t *)(y + 160);
                st[0] = (int32_t)(t0 & 0xffffffffu), st[1] = (int32_t)(t0 >> 32);
                st[2] = (int32_t)(t1 & 0xffffffffu), st[3] = (int32_t)(t1 >> 32);
            }
#else
            (void)aie::load_unaligned_v<64>(idb + MK_MR * MA_IB - 64, 32);
            for (int i = 0; i < 6144; i++)
                y[i] = 0;
#endif
            aie::commit(xo);
        }
        aie::release(ib);
    }
    aie::release(tb);
}

#if !MA_PREFIX_ONLY // MA_PREFIX_ONLY=1: the prefix pass alone (no conv kernel in the build)
__global__ void magika_conv(aie::port<input_window_int8 *, aie::IFM, aie::shape<MK_MR * MH_FR * 32, MH_RB>> xa,
                            aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<MK_MC, MH_WS>> wb,
                            aie::port<output_window_int8 *, aie::OFM, aie::shape<MH_YR, MH_YC>> yc) {
    const int pm = aie::program_id(0); // mesh row: which files
    const int pn = aie::program_id(1); // mesh col: which slab of the launch's MK_MC
    // This launch's slab: 32 output channels as mmul B tiles [nb 4][cb 32][t 5][8 k][8 n] (host-packed), resident.
    const int8_t *w = aie::load_buffer(wb, {pn, 0}, {1, MH_WS}, {.resident = true});
#if defined(__chess__)
    using MM = aie::mmul<8, 8, 8, int8_t, int8_t>;
    const aie::accum<acc32, 64> zero = aie::zeros<acc32, 64>();
    const unsigned long long t0 = aie::tile::current().cycles();
#endif
    for (int f = 0; f < MH_FR; f++) {
#if defined(__chess__)
        aie::vector<int32_t, 64> vmax[4], vmin[4];
        for (int nb = 0; nb < MH_SC / 8; nb++) {
            vmax[nb] = aie::broadcast<int32_t, 64>(-2147483647 - 1);
            vmin[nb] = aie::broadcast<int32_t, 64>(2147483647);
        }
#endif
        for (int b = 0; b < 32; b++) {
            // 20 input rows -> 16 output positions: channel block cb = 24 rows x 8 B at cb * 192.
            const int8_t *x = aie::load_buffer(xa, {(pm * MH_FR + f) * 32 + b, 0}, {1, MH_RB}, {.depth = 2});
#if defined(__chess__)
            for (int nh = 0; nh < MH_SC / 16; nh++) { // output channels 16 nh .. 16 nh + 15: N-blocks 2 nh, 2 nh + 1
                MM c00(zero), c01(zero), c10(zero), c11(zero);
                const int8_t *__restrict pb0 =
                    w + nh * 2 * 160 * 64; // B tile (nb, cb, t) at ((nb * 32 + cb) * 5 + t) * 64
                const int8_t *__restrict pb1 = pb0 + 160 * 64;
                const int8_t *__restrict pa = x;
                for (int cb = 0; cb < 32; cb++)
                    chess_prepare_for_pipelining chess_loop_range(32, 32) {
                        const aie::vector<int8_t, 64> r0 = aie::load_v<64>(pa);
                        const aie::vector<int8_t, 64> r1 = aie::load_v<64>(pa + 64);
                        const aie::vector<int8_t, 64> r2 = aie::load_v<64>(pa + 128);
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
                        pa += 192;
                        pb0 += 5 * 64;
                        pb1 += 5 * 64;
                    }
                const aie::vector<int32_t, 64> v00 = c00.to_vector<int32_t>(0), v10 = c10.to_vector<int32_t>(0);
                const aie::vector<int32_t, 64> v01 = c01.to_vector<int32_t>(0), v11 = c11.to_vector<int32_t>(0);
                vmax[2 * nh] = aie::max(vmax[2 * nh], aie::max(v00, v10));
                vmin[2 * nh] = aie::min(vmin[2 * nh], aie::min(v00, v10));
                vmax[2 * nh + 1] = aie::max(vmax[2 * nh + 1], aie::max(v01, v11));
                vmin[2 * nh + 1] = aie::min(vmin[2 * nh + 1], aie::min(v01, v11));
            }
#else
            for (int cb = 0; cb < 32; cb += 31) {
                (void)aie::load_unaligned_v<64>(x + cb * 192, 32);
                (void)aie::load_unaligned_v<64>(x + cb * 192 + 128, 32);
                (void)aie::load_unaligned_v<64>(w + (((MH_SC / 8 - 1) * 32 + cb) * 5 + 4) * 64, 32);
            }
#endif
            aie::release(xa);
        }
        int8_t *y = aie::store_buffer(yc, MH_YAT(pm, f, pn), {1, MH_OB});
#if defined(__chess__)
        int32_t *yo = (int32_t *)y;
        for (int nb = 0; nb < MH_SC / 8; nb++) { // reduce the 8 rows (positions) of each 8x8 tile
            const aie::vector<int32_t, 32> a32 = aie::max(vmax[nb].extract<32>(0), vmax[nb].extract<32>(1));
            const aie::vector<int32_t, 16> a16 = aie::max(a32.extract<16>(0), a32.extract<16>(1));
            aie::store_v(yo + nb * 8, aie::max(a16.extract<8>(0), a16.extract<8>(1)));
            const aie::vector<int32_t, 32> i32 = aie::min(vmin[nb].extract<32>(0), vmin[nb].extract<32>(1));
            const aie::vector<int32_t, 16> i16 = aie::min(i32.extract<16>(0), i32.extract<16>(1));
            aie::store_v(yo + MH_SC + nb * 8, aie::min(i16.extract<8>(0), i16.extract<8>(1)));
        }
        const unsigned long long t1 = aie::tile::current().cycles();
        yo[2 * MH_SC] = (int32_t)(t0 & 0xffffffffu);
        yo[2 * MH_SC + 1] = (int32_t)(t0 >> 32);
        yo[2 * MH_SC + 2] = (int32_t)(t1 & 0xffffffffu);
        yo[2 * MH_SC + 3] = (int32_t)(t1 >> 32);
        yo[2 * MH_SC + 4] = yo[2 * MH_SC + 5] = yo[2 * MH_SC + 6] = yo[2 * MH_SC + 7] = 0;
#else
        for (int i = 0; i < MH_OB; i++)
            y[i] = 0;
#endif
        aie::commit(yc);
    }
    aie::release(wb);
}

#endif // !MA_PREFIX_ONLY
// ---------------------------------------------------------------------------------------------
// Host
// ---------------------------------------------------------------------------------------------
#define MH_NB (MK_MR * MH_FR) // files per batch
#define MH_NS (512 / MH_SC)   // weight slabs
#define MH_NL (MH_NS / MK_MC) // launches per batch
#define MH_XBYTES ((size_t)MK_MR * MH_FR * 32 * MH_RB)
#define MH_YBYTES ((size_t)MK_MR * MH_FR * MK_MC * MH_OB)
// byte offset of core (pm, pn)'s record for its file f in a launch's output
#if MK_MC >= 16
#define MH_YOFF(pm, f, pn) (((size_t)(pn) * MK_MR * MH_FR + (pm) * MH_FR + (f)) * MH_OB)
#else
#define MH_YOFF(pm, f, pn) (((size_t)((pm) * MH_FR + (f)) * MK_MC + (pn)) * MH_OB)
#endif
#ifndef MK_E2E_BATCHES
#define MK_E2E_BATCHES 40
#endif
#ifndef MK_HOST_CORES
#define MK_HOST_CORES 7 // the launching core + workers
#endif
static void magika_launch(int8_t *X, int8_t *W, int8_t *Y) {
    __Runtime_ctrl_high_throughput_enable(1); // REQUIRED for the control-packet path (see magika_conv.cc)
    __Runtime_ctrl_pmap_enable(0);
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({2, 2 + MK_MC, 0, 6}, MK_MR, MK_MC); // col 2 = control spine
#if MA_PREFIX_ONLY
    (void)mesh, (void)X, (void)W, (void)Y;
#else
    magika_conv<<<mesh>>>(X, W, Y);
#endif
}
// prefix launches per batch: MH_NB files in PL x MA_NP slots (the slots past MH_NB hold file 0, never read)
#define MA_PL ((MH_NB + MA_NP - 1) / MA_NP)
#define MA_XBYTES ((size_t)MA_PL * MA_NP * 32 * MH_RB)
#define MA_IBYTES ((size_t)MA_NP * MA_IB)
static void magika_launch_prefix(int8_t *T, int8_t *I, int8_t *X) {
    __Runtime_ctrl_high_throughput_enable(1);
    __Runtime_ctrl_pmap_enable(0);
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({2, 2 + MK_MC, 0, 6}, MK_MR, MK_MC);
    magika_prefix<<<mesh>>>(T, I, X);
}
// ids address of activation slot j (launch j / MA_NP; column pn, row pm, file f of that launch)
static int8_t *ma_ids_slot(int8_t *I, int j) {
    const int p = j / MA_NP, s = j % MA_NP, pn = s / (MK_MR * MA_F), r = s % (MK_MR * MA_F), pm = r / MA_F,
              f = r % MA_F;
    return I + (size_t)p * MA_IBYTES + ((size_t)(pn * MA_F + f) * MK_MR + pm) * MA_IB;
}
// the prefix pass's AIE core time of launch p: max over the cores of the stamps in its last round
static unsigned long long ma_prefix_cycles(const int8_t *X, int p) {
    unsigned long long cmax = 0;
    for (int pn = 0; pn < MK_MC; pn++)
        for (int pm = 0; pm < MK_MR; pm++) {
            const int slot = p * MA_NP + pn * MK_MR * MA_F + pm * MA_F + MA_F - 1;
            const int32_t *o = (const int32_t *)(X + ((size_t)slot * 32 + 31) * MH_RB + 160);
            const unsigned long long a = (unsigned)o[0] | ((unsigned long long)(unsigned)o[1] << 32);
            const unsigned long long b = (unsigned)o[2] | ((unsigned long long)(unsigned)o[3] << 32);
            cmax = b - a > cmax ? b - a : cmax;
        }
    return cmax;
}
static int8_t *g_W, *g_X[2], *g_Yh[2][MH_NL], *g_T, *g_I[2];
static struct mk_scratch g_sc[7];
// file slot j of a batch: mesh row j / MH_FR, file j % MH_FR; launch L, column pn: channels (MK_MC L + pn) * 32 ..
static void mh_combine(int8_t *const *Y, int j, int32_t *mm) {
    const int pm = j / MH_FR, f = j % MH_FR;
    for (int L = 0; L < MH_NL; L++)
        for (int pn = 0; pn < MK_MC; pn++) {
            const int32_t *o = (const int32_t *)(Y[L] + MH_YOFF(pm, f, pn));
            memcpy(mm + (MK_MC * L + pn) * MH_SC, o, MH_SC * 4);
            memcpy(mm + MKH_NOUT + (MK_MC * L + pn) * MH_SC, o + MH_SC, MH_SC * 4);
        }
}
static unsigned long long mh_aie_cycles(const int8_t *Y) {
    unsigned long long cmax = 0;
    for (int pm = 0; pm < MK_MR; pm++)
        for (int pn = 0; pn < MK_MC; pn++) {
            const int32_t *o = (const int32_t *)(Y + MH_YOFF(pm, MH_FR - 1, pn)) + 2 * MH_SC;
            const unsigned long long a = (unsigned)o[0] | ((unsigned long long)(unsigned)o[1] << 32);
            const unsigned long long b = (unsigned)o[2] | ((unsigned long long)(unsigned)o[3] << 32);
            cmax = b - a > cmax ? b - a : cmax;
        }
    return cmax;
}
static int32_t g_maxmin_ref[MKD_NFILES][2 * MKH_NOUT];

// ---- the host work of a batch, shared by all cores: items [0, npack) = prefix + pack of a file of the next batch,
// [npack, npack + ntail) = the tail of a file of the previous batch; each core takes the next item ----
static struct {
    volatile int next __attribute__((aligned(64)));
    int npack, ntail, ncores;
    int pack_buf, pack_base, tail_buf, tail_base;
    signed char ok[2 * MH_NB], bad[2 * MH_NB];
} g_w;
static void mh_item(int i, int core) {
    struct mk_scratch *sc = &g_sc[core];
    if (i < g_w.npack) {
        const int fi = (g_w.pack_base + i) % MKD_NFILES;
        mk_pack_ids(mkd_feat + fi * 2048, ma_ids_slot(g_I[g_w.pack_buf], i));
    } else {
        const int j = i - g_w.npack, fi = (g_w.tail_base + j) % MKD_NFILES;
        mh_combine(g_Yh[g_w.tail_buf], j, sc->mm);
        float score;
        const int lab = mk_tail_fast_sc(sc->mm, &score, sc->th, sc->lg);
        g_w.ok[i] = lab == mkd_ref_label[fi];
        g_w.bad[i] = memcmp(sc->mm, g_maxmin_ref[fi], sizeof(sc->mm)) != 0;
    }
}
static int mh_grab(int core) { // one item; 0 when none is left
    const int i = __atomic_fetch_add(&g_w.next, 1, __ATOMIC_RELAXED);
    if (i >= g_w.npack + g_w.ntail)
        return 0;
    mh_item(i, core);
    return 1;
}
static void mh_worker(void *ctx, int part, int nparts) { // workers: take items until none is left
    (void)ctx, (void)nparts;
    if (part >= g_w.ncores)
        return;
    while (mh_grab(part)) {
    }
}
static void mh_work_begin(int npack, int pack_buf, int pack_base, int ntail, int tail_buf, int tail_base) {
    g_w.npack = npack, g_w.pack_buf = pack_buf, g_w.pack_base = pack_base;
    g_w.ntail = ntail, g_w.tail_buf = tail_buf, g_w.tail_base = tail_base;
    __atomic_store_n(&g_w.next, 0, __ATOMIC_RELEASE);
    mk_smp_start(mh_worker, 0);
}
static void mh_work_end(void) { // the launching core helps, then waits for the workers
    while (mh_grab(0)) {
    }
    mk_smp_wait();
}
static XTime g_launch_t0;
static double g_hook_calls;
static int mh_wait_hook(void *) { // the launching core takes items while its launch runs
    XTime now;
    XTime_GetTime(&now);
    if (mk_ms(g_launch_t0, now) < 0.2) // not while the launch configures the array
        return 0;
    g_hook_calls++;
    return !mh_grab(0);
}

int main() {
    printf("=== magika standard_v3_3, method A: AIE prefix pass + AIE conv on the %dx%d mesh, %d files, %d per batch "
           "(%d prefix launches of %d slots + %d conv launches) ===\n",
           MK_MR, MK_MC, MKD_NFILES, MH_NB, MA_PL, MA_NP, MH_NL);
    const int workers = qw_smp_init(MK_HOST_CORES - 1);
    printf("[magika] host cores: launching core + %d worker A78 cores\n", workers);
    printf("[magika] PARTITION cols %d..%d (start col 2 = dedicated control spine, west), rows 0..6; mesh %dx%d; "
           "prefix %d file(s) per core and launch, conv slab %d channels\n",
           2, 2 + MK_MC, MK_MR, MK_MC, MA_F, MH_SC);
    g_W = (int8_t *)__Runtime_alloc_uncached(MH_NS * MH_WS);
    g_T = (int8_t *)__Runtime_alloc_uncached(MA_TB);
    for (int b = 0; b < 2; b++) {
        g_X[b] = (int8_t *)__Runtime_alloc_uncached(MA_XBYTES);
        g_I[b] = (int8_t *)__Runtime_alloc_uncached(MA_PL * MA_IBYTES);
        for (int L = 0; L < MH_NL; L++)
            g_Yh[b][L] = (int8_t *)__Runtime_alloc_uncached(MH_YBYTES);
        for (int j = MH_NB; j < MA_PL * MA_NP; j++) // padding slots: file 0, never read by the conv
            mk_pack_ids(mkd_feat, ma_ids_slot(g_I[b], j));
    }
    static int8_t slab[MH_WS];
    for (int S = 0; S < MH_NS; S++) {
        mk_pack_slab(mkd_wq, S, MH_SC, slab);
        memcpy(g_W + (size_t)S * MH_WS, slab, MH_WS);
    }
    {
        static int8_t tb[MA_TB];
        memset(tb, 0, sizeof(tb));
        mk_pack_table(tb);
        memcpy(g_T, tb, MA_TB);
    }
    mk_tail_init(MKD_SX);

#ifdef MA_CONV_FIRST // diagnosis: one conv launch before any prefix launch
    {
        XTime a, b;
        XTime_GetTime(&a);
        magika_launch(g_X[0], g_W, g_Yh[0][0]);
        XTime_GetTime(&b);
        printf("[magika] MA_CONV_FIRST: conv launch before any prefix launch done, %.3f ms\n", mk_ms(a, b));
    }
#endif
    // ---- 1. correctness pass (not timed, launching core only) ----
    long act_files = 0, act_bad = 0;
    long exact_files = 0, bad_vals = 0, py_bad = 0, lab_ref = 0, lab_q = 0, n_done = 0;
    double tail_ms = 0;
    static int32_t mm[2 * MKH_NOUT] __attribute__((aligned(64))), ref[2 * MKH_NOUT];
    static int8_t xq[512 * 256] __attribute__((aligned(64)));
    for (int base = 0, nb = 0; base < MKD_NFILES; base += MH_NB, nb++) {
        for (int j = 0; j < MH_NB; j++) {
            const int fi = base + j < MKD_NFILES ? base + j : 0;
            mk_pack_ids(mkd_feat + fi * 2048, ma_ids_slot(g_I[0], j));
        }
        double pcyc = 0, pwall = 0, cyc = 0, wall = 0;
        for (int P = 0; P < MA_PL; P++) {
            XTime a, b;
            XTime_GetTime(&a);
            magika_launch_prefix(g_T, g_I[0] + (size_t)P * MA_IBYTES, g_X[0] + (size_t)P * MA_NP * 32 * MH_RB);
            XTime_GetTime(&b);
            pwall += mk_ms(a, b);
            pcyc += ma_prefix_cycles(g_X[0], P);
            if (nb == 0)
                printf("[magika] check batch 0: prefix launch %d done, %.3f ms, AIE %.0f cycles\n", P, mk_ms(a, b),
                       (double)ma_prefix_cycles(g_X[0], P));
        }
        for (int j = 0; j < MH_NB && base + j < MKD_NFILES; j++) { // the AIE activations vs mk_fx_prefix, rows 0..19
            static int8_t xr[32 * MH_RB];
            mk_fx_prefix(mkd_feat + (base + j) * 2048, xq);
            mk_hp_pack(xq, xr);
            const int8_t *xa = g_X[0] + (size_t)j * 32 * MH_RB;
            long d = 0;
            for (int r = 0; r < 32 * 32; r++)
                d += memcmp(xa + (size_t)r * 192, xr + (size_t)r * 192, 160) != 0;
            act_files += d == 0, act_bad += d;
        }
        for (int L = 0; L < (MA_PREFIX_ONLY ? 0 : MH_NL); L++) {
            XTime a, b;
            XTime_GetTime(&a);
            magika_launch(g_X[0], g_W + (size_t)L * MK_MC * MH_WS, g_Yh[0][L]);
            XTime_GetTime(&b);
            wall += mk_ms(a, b);
            cyc += mh_aie_cycles(g_Yh[0][L]);
            if (nb == 0)
                printf("[magika] check batch 0: conv launch %d done, %.3f ms\n", L, mk_ms(a, b));
        }
        printf(
            "[magika] check batch %d: prefix %d launches wall %.3f ms, AIE core %.3f ms | conv %d launches wall %.3f "
            "ms, AIE core %.3f ms\n",
            nb, MA_PL, pwall, pcyc / 1e6, MH_NL, wall, cyc / 1e6);
        for (int j = 0; j < (MA_PREFIX_ONLY ? 0 : MH_NB) && base + j < MKD_NFILES; j++) {
            const int fi = base + j;
            mh_combine(g_Yh[0], j, mm);
            memcpy(g_maxmin_ref[fi], mm, sizeof(mm));
            XTime a, b;
            XTime_GetTime(&a);
            float score;
            const int lab = mk_tail_fast(mm, &score);
            XTime_GetTime(&b);
            tail_ms += mk_ms(a, b);
            mk_fx_prefix(mkd_feat + fi * 2048, xq);
            mk_ref_maxmin(xq, mkd_wq, ref);
            int bad = 0, pyb = 0;
            for (int i = 0; i < 2 * MKH_NOUT; i++) {
                bad += mm[i] != ref[i];
                pyb += mm[i] != mkd_q_maxmin[fi * 2 * MKH_NOUT + i];
            }
            exact_files += bad == 0;
            bad_vals += bad;
            py_bad += pyb;
            lab_ref += lab == mkd_ref_label[fi];
            lab_q += lab == mkd_q_label[fi];
            n_done++;
            if (bad || pyb || fi < 4)
                printf("[magika] file %d label %s | fp32 %s | aie-vs-armref mismatches %d, vs-python %d [%s]\n", fi,
                       mkd_labels[lab], mkd_labels[mkd_ref_label[fi]], bad, pyb, mkd_group[fi]);
        }
    }
    printf("[magika] RESULT mesh %dx%d METHOD_A prefix pass: activations bit-exact for %ld/%d files vs mk_fx_prefix "
           "(%ld differing 8-channel row blocks)\n",
           MK_MR, MK_MC, act_files, MKD_NFILES, act_bad);
    printf("[magika] RESULT mesh %dx%d METHOD_A bit-exact files %ld/%ld (%ld bad values) vs ARM reference (fixed-point "
           "prefix mk_fx_prefix + int8 conv); vs python fixed-point emulation %ld differing values\n",
           MK_MR, MK_MC, exact_files, n_done, bad_vals, py_bad);
    printf("[magika] RESULT mesh %dx%d METHOD_A top-1 agreement: vs fp32 reference %ld/%ld, vs python fixed-point "
           "emulation %ld/%ld\n",
           MK_MR, MK_MC, lab_ref, n_done, lab_q, n_done);

    // ---- host scaling: ids pack + tail of MH_NB files on 1 .. 7 cores (no AIE running) ----
    for (int n = 1; n <= workers + 1; n++) {
        g_w.ncores = n;
        XTime a, b;
        XTime_GetTime(&a);
        mh_work_begin(MH_NB, 1, 0, MH_NB, 0, 0);
        mh_work_end();
        XTime_GetTime(&b);
        printf("[magika] HOSTSCALE %d core(s): ids pack + tail %.4f ms per file aggregate (%.4f ms per file per "
               "core)\n",
               n, mk_ms(a, b) / MH_NB, mk_ms(a, b) / MH_NB * n);
    }
    g_w.ncores = workers + 1;

    // ---- 2. E2E: batch k's prefix + conv launches run while the host cores pack batch k+1's ids and run batch
    // k-1's tail ----
    const int B = MK_E2E_BATCHES;
    double aie_ms = 0, paie_ms = 0, launch_ms = 0, plaunch_ms = 0, sync_ms = 0;
    long labels_ok = 0, labels_n = 0, maxmin_bad = 0;
    unsigned long long ph0[5] = {0, 0, 0, 0, 0}, ph1[5] = {0, 0, 0, 0, 0};
    {
        unsigned int n[4];
        __Runtime_phase_cycles(ph0, n);
        __Runtime_wait_io_cycles(&ph0[4], &n[0]);
    }
    XTime T0, T1;
    XTime_GetTime(&T0);
    mh_work_begin(MH_NB, 0, 0, 0, 0, 0);
    mh_work_end();
    for (int k = 0; k < B; k++) {
        mh_work_begin(k + 1 < B ? MH_NB : 0, (k + 1) & 1, (k + 1) * MH_NB, k > 0 ? MH_NB : 0, (k - 1) & 1,
                      (k - 1) * MH_NB);
        for (int P = 0; P < MA_PL; P++) {
            __Runtime_set_wait_hook(mh_wait_hook, 0);
            XTime a, b;
            XTime_GetTime(&a);
            g_launch_t0 = a;
            magika_launch_prefix(g_T, g_I[k & 1] + (size_t)P * MA_IBYTES, g_X[k & 1] + (size_t)P * MA_NP * 32 * MH_RB);
            XTime_GetTime(&b);
            __Runtime_set_wait_hook(0, 0);
            plaunch_ms += mk_ms(a, b);
            paie_ms += ma_prefix_cycles(g_X[k & 1], P) / 1.0e6;
        }
        for (int L = 0; L < (MA_PREFIX_ONLY ? 0 : MH_NL); L++) {
            __Runtime_set_wait_hook(mh_wait_hook, 0);
            XTime a, b;
            XTime_GetTime(&a);
            g_launch_t0 = a;
            magika_launch(g_X[k & 1], g_W + (size_t)L * MK_MC * MH_WS, g_Yh[k & 1][L]);
            XTime_GetTime(&b);
            __Runtime_set_wait_hook(0, 0);
            launch_ms += mk_ms(a, b);
            aie_ms += mh_aie_cycles(g_Yh[k & 1][L]) / 1.0e6;
        }
        XTime a, b;
        XTime_GetTime(&a);
        mh_work_end();
        XTime_GetTime(&b);
        sync_ms += mk_ms(a, b);
        for (int i = g_w.npack; i < g_w.npack + g_w.ntail; i++)
            labels_ok += g_w.ok[i], maxmin_bad += g_w.bad[i], labels_n++;
    }
    mh_work_begin(0, 0, 0, MH_NB, (B - 1) & 1, (B - 1) * MH_NB);
    mh_work_end();
    for (int i = 0; i < MH_NB; i++)
        labels_ok += g_w.ok[i], maxmin_bad += g_w.bad[i], labels_n++;
    XTime_GetTime(&T1);
    const double wall_ms = mk_ms(T0, T1);
    const long nfiles = (long)B * MH_NB;
    const double fps = nfiles / (wall_ms * 1e-3), mac_file = 508.0 * 512.0 * 1280.0,
                 peak = MK_MR * MK_MC * 512.0 * 1.0e9;
    printf(
        "[magika] E2E mesh %dx%d METHOD_A: %d batches x %d files (%d prefix + %d conv launches each) on %d host "
        "cores in %.3f ms; per file: prefix AIE core %.4f ms, prefix launch wall %.4f ms | conv AIE core %.4f ms, "
        "conv launch wall %.4f ms | host work not hidden %.4f ms; hook items %.0f; timed-pass labels vs fp32 %ld/%ld, "
        "AIE max/min differing from the check pass %ld\n",
        MK_MR, MK_MC, B, MH_NB, MA_PL, MH_NL, workers + 1, wall_ms, paie_ms / nfiles, plaunch_ms / nfiles,
        aie_ms / nfiles, launch_ms / nfiles, sync_ms / nfiles, g_hook_calls, labels_ok, labels_n, maxmin_bad);
    {
        unsigned int n[4];
        __Runtime_phase_cycles(ph1, n);
        __Runtime_wait_io_cycles(&ph1[4], &n[0]);
        const char *nm[5] = {"kload", "bdcfg", "coreen", "startio", "wait_io"};
        for (int i = 0; i < 5; i++)
            printf("[magika] PHASE mesh %dx%d %-7s %12.0f A78 PMU cycles/launch\n", MK_MR, MK_MC, nm[i],
                   (double)(ph1[i] - ph0[i]) / ((double)B * ((MA_PREFIX_ONLY ? 0 : MH_NL) + MA_PL)));
    }
    if (MA_PREFIX_ONLY) {
        printf(
            "[magika] PREFIX_PASS mesh %dx%d: %d launches x %d slots per batch of %d files; per file: AIE core %.4f ms "
            "(%.4f core-ms on %d cores), launch wall %.4f ms; files/s through the prefix pass alone %.0f (host ids "
            "pack "
            "+ tail on %d cores hidden: not hidden %.4f ms/file); DDR %.2f GB/s (ids + activation write)\n",
            MK_MR, MK_MC, MA_PL, MA_NP, MH_NB, paie_ms / nfiles, paie_ms / nfiles * MK_MR * MK_MC, MK_MR * MK_MC,
            plaunch_ms / nfiles, fps, workers + 1, sync_ms / nfiles,
            (MA_IB * (1.0 + MK_MR) + 32.0 * MH_RB) * MA_PL * MA_NP / MH_NB * fps * 1e-9);
        return 0;
    }
    printf("[magika] PERF mesh %dx%d METHOD_A conv AIE core time %.4f ms/file -> %.2f%% of the %d-core peak; prefix "
           "pass AIE core %.4f ms/file (%.1f%% of the conv's)\n",
           MK_MR, MK_MC, aie_ms / nfiles, 100.0 * mac_file / (aie_ms / nfiles * 1e-3) / peak, MK_MR * MK_MC,
           paie_ms / nfiles, 100.0 * paie_ms / aie_ms);
    printf("[magika] E2E_GOAL mesh=%dx%d files/s=%.0f e2e_pct_%dx%d_peak=%.2f%% host_cores=%d (wall incl. host ids "
           "pack+prefix launch+conv launch+tail, steady, %ld files; METHOD_A)\n",
           MK_MR, MK_MC, fps, MK_MR, MK_MC, 100.0 * fps * mac_file / peak, workers + 1, nfiles);
    // DDR per file: ids (host write + AIE read x MK_MR), AIE activation write once, conv reads it per launch
    const double i_b = MA_IB * (1.0 + MK_MR) * MA_PL * MA_NP / MH_NB, x_wr = 32.0 * MH_RB * MA_PL * MA_NP / MH_NB,
                 rd_b = (double)MH_NL * 32.0 * MH_RB, y_b = (double)MH_NL * MK_MC * MH_OB,
                 w_b = (double)MH_NL * MK_MC * MH_WS / MH_NB;
    printf("[magika] DDR mesh %dx%d METHOD_A: %.0f B/file (ids %.0f, AIE x write %.0f, AIE x read %.0f, AIE y write "
           "%.0f, weights %.0f) -> %.2f GB/s at %.0f files/s; e2e_pct_144core_peak=%.2f%%\n",
           MK_MR, MK_MC, i_b + x_wr + rd_b + y_b + w_b, i_b, x_wr, rd_b, y_b, w_b,
           (i_b + x_wr + rd_b + y_b + w_b) * fps * 1e-9, fps, 100.0 * fps * mac_file / (144 * 512.0 * 1.0e9));
    return 0;
}
