/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * YOLO engine -- the AIE core program (conv variant). Loaded once per run of
 * conv layers; one layer (one image) per 2 KB head arriving on the weight
 * channel. Contract: yeng_desc.h; design: doc/design/yolo_aie_engine.md.
 *
 * Per layer, per core (mesh row r, mesh col c):
 *   S2MM ch1  head, then weight chunks (resident: every chunk once; streamed:
 *             through a 2-slot ring, per row group)
 *   S2MM ch0  input slots (RING: one input row each, rolling window; CHUNK: a
 *             Cin chunk of a row group each) + addend rows/groups (fused add)
 *   MM2S ch0  one packet per output row: [CO][NPX][8] (out-of-order shim BD)
 *
 * Math per output element (exact, = yolo_quant.conv_int):
 *   p = sat8((acc + B) * M + 2^(S-1) >> S)      (srs, rounding positive_inf)
 *   v = LUT[p]                                   (YF_LUT, SiLU)
 *   ADD: out = sat8(v Av + a Aa + C + 2^(SH-1) >> SH)
 ******************************************************************************/
#include <stdint.h>
#include <adf.h>
#include <aie_api/aie.hpp>
#include "aie_kernel_runtime.h"
#include "engine_fabric.h"
#include "yeng_desc.h"

#define YE_ARENA 0x71600 /* see aieml.bcf */
#define YE_ARENA_END 0x80000
alignas(64) int8_t ye_arena[YE_ARENA_END - YE_ARENA];
alignas(64) int8_t ye_head[YE_HEAD_BYTES];
alignas(64) int16_t ye_lut_ab[512]; /* two banks, 16-entry groups stored twice */
alignas(64) int16_t ye_lut_cd[512];
/* The lookup reads ab and cd in one cycle: in one 16 KB bank (ye_lut_ab / ye_lut_cd both sit in
 * bank 0) it costs 0.77 instead of 0.52 cycles/B (skill aielutbankconflict). YH_A_LUTCD puts cd
 * in a free 1 KB of the layer's arena outside bank 0, or names ye_lut_cd (no room). */
static int16_t *g_lutcd = ye_lut_cd;
#ifdef YE_DBG_CAPTURE
/* debug: A tiles [kh][kw][64] @0, B tiles [kh][kw][2][64] @576, acc c10, c00 int32[64] @1728 */
#define ye_dbg ARENA(0x7C000)
static int g_dbg_on, g_dbg_row;
#endif

static const int k_pkt[EF_MESH_ROWS][EF_MESH_COLS] = EF_PKT_ID_TABLE;
static const int k_ooo[EF_MESH_ROWS][EF_MESH_COLS] = EF_OOO_BD_TABLE;

#define LK_ACQ(id, v) acquire_greater_equal(EF_LOCK_BASE + (id), (v))
#define LK_REL(id, v) release(EF_LOCK_BASE + (id), (v))
// Diagnostic (KDEFS=YE_WAITS): cycles blocked per lock kind. The timer reads and
// the acquire are separate noinline calls: chess moves an inline timer read across
// acquire_greater_equal (skill aiecoretimerlock). yk32 / ykpu: no program memory left.
#if defined(YE_WAITS) && !defined(YE_KV1) && !defined(YE_KV31) && !defined(YE_KVPU) /* those three: no program memory left */
#define YE_WAITS_ON 1
#define YW_IN 0  // input rows / chunks + ADD addend rows
#define YW_OUT 1 // a free output packet slot
#define YW_W 2   // weight chunks
#define YW_GO 3  // the host's per-image go
static unsigned g_wt[4];
__attribute__((noinline)) static unsigned yw_cyc() { return (unsigned)aie::tile::current().cycles(); }
__attribute__((noinline)) static void yw_lock(int id, int v) { LK_ACQ(id, v); }
#define LK_ACQW(id, v, k)                                                                                              \
    do {                                                                                                               \
        const unsigned _t = yw_cyc();                                                                                  \
        yw_lock(id, v);                                                                                                \
        g_wt[k] += yw_cyc() - _t;                                                                                      \
    } while (0)
#else
#define YE_WAITS_ON 0
#define LK_ACQW(id, v, k) LK_ACQ(id, v)
#endif
#define LK_IN_EMPTY 0
#define LK_IN_FULL 1
#define LK_W_EMPTY 2
#define LK_W_FULL 3
#define LK_OUT_EMPTY 4
#define LK_OUT_FULL 5
#define LK_HDR_EMPTY 6
#define LK_HDR_FULL 7
#define LK_RES_EMPTY 9
#define LK_RES_FULL 10
#define LK_GO 8 /* host -> core: this image's out-of-order shim BDs are armed */
#define BD_RING 0
#define BD_RES 1
#define BD_W 2
#define BD_HDR 3
#define BD_OUT 4
#define BD_CHUNK 5
#define BD_TPRE 6
#define BD_TPOST 7
#define BD_TPRE_X 8   /* 8..10: further pieces of a > 60 KB TPRE drop */
#define BD_TPOST_X 11 /* 11..13: ... of TPOST */
#define ARENA(addr) (ye_arena + ((addr) - YE_ARENA))
#define LD64(p) aie::load_v<64>(p)

#ifdef YE_NO_MAC
#define YE_MAC_K3 0
#else
#define YE_MAC_K3 1
#endif
/* Variants (eng/kernel_variants): one ELF per conv kind keeps each under the
 * 16 KB program memory -- YE_KV1 = 1x1, YE_KV31 = 3x3 s1, YE_KV32 = 3x3 s2; none = all.
 * YE_KV32D (with YE_KV32): yk32 + the on-core deinterleave of 3x3 s2 CHUNK rows (k3s2_deint).
 * The host reloads (~70 us, control packets) when consecutive layers differ. */
#ifdef YE_KVATT
#define YE_HAS_ATT 1
#else
#define YE_HAS_ATT 0
#endif
#ifdef YE_KVPU /* upsample + max pool (own variant: ykdw is at the 16 KB limit) */
#define YE_HAS_PU 1
#else
#define YE_HAS_PU 0
#endif
#if !defined(YE_KV1) && !defined(YE_KV31) && !defined(YE_KV32) && !defined(YE_KVDW) && !defined(YE_KVATT) &&           \
    !defined(YE_KVPU)
#define YE_HAS_K1 1
#define YE_HAS_K31 1
#define YE_HAS_K32 1
#define YE_HAS_DW 0
#else
#ifdef YE_KVDW
#define YE_HAS_DW 1
#else
#define YE_HAS_DW 0
#endif
#ifdef YE_KV1
#define YE_HAS_K1 1
#else
#define YE_HAS_K1 0
#endif
#ifdef YE_KV31
#define YE_HAS_K31 1
#else
#define YE_HAS_K31 0
#endif
#ifdef YE_KV32
#define YE_HAS_K32 1
#else
#define YE_HAS_K32 0
#endif
#endif
// Triple kernels (YE_TRI): 3 px blocks x 2 co blocks, for a row whose valid px blocks
// ceil(NPX / 8) are odd -- its last three blocks in one call instead of a pair plus a
// padding pair (20 px rows: 3 blocks in 1 call instead of 4 in 2). conv_row_mid only.
#ifdef YE_NO_TRI /* A/B switch (KDEFS=YE_NO_TRI) */
#define YE_TRI 0
#else
#define YE_TRI 1
#endif
// conv_row's triple (first / last chunks, Q = 1 layers): yk1 and yk31
#if YE_TRI && (defined(YE_KV1) || defined(YE_KV31) && !defined(YE_KV31R)) /* yk1, yk1r, yk31 (yk32: no room) */
#define YE_TRI_ROW 1
#else
#define YE_TRI_ROW 0
#endif
// conv_row_mid's triple: every CHUNK conv variant; TRI_MAC(row, rowb) runs the variant's triple on d00..d21
#if YE_TRI && (defined(YE_KV1) && !defined(YE_KV1R) || defined(YE_KV31) && !defined(YE_KV31R) ||                        \
               defined(YE_KV32) && !defined(YE_KV32R))
#define YE_TRI_ANY 1
#else
#define YE_TRI_ANY 0
#endif
// Compact OUT segments (read_head): variants whose rows always end in a triple
#if !defined(YE_NO_COMPACT) && YE_TRI &&                                                                                \
    (YE_TRI_ROW || defined(YE_KV32) && !defined(YE_KV32R) && !defined(YE_NO_FULLMID) ||                                \
     defined(YE_KVDW) && !defined(YE_NO_DW_COMPACT))
#define YE_OUT_COMPACT 1
#else
#define YE_OUT_COMPACT 0
#endif
#ifdef YE_NO_ADD_COMPACT /* A/B switch: layers with a fused add keep the padded OUT segments */
#define YE_ADD_COMPACT 0
#else
#define YE_ADD_COMPACT 1
#endif
#ifdef YE_NO_OUT
#define YE_OUT_ON 0
#else
#define YE_OUT_ON 1
#endif
#ifdef YE_NO_IN /* experiment: no input stream -- the output path alone */
#define YE_IN_ON 0
#else
#define YE_IN_ON 1
#endif
typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM;
typedef aie::accum<acc32, 64> Acc;
typedef aie::lut<4, int8_t, int8_t> Lut;
typedef aie::parallel_lookup<int8_t, Lut, aie::lut_oor_policy::truncate> Lookup;

// Decoded head.
static int g_kind, g_mode, g_k, g_s, g_cbi, g_cq, g_q, g_co, g_p, g_npx, g_mb, g_wstc, g_rinpx, g_rows, g_r, g_g,
    g_rows_in;
static int g_shift1, g_shift2; // two-stage requant shifts (g_shift1 < 0: one stage)
static int g_wres, g_flags, g_shift, g_av, g_aa, g_ac, g_ash, g_cba, g_cb0, g_nslot, g_slot, g_chunk, g_oslot, g_rpp;
static int8_t *g_w, *g_ring, *g_acc, *g_out, *g_res;
static int g_bs;       // bytes between consecutive input blocks in a slot
static int g_orow_b;   // bytes per output row in an OUT slot: CO x MB*8 px x 8
static int g_obs;      // bytes between output blocks of an OUT row (MB * 64)
static int g_oslot_b;  // bytes per OUT slot (one packet): RPP rows
static int g_res_slot; // bytes per addend staging slot
static int g_res_bs;   // bytes between addend blocks in a staging slot
static int g_ks, g_kpos, g_tpre, g_tpost, g_emit; // cascade chain; g_emit: this core writes the output
static int8_t *g_trash;
static int g_mr; // mesh row (POOL: spatial tile = output rows mr * ROWS ..)
// 3x3 s2 CHUNK input deinterleaved by the S2MM BD (one row per BD use, even px
// to the row's first half, odd px to its second): rows per chunk, 0 = the core
// deinterleaves (k3s2_deint). The input locks then count rows, not chunks.
static int g_dd;
static int g_rdd; // RING 3x3 s2 with one input channel block: the core DMA de-interleaves each row ([even | odd])
static int g_go; // the image's first output packet still has to wait for the host's go
/* YE_WKEEP (host built with -DYE_WKEEP too): when a layer's weights stay whole in core memory (WRES / RING)
 * and the previous image ran the same layer, they are still there -- the memtile sends the head only. */
static int g_last_layer, g_wkeep;

// Release one output packet; the image's first waits for the host's go: its
// out-of-order shim BDs are re-armed per image, and an idle OOO channel would
// land an early packet at the previous image's address.
static inline void out_release() {
    if (g_go) {
        LK_ACQW(LK_GO, 1, YW_GO);
        g_go = 0;
    }
    LK_REL(LK_OUT_FULL, 1);
}
static unsigned long long g_busy; // cycles inside conv_row this layer (core-busy share)
#if defined(YE_KVPU) /* ykpu: no program memory left for the diagnostics */
#undef YE_PHASES
#undef YE_BUSY
#undef YE_OTHER
#endif
#ifdef YE_PHASES /* diagnostic: split of conv_row's cycles (drain / head stamps). NOTE: a yolo26n build with           \
                    it timed out (wait_io) at layer 16 on the board, 2026-10-29 -- not yet understood */
static unsigned long long g_ph_mac, g_ph_post;
// noinline: chess moves inline timer reads across loops / lock acquires (skill aiecoretimerlock)
__attribute__((noinline)) static unsigned long long ph_tn() { return aie::tile::current().cycles(); }
#define PH_T() ph_tn()
#define PH_ADD(v, t0) (v += PH_T() - (t0))
#else
#define PH_T() 0ULL
#define PH_ADD(v, t0) ((void)0)
#endif
#if YE_HAS_PU /* ykpu runs upsample / pool layers only (host layer_kv): no conv_row there -- program memory */
#define CONV_ROW(...) ((void)K)
#elif defined(YE_NOCOMPUTE) /* data path only (src/tool/ddrflow): every lock, DMA, header and GO as in a real run, no  \
                      MAC rows -- outputs are garbage. A conv row spins for the head's YE_CAL_DELAY_OFF cycles instead \
                      (the host writes the layer's measured cycles per row, scaled; 0 = no compute at all) */
__attribute__((noinline)) static void cal_spin(unsigned n) {
    const unsigned long long t0 = aie::tile::current().cycles();
    while (aie::tile::current().cycles() - t0 < n)
        ;
}
/* ... and a cascade chain stays in step as in a real run: the row that closes a K split passes one vector east
 * (instead of its partial sums) -- without it the chain's cores drift apart while they spin and the run hangs */
