/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * magika standard_v3_3, MK_PREFIX_HOST variant (any MK_MR x MK_MC mesh): the A78 cores run the prefix with NEON
 * and the tail, the AIE runs the conv on the int8 activations. build_mesh.sh selects this file with MK_PREFIX_HOST=1;
 * the AIE kernel is aiednn's template conv1d_maxmin (src/aiednn/engine/conv1d_maxmin.cc) by default, the hand-written
 * one of this file with MK_HANDWRITTEN=1 (build_mesh.sh / build.sh / web/build_scan.sh pass it as --define);
 *magika_conv.cc is the variant with the prefix on the AIE. README.md in this directory.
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
// The partition: MK_PCOL0 = its first column, MK_PROW1 = its last row. VEK385 / palmyra (36 x 4 cores): column 2
// (the control spine) + MK_MC mesh columns, rows 0..6 (shim, 2 MemTile rows, 4 core rows). T10 (xc2ve3358, build
// with AIEHLC_AIE_DEVICE=T10 and -DMK_T10): 12 columns, rows 0..3 (shim, 1 MemTile row, 2 core rows). MK_NO_CTRL:
// no control plane (a T10 2 x 12 mesh takes all 12 columns, no spare spine column): the launches program the array
// over the configuration bus.
#ifdef MK_T10
#ifndef MK_PCOL0
#define MK_PCOL0 0
#endif
#define MK_PROW1 3
#ifndef MK_NO_CTRL // T10: the control-packet kernel load does not answer (ctrl_elf ack TIMEOUT, measured on m1a1440-4)
#define MK_NO_CTRL 1
#endif
#else
#ifndef MK_PCOL0
#define MK_PCOL0 2
#endif
#define MK_PROW1 6
#endif
#ifdef MK_NO_CTRL
#define MK_PCOLS MK_MC // no spine column
#else
#define MK_PCOLS (MK_MC + 1) // + the spine column
#endif
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma KERNELCONFIGOFFLOAD
#ifndef MK_NO_CTRL
#pragma control_plan_op_control_packet
#pragma CONTROL_PLAN_GROUP_REG_WRITE
#pragma control_plan_dedicated_shim
#pragma control_plan_shim_bd_ctrl
#pragma control_packet_mode(aot)
#endif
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
#ifndef MK_SC // slab channels: 32; 16 at 32 columns; 2x12 picks with --define MK_SC=16 / 32 (build_mesh.sh)
#define MK_SC (32 - 16 * (MK_MC / 32))
#endif
#define MH_SC MK_SC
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

#ifdef MK_HANDWRITTEN
// the hand-written kernel (build with MK_HANDWRITTEN=1); by default the same kernel from aiednn's template
// conv1d_maxmin (src/aiednn/engine/conv1d_maxmin.cc), launched as conv1d_maxmin<MK_MR, MK_MC, MH_SC, MH_FR>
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
#else
#include "../../../src/aiednn/engine/conv1d_maxmin.cc"
#endif