__attribute__((noinline)) static void cal_row(int last) {
    cal_spin(((const uint32_t *)(ye_head + YE_CAL_DELAY_OFF))[0]);
    if (last && g_ks > 1) {
        aie::accum<acc32, 16> v = aie::zeros<acc32, 16>();
        if (g_kpos > 0)
            v = aie::accum<acc32, 16>(get_scd_v16acc32());
        if (g_kpos < g_ks - 1)
            put_mcd(v);
    }
}
#define CONV_ROW(rows, wb, p, r, first, last, dst, res) cal_row(last)
#elif !defined(YE_BUSY) &&                                                                                             \
    !defined(YE_CALIB) /* busy (cycles in conv_row) costs two timer reads per call: -0.24 ms/image; KDEFS=YE_BUSY */
#define CONV_ROW(...) conv_row(K, __VA_ARGS__)
#else
#define CONV_ROW(...)                                                                                                  \
    do {                                                                                                               \
        const unsigned long long _t0 = aie::tile::current().cycles();                                                  \
        conv_row(K, __VA_ARGS__);                                                                                      \
        g_busy += aie::tile::current().cycles() - _t0;                                                                 \
        YE_CAL_COUNT();                                                                                                \
    } while (0)
#ifdef YE_CALIB /* (calibration builds only: yk32 has no program memory to spare) */
static int g_ncall;
#define YE_CAL_COUNT() (g_ncall++)
#else
#define YE_CAL_COUNT() ((void)0)
#endif
#endif

// Diagnostic (KDEFS=YE_OTHER, host -DYE_WAITS prints st[4..7]): run_chunk's cycles outside
// conv_row -- [0] load_pass, [1] each pass's loop minus conv_row, [2] each chunk's head
// (input / addend / output acquires), [3] each group's head + tail (task pushes, post, release).
#if defined(YE_OTHER) && defined(YE_KVPU) /* ykpu: no program memory left */
#undef YE_OTHER
#endif
#ifdef YE_OTHER
static unsigned long long g_ot[4];
__attribute__((noinline)) static unsigned long long ot_tn() { return aie::tile::current().cycles(); }
#define OT_T() ot_tn()
#define OT_ADD(k, t) (g_ot[k] += OT_T() - (t))
#else
#define OT_T() 0ULL
#define OT_ADD(k, t) ((void)0)
#endif
// Diagnostic (KDEFS=YE_RGN_ROW | YE_RGN_MAC | YE_RGN_POST | YE_RGN_REQ, host -DYE_RGN): the core raises
// instruction event 0 / 1 at the start / end of ONE code region and the host counts the cycles between them
// with a core performance counter -- a region's cycles without timer reads (two instructions per entry; the
// conv variants have no program memory left for the timers). ROW: a row's kernel call(s) in run_ring /
// run_chunk; MAC: the MAC kernels alone (accumulator loads / stores excluded); POST: post_block; REQ:
// acc_bias + req_row (FULLMID).
#define RG_B() event0()
#define RG_E() event1()
#ifdef YE_RGN_ROW
#define RGROW_B() RG_B()
#define RGROW_E() RG_E()
#else
#define RGROW_B() ((void)0)
#define RGROW_E() ((void)0)
#endif
#ifdef YE_RGN_MAC
#define RGMAC_B() RG_B()
#define RGMAC_E() RG_E()
#else
#define RGMAC_B() ((void)0)
#define RGMAC_E() ((void)0)
#endif
#ifdef YE_RGN_POST
#define RGPOST_B() RG_B()
#define RGPOST_E() RG_E()
#else
#define RGPOST_B() ((void)0)
#define RGPOST_E() ((void)0)
#endif
// SLOT: post_slot + out_release; PBODY: one pass's body (weight lock, load_pass, its rows); HEAD: run_chunk's
// group head (task pushes) + chunk head (input / addend / output locks, deinterleave).
#ifdef YE_RGN_SLOT
#define RGSLOT_B() RG_B()
#define RGSLOT_E() RG_E()
#else
#define RGSLOT_B() ((void)0)
#define RGSLOT_E() ((void)0)
#endif
#ifdef YE_RGN_PBODY
#define RGPBODY_B() RG_B()
#define RGPBODY_E() RG_E()
#else
#define RGPBODY_B() ((void)0)
#define RGPBODY_E() ((void)0)
#endif
#ifdef YE_RGN_HEAD
#define RGHEAD_B() RG_B()
#define RGHEAD_E() RG_E()
#else
#define RGHEAD_B() ((void)0)
#define RGHEAD_E() ((void)0)
#endif
#ifdef YE_RGN_REQ
#define RGREQ_B() RG_B()
#define RGREQ_E() RG_E()
#else
#define RGREQ_B() ((void)0)
#define RGREQ_E() ((void)0)
#endif
static inline int32_t hw(int i) { return ((const int32_t *)ye_head)[i]; }

static void lock_set(int id, int v) {
    AieKcReg kc[1];
    aie_kc_encode_lock(kc, (uint8_t)id, v);
    core_reg_write(kc[0].off, kc[0].val);
}

static void read_head() {
    g_mode = hw(YH_MODE);
    g_kind = hw(YH_KIND);
    g_k = hw(YH_K);
    g_s = hw(YH_S);
    g_cbi = hw(YH_CBI);
    g_cq = hw(YH_CQ);
    g_q = hw(YH_Q);
    g_co = hw(YH_CO);
    g_p = hw(YH_P);
    g_npx = hw(YH_NPX);
    g_mb = hw(YH_MB);
    g_wstc = hw(YH_WSTC);
    g_rinpx = hw(YH_RINPX);
    g_rows = hw(YH_ROWS);
    g_r = hw(YH_R);
    g_g = hw(YH_G);
    g_rows_in = hw(YH_ROWS_IN);
    g_wres = hw(YH_WRES);
    g_flags = hw(YH_FLAGS);
    g_shift = hw(YH_SHIFT);
    g_shift1 = hw(YH_SHIFT1) - 1; // header: S1 + 1, 0 = one stage
    g_shift2 = g_shift - g_shift1;
    g_av = hw(YH_AV);
    g_aa = hw(YH_AA);
    g_ac = hw(YH_AC);
    g_ash = hw(YH_ASH);
    g_cba = hw(YH_CBA);
    g_cb0 = hw(YH_CB0);
    g_nslot = hw(YH_NSLOT);
    g_slot = hw(YH_SLOT);
    g_chunk = hw(YH_CHUNK);
    g_oslot = hw(YH_OSLOT);
    g_rpp = hw(YH_RPP);
    g_ks = hw(YH_KS);
    g_kpos = hw(YH_KPOS);
    g_tpre = hw(YH_TPRE);
    g_tpost = hw(YH_TPOST);
    g_trash = ARENA(hw(YH_A_TRASH));
    g_emit = g_co && g_kpos == g_ks - 1;
    g_w = ARENA(hw(YH_A_W));
    g_ring = ARENA(hw(YH_A_RING));
    g_acc = ARENA(hw(YH_A_ACC));
    g_out = ARENA(hw(YH_A_OUT));
    g_res = ARENA(hw(YH_A_RES));
    g_lutcd = (int16_t *)ARENA(hw(YH_A_LUTCD)); /* the planner writes ye_lut_cd (0x71000) for no room */
    g_bs = g_mode == YM_RING ? g_wstc * 8 : g_rows_in * g_wstc * 8;
    g_obs = g_kind == YK_ATTN ? g_npx * 8 : g_mb * 64; // attention packs rows at W px (memory)
#if YE_OUT_COMPACT
    {   // Compact OUT segments: where the triple kernels never write a row's padding block (odd count of
        // real px blocks), a segment is those blocks only, so the slot LUT (post_slot) runs over real
        // bytes -- up to 25 % fewer. Not with a fused add (the addend rows keep the MB stride); the
        // slot's 32 B pieces must stay a multiple of 4 (the LUT loop is 4 wide): RPP x CO even.
        const int mbv = (g_npx + 7) >> 3;
        // (a fused add is fine: post_block's add pass walks 64 B at a time, and the addend keeps its padded pitch)
        int ok = g_kind == (YE_HAS_DW ? YK_DW : YK_CONV) && (YE_ADD_COMPACT || !(g_flags & YF_ADD)) && g_ks == 1 &&
                 (mbv & 1) && mbv >= 3 && !((g_rpp * g_co) & 1);
#if YE_HAS_DW /* ykdw: pair kernels only; conv_row sends the padded block's bytes to the trash area */
        ok = ok && g_trash != 0;
#elif YE_TRI_ROW /* yk1, yk1r, yk31: conv_row and conv_row_mid both end a row in a triple */
        ok = ok && g_k == (YE_HAS_K1 ? 1 : 3);
#else /* yk32: only FULLMID rows (conv_row_mid + req_row) */
        ok = ok && g_k == 3 && g_s == 2 && g_q > 1 && g_shift1 >= 0;
#endif
        if (ok)
            g_obs = mbv * 64;
    }
#endif
    g_orow_b = g_co * g_obs;
    g_oslot_b = g_rpp * g_orow_b;
    g_res_bs = g_mode == YM_RING ? g_mb * 64 : g_r * g_mb * 64;
    g_res_slot = g_cba * g_res_bs;
    if (g_flags & YF_LUT) { // head LUT[256] (key -128..127) -> the 4-parallel layout
        const int8_t *l = (const int8_t *)ye_head + YE_LUT_OFF;
        for (int j = 0; j < 16; j++) {
            const aie::vector<int16_t, 16> v = aie::unpack(aie::load_v<16>(l + 16 * j));
            aie::store_v(ye_lut_ab + 32 * j, v);
            aie::store_v(ye_lut_ab + 32 * j + 16, v);
            aie::store_v(g_lutcd + 32 * j, v);
            aie::store_v(g_lutcd + 32 * j + 16, v);
        }
    }
}

// n uses of bd on channel ch, as start-queue tasks of <= 255 repeats each.
static void push_task(int s2mm, int ch, int bd, int n) {
    AieKcReg kc[1];
    while (n > 0) {
        const int m = n < 255 ? n : 255;
        if (s2mm)
            aie_kc_encode_s2mm_start(kc, (uint8_t)ch, (uint8_t)bd, (uint32_t)m, 0);
        else
            aie_kc_encode_mm2s_start(kc, (uint8_t)ch, (uint8_t)bd, (uint32_t)m, 0);
        core_reg_write(kc[0].off, kc[0].val);
        n -= m;
    }
}

// Input slots of one (RING) image or (CHUNK) group on S2MM ch0.
static void push_input_tasks() {
    AieKcReg kc[1];
    if (g_kind == YK_ATTN)
        return; // run_attn queues its heads
    if (g_mode == YM_RING) {
        push_task(1, 0, BD_RING, g_rows_in);
        return;
    } else {
        if (g_ks > 1 || g_tpre || g_tpost) { // one chained task per group (Q = 1): drop / chunk / drop / addend
            push_task(1, 0, g_tpre ? BD_TPRE : BD_CHUNK, 1);
            return;
        }
        push_task(1, 0, BD_CHUNK, g_dd ? g_q * g_dd : g_q);
        if (!(g_flags & YF_ADD))
            return;
        aie_kc_encode_s2mm_start(kc, 0, BD_RES, 1, 0);
    }
    core_reg_write(kc[0].off, kc[0].val);
}

// n bytes dropped onto the 2 KB trash (an address pattern of 16 words x 255
// steps of 1 word overlaps itself), then BD next. A BD moves at most 16383
// words: longer drops chain pieces of TRASH_PIECE bytes through BDs bd_x + i.
#define TRASH_PIECE 61440
static void arm_trash(int bd, int bd_x, uint32_t n, int next) {
    AieKcReg kc[8];
    AieKcDims t = {1, 16, 1, 255, 1, 0, 0};
    for (int i = 0; n; i++) {
        const uint32_t m = n > TRASH_PIECE ? TRASH_PIECE : n;
        n -= m;
        const int id = i ? bd_x + i - 1 : bd;
        core_reg_write_block(kc, aie_kc_encode_bd_nd(kc, (uint8_t)id, (uintptr_t)g_trash, m, n ? bd_x + i : next, -1, 0,
                                                     -1, 0, 0, 0, 0, -1, &t));
    }
}

// Program this layer's channels (all BDs own their iteration ring).
static void arm_layer(int pkt, int ooo) {
    AieKcReg kc[8];
    const int add = (g_flags & YF_ADD) != 0;
    g_dd = 0;
#if YE_HAS_K32
    {
        const int n = g_cq * g_rows_in; // lock values are 6-bit signed: <= 31 rows ahead
        if (g_kind == YK_CONV && g_mode != YM_RING && g_k == 3 && g_s == 2 && g_ks == 1 && !g_tpre && !g_tpost &&
            !add && n <= 31 && n * g_nslot <= 64 && g_slot == n * g_wstc * 8)
            g_dd = n;
    }
#endif
    lock_set(LK_IN_EMPTY, g_dd ? (g_dd * g_nslot < 31 ? g_dd * g_nslot : 31) : g_nslot);
    lock_set(LK_IN_FULL, 0);
    lock_set(LK_RES_EMPTY, 2);
    lock_set(LK_RES_FULL, 0);
    lock_set(LK_OUT_EMPTY, g_oslot);
    lock_set(LK_OUT_FULL, 0);
    lock_set(LK_W_EMPTY, g_wres ? g_p * g_q : 2);
    lock_set(LK_W_FULL, g_wkeep ? g_p * g_q : 0); // kept weights: every chunk is "full" already
    // weights: resident (every chunk its own slot) or a 2-slot ring
    // resident: all chunks now; streamed (CHUNK): one group's Q x P chunks at a
    // time, queued group by group by run_chunk (no per-layer cap on groups)
    const int nchunks = g_wres || g_mode == YM_RING ? g_p * g_q : g_q * g_p;
    AieKcDims d = {0, 0, 0, 0, 0, (uint32_t)g_chunk / 4, (uint32_t)(g_wres ? g_p * g_q : 2)};
    if (g_co && !g_wkeep) {
        core_reg_write_block(kc, aie_kc_encode_bd_nd(kc, BD_W, (uintptr_t)g_w, g_chunk, -1, LK_W_EMPTY, -1, LK_W_FULL,
                                                     1, 0, 0, 0, -1, &d));
        push_task(1, 1, BD_W, nchunks);
    }
    if (g_kind == YK_ATTN) {
        // per head one group [Q][K][V], landed whole (own heads) or dropped
        AieKcDims t = {1, 16, 1, 255, 1, 0, 0};
        core_reg_write_block(kc, aie_kc_encode_bd(kc, BD_CHUNK, (uintptr_t)g_ring, g_slot, -1, LK_IN_EMPTY, -1,
                                                  LK_IN_FULL, 1, 0, 0, 0, -1));
        core_reg_write_block(
            kc, aie_kc_encode_bd_nd(kc, BD_TPRE, (uintptr_t)g_trash, g_slot, -1, -1, 0, -1, 0, 0, 0, 0, -1, &t));
    } else if (g_mode == YM_RING) {
        // one input row per use: [CBI][WSTC][8], RINPX px of each block
        // (d0 = one px, d1 = px: a row may exceed d0's 255-word wrap)
        AieKcDims r = {1, 2, 2, (uint32_t)g_rinpx, (uint32_t)g_wstc * 2, (uint32_t)g_slot / 4, (uint32_t)g_nslot};
        g_rdd = YE_HAS_K32 && g_kind == YK_CONV && g_k == 3 && g_s == 2 && g_cbi == 1 && !add;
        if (g_rdd) // d0 = a px, d1 = even / odd half, d2 = px pair (as CHUNK's g_dd): no k3s2_deint pass per row
            r = AieKcDims{1, 2, (uint32_t)g_wstc, 2, 2, (uint32_t)g_slot / 4, (uint32_t)g_nslot};
        core_reg_write_block(kc,
                             aie_kc_encode_bd_nd(kc, BD_RING, (uintptr_t)g_ring, g_cbi * g_rinpx * 8, add ? BD_RES : -1,
                                                 LK_IN_EMPTY, -1, LK_IN_FULL, 1, 0, 0, 0, -1, &r));
        if (add) { // the addend row rides right after each input row: [CBA][NPX] -> [CBA][MB*8][8]
            AieKcDims a = {1, (uint32_t)g_npx * 2, (uint32_t)g_mb * 16, (uint32_t)g_cba, 0, (uint32_t)g_res_slot / 4,
                           2};
            core_reg_write_block(kc, aie_kc_encode_bd_nd(kc, BD_RES, (uintptr_t)g_res, g_cba * g_npx * 8, -1,
                                                         LK_RES_EMPTY, -1, LK_RES_FULL, 1, 0, 0, 0, -1, &a));
        }
    } else {
        // one Cin chunk of a row group per use: [CQ][ROWS_IN][RINPX] -> [CQ][ROWS_IN][WSTC][8]
        AieKcDims c = {1,
                       (uint32_t)g_rinpx * 2,
                       (uint32_t)g_wstc * 2,
                       (uint32_t)g_rows_in,
                       (uint32_t)(g_rows_in * g_wstc * 2),
                       (uint32_t)g_slot / 4,
                       (uint32_t)g_nslot};
        // cascade layers (Q = 1) chain a group's pieces into one task
        const int after = g_ks > 1 || g_tpre || g_tpost ? (g_tpost ? BD_TPOST : add ? BD_RES : -1) : -1;
        if (g_dd) { // one row per use: d0 = a px, d1 = even / odd half, d2 = px pair; iteration = row
            c = AieKcDims{1, 2, (uint32_t)g_wstc, 2, 2, (uint32_t)g_wstc * 2, (uint32_t)(g_dd * g_nslot)};
            core_reg_write_block(kc, aie_kc_encode_bd_nd(kc, BD_CHUNK, (uintptr_t)g_ring, g_rinpx * 8, -1, LK_IN_EMPTY,
                                                         -1, LK_IN_FULL, 1, 0, 0, 0, -1, &c));
        } else
            core_reg_write_block(kc, aie_kc_encode_bd_nd(kc, BD_CHUNK, (uintptr_t)g_ring,
                                                         g_cq * g_rows_in * g_rinpx * 8, after, LK_IN_EMPTY, -1,
                                                         LK_IN_FULL, 1, 0, 0, 0, -1, &c));
        // blocks of other cores' K shares (or channel blocks) land on 2 KB of trash
        const uint32_t blkb = (uint32_t)(g_rows_in * g_rinpx * 8);
        if (g_tpre)
            arm_trash(BD_TPRE, BD_TPRE_X, g_tpre * blkb, BD_CHUNK);
        if (g_tpost)
            arm_trash(BD_TPOST, BD_TPOST_X, g_tpost * blkb, add ? BD_RES : -1);
        AieKcDims t = {1, 16, 1, 255, 1, 0, 0};
        if (add && !g_emit) // the addend is the chain tail's: drop it
            core_reg_write_block(kc, aie_kc_encode_bd_nd(kc, BD_RES, (uintptr_t)g_trash, g_cba * g_r * g_npx * 8, -1,
                                                         -1, 0, -1, 0, 0, 0, 0, -1, &t));
        else if (add) { // the group's addend: [CBA][R][NPX] -> [CBA][R][MB*8][8]
            AieKcDims a = {1,
                           (uint32_t)g_npx * 2,
                           (uint32_t)g_mb * 16,
                           (uint32_t)g_r,
                           (uint32_t)(g_r * g_mb * 16),
                           (uint32_t)g_res_slot / 4,
                           2};
            core_reg_write_block(kc, aie_kc_encode_bd_nd(kc, BD_RES, (uintptr_t)g_res, g_cba * g_r * g_npx * 8, -1,
                                                         LK_RES_EMPTY, -1, LK_RES_FULL, 1, 0, 0, 0, -1, &a));
        }
    }
    push_input_tasks();
#ifdef YE_NO_OUT /* experiment: no output stream -- is the output path the bottleneck? */
    if (0) {
#else
    if (g_emit) { // output: one packet per RPP rows = [RPP][CO][NPX] of an OUT slot [RPP][CO][MB*8][8]
#endif
        AieKcDims o = {1,
                       (uint32_t)g_npx * 2,
                       (uint32_t)g_obs / 4,
                       (uint32_t)g_co,
                       (uint32_t)g_orow_b / 4,
                       (uint32_t)g_oslot_b / 4,
                       (uint32_t)g_oslot};
        core_reg_write_block(kc, aie_kc_encode_bd_nd(kc, BD_OUT, (uintptr_t)g_out, g_rpp * g_co * g_npx * 8, -1,
                                                     LK_OUT_FULL, -1, LK_OUT_EMPTY, 1, 1, pkt, 0, ooo, &o));
        volatile int npk = 0; // g_rows / g_rpp without the software divide (volatile: chess turns the
        for (int t = g_rpp; t <= g_rows; t += g_rpp) // counting loop back into a udiv call otherwise)
            npk = npk + 1;
        push_task(0, 0, BD_OUT, npk);
    }
}

// ---- epilogue -------------------------------------------------------------------

struct Ep {
    aie::vector<int16_t, 32> m[2]; // per N-block, lanes [4 px][8 co]
    Acc bias[2];                   // per N-block, lanes [8 px][8 co]
};
static Ep g_ep;

// Pass p's epilogue constants (output blocks p*2, p*2+1 of this core).
static void load_pass(const int8_t *wb) { // a chunk opens with its pass's {B int32[16], M int16[16]}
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

// 64 accumulator lanes ([8 px][8 co]) of N-block nb -> requantized p (int8) at dst.
static inline void req64(const Acc &c, int nb, int8_t *dst, int sh1, int sh2, int sh) {
#ifdef YE_NO_REQ /* experiment (timing only, wrong output): one SRS to int8, no int32 + per-channel multiply */
    for (int h = 0; h < 2; h++)
        aie::store_v(dst + h * 32, c.template extract<32>(h).template to_vector<int8_t>(sh));
    return;
#endif
    if (sh1 >= 0) { // two stage: sat16(acc >> S1) x M (int16 x int16) >> (S - S1)
        for (int h = 0; h < 2; h++) {
            const aie::vector<int16_t, 32> t = c.template extract<32>(h).template to_vector<int16_t>(sh1);
            aie::store_v(dst + h * 32, aie::mul(t, g_ep.m[nb]).template to_vector<int8_t>(sh2));
        }
        return;
    }
    for (int h = 0; h < 2; h++) {
        const aie::vector<int32_t, 32> x = c.template extract<32>(h).template to_vector<int32_t>(0);
        aie::store_v(dst + h * 32, aie::mul(x, g_ep.m[nb]).template to_vector<int8_t>(sh));
    }
}

// LUT (SiLU) and the fused add over n32 32-byte pieces of one OUT block, in
// place; res: the block's addend. A loop of its own so it software-pipelines.
// The lookup is constructed here, next to its use: aie::parallel_lookup
// pre-biases its table pointers only when its constructor can PROVE (chess
// manifest) the table covers the key space, and fetch() re-decides that by
// itself -- built in one function and used in a non-inlined other, the bias is
// applied twice and the lookup reads garbage.
__attribute__((noinline)) static void post_block(int8_t *__restrict d, const int8_t *__restrict res, int n32) {
    const Lut lut(256, (const int8_t *)ye_lut_ab, (const int8_t *)g_lutcd);
    Lookup lk(lut, 0, 128);
    // 4 independent lookups per iteration, every load before any store: the
    // API keeps its table pointers as plain int*, so the compiler will not
    // overlap a store with the next lookup -- n32 is a multiple of 4 (MB even)
    if (!(g_flags & YF_ADD)) {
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
    const aie::vector<int16_t, 32> av = aie::broadcast<int16_t, 32>((int16_t)g_av);
    const aie::vector<int16_t, 32> aa = aie::broadcast<int16_t, 32>((int16_t)g_aa);
    const aie::vector<int32_t, 32> ac = aie::broadcast<int32_t, 32>(g_ac);
    const int use_lut = (g_flags & YF_LUT) != 0;
    for (int i = 0; i < n32; i += 2)
        chess_prepare_for_pipelining chess_loop_range(1, ) {
            aie::vector<int8_t, 32> v0 = aie::load_v<32>(d + i * 32), v1 = aie::load_v<32>(d + i * 32 + 32);
            if (use_lut) {
                v0 = lk.fetch(v0);
                v1 = lk.fetch(v1);
            }
            aie::accum<acc32, 32> r0, r1;
            r0.from_vector(ac, 0);
            r1.from_vector(ac, 0);
            r0 = aie::mac(r0, aie::unpack(v0), av);
            r1 = aie::mac(r1, aie::unpack(v1), av);
            r0 = aie::mac(r0, aie::unpack(aie::load_v<32>(res + i * 32)), aa);
            r1 = aie::mac(r1, aie::unpack(aie::load_v<32>(res + i * 32 + 32)), aa);
            aie::store_v(d + i * 32, r0.template to_vector<int8_t>(g_ash));
            aie::store_v(d + i * 32 + 32, r1.template to_vector<int8_t>(g_ash));
        }
}

// SiLU without a fused add: one LUT pass over a whole OUT packet slot right before it
// leaves, instead of one short post_block call per row and block -- the loop runs
// at its steady 0.46 cycles/byte instead of ~0.8 with prologues (same bytes, same table).
#ifdef YE_LUT_PER_ROW
#define YF_LUT_ROW YF_LUT
static inline void post_slot(int) {}
#else
#define YF_LUT_ROW 0
static inline void post_slot(int pko) { // pko: the packet's OUT slot (callers count it: no udiv)
    if ((g_flags & (YF_LUT | YF_ADD)) != YF_LUT)
        return;
    const unsigned long long t0 = aie::tile::current().cycles();
    { RGPOST_B(); post_block(g_out + pko * g_oslot_b, g_out, g_oslot_b >> 5); RGPOST_E(); }
    chess_memory_fence(); // the LUT's stores land before the release hands the slot to the DMA
    g_busy += aie::tile::current().cycles() - t0;
    PH_ADD(g_ph_post, t0); // YE_PHASES: the slot LUT is post work too
}
#endif

// ---- cascade (K split over a chain of cores, west -> east) ------------------------
static inline void put_acc(const Acc &a) {
    for (int i = 0; i < 4; i++)
        put_mcd(a.template extract<16>(i));
}
static inline Acc get_acc() {
    Acc a;
    for (int i = 0; i < 4; i++)
        a.insert(i, aie::accum<acc32, 16>(get_scd_v16acc32()));
    return a;
}

// ---- MAC kernels: 2 px blocks (16 output px) x 2 co blocks ------------------------
// rows[kh]: input row kh's slot data at the first px of the pair's window; bs:
// bytes between input blocks; wb: chunk; ncb: input blocks of the chunk.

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

// (YE_TRI / YE_TRI_ROW / YE_TRI_ANY: defined with the variant switches at the top)
#if defined(YE_KV1)
#define TRI_MAC(row, rowb) k1_tri(row, wb, ncb, bs, d00, d01, d10, d11, d20, d21)
#elif defined(YE_KV31)
#define TRI_MAC(row, rowb) k3s1_tri_s(row, rowb, wb, ncb, bs, d00, d01, d10, d11, d20, d21)
#else
#define TRI_MAC(row, rowb) k3s2_tri_s(row, rowb, wb, ncb, bs, h2, d00, d01, d10, d11, d20, d21)
#endif
static inline void k1_tri(const int8_t *row, const int8_t *wb, int ncb, int bs, MM &c00, MM &c01, MM &c10, MM &c11,
                          MM &c20, MM &c21) {
    for (int kc = 0; kc < ncb; kc++)
        chess_prepare_for_pipelining chess_loop_range(1, ) {
            const int8_t *a = row + kc * bs, *b = wb + kc * 128;
            const aie::vector<int8_t, 64> a0 = LD64(a), a1 = LD64(a + 64), a2 = LD64(a + 128), b0 = LD64(b),
                                          b1 = LD64(b + 64);
            c00.mac(a0, b0);
            c01.mac(a0, b1);
            c10.mac(a1, b0);
            c11.mac(a1, b1);
            c20.mac(a2, b0);
            c21.mac(a2, b1);
        }
}

// kh and kc flattened into one pipelined loop (one prologue per tile visit):
// iteration i walks kh-major, kc-minor
static inline void k3s1_pair(const int8_t *const *rows, const int8_t *wb, int ncb, int bs, MM &cA0, MM &cA1, MM &cB0,
                             MM &cB1) {
    const int n = 3 * ncb;
    for (int i = 0, kh = 0, kc = 0; i < n; i++)
        chess_prepare_for_pipelining chess_loop_range(3, ) {
            const int8_t *seg = rows[kh] + kc * bs;
            const aie::vector<int8_t, 64> v0 = LD64(seg), v1 = LD64(seg + 64), v2 = LD64(seg + 128);
            const int8_t *bk = wb + (kh * 3 * ncb + kc) * 128;
            for (int kw = 0; kw < 3; kw++)
                chess_unroll_loop() {
                    const int8_t *b = bk + kw * ncb * 128;
                    const aie::vector<int8_t, 64> b0 = LD64(b), b1 = LD64(b + 64);
                    const aie::vector<int8_t, 64> aA = aie::shuffle_down_fill(v0, v1, kw * 8);
                    const aie::vector<int8_t, 64> aB = aie::shuffle_down_fill(v1, v2, kw * 8);
                    cA0.mac(aA, b0);
                    cA1.mac(aA, b1);
                    cB0.mac(aB, b0);
                    cB1.mac(aB, b1);
                }
            if (++kc == ncb) {
                kc = 0;
                kh++;
            }
        }
}

// 3x3 s2 on deinterleaved rows: each slot row is [even px | odd px] (k3s2_deint,
// once per arrival), the odd half at byte offset h2. Output px q reads input
// 2q + kw: kw 0 -> even q, kw 1 -> odd q, kw 2 -> even q + 1 (one 8-byte shift).
static inline void k3s2_pair(const int8_t *const *rows, const int8_t *wb, int ncb, int bs, int h2, MM &cA0, MM &cA1,
                             MM &cB0, MM &cB1) {
    const int n = 3 * ncb;
    for (int i = 0, kh = 0, kc = 0; i < n; i++)
        chess_prepare_for_pipelining chess_loop_range(3, ) {
            const int8_t *seg = rows[kh] + kc * bs;
            const aie::vector<int8_t, 64> e0 = LD64(seg), e1 = LD64(seg + 64), e2 = LD64(seg + 128),
                                          o0 = LD64(seg + h2), o1 = LD64(seg + h2 + 64);
            const aie::vector<int8_t, 64> aA[3] = {e0, o0, aie::shuffle_down_fill(e0, e1, 8)};
            const aie::vector<int8_t, 64> aB[3] = {e1, o1, aie::shuffle_down_fill(e1, e2, 8)};
            const int8_t *bk = wb + (kh * 3 * ncb + kc) * 128;
            for (int kw = 0; kw < 3; kw++)
                chess_unroll_loop() {
                    const int8_t *b = bk + kw * ncb * 128;
                    const aie::vector<int8_t, 64> b0 = LD64(b), b1 = LD64(b + 64);
                    cA0.mac(aA[kw], b0);
                    cA1.mac(aA[kw], b1);
                    cB0.mac(aB[kw], b0);
                    cB1.mac(aB[kw], b1);
                }
            if (++kc == ncb) {
                kc = 0;
                kh++;
            }
        }
}

// The same two loops for CHUNK slots, whose three rows are rowb bytes apart: the
// operand pointers advance by increments (no rows[] array, no index multiplies).
static inline void k3s1_pair_s(const int8_t *row0, int rowb, const int8_t *wb, int ncb, int bs, MM &cA0, MM &cA1,
                               MM &cB0, MM &cB1) {
    const int n = 3 * ncb, rskip = rowb - ncb * bs, wskip = 2 * ncb * 128, wkw = ncb * 128;
    const int8_t *seg = row0, *bk = wb;
    for (int i = 0, kc = 0; i < n; i++)
        chess_prepare_for_pipelining chess_loop_range(3, ) {
            const aie::vector<int8_t, 64> v0 = LD64(seg), v1 = LD64(seg + 64), v2 = LD64(seg + 128);
            for (int kw = 0; kw < 3; kw++)
                chess_unroll_loop() {
                    const int8_t *b = bk + kw * wkw;
                    const aie::vector<int8_t, 64> b0 = LD64(b), b1 = LD64(b + 64);
                    const aie::vector<int8_t, 64> aA = aie::shuffle_down_fill(v0, v1, kw * 8);
                    const aie::vector<int8_t, 64> aB = aie::shuffle_down_fill(v1, v2, kw * 8);
                    cA0.mac(aA, b0);
                    cA1.mac(aA, b1);
                    cB0.mac(aB, b0);
                    cB1.mac(aB, b1);
                }
            seg += bs;
            bk += 128;
            if (++kc == ncb) {
                kc = 0;
                seg += rskip;
                bk += wskip;
            }
        }
}
static inline void k3s1_tri_s(const int8_t *row0, int rowb, const int8_t *wb, int ncb, int bs, MM &cA0, MM &cA1,
                              MM &cB0, MM &cB1, MM &cC0, MM &cC1) {
    const int n = 3 * ncb, rskip = rowb - ncb * bs, wskip = 2 * ncb * 128, wkw = ncb * 128;
    const int8_t *seg = row0, *bk = wb;
    for (int i = 0, kc = 0; i < n; i++)
        chess_prepare_for_pipelining chess_loop_range(3, ) {
            const aie::vector<int8_t, 64> v0 = LD64(seg), v1 = LD64(seg + 64), v2 = LD64(seg + 128),
                                          v3 = LD64(seg + 192);
            for (int kw = 0; kw < 3; kw++)
                chess_unroll_loop() {
                    const int8_t *b = bk + kw * wkw;
                    const aie::vector<int8_t, 64> b0 = LD64(b), b1 = LD64(b + 64);
                    const aie::vector<int8_t, 64> aA = aie::shuffle_down_fill(v0, v1, kw * 8);
                    const aie::vector<int8_t, 64> aB = aie::shuffle_down_fill(v1, v2, kw * 8);
                    const aie::vector<int8_t, 64> aC = aie::shuffle_down_fill(v2, v3, kw * 8);
                    cA0.mac(aA, b0);
                    cA1.mac(aA, b1);
                    cB0.mac(aB, b0);
                    cB1.mac(aB, b1);
                    cC0.mac(aC, b0);
                    cC1.mac(aC, b1);
                }
            seg += bs;
            bk += 128;
            if (++kc == ncb) {
                kc = 0;
                seg += rskip;
                bk += wskip;
            }
        }
}
static inline void k3s2_pair_s(const int8_t *row0, int rowb, const int8_t *wb, int ncb, int bs, int h2, MM &cA0,
                               MM &cA1, MM &cB0, MM &cB1) {
    const int n = 3 * ncb, rskip = rowb - ncb * bs, wskip = 2 * ncb * 128, wkw = ncb * 128;
    const int8_t *seg = row0, *bk = wb;
    for (int i = 0, kc = 0; i < n; i++)
        chess_prepare_for_pipelining chess_loop_range(3, ) {
            const aie::vector<int8_t, 64> e0 = LD64(seg), e1 = LD64(seg + 64), e2 = LD64(seg + 128),
                                          o0 = LD64(seg + h2), o1 = LD64(seg + h2 + 64);
            const aie::vector<int8_t, 64> aA[3] = {e0, o0, aie::shuffle_down_fill(e0, e1, 8)};
            const aie::vector<int8_t, 64> aB[3] = {e1, o1, aie::shuffle_down_fill(e1, e2, 8)};
            for (int kw = 0; kw < 3; kw++)
                chess_unroll_loop() {
                    const int8_t *b = bk + kw * wkw;
                    const aie::vector<int8_t, 64> b0 = LD64(b), b1 = LD64(b + 64);
                    cA0.mac(aA[kw], b0);
                    cA1.mac(aA[kw], b1);
                    cB0.mac(aB[kw], b0);
                    cB1.mac(aB[kw], b1);
                }
            seg += bs;
            bk += 128;
            if (++kc == ncb) {
                kc = 0;
                seg += rskip;
                bk += wskip;
            }
        }
}

static inline void k3s2_tri_s(const int8_t *row0, int rowb, const int8_t *wb, int ncb, int bs, int h2, MM &cA0,
                              MM &cA1, MM &cB0, MM &cB1, MM &cC0, MM &cC1) {
    const int n = 3 * ncb, rskip = rowb - ncb * bs, wskip = 2 * ncb * 128, wkw = ncb * 128;
    const int8_t *seg = row0, *bk = wb;
    for (int i = 0, kc = 0; i < n; i++)
        chess_prepare_for_pipelining chess_loop_range(3, ) {
            const aie::vector<int8_t, 64> e0 = LD64(seg), e1 = LD64(seg + 64), e2 = LD64(seg + 128),
                                          e3 = LD64(seg + 192), o0 = LD64(seg + h2), o1 = LD64(seg + h2 + 64),
                                          o2 = LD64(seg + h2 + 128);
            const aie::vector<int8_t, 64> aA[3] = {e0, o0, aie::shuffle_down_fill(e0, e1, 8)};
            const aie::vector<int8_t, 64> aB[3] = {e1, o1, aie::shuffle_down_fill(e1, e2, 8)};
            const aie::vector<int8_t, 64> aC[3] = {e2, o2, aie::shuffle_down_fill(e2, e3, 8)};
            for (int kw = 0; kw < 3; kw++)
                chess_unroll_loop() {
                    const int8_t *b = bk + kw * wkw;
                    const aie::vector<int8_t, 64> b0 = LD64(b), b1 = LD64(b + 64);
                    cA0.mac(aA[kw], b0);
                    cA1.mac(aA[kw], b1);
                    cB0.mac(aB[kw], b0);
                    cB1.mac(aB[kw], b1);
                    cC0.mac(aC[kw], b0);
                    cC1.mac(aC[kw], b1);
                }
            seg += bs;
            bk += 128;
            if (++kc == ncb) {
                kc = 0;
                seg += rskip;
                bk += wskip;
            }
        }
}

// Split n slot rows of WSTC px in place into [even px | odd px] (3x3 s2 input).
// Evens go behind the read position; odds through scratch (half a row).
__attribute__((noinline)) static void k3s2_deint(int8_t *rows, int n, int8_t *scratch) {
    const int half = g_wstc >> 1, nv = half >> 3; // 64-byte vectors per half (WSTC % 16 == 0)
    for (int r = 0; r < n; r++) {
        int8_t *row = rows + r * g_wstc * 8;
        for (int m = 0; m < nv; m++)
            chess_prepare_for_pipelining chess_loop_range(1, ) {
                const aie::vector<int8_t, 128> v = aie::concat(LD64(row + m * 128), LD64(row + m * 128 + 64));
                aie::store_v(scratch + m * 64, aie::filter_odd(v, 8));
                aie::store_v(row + m * 64, aie::filter_even(v, 8));
            }
        for (int m = 0; m < nv; m++)
            chess_prepare_for_pipelining chess_loop_range(1, ) {
                aie::store_v(row + half * 8 + m * 64, LD64(scratch + m * 64));
            }
    }
}

// Depthwise 3x3 s1, one pass (2 channel blocks) x 2 px blocks: input block
// nb of the core's chunk feeds output block nb; w: [tap 9][nb 2][64] (each
// channel's tap weight replicated over the tile's 8 px).
static inline void dw_pair(const int8_t *const *rows, const int8_t *w, int bs, MM &cA0, MM &cA1, MM &cB0, MM &cB1) {
    Acc a[2][2] = {{cA0.to_accum(), cA1.to_accum()}, {cB0.to_accum(), cB1.to_accum()}};
    for (int nb = 0; nb < 2; nb++)
        for (int kh = 0; kh < 3; kh++) {
            const int8_t *seg = rows[kh] + nb * bs;
            const aie::vector<int8_t, 64> v0 = LD64(seg), v1 = LD64(seg + 64), v2 = LD64(seg + 128);
            for (int kw = 0; kw < 3; kw++)
                chess_unroll_loop() {
                    const aie::vector<int8_t, 64> wt = LD64(w + ((kh * 3 + kw) * 2 + nb) * 64);
                    a[0][nb] = aie::mac(a[0][nb], aie::shuffle_down_fill(v0, v1, kw * 8), wt);
                    a[1][nb] = aie::mac(a[1][nb], aie::shuffle_down_fill(v1, v2, kw * 8), wt);
                }
        }
    cA0 = MM(a[0][0]);
    cA1 = MM(a[0][1]);
    cB0 = MM(a[1][0]);
    cB1 = MM(a[1][1]);
}

#if YE_HAS_PU
// Nearest 2x upsample of one output row, pass p's channel blocks: output px
// 2i, 2i + 1 <- input px i (an 8-byte zip of a vector with itself). The row
// pair 2h, 2h + 1 both read input row h (run_chunk picks the source row).
__attribute__((noinline)) static void up_row(const int8_t *src, int p, int8_t *dst) {
    const int nvalid = g_co - p * 2;
    for (int nb = 0; nb < (nvalid > 1 ? 2 : 1); nb++) {
        const int8_t *sp = src + (p * 2 + nb) * g_bs;
        int8_t *dp = dst + (p * 2 + nb) * g_mb * 64;
        for (int j = 0; j < g_mb; j++)
            chess_prepare_for_pipelining {
                const aie::vector<int8_t, 32> v = aie::load_v<32>(sp + j * 32);
                const auto z = aie::interleave_zip(v, v, 8);
                aie::store_v(dp + j * 64, aie::concat(z.first, z.second));
            }
    }
}

// Max pool, clipped K x K window (s 1), output row oh of pass p's blocks. The
// slot holds every input row of the image; the vertical max goes to g_res with
// 8 px replicas of the edge px each side (= the clipped window), then each 4-px
// vector is the max of K px-shifted (8-byte aligned) loads.
__attribute__((noinline)) static void pool_row(const int8_t *src, int p, int oh, int8_t *dst) {
    const int h = g_k >> 1, H = g_rows_in, W = g_npx, nv = W >> 2;
    const int y0 = oh - h < 0 ? 0 : oh - h, y1 = oh + h >= H ? H - 1 : oh + h;
    int8_t *t = g_res + 64; // px 0 of the vertical-max row
    const int nvalid = g_co - p * 2;
    for (int nb = 0; nb < (nvalid > 1 ? 2 : 1); nb++) {
        const int8_t *sp = src + (p * 2 + nb) * g_bs + y0 * g_wstc * 8;
        for (int j = 0; j < nv; j++) {
            aie::vector<int8_t, 32> m = aie::load_v<32>(sp + j * 32);
            for (int y = 1; y <= y1 - y0; y++)
                m = aie::max(m, aie::load_v<32>(sp + y * g_wstc * 8 + j * 32));
            aie::store_v(t + j * 32, m);
        }
        chess_memory_fence();
        int32_t *t32 = (int32_t *)t; // a px is two words
        const int32_t a0 = t32[0], a1 = t32[1], b0 = t32[2 * W - 2], b1 = t32[2 * W - 1];
        for (int i = 0; i < 8; i++) {
            t32[-2 - 2 * i] = a0;
            t32[-1 - 2 * i] = a1;
            t32[2 * W + 2 * i] = b0;
            t32[2 * W + 2 * i + 1] = b1;
        }
        chess_memory_fence();
        int8_t *dp = dst + (p * 2 + nb) * g_mb * 64;
        for (int j = 0; j < nv; j++) {
            const int8_t *q = t + (j * 4 - h) * 8;
            aie::vector<int8_t, 32> m = aie::load_unaligned_v<32>(q, 8);
            for (int d = 1; d < g_k; d++)
                m = aie::max(m, aie::load_unaligned_v<32>(q + d * 8, 8));
            aie::store_v(dp + j * 32, m);
        }
    }
}
#endif

// ACC layout (CHUNK, Q > 1): [p][r][j][nb][64] int32.
static inline int8_t *acc_at(int p, int r, int j, int nb) {
    return g_acc + ((((p * g_r + r) * g_mb + j) * 2 + nb) << 8);
}
#define ACC_AT(p, r, j, nb) (acc0 + ((((p) * rr + (r)) * mb + (j)) * 2 + (nb) << 8))

// The layer's invariants a row function needs, read from the globals ONCE per layer (rowk_init) and handed
// down: conv_row used to reload ~20 globals on every call (the int8 stores may alias any global), ~60 cycles
// of the ~280 a call spends without a vector instruction. In the single-schedule variants the row functions
// are inlined into their one call site (YE_ROW_ATTR), so the fields live in registers across the row loops.
struct RowK {
    int ncb, mb, ks, kpos, bs, rr, sh1, sh2, sh, obs, co, k, s, mode, kind, flags, emit, cb0, res_bs, h2;
    int jt_row, jt_mid; // first block of the row's triple (= mb: none) in conv_row / conv_row_mid
    int8_t *acc0;
};
static inline void rowk_init(RowK &K) {
    K.ncb = g_cq, K.mb = g_mb, K.ks = g_ks, K.kpos = g_kpos, K.bs = g_bs, K.rr = g_r;
    K.sh1 = g_shift1, K.sh2 = g_shift2, K.sh = g_shift, K.obs = g_obs, K.co = g_co, K.k = g_k, K.s = g_s;
    K.mode = g_mode, K.kind = g_kind, K.flags = g_flags, K.emit = g_emit, K.cb0 = g_cb0, K.res_bs = g_res_bs;
    K.h2 = g_wstc * 4, K.acc0 = g_acc;
    const int mbv = (g_npx + 7) >> 3, odd = (mbv & 1) && mbv >= 3;
    K.jt_row = K.jt_mid = g_mb;
#if YE_TRI_ROW
    if (g_ks == 1 && g_kind == YK_CONV && g_k == (YE_HAS_K1 ? 1 : 3) && odd)
        K.jt_row = mbv - 3;
#endif
#if YE_TRI_ANY
    if (YE_TRI && g_k == (YE_HAS_K1 ? 1 : 3) && odd)
        K.jt_mid = mbv - 3;
#endif
}
// one schedule per variant = one call site per row function: inline them there
// (CHUNK variants only: inlined into run_ring, yk1r's frame is 1600 B of the core's 1536 B stack)
// (yk31: inlined it is 16766 B of program memory)
#if (defined(YE_KV1) && !defined(YE_KV1R)) || (defined(YE_KV32) && !defined(YE_KV32R))
#define YE_ROW_ATTR static inline __attribute__((always_inline))
#else
#define YE_ROW_ATTR __attribute__((noinline)) static
#endif

// A middle chunk of a K reduction (Q > 1, neither first nor last, no cascade): partial sums in,
// MACs, partial sums out -- no flag tests, no epilogue, so the pair loop stays tight.
#if YE_HAS_K1 || YE_HAS_K31 || YE_HAS_K32
#define YE_MID 1
YE_ROW_ATTR void conv_row_mid(const RowK &K, const int8_t *const *rows, const int8_t *wb, int p, int r) {
    const int ncb = K.ncb, mb = K.mb, bs = K.bs, rr = K.rr, rowb = (int)(rows[1] - rows[0]), h2 = K.h2, jt = K.jt_mid;
    int8_t *const acc0 = K.acc0;
    (void)rowb;
    (void)h2;
    for (int j = 0; j < jt; j += 2) { // pairs (jt = mb: no triple)
        int32_t *const a0 = (int32_t *)ACC_AT(p, r, j, 0), *const a1 = (int32_t *)ACC_AT(p, r, j, 1);
        int32_t *const a2 = (int32_t *)ACC_AT(p, r, j + 1, 0), *const a3 = (int32_t *)ACC_AT(p, r, j + 1, 1);
        Acc t;
        t.from_vector(aie::load_v<64>(a0), 0);
        MM c00(t);
        t.from_vector(aie::load_v<64>(a1), 0);
        MM c01(t);
        t.from_vector(aie::load_v<64>(a2), 0);
        MM c10(t);
        t.from_vector(aie::load_v<64>(a3), 0);
        MM c11(t);
        RGMAC_B();
#if YE_HAS_K1
        if (K.k == 1)
            k1_pair(rows[0] + j * 64, wb, ncb, bs, c00, c01, c10, c11);
#endif
#if YE_MAC_K3 && (YE_HAS_K31 || YE_HAS_K32)
        if (K.k == 3) { // CHUNK slot rows are rowb apart: the strided loops
#if YE_HAS_K31
            if (K.s == 1)
                k3s1_pair_s(rows[0] + j * 64, rowb, wb, ncb, bs, c00, c01, c10, c11);
#endif
#if YE_HAS_K32
            if (K.s == 2)
                k3s2_pair_s(rows[0] + j * 64, rowb, wb, ncb, bs, h2, c00, c01, c10, c11);
#endif
        }
#endif
        RGMAC_E();
        aie::store_v(a0, c00.to_accum().template to_vector<int32_t>(0));
        aie::store_v(a1, c01.to_accum().template to_vector<int32_t>(0));
        aie::store_v(a2, c10.to_accum().template to_vector<int32_t>(0));
        aie::store_v(a3, c11.to_accum().template to_vector<int32_t>(0));
    }
#if YE_TRI_ANY
    if (jt < mb) { // the row's last three blocks, j = jt
        const int j = jt;
        int32_t *const a0 = (int32_t *)ACC_AT(p, r, j, 0), *const a1 = (int32_t *)ACC_AT(p, r, j, 1);
        int32_t *const a2 = (int32_t *)ACC_AT(p, r, j + 1, 0), *const a3 = (int32_t *)ACC_AT(p, r, j + 1, 1);
        int32_t *const a4 = (int32_t *)ACC_AT(p, r, j + 2, 0), *const a5 = (int32_t *)ACC_AT(p, r, j + 2, 1);
        Acc u;
        u.from_vector(aie::load_v<64>(a0), 0);
        MM d00(u);
        u.from_vector(aie::load_v<64>(a1), 0);
        MM d01(u);
        u.from_vector(aie::load_v<64>(a2), 0);
        MM d10(u);
        u.from_vector(aie::load_v<64>(a3), 0);
        MM d11(u);
        u.from_vector(aie::load_v<64>(a4), 0);
        MM d20(u);
        u.from_vector(aie::load_v<64>(a5), 0);
        MM d21(u);
        RGMAC_B();
        TRI_MAC(rows[0] + j * 64, rowb);
        RGMAC_E();
        aie::store_v(a0, d00.to_accum().template to_vector<int32_t>(0));
        aie::store_v(a1, d01.to_accum().template to_vector<int32_t>(0));
        aie::store_v(a2, d10.to_accum().template to_vector<int32_t>(0));
        aie::store_v(a3, d11.to_accum().template to_vector<int32_t>(0));
        aie::store_v(a4, d20.to_accum().template to_vector<int32_t>(0));
        aie::store_v(a5, d21.to_accum().template to_vector<int32_t>(0));
    }
#endif
}
// FULLMID (Q > 1, KS = 1): the first and last chunks run conv_row_mid too -- the
// first after acc_bias put the bias in the ACC rows, the last before req_row
// requantizes the row from ACC in a loop of its own -- so every chunk gets the tight
// pair / triple loops instead of conv_row's general body.
#if defined(YE_NO_FULLMID) || defined(YE_KV1) /* A/B switch (KDEFS=YE_NO_FULLMID); yk1: measured slower (17.72 vs 17.66 ms) */
#define YE_FULLMID 0
#else
#define YE_FULLMID 1
#endif
#if YE_FULLMID
__attribute__((noinline)) static void acc_bias(int p, int r) {
    const int mb = g_mb, rr = g_r;
    int8_t *const acc0 = g_acc;
    const aie::vector<int32_t, 64> b0 = g_ep.bias[0].template to_vector<int32_t>(0),
                                   b1 = g_ep.bias[1].template to_vector<int32_t>(0);
    for (int j = 0; j < mb; j++) // not pipelined: program memory (two stores per block)
        chess_loop_range(2, ) {
            aie::store_v((int32_t *)ACC_AT(p, r, j, 0), b0);
            aie::store_v((int32_t *)ACC_AT(p, r, j, 1), b1);
        }
}
__attribute__((noinline)) static void req_row(int p, int r, int8_t *dst, const int8_t *res) {
    const int mb = g_mb, rr = g_r, sh1 = g_shift1, sh2 = g_shift2;
    const int nvalid = g_co - p * 2, obs = g_obs, nblk = obs >> 6; // compact segments: the real blocks only
    const int8_t *const acc0 = g_acc;
    for (int nb = 0; nb < (nvalid > 1 ? 2 : 1); nb++) {
        int8_t *o = dst + (p * 2 + nb) * obs;
        const aie::vector<int16_t, 32> m = g_ep.m[nb];
        for (int j = 0; j < nblk; j++) // two stage only (run_chunk takes FULLMID when SHIFT1 >= 0)
            chess_prepare_for_pipelining chess_loop_range(2, ) {
                Acc t;
                t.from_vector(aie::load_v<64>((const int32_t *)ACC_AT(p, r, j, nb)), 0);
                for (int h = 0; h < 2; h++) {
                    const aie::vector<int16_t, 32> v = t.template extract<32>(h).template to_vector<int16_t>(sh1);
                    aie::store_v(o + j * 64 + h * 32, aie::mul(v, m).template to_vector<int8_t>(sh2));
                }
            }
    }
    if (g_emit && (g_flags & (YF_LUT_ROW | YF_ADD)))
        for (int nb = 0; nb < (nvalid > 1 ? 2 : 1); nb++)
            { RGPOST_B(); post_block(dst + (p * 2 + nb) * g_obs, res + (g_cb0 + p * 2 + nb) * g_res_bs, g_obs >> 5); RGPOST_E(); }
}
#else
static inline void acc_bias(int, int) {}
static inline void req_row(int, int, int8_t *, const int8_t *) {}
#endif
#else
#define YE_MID 0
#define YE_FULLMID 0
static inline void conv_row_mid(const RowK &, const int8_t *const *, const int8_t *, int, int) {}
static inline void acc_bias(int, int) {}
static inline void req_row(int, int, int8_t *, const int8_t *) {}
#endif

// One pass p of one output row: every px pair, full or partial K.
//   rows[kh]: input row kh of the window (slot data at px 0)
//   first/last: chunk q is the first / last of the K reduction
//   dst: OUT slot of the row; res: the row's addend [CBA][MB*8][8] (ADD)
YE_ROW_ATTR void conv_row(const RowK &K, const int8_t *const *rows, const int8_t *wb, int p, int r, int first, int last,
                          int8_t *dst, const int8_t *res) {
#if YE_FULLMID
    // FULLMID: every Q > 1 row goes through conv_row_mid, and the planner gives cascade (KS > 1) plans Q = 1
    // only (yolo_engine.conv_candidates), so this is always a whole-K row
    first = 1;
    last = 1;
#endif
    const int ncb = K.ncb, mb = K.mb, ks = K.ks, kpos = K.kpos, bs = K.bs, rr = K.rr, sh1 = K.sh1, sh2 = K.sh2, sh = K.sh;
    int8_t *const acc0 = K.acc0;
    const int nvalid = K.co - p * 2; // output blocks of this pass that exist (1 or 2)
    const int obs = K.obs, h2 = K.h2, jt = K.jt_row;
    (void)h2;
    (void)rr;
    (void)acc0;
    for (int j = 0; j < jt; j += 2) {
#ifdef YE_DBG_CAPTURE
        g_dbg_on = g_dbg_row && j == 2;
#endif
        MM c00, c01, c10, c11;
        if (first && kpos == 0) {
            c00 = MM(g_ep.bias[0]);
            c01 = MM(g_ep.bias[1]);
            c10 = MM(g_ep.bias[0]);
            c11 = MM(g_ep.bias[1]);
        } else if (first) { // later in a cascade chain: the head added the bias
            const Acc z = aie::zeros<acc32, 64>();
            c00 = MM(z);
            c01 = MM(z);
            c10 = MM(z);
            c11 = MM(z);
        } else {
            Acc t;
            t.from_vector(aie::load_v<64>((const int32_t *)ACC_AT(p, r, j, 0)), 0);
            c00 = MM(t);
            t.from_vector(aie::load_v<64>((const int32_t *)ACC_AT(p, r, j, 1)), 0);
            c01 = MM(t);
            t.from_vector(aie::load_v<64>((const int32_t *)ACC_AT(p, r, j + 1, 0)), 0);
            c10 = MM(t);
            t.from_vector(aie::load_v<64>((const int32_t *)ACC_AT(p, r, j + 1, 1)), 0);
            c11 = MM(t);
        }
        const unsigned long long tm = PH_T();
        RGMAC_B();
#ifdef YE_NO_MAC /* experiment: data movement + epilogue only */
        if (0) {
#else
        if (YE_HAS_K1 && K.k == 1) {
#endif
            k1_pair(rows[0] + j * 64, wb, ncb, bs, c00, c01, c10, c11);
        } else if (YE_HAS_DW) { // depthwise: input blocks p*2.. of the core's chunk
            const int8_t *rw[3];
            for (int kh = 0; kh < 3; kh++)
                rw[kh] = rows[kh] + p * 2 * bs + j * 64;
            dw_pair(rw, wb, bs, c00, c01, c10, c11);
        } else if (YE_MAC_K3 && (YE_HAS_K31 || YE_HAS_K32)) {
            const int8_t *rw[3];
            const int off = j * 64; // s 2: rows are deinterleaved, the even half is the s 1 view
            for (int kh = 0; kh < 3; kh++)
                rw[kh] = rows[kh] + off;
            if (YE_HAS_K31 && K.s == 1) {
#if defined(YE_KV31) && !defined(YE_KV31R) /* yk31: CHUNK only, slot rows evenly spaced */
                k3s1_pair_s(rw[0], (int)(rows[1] - rows[0]), wb, ncb, bs, c00, c01, c10, c11);
#elif defined(YE_KV31R) /* yk31r: RING only */
                k3s1_pair(rw, wb, ncb, bs, c00, c01, c10, c11);
#else
                if (K.mode != YM_RING) // CHUNK slot rows are evenly spaced
                    k3s1_pair_s(rw[0], (int)(rows[1] - rows[0]), wb, ncb, bs, c00, c01, c10, c11);
                else
                    k3s1_pair(rw, wb, ncb, bs, c00, c01, c10, c11);
#endif
            } else if (YE_HAS_K32) {
#if defined(YE_KV32) && !defined(YE_KV32R) /* yk32 runs CHUNK plans only */
                k3s2_pair_s(rw[0], (int)(rows[1] - rows[0]), wb, ncb, bs, h2, c00, c01, c10, c11);
#else
                k3s2_pair(rw, wb, ncb, bs, h2, c00, c01, c10, c11);
#endif
            }
        }
        RGMAC_E();
        PH_ADD(g_ph_mac, tm);
#ifdef YE_DBG_CAPTURE
        if (g_dbg_on) {
            aie::store_v((int32_t *)(ye_dbg + 1728), c10.to_accum().template to_vector<int32_t>(0));
            aie::store_v((int32_t *)(ye_dbg + 1728 + 256), c00.to_accum().template to_vector<int32_t>(0));
            g_dbg_on = 0;
        }
#endif
        if (last && ks > 1) { // cascade: + the west neighbour's partial sums, then pass on or finish
            Acc a00 = c00.to_accum(), a01 = c01.to_accum(), a10 = c10.to_accum(), a11 = c11.to_accum();
            if (kpos > 0) {
                a00 = aie::add(a00, get_acc());
                a01 = aie::add(a01, get_acc());
                a10 = aie::add(a10, get_acc());
                a11 = aie::add(a11, get_acc());
            }
            if (kpos < ks - 1) {
                put_acc(a00);
                put_acc(a01);
                put_acc(a10);
                put_acc(a11);
                continue;
            }
            c00 = MM(a00);
            c01 = MM(a01);
            c10 = MM(a10);
            c11 = MM(a11);
        }
        if (last) {
            // OUT slot [CO][MB*8][8]: block (p*2 + nb), px block j
            int8_t *o0 = dst + (p * 2) * obs + j * 64;
#if YE_HAS_DW && YE_OUT_COMPACT /* compact segments without a triple kernel: a pair's block past the segment is dropped */
            const int pad = (j + 1) * 64 >= obs;
            int8_t *const o1 = pad ? g_trash : o0 + 64, *const o3 = pad ? g_trash + 64 : o0 + obs + 64;
#else
            int8_t *const o1 = o0 + 64, *const o3 = o0 + obs + 64;
#endif
            req64(c00.to_accum(), 0, o0, sh1, sh2, sh);
            req64(c10.to_accum(), 0, o1, sh1, sh2, sh);
            if (nvalid > 1) {
                req64(c01.to_accum(), 1, o0 + obs, sh1, sh2, sh);
                req64(c11.to_accum(), 1, o3, sh1, sh2, sh);
            }
        } else {
            aie::store_v((int32_t *)ACC_AT(p, r, j, 0), c00.to_accum().template to_vector<int32_t>(0));
            aie::store_v((int32_t *)ACC_AT(p, r, j, 1), c01.to_accum().template to_vector<int32_t>(0));
            aie::store_v((int32_t *)ACC_AT(p, r, j + 1, 0), c10.to_accum().template to_vector<int32_t>(0));
            aie::store_v((int32_t *)ACC_AT(p, r, j + 1, 1), c11.to_accum().template to_vector<int32_t>(0));
        }
    }
#if YE_TRI_ROW
    if (jt < mb) { // the row's last three blocks (KS = 1: no cascade)
        const int j = jt;
        MM d00, d01, d10, d11, d20, d21;
        if (first) {
            d00 = d10 = d20 = MM(g_ep.bias[0]);
            d01 = d11 = d21 = MM(g_ep.bias[1]);
        } else {
            Acc u;
            u.from_vector(aie::load_v<64>((const int32_t *)ACC_AT(p, r, j, 0)), 0);
            d00 = MM(u);
            u.from_vector(aie::load_v<64>((const int32_t *)ACC_AT(p, r, j, 1)), 0);
            d01 = MM(u);
            u.from_vector(aie::load_v<64>((const int32_t *)ACC_AT(p, r, j + 1, 0)), 0);
            d10 = MM(u);
            u.from_vector(aie::load_v<64>((const int32_t *)ACC_AT(p, r, j + 1, 1)), 0);
            d11 = MM(u);
            u.from_vector(aie::load_v<64>((const int32_t *)ACC_AT(p, r, j + 2, 0)), 0);
            d20 = MM(u);
            u.from_vector(aie::load_v<64>((const int32_t *)ACC_AT(p, r, j + 2, 1)), 0);
            d21 = MM(u);
        }
        RGMAC_B();
        TRI_MAC(rows[0] + j * 64, (int)(rows[1] - rows[0]));
        RGMAC_E();
        if (last) {
            int8_t *o0 = dst + (p * 2) * obs + j * 64;
            req64(d00.to_accum(), 0, o0, sh1, sh2, sh);
            req64(d10.to_accum(), 0, o0 + 64, sh1, sh2, sh);
            req64(d20.to_accum(), 0, o0 + 128, sh1, sh2, sh);
            if (nvalid > 1) {
                req64(d01.to_accum(), 1, o0 + obs, sh1, sh2, sh);
                req64(d11.to_accum(), 1, o0 + obs + 64, sh1, sh2, sh);
                req64(d21.to_accum(), 1, o0 + obs + 128, sh1, sh2, sh);
            }
        } else {
            aie::store_v((int32_t *)ACC_AT(p, r, j, 0), d00.to_accum().template to_vector<int32_t>(0));
            aie::store_v((int32_t *)ACC_AT(p, r, j, 1), d01.to_accum().template to_vector<int32_t>(0));
            aie::store_v((int32_t *)ACC_AT(p, r, j + 1, 0), d10.to_accum().template to_vector<int32_t>(0));
            aie::store_v((int32_t *)ACC_AT(p, r, j + 1, 1), d11.to_accum().template to_vector<int32_t>(0));
            aie::store_v((int32_t *)ACC_AT(p, r, j + 2, 0), d20.to_accum().template to_vector<int32_t>(0));
            aie::store_v((int32_t *)ACC_AT(p, r, j + 2, 1), d21.to_accum().template to_vector<int32_t>(0));
        }
    }
#endif
#ifdef YE_NO_POST /* experiment: no LUT / add pass */
    if (0)
#else
    if (last && K.emit && (K.flags & (YF_LUT_ROW | YF_ADD)))
#endif
    {
        const unsigned long long tp = PH_T();
        for (int nb = 0; nb < (nvalid > 1 ? 2 : 1); nb++)
            { RGPOST_B(); post_block(dst + (p * 2 + nb) * obs, res + (K.cb0 + p * 2 + nb) * K.res_bs, obs >> 5); RGPOST_E(); }
        PH_ADD(g_ph_post, tp);
    }
}

// RING: rows stream through NSLOT one-row slots; all P chunks resident.
__attribute__((noinline)) static void run_ring() {
    RowK K;
    rowk_init(K);
    const int add = (g_flags & YF_ADD) != 0;
    int have = 0, freed = 0;
    for (int p = 0; p < g_p; p++)
        LK_ACQW(LK_W_FULL, 1, YW_W);
    // ADD: each input row brings an addend row; the first K - 1 (output rows
    // -K+1 .. -1) are padding the stream carries so every row has a partner
    for (int i = 0; YE_IN_ON && add && i < g_k - 1; i++) {
        LK_ACQW(LK_RES_FULL, 1, YW_IN);
        LK_REL(LK_RES_EMPTY, 1);
    }
    // no udiv per row (a software routine on the core): slot / packet positions as counters
    int sb = 0, pk = 0, pr = 0, pko = 0; // slot of input row oh * s; packet, row within it, packet slot
    // the layer in locals (conv_row is a call; every global would be re-loaded per row / pass)
    const int P = g_p, KK = g_k, SS = g_s, NS = g_nslot, slotb = g_slot, chunkb = g_chunk, RPP = g_rpp;
    const int OS = g_oslot, oslotb = g_oslot_b, orowb = g_orow_b, resslot = g_res_slot, emit = g_emit;
    int8_t *const ring = g_ring, *const out = g_out, *const res0 = g_res, *const w0 = g_w;
    const int ROWS = g_rows;
    for (int oh = 0; oh < ROWS; oh++) {
        const int need = oh * SS + KK;
        if (need > have) {
            if (YE_IN_ON)
                LK_ACQW(LK_IN_FULL, need - have, YW_IN);
            if (YE_HAS_K32 && KK == 3 && SS == 2 && !g_rdd)
                for (int y = have; y < need; y++)
                    k3s2_deint(ring + (y % NS) * slotb, g_cbi, g_trash + 2048);
            have = need;
        }
        // the addend of row oh rides with input row oh + K - 1 (s = 1)
        if (YE_IN_ON && add)
            LK_ACQW(LK_RES_FULL, 1, YW_IN);
        const int8_t *rows[3];
        for (int kh = 0, sl = sb; kh < KK; kh++, sl = sl + 1 == NS ? 0 : sl + 1)
            rows[kh] = ring + sl * slotb;
        const int8_t *res = res0 + ((oh + KK - 1) & 1) * resslot;
        int8_t *dst = out + pko * oslotb + pr * orowb;
        if (YE_OUT_ON && emit && pr == 0)
            LK_ACQW(LK_OUT_EMPTY, 1, YW_OUT);
        RGPBODY_B();
        for (int p = 0; p < P; p++) {
            load_pass(w0 + p * chunkb);
#ifdef YE_DBG_CAPTURE
            g_dbg_row = oh == g_rows - 1; // capture pair j = 2 of the last row
#endif
            RGROW_B();
            CONV_ROW(rows, w0 + p * chunkb + YE_PRM_CHUNK, p, 0, 1, 1, dst, res);
            RGROW_E();
        }
        RGPBODY_E();
        chess_memory_fence();
        if (YE_OUT_ON && emit && pr == RPP - 1) {
            RGSLOT_B();
            post_slot(pko);
            out_release();
            RGSLOT_E();
        }
        if (++pr == RPP) {
            pr = 0;
            pk++;
            pko = pko + 1 == OS ? 0 : pko + 1;
        }
        for (sb += SS; sb >= NS;)
            sb -= NS;
        if (YE_IN_ON && add)
            LK_REL(LK_RES_EMPTY, 1);
        const int done = (oh + 1) * SS; // input rows no later output row reads
        const int rel = (done < have ? done : have) - freed;
        if (YE_IN_ON && rel > 0 && oh + 1 < ROWS) {
            LK_REL(LK_IN_EMPTY, rel);
            freed += rel;
        }
    }
    if (YE_IN_ON && have > freed)
        LK_REL(LK_IN_EMPTY, have - freed);
}

// CHUNK: per group of R rows, Q chunk slots (q outer), passes inner.
__attribute__((noinline)) static void run_chunk() {
    RowK K;
    rowk_init(K);
    const int add = (g_flags & YF_ADD) != 0;
    int w = 0; // weight chunk counter (streamed: ring position)
    int cs = 0, pk = 0, pr = 0, pko = 0; // chunk slot; output packet, its first row here, packet slot (no udiv)
    // the layer's geometry in locals: conv_row is a call, so every global would be re-read (and
    // waited for) on every pass
    const int P = g_p, R = g_r, wres = g_wres, chunkb = g_chunk, orowb = g_orow_b;
    const int rowb = g_wstc * 8, srowb = g_s * rowb, mb64 = g_mb * 64, resslot = g_res_slot;
    int8_t *const w0 = g_w, *const res0 = g_res;
    const int midk = YE_MID && g_kind == YK_CONV && g_ks == 1 && (g_k == 1 || g_k == 3); // conv_row_mid serves middle chunks
    const int fullmid = YE_MID && YE_FULLMID && midk && g_q > 1 && g_shift1 >= 0; // ... and the first / last ones
    for (int g = 0; g < g_g; g++) {
        unsigned long long ot = OT_T();
        RGHEAD_B();
        if (YE_IN_ON && g + 1 < g_g)
            push_input_tasks(); // group g + 1 (the channel queue holds two groups)
        if (!g_wres && g_co && g + 1 < g_g)
            push_task(1, 1, BD_W, g_q * g_p); // group g + 1's weight chunks
        OT_ADD(3, ot);
        RGHEAD_E();
        for (int q = 0; q < g_q; q++) {
            ot = OT_T();
            RGHEAD_B();
            if (YE_IN_ON)
                LK_ACQW(LK_IN_FULL, g_dd ? g_dd : 1, YW_IN);
            const int8_t *chunk = g_ring + cs * g_slot;
            cs = cs + 1 == g_nslot ? 0 : cs + 1;
#if !(defined(YE_KV32) && !defined(YE_KV32R) && !defined(YE_KV32D)) /* yk32: the planner gives 3x3 s2 CHUNK only       \
    DMA-deinterleaved plans; yk32d (yolo_engine.py --k3s2-core-deint) runs the ones the DMA cannot serve */
            if (YE_HAS_K32 && g_k == 3 && g_s == 2 && !g_dd)
                k3s2_deint((int8_t *)chunk, g_cq * g_rows_in, g_trash + 2048);
#endif
            const int last = q == g_q - 1;
            if (YE_IN_ON && last && add && g_emit)
                LK_ACQW(LK_RES_FULL, 1, YW_IN);
            // a packet spans RPP rows = RPP / R groups: claim its slot at its first group
            if (YE_OUT_ON && last && g_emit && pr == 0)
                LK_ACQW(LK_OUT_EMPTY, 1, YW_OUT);
            OT_ADD(2, ot);
            RGHEAD_E();
            int8_t *const dst0 = g_out + pko * g_oslot_b + pr * g_orow_b;
            const int8_t *const resg = res0 + (g & 1) * resslot;
            for (int p = 0; p < P; p++) {
                RGPBODY_B();
                const unsigned long long op = OT_T(), ob = g_busy;
                const int8_t *wb;
                if (wres) {
                    if (g == 0)
                        LK_ACQW(LK_W_FULL, 1, YW_W);
                    wb = w0 + (q * P + p) * chunkb;
                } else {
                    LK_ACQW(LK_W_FULL, 1, YW_W);
                    wb = w0 + (w & 1) * chunkb;
                }
                {
                    const unsigned long long ol = OT_T();
                    load_pass(wb);
                    OT_ADD(0, ol);
                }
                wb += YE_PRM_CHUNK;
                for (int r = 0; r < R; r++) {
                    int8_t *dst = dst0 + r * orowb;
#if YE_HAS_PU
                    if (g_kind == YK_UP) {
                        up_row(chunk + (r >> 1) * g_wstc * 8, p, dst);
                        continue;
                    }
                    if (g_kind == YK_POOL) {
                        pool_row(chunk, p, g_mr * g_rows + r, dst);
                        continue;
                    }
#endif
                    const int8_t *rows[3];
                    rows[0] = chunk + r * srowb;
                    rows[1] = rows[0] + rowb; // K = 1 reads rows[0] only
                    rows[2] = rows[1] + rowb;
                    RGROW_B();
                    if (fullmid || (midk && q > 0 && !last)) { // (one call site: conv_row_mid is inlined here)
                        if (fullmid && q == 0) {
                            RGREQ_B();
                            acc_bias(p, r);
                            RGREQ_E();
                        }
                        conv_row_mid(K, rows, wb, p, r);
                        if (fullmid && last) {
                            RGREQ_B();
                            req_row(p, r, dst, resg + r * mb64);
                            RGREQ_E();
                        }
                    } else
                        CONV_ROW(rows, wb, p, r, q == 0, last, dst, resg + r * mb64);
                    RGROW_E();
                }
                if (!wres) {
                    chess_memory_fence();
                    LK_REL(LK_W_EMPTY, 1);
                    w++;
                }
#ifdef YE_OTHER
                g_ot[1] += OT_T() - op - (g_busy - ob);
#else
                (void)op;
                (void)ob;
#endif
                RGPBODY_E();
            }
            chess_memory_fence();
            if (YE_IN_ON)
                LK_REL(LK_IN_EMPTY, g_dd ? g_dd : 1);
        }
        ot = OT_T();
        if (YE_IN_ON && add && g_emit)
            LK_REL(LK_RES_EMPTY, 1);
        if ((pr += g_r) == g_rpp) { // a packet spans RPP / R whole groups
            if (YE_OUT_ON && g_emit) {
                RGSLOT_B();
                post_slot(pko);
                out_release();
                RGSLOT_E();
            }
            pr = 0;
            pk++;
            pko = pko + 1 == g_oslot ? 0 : pko + 1;
        }
        OT_ADD(3, ot);
    }
}

#if YE_HAS_ATT
typedef aie::mmul<4, 8, 8, int8_t, int8_t> MA;
static int g_mc;                                               // mesh column: owns attention units mc, mc + 4, ...
static unsigned long long g_ph_s, g_ph_lut, g_ph_pre, g_ph_pv, g_ph_kt, g_ph_in; // cycles per phase
// a timer read chess cannot move across the loops it brackets (skill aiecoretimerlock)
__attribute__((noinline)) static unsigned long long att_tn() { return aie::tile::current().cycles(); }
#define ATT_T() att_tn()
static inline int att_owns(int h, int P) {
    for (int part = 0; part < P; part++)
        if ((h * P + part) % 4 == g_mc)
            return 1;
    return 0;
}

// Queue the head groups from h on: drop every head this core owns no unit of,
// then land the next owned one (at most 2 tasks pending: core queue depth).
static int s_att_q; // first head whose stream data is not yet queued on this core
// Queue the stream from s_att_q on: drop every head this core owns no unit of, land the
// next owned one, and drop the heads after it up to the following owned one -- the
// drops after it are queued now, so the row's shared input stream never waits for
// this core's compute (it used to: the four cores of a row ran their heads one after
// another). At most 3 tasks pending. Returns the head that lands next (g_g: none).
static int att_push(int P) {
    int h = s_att_q, n = 0;
    while (h + n < g_g && !att_owns(h + n, P))
        n++;
    if (n)
        push_task(1, 0, BD_TPRE, n);
    if (h + n >= g_g) {
        s_att_q = g_g;
        return g_g;
    }
    push_task(1, 0, BD_CHUNK, 1);
    int m = 0;
    while (h + n + 1 + m < g_g && !att_owns(h + n + 1 + m, P))
        m++;
    if (m)
        push_task(1, 0, BD_TPRE, m);
    s_att_q = h + n + 1 + m;
    return h + n;
}

// The LUT pass over n e' vectors in place (4 independent lookups per trip, as post_block).
static void att_lut(int8_t *__restrict d, int n) {
    const Lut lut(256, (const int8_t *)ye_lut_ab, (const int8_t *)g_lutcd);
    Lookup lk(lut, 0, 128);
    for (int i = 0; i < n; i += 4)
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
}

// Attention (yolo_quant.attn_int, reordered -- see yolo_engine.attn_emulate).
// Units (head, part of P) go round-robin to the mesh columns (column c: units
// c, c + 4, ..), so each head of the row broadcast feeds columns in parallel.
// Per owned head, per 4-token query block (kd = 32: 4 K blocks):
//   pass 1 row max of S = Q K^T; pass 2 key = min(255, rsr(min(max - S, Dmax) Me, Se)) - 128
//   into a strip, LUT -> e' = e - 128; den = sum e' + 128 N; per own V block
//   num = e' V + 128 sum_j v; w = rsr(num * (2^30 / den), 30 - F); out = sat8(rsr(w Mg, Sg + F)).
__attribute__((noinline)) static void run_attn() {
    const int N = g_rows_in * g_npx, nj = N / 8, nq = g_rows * g_npx, nvb = g_cba, P = hw(YH_NP), bpu = nvb / P;
    int8_t *strip = g_res;                                    // e' [nj][32]
    int32_t *scr = (int32_t *)(g_res + ((nj + 3) & ~3) * 32); // row max [32] | 128 sum_j v [8 per V block]
    LK_ACQ(LK_W_FULL, 1);                                     // the (empty) parameter chunk
    if (YE_OUT_ON)
        LK_ACQ(LK_OUT_EMPTY, g_rows); // one 1-row packet per output row
    const aie::vector<int8_t, 64> ones = aie::broadcast<int8_t, 64>(1);
    const aie::vector<int8_t, 32> ones32 = aie::broadcast<int8_t, 32>(1);
    const aie::vector<int32_t, 32> vdmax = aie::broadcast<int32_t, 32>(g_ac);
    s_att_q = 0;
    int h = att_push(P);
    while (h < g_g) {
        const unsigned long long tw = att_tn();
        LK_ACQ(LK_IN_FULL, 1);
        const unsigned long long tc = att_tn(); // busy: compute, not input waits (noinline: chess moved an
                                                // inline read above the acquire, skill aiecoretimerlock)
        g_ph_in += tc - tw;
        const unsigned long long tp = tc;
        int8_t *qp = g_ring, *kp = qp + 4 * nq * 8, *vp = kp + 4 * N * 8;
        // K tiles [8 j][8 c] -> [8 c][8 j]: a zip of the two halves rotates the
        // 6-bit element index left by one; three rotations swap row and column
        // (aie::transpose of int8 8x8 cost ~900 cycles a tile)
#ifndef YE_NO_KT /* experiment (timing only, wrong output): no K transpose */
        for (int t = 0; t < 4 * nj; t++)
#else
        for (int t = 0; t < 0; t++)
#endif
            chess_prepare_for_pipelining chess_loop_range(8, ) {
                aie::vector<int8_t, 64> v = aie::load_v<64>(kp + t * 64);
#ifndef YE_KT_ROUNDS
#define YE_KT_ROUNDS 3 /* experiment: 9 = the same transpose with 3x the shuffle work */
#endif
                for (int r = 0; r < YE_KT_ROUNDS; r++) {
                    const auto z = aie::interleave_zip(v.template extract<32>(0), v.template extract<32>(1), 1);
                    v = aie::concat(z.first, z.second);
                }
                aie::store_v(kp + t * 64, v);
            }
        g_ph_kt += att_tn() - tp;
        const int8_t *k0 = kp, *k1 = kp + nj * 64, *k2 = kp + 2 * nj * 64, *k3 = kp + 3 * nj * 64;
        // this core's V blocks of head h: units u = h P + part with u % 4 == mc
        for (int part = 0; part < P; part++) {
            if ((h * P + part) % 4 != g_mc)
                continue;
            for (int vb = part * bpu; vb < (part + 1) * bpu; vb++) { // 128 sum_j v, every row alike
                const int8_t *vt = vp + vb * N * 8;
                MA sv;
                sv.mul(ones32, aie::load_v<64>(vt));
                for (int jb = 1; jb < nj; jb++)
                    chess_prepare_for_pipelining chess_loop_range(8, ) {
                        sv.mac(ones32, aie::load_v<64>(vt + jb * 64));
                    }
                aie::store_v(scr + 32 + vb * 8,
                             aie::upshift(sv.template to_vector<int32_t>(0), 7).template extract<8>(0));
            }
        }
        g_ph_pre += att_tn() - tp;
        for (int ib = 0; ib < nq / 4; ib++) {
            const int8_t *qb = qp + ib * 32;
            const aie::vector<int8_t, 32> q0 = aie::load_v<32>(qb), q1 = aie::load_v<32>(qb + nq * 8),
                                          q2 = aie::load_v<32>(qb + 2 * nq * 8), q3 = aie::load_v<32>(qb + 3 * nq * 8);
            const unsigned long long t0 = ATT_T();
            aie::vector<int32_t, 32> mx = aie::broadcast<int32_t, 32>(-2147483647 - 1);
            for (int jb = 0; jb < nj; jb++)
                chess_prepare_for_pipelining chess_loop_range(8, ) {
                    MA m;
                    m.mul(q0, aie::load_v<64>(k0 + jb * 64));
                    m.mac(q1, aie::load_v<64>(k1 + jb * 64));
                    m.mac(q2, aie::load_v<64>(k2 + jb * 64));
                    m.mac(q3, aie::load_v<64>(k3 + jb * 64));
                    mx = aie::max(mx, m.template to_vector<int32_t>(0));
                }
            aie::store_v(scr, mx);
            chess_memory_fence();
            for (int i = 0; i < 4; i++) {
                int32_t m = scr[i * 8];
                for (int j = 1; j < 8; j++)
                    m = scr[i * 8 + j] > m ? scr[i * 8 + j] : m;
                for (int j = 0; j < 8; j++)
                    scr[i * 8 + j] = m;
            }
            chess_memory_fence();
            const aie::vector<int32_t, 32> rowmax = aie::load_v<32>(scr);
            for (int jb = 0; jb < nj; jb++)
                chess_prepare_for_pipelining chess_loop_range(8, ) {
                    MA m;
                    m.mul(q0, aie::load_v<64>(k0 + jb * 64));
                    m.mac(q1, aie::load_v<64>(k1 + jb * 64));
                    m.mac(q2, aie::load_v<64>(k2 + jb * 64));
                    m.mac(q3, aie::load_v<64>(k3 + jb * 64));
                    aie::accum<acc32, 32> a;
                    a.from_vector(aie::min(aie::sub(rowmax, m.template to_vector<int32_t>(0)), vdmax), 0);
                    const aie::vector<int16_t, 32> idx = aie::min(
                        aie::mul(a.template to_vector<int16_t>(0), (int16_t)g_av).template to_vector<int16_t>(g_ash),
                        (int16_t)255);
                    aie::store_v(strip + jb * 32, aie::pack(aie::sub(idx, (int16_t)128)));
                }
            const unsigned long long t1 = ATT_T();
            g_ph_s += t1 - t0;
            att_lut(strip, nj); // in groups of 4: the strip is padded to a multiple of 4
            MA den;
            den.mul(aie::load_v<32>(strip), ones);
            for (int jb = 1; jb < nj; jb++)
                chess_prepare_for_pipelining chess_loop_range(8, ) { den.mac(aie::load_v<32>(strip + jb * 32), ones); }
            aie::store_v(scr, den.template to_vector<int32_t>(0));
            chess_memory_fence();
            int32_t r[4];
            for (int i = 0; i < 4; i++)
                r[i] = (int32_t)((1u << 30) / (uint32_t)(scr[i * 8] + 128 * N));
            const aie::vector<int32_t, 32> rv =
                aie::concat(aie::broadcast<int32_t, 8>(r[0]), aie::broadcast<int32_t, 8>(r[1]),
                            aie::broadcast<int32_t, 8>(r[2]), aie::broadcast<int32_t, 8>(r[3]));
            g_ph_lut += ATT_T() - t1;
            const int tok = ib * 4, row = tok / g_npx, px = tok - row * g_npx;
            const unsigned long long t2 = ATT_T();
            for (int part = 0; part < P; part++) {
                const int u = h * P + part;
                if (u % 4 != g_mc)
                    continue;
                for (int vb = part * bpu; vb < (part + 1) * bpu; vb++) {
                    const int8_t *vt = vp + vb * N * 8;
                    MA nm;
                    nm.mul(aie::load_v<32>(strip), aie::load_v<64>(vt));
                    for (int jb = 1; jb < nj; jb++)
                        chess_prepare_for_pipelining chess_loop_range(8, ) {
                            nm.mac(aie::load_v<32>(strip + jb * 32), aie::load_v<64>(vt + jb * 64));
                        }
                    const aie::vector<int32_t, 8> vs = aie::load_v<8>(scr + 32 + vb * 8);
                    const aie::vector<int32_t, 32> num =
                        aie::add(nm.template to_vector<int32_t>(0), aie::concat(vs, vs, vs, vs));
                    aie::accum<acc32, 32> wa;
                    wa.from_vector(aie::mul<acc64>(num, rv).template to_vector<int32_t>(30 - 8), 0);
                    const aie::vector<int8_t, 32> o =
                        aie::mul(wa.template to_vector<int16_t>(0), (int16_t)g_aa).template to_vector<int8_t>(g_shift);
                    const int ob = (u / 4) * bpu + vb - part * bpu; // block within this core's output
                    aie::store_v(g_out + row * g_orow_b + ob * g_obs + px * 8, o);
                }
            }
            g_ph_pv += ATT_T() - t2;
        }
        chess_memory_fence();
        g_busy += aie::tile::current().cycles() - tc;
        LK_REL(LK_IN_EMPTY, 1);
        h = att_push(P);
    }
    for (int r = 0; r < g_rows; r++)
        if (YE_OUT_ON)
            out_release();
}
#endif

// kernel_decl yconv
int32_t main() {
    AieKcReg kc[8];
    lock_set(LK_HDR_EMPTY, 1);
    lock_set(LK_HDR_FULL, 0);
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    const unsigned cid = get_coreid();
    // modulo the partition width: one kernel ELF serves partitions at EF_PART_START_COL + 5k
    const int mc = ((int)(cid >> 16) - EF_PART_START_COL - EF_FIRST_COL) % EF_PART_NUM_COLS;
    const int mr = (int)(cid & 0x1F) - EF_FIRST_ROW;
    const int pkt = k_pkt[mr][mc], ooo = k_ooo[mr][mc];
    g_mr = mr;
#if YE_HAS_ATT
    g_mc = mc;
#endif
    core_reg_write_block(kc, aie_kc_encode_bd(kc, BD_HDR, (uintptr_t)ye_head, YE_HEAD_BYTES, -1, LK_HDR_EMPTY, -1,
                                              LK_HDR_FULL, 1, 0, 0, 0, -1));
    g_last_layer = -1; // (a warm reload keeps .bss)
    g_wkeep = 0;
    for (;;) {
        aie_kc_encode_s2mm_start(kc, 1, BD_HDR, 1, 0);
        core_reg_write(kc[0].off, kc[0].val);
        LK_ACQ(LK_HDR_FULL, 1);
        const unsigned long long t0 = aie::tile::current().cycles();
        read_head();
#if defined(YE_WKEEP) && !defined(YE_KV32) /* (the 3x3 stride-2 variant has no program memory for it: its layers       \
                                              get their weights with every image, host.cc wkeep_ok) */
        g_wkeep = (g_wres || g_mode == YM_RING) && g_co && g_kind != YK_ATTN && hw(YH_LAYER) == g_last_layer;
        g_last_layer = hw(YH_LAYER);
#endif
        g_go = g_emit;
        const unsigned long long th = aie::tile::current().cycles();
        arm_layer(pkt, ooo);
        const unsigned long long t1 = aie::tile::current().cycles();
#if YE_HAS_ATT
        run_attn(); // the attention variant runs nothing else (16 KB program memory)
#else
#if defined(YE_KV32R) || defined(YE_KV1R) || defined(YE_KV31R) /* RING plans only (CHUNK: yk32 / yk1 / yk31) */
        run_ring();
#elif defined(YE_KV32) || defined(YE_KV1) || defined(YE_KV31) /* CHUNK plans only (RING: yk32r / yk1r / yk31r) */
        run_chunk();
#else
        if (g_mode == YM_RING)
            run_ring();
        else
            run_chunk();
#endif
#endif
        const unsigned long long t2 = aie::tile::current().cycles();
        /* Every packet sent: BDs/locks may be reused. A core that sends no output this image (a cascade's upstream
         * core, a column without output channels) takes the image's go instead. The go is a lock SET to 1 on
         * every core: left untaken, it is still there in the next layer where this core does emit, its first
         * packet then does not wait, and when it beats the re-arm it lands at the previous image's address (two
         * adjacent images wrong, seen 1 tick in ~50 once DDR was fast enough). The host gives a batch-released
         * layer B gos on every core. One acquire with a computed lock: yk31 has no program memory for two. */
        if (YE_OUT_ON)
            LK_ACQ(g_emit ? LK_OUT_EMPTY : LK_GO, g_emit ? g_oslot : 1);
        // cycle stamps in the head's unused tail, for the host's per-layer split
        int32_t *st = (int32_t *)(ye_head + YE_STAMP_OFF);
        st[0] = (int32_t)(t1 - t0);
        st[1] = (int32_t)(t2 - t1);
#ifndef YE_KV32 /* (the 3x3 stride-2 variants have no program memory left: they gave these two stamps up for           \
                   the go of a core that emits nothing, above) */
        st[2] = (int32_t)(aie::tile::current().cycles() - t2);
        st[3] = (int32_t)(th - t0);
#endif
        st[0] = (int32_t)g_busy; // replaces the arm stamp: busy cycles in conv_row
        g_busy = 0;
#ifdef YE_CALIB
        ((int32_t *)(ye_head + YE_CAL_NCALL_OFF))[0] = g_ncall;
        g_ncall = 0;
#endif
#if YE_WAITS_ON
        for (int k = 0; k < 4; k++) { // st[4..7]: blocked cycles in / out / weights / go (YE_STAMP_OFF + 16)
            st[4 + k] = (int32_t)g_wt[k];
            g_wt[k] = 0;
        }
#endif
#ifdef YE_OTHER
        for (int k = 0; k < 4; k++) {
            st[4 + k] = (int32_t)g_ot[k];
            g_ot[k] = 0;
        }
#endif
#ifdef YE_PHASES
        st[2] = (int32_t)g_ph_mac; // conv_row: MAC loops / LUT + add pass (requant = busy - both - loop)
        st[3] = (int32_t)g_ph_post;
        g_ph_mac = g_ph_post = 0;
#endif
#if YE_HAS_ATT                     // attention: drain / head stamps carry the S passes / LUT + den cycles
        st[2] = (int32_t)g_ph_pre; // this run: K transpose + sum_j v, and PV (S, LUT measured before)
        st[3] = (int32_t)g_ph_pv;
#ifdef YE_PHASES /* + st[4] S passes, st[5] LUT + den (host -DYE_WAITS prints them as in / out) */
        st[4] = (int32_t)g_ph_s;
        st[5] = (int32_t)g_ph_lut;
        st[6] = (int32_t)g_ph_kt; /* K transpose alone (part of drain) */
        st[7] = (int32_t)g_ph_in; /* waiting for each head's Q K V */
        g_ph_kt = g_ph_in = 0;
#endif
        g_ph_s = g_ph_lut = g_ph_pre = g_ph_pv = 0;
#endif
        LK_REL(LK_HDR_EMPTY, 1);
    }
    return 0;
}