// ---------------------------------------------------------------------------------------------
// Host
// ---------------------------------------------------------------------------------------------
#define MH_NB (MK_MR * MH_FR) // files per batch
#define MH_NS (512 / MH_SC)   // weight slabs
// launches per batch; when MK_MC does not divide the slabs (2x12) the last launch's spare columns run zero slabs
#define MH_NL ((MH_NS + MK_MC - 1) / MK_MC)
#define MH_XBYTES ((size_t)MK_MR * MH_FR * 32 * MH_RB)
#define MH_YBYTES ((size_t)MK_MR * MH_FR * MK_MC * MH_OB)
// byte offset of core (pm, pn)'s record for its file f in a launch's output. #pragma output_tile_major: the
// gather writes each core's 31 records back to back (the kernel's blocks, tile-major), in gather order -- per mesh
// row [pm][pn][f] below 16 columns, per mesh column [pn][pm][f] from 16 columns (MH_YCOL: there the tensor itself
// is y[pn][pm * 31 + f], so both orders agree)
#if MK_MC >= 16
#define MH_YOFF(pm, f, pn) (((size_t)(pn) * MK_MR * MH_FR + (pm) * MH_FR + (f)) * MH_OB)
#else
#define MH_YOFF(pm, f, pn) ((((size_t)(pm) * MK_MC + (pn)) * MH_FR + (f)) * MH_OB)
#endif
#ifndef MK_E2E_BATCHES
#define MK_E2E_BATCHES 40
#endif
#ifndef MK_HOST_CORES
#define MK_HOST_CORES 7 // the launching core + workers
#endif
static void magika_launch(int8_t *X, int8_t *W, int8_t *Y) {
#ifndef MK_NO_CTRL
    __Runtime_ctrl_high_throughput_enable(1); // REQUIRED for the control-packet path (see magika_conv.cc)
    __Runtime_ctrl_pmap_enable(0);
#endif
    aieSetDevice(0);
    aieArray device;
    // columns MK_PCOL0 .. MK_PCOL0 + MK_PCOLS - 1 (the first one is the control spine unless MK_NO_CTRL)
    aieMesh mesh = device.partition({MK_PCOL0, MK_PCOL0 + MK_PCOLS - 1, 0, MK_PROW1}, MK_MR, MK_MC);
#ifdef MK_HANDWRITTEN
    magika_conv<<<mesh>>>(X, W, Y);
#else
    conv1d_maxmin<MK_MR, MK_MC, MH_SC, MH_FR><<<mesh>>>(X, W, Y);
#endif
}
static int8_t *g_W, *g_X[2], *g_Yh[2][MH_NL];
static struct mk_scratch g_sc[7];
// file slot j of a batch: mesh row j / MH_FR, file j % MH_FR; launch L, column pn: channels (MK_MC L + pn) * 32 ..
static void mh_combine(int8_t *const *Y, int j, int32_t *mm) {
    const int pm = j / MH_FR, f = j % MH_FR;
    for (int L = 0; L < MH_NL; L++)
        for (int pn = 0; pn < MK_MC; pn++) {
            const int32_t *o = (const int32_t *)(Y[L] + MH_YOFF(pm, f, pn));
            if (MK_MC * L + pn >= MH_NS) // a spare column of the last launch
                continue;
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
        mk_hp_prefix(mkd_feat + fi * 2048, sc->xq, sc);
        mk_hp_pack(sc->xq, g_X[g_w.pack_buf] + (size_t)i * 32 * MH_RB);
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
    printf("=== magika standard_v3_3, MK_PREFIX_HOST: A78 NEON prefix + AIE conv on the %dx%d mesh, %d files, %d per "
           "batch (%d launches) ===\n",
           MK_MR, MK_MC, MKD_NFILES, MH_NB, MH_NL);
    const int workers = qw_smp_init(MK_HOST_CORES - 1);
    printf("[magika] host cores: launching core + %d worker A78 cores\n", workers);
    printf("[magika] PARTITION cols %d..%d (%s), rows 0..%d; mesh %dx%d; slab %d channels, %d slabs\n", MK_PCOL0,
           MK_PCOL0 + MK_PCOLS - 1, MK_PCOLS > MK_MC ? "first col = control spine" : "no control plane", MK_PROW1,
           MK_MR, MK_MC, MH_SC, MH_NS);
    g_W = (int8_t *)__Runtime_alloc_uncached((size_t)MH_NL * MK_MC * MH_WS);
    memset(g_W, 0, (size_t)MH_NL * MK_MC * MH_WS);
    for (int b = 0; b < 2; b++) {
        g_X[b] = (int8_t *)__Runtime_alloc_uncached(MH_XBYTES);
        for (int L = 0; L < MH_NL; L++)
            g_Yh[b][L] = (int8_t *)__Runtime_alloc_uncached(MH_YBYTES);
    }
    static int8_t slab[MH_WS];
    for (int S = 0; S < MH_NS; S++) {
        mk_pack_slab(mkd_wq, S, MH_SC, slab);
        memcpy(g_W + (size_t)S * MH_WS, slab, MH_WS);
    }
    mk_tail_init(MKD_SX);
    mk_hp_init();

    // ---- 1. correctness pass (not timed, launching core only) ----
    long exact_files = 0, bad_vals = 0, py_bad = 0, lab_ref = 0, lab_q = 0, n_done = 0;
    double tail_ms = 0;
    static int32_t mm[2 * MKH_NOUT] __attribute__((aligned(64))), ref[2 * MKH_NOUT];
    struct mk_scratch *sc0 = &g_sc[0];
    for (int base = 0, nb = 0; base < MKD_NFILES; base += MH_NB, nb++) {
        for (int j = 0; j < MH_NB; j++) {
            const int fi = base + j < MKD_NFILES ? base + j : 0;
            mk_hp_prefix(mkd_feat + fi * 2048, sc0->xq, sc0);
            mk_hp_pack(sc0->xq, g_X[0] + (size_t)j * 32 * MH_RB);
        }
        double cyc = 0, wall = 0;
        for (int L = 0; L < MH_NL; L++) {
            XTime a, b;
            XTime_GetTime(&a);
            magika_launch(g_X[0], g_W + (size_t)L * MK_MC * MH_WS, g_Yh[0][L]);
            XTime_GetTime(&b);
            wall += mk_ms(a, b);
            cyc += mh_aie_cycles(g_Yh[0][L]);
        }
        printf("[magika] check batch %d: %d launches wall %.3f ms, AIE core %.3f ms\n", nb, MH_NL, wall, cyc / 1e6);
        for (int j = 0; j < MH_NB && base + j < MKD_NFILES; j++) {
            const int fi = base + j;
            mh_combine(g_Yh[0], j, mm);
            memcpy(g_maxmin_ref[fi], mm, sizeof(mm));
            XTime a, b;
            XTime_GetTime(&a);
            float score;
            const int lab = mk_tail_fast(mm, &score);
            XTime_GetTime(&b);
            tail_ms += mk_ms(a, b);
            mk_hp_prefix(mkd_feat + fi * 2048, sc0->xq, sc0);
            mk_ref_maxmin(sc0->xq, mkd_wq, ref);
            int bad = 0, pyb = 0;
            for (int i = 0; i < 2 * MKH_NOUT; i++) {
                bad += mm[i] != ref[i];
                pyb += mm[i] != mkd_hq_maxmin[fi * 2 * MKH_NOUT + i];
            }
            exact_files += bad == 0;
            bad_vals += bad;
            py_bad += pyb;
            lab_ref += lab == mkd_ref_label[fi];
            lab_q += lab == mkd_hq_label[fi];
            n_done++;
            printf("[magika] file %d label %s | fp32 %s | aie-vs-armref mismatches %d, vs-python %d [%s]\n", fi,
                   mkd_labels[lab], mkd_labels[mkd_ref_label[fi]], bad, pyb, mkd_group[fi]);
        }
    }
    printf("[magika] RESULT mesh %dx%d MK_PREFIX_HOST bit-exact files %ld/%ld (%ld bad values) vs ARM reference (same "
           "int8 activations); vs python host-prefix emulation %ld differing values\n",
           MK_MR, MK_MC, exact_files, n_done, bad_vals, py_bad);
    printf("[magika] RESULT mesh %dx%d MK_PREFIX_HOST top-1 agreement: vs fp32 reference %ld/%ld, vs python "
           "host-prefix emulation %ld/%ld\n",
           MK_MR, MK_MC, lab_ref, n_done, lab_q, n_done);

    // ---- host stage profile (launching core, 62 files) ----
    {
        g_mkh_prof = 1;
        memset(g_mkh_t, 0, sizeof(g_mkh_t));
        unsigned long long tpack = 0;
        const int n = 62;
        for (int r = 0; r < n; r++) {
            const int fi = r % MKD_NFILES;
            mk_hp_prefix(mkd_feat + fi * 2048, sc0->xq, sc0);
            XTime a, b;
            XTime_GetTime(&a);
            mk_hp_pack(sc0->xq, g_X[1] + (size_t)(r % MH_NB) * 32 * MH_RB);
            XTime_GetTime(&b);
            tpack += b - a;
            mh_combine(g_Yh[0], r % MH_NB, mm);
            MKH_PROF(0);
            float sco;
            (void)mk_tail_fast_sc(mm, &sco, sc0->th, sc0->lg);
        }
        g_mkh_prof = 0;
        const double k = 1000.0 / COUNTS_PER_SECOND / n;
        printf("[magika] HOSTPROF per file (1 core): histogram+stats %.4f, rsqrt+R16 %.4f, z tables %.4f, x rows %.4f, "
               "pack %.4f, tail GELU+LN %.4f, tail dense+softmax %.4f ms\n",
               g_mkh_t[1] * k, g_mkh_t[2] * k, g_mkh_t[3] * k, g_mkh_t[4] * k, tpack * k, g_mkh_t[6] * k,
               g_mkh_t[7] * k);
    }
    // ---- host scaling: prefix + pack + tail of MH_NB files on 1 .. 7 cores (no AIE running) ----
    double host_ms = 0; // per file, aggregate, on all host cores
    for (int n = 1; n <= workers + 1; n++) {
        g_w.ncores = n;
        XTime a, b;
        XTime_GetTime(&a);
        mh_work_begin(MH_NB, 1, 0, MH_NB, 0, 0);
        mh_work_end();
        XTime_GetTime(&b);
        printf("[magika] HOSTSCALE %d core(s): prefix+pack+tail %.4f ms per file aggregate (%.4f ms per file per "
               "core)\n",
               n, mk_ms(a, b) / MH_NB, mk_ms(a, b) / MH_NB * n);
        host_ms = mk_ms(a, b) / MH_NB;
    }
    g_w.ncores = workers + 1;

    // ---- 2. E2E: batch k's launches run while all host cores prefix batch k+1 and run batch k-1's tail ----
    const int B = MK_E2E_BATCHES;
    double aie_ms = 0, launch_ms = 0, sync_ms = 0;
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
        for (int L = 0; L < MH_NL; L++) {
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
    printf("[magika] E2E mesh %dx%d MK_PREFIX_HOST: %d batches x %d files (%d launches each) on %d host cores in %.3f "
           "ms; per file: AIE core %.4f ms, launch wall %.4f ms (launch overhead %.4f ms), host work not hidden %.4f "
           "ms; NEON tail %.4f ms/file (1 core); hook items %.0f; timed-pass labels vs fp32 %ld/%ld, AIE max/min "
           "differing from the check pass %ld\n",
           MK_MR, MK_MC, B, MH_NB, MH_NL, workers + 1, wall_ms, aie_ms / nfiles, launch_ms / nfiles,
           (launch_ms - aie_ms) / nfiles, sync_ms / nfiles, tail_ms / n_done, g_hook_calls, labels_ok, labels_n,
           maxmin_bad);
    {
        unsigned int n[4];
        __Runtime_phase_cycles(ph1, n);
        __Runtime_wait_io_cycles(&ph1[4], &n[0]);
        // A78 PMU cycles per launch of the launching core's runtime phases (wait_io includes the hook's host work)
        const char *nm[5] = {"kload", "bdcfg", "coreen", "startio", "wait_io"};
        for (int i = 0; i < 5; i++)
            printf("[magika] PHASE mesh %dx%d %-7s %12.0f A78 PMU cycles/launch\n", MK_MR, MK_MC, nm[i],
                   (double)(ph1[i] - ph0[i]) / ((double)B * MH_NL));
    }
    printf("[magika] PERF mesh %dx%d MK_PREFIX_HOST AIE core time %.4f ms/file -> %.2f%% of the %d-core peak\n", MK_MR,
           MK_MC, aie_ms / nfiles, 100.0 * mac_file / (aie_ms / nfiles * 1e-3) / peak, MK_MR * MK_MC);
    printf("[magika] E2E_GOAL mesh=%dx%d files/s=%.0f e2e_pct_%dx%d_peak=%.2f%% host_cores=%d (wall incl. host "
           "prefix+pack+launch+AIE+tail, steady, %ld files; MK_PREFIX_HOST=1)\n",
           MK_MR, MK_MC, fps, MK_MR, MK_MC, 100.0 * fps * mac_file / peak, workers + 1, nfiles);
    const double ddr_gbs = (32.0 * MH_RB + (double)MH_NL * 32.0 * MH_RB + (double)MH_NL * MK_MC * MH_OB +
                            (double)MH_NL * MK_MC * MH_WS / MH_NB) *
                           fps * 1e-9;
    printf("[magika] E2E_SUMMARY mesh=%dx%d slab=%dch launches/batch=%d column_util=%.1f%% aie_ms/file=%.4f "
           "aie_pct_%d_core_peak=%.2f%% launch_overhead_ms/file=%.4f host_ms/file(%d cores)=%.4f ddr_GB/s=%.2f "
           "files/s=%.0f pct_mesh_peak=%.2f%% pct_144core_peak=%.2f%%\n",
           MK_MR, MK_MC, MH_SC, MH_NL, 100.0 * MH_NS / (MH_NL * MK_MC), aie_ms / nfiles, MK_MR * MK_MC,
           100.0 * mac_file / (aie_ms / nfiles * 1e-3) / peak, (launch_ms - aie_ms) / nfiles, workers + 1, host_ms,
           ddr_gbs, fps, 100.0 * fps * mac_file / peak, 100.0 * fps * mac_file / (144 * 512.0 * 1.0e9));
    // DDR per file: the A78 writes its 32 x 6144 B activation rows once, every launch re-reads them, the
    // AIE writes MK_MC x MH_OB B per launch (resident weights: once per launch per column, not per file)
    const double wr_b = 32.0 * MH_RB, rd_b = (double)MH_NL * 32.0 * MH_RB, y_b = (double)MH_NL * MK_MC * MH_OB,
                 w_b = (double)MH_NL * MK_MC * MH_WS / MH_NB;
    printf("[magika] DDR mesh %dx%d: %.0f B/file (host x write %.0f, AIE x read %.0f, AIE y write %.0f, weights "
           "%.0f) -> %.2f GB/s at %.0f files/s; e2e_pct_144core_peak=%.2f%%\n",
           MK_MR, MK_MC, wr_b + rd_b + y_b + w_b, wr_b, rd_b, y_b, w_b, (wr_b + rd_b + y_b + w_b) * fps * 1e-9, fps,
           100.0 * fps * mac_file / (144 * 512.0 * 1.0e9));
    return 0;
}
