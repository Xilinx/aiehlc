/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* The 15-camera pose pipeline on 1 + K engines (plan Phase 5): YOLO26n-pose on partition col 2,
 * K HRNet-W32 engines on cols 7, 12, 17, 22 (the yolo engine runs on any partition at 2 + 5k), each
 * driven by its own cooperative task. A task yields only while its array works (YE_YIELD in the
 * engine's wait loops) and the switch swaps the runtime's shim-BD batch state, so every partition
 * progresses while the A78 serves another. YOLO streams its weights (YE_NO_RESIDENT): its
 * memtile-resident path's MMIO hangs a partition whose batch is open (pipeline H4).
 *
 * Tick t: YOLO task -> preprocess, YOLO x15, decode, 60 crops into staging[t % PIPE_SLOTS];
 *         HRNet task k -> ROIs [k * 60/K, (k + 1) * 60/K) of staging[t % PIPE_SLOTS] -> keypoints.
 * The keypoints of every tick are checked against pipe_ref.py (one hash, all 60 ROIs).
 * Build: PIPE_SRC=pipe_multi.cc EXTRA="-O3 -DPIPE_HR_ENGINES=3" bash build.sh <gen> <out> */
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include "netboot_serve.h"
#include "yeng_desc.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void __Runtime_ctrl_high_throughput_enable(int on);
void __Runtime_ctrl_pmap_enable(int on);

#include "pipe_gen.h"

#ifndef PIPE_TICKS
#define PIPE_TICKS 6
#endif
#ifndef PIPE_HR_ENGINES
#define PIPE_HR_ENGINES 1 /* measured: 1 -> 769 ms per tick, 3 -> 878 ms (the A78 is the bound, README) */
#endif
#ifndef PIPE_NO_YP_PINGPONG /* a prep task preprocesses tick t + 1 into a second image-buffer set while YOLO runs t */
#define PIPE_YP_PP 1
#else
#define PIPE_YP_PP 0
#endif
#ifdef PIPE_SMP /* the prep work on a second A78 core (board/smpcore; needs the netboot aux-core park) */
#include "smp_core.h"
#include "xil_cache.h"
#define PIPE_PREP_TASK 0
#else
#define PIPE_PREP_TASK PIPE_YP_PP
#endif
#ifndef PIPE_YP2
#define PIPE_YP2 0
#endif
#define PIPE_NTASK (1 + PIPE_HR_ENGINES + PIPE_PREP_TASK + (PIPE_YP2 > 0)) /* yolo, hrnet.., [yolo 2], [prep] */
#ifndef PIPE_GUEST_A /* ROIs a guest HRNet engine runs on the first / second YOLO partition (needs PIPE_YP2) */
#define PIPE_GUEST_A 0
#define PIPE_GUEST_B 0
#endif
#define PIPE_GUESTS ((PIPE_GUEST_A > 0) + (PIPE_GUEST_B > 0))
#define PIPE_HR_ALL (PIPE_HR_ENGINES + PIPE_GUESTS) /* engines that finish a tick */
#define PIPE_SHARE ((PIPE_NCAM * PIPE_NROI - PIPE_GUEST_A - PIPE_GUEST_B) / PIPE_HR_ENGINES)
static_assert(PIPE_SHARE * PIPE_HR_ENGINES + PIPE_GUEST_A + PIPE_GUEST_B == PIPE_NCAM * PIPE_NROI,
              "ROIs must split evenly over the engines");
static_assert(PIPE_GUESTS == 0 || (PIPE_GUEST_A > 0 && PIPE_GUEST_B > 0), "both guests or none");

static void pipe_yield();
#define YE_YIELD() pipe_yield()
#ifndef PIPE_NO_CPU_YIELD
#define PIPE_CPU_YIELD() pipe_yield() /* inside preprocess / crops: the engines keep their partitions busy */
#endif
#define YE_NET_EXTERNAL
#define YE_HOST_IN_NAMESPACE

/* Phases, patchable in the ELF (mcpose_work/phase.py): {marker, YOLO start delay (us) after the HRNet engines'
 * pass start, HRNet engine k's one-time start delay k x this (us, at tick PIPE_STAGGER_TICK), marker}. */
#ifndef PIPE_YOLO_DELAY_US
#define PIPE_YOLO_DELAY_US 0
#endif
#ifndef PIPE_STAGGER_US
#define PIPE_STAGGER_US 0
#endif
#ifndef PIPE_STAGGER_TICK
#define PIPE_STAGGER_TICK 4
#endif
__attribute__((used)) static volatile uint32_t g_phase_cfg[4] = {0x9BA5E0C5u, PIPE_YOLO_DELAY_US, PIPE_STAGGER_US,
                                                                 0x5C0E5AB9u};

/* -DPIPE_HI_BASE=<address> -DPIPE_HI_MASK=<bit per task slot>: the engines of the mask keep their activation
 * buffers in a second DDR controller group (a VEK385 all-GMIO PDI: C2C3 at 0x500_0000_0000), so that the
 * partitions do not all load one group. The BSP's address space ends at 4 TB: every A78 core that runs
 * pipeline code switches to a 44-bit regime whose level-0 table adds a one-to-one 512 GB block of the
 * group (pipe_hi_map), as app/kernelonly/qwen/board/qwen_load.c does. */
#ifdef PIPE_HI_BASE
#ifndef PIPE_HI2_BASE /* a second such region (the third controller group, C4 at 0x600_0000_0000) */
#define PIPE_HI2_BASE 0
#define PIPE_HI2_MASK 0
#endif
#ifndef PIPE_HI_SPREAD /* each engine's region starts this much further into its 2 MB block (task slot x this):        \
                          the regions do not all begin on DDR bank 0 (bank bits 12-15; RWHeavy README rule 4) */
#define PIPE_HI_SPREAD 0
#endif
static uintptr_t g_hi_cur, g_hi_next[2] = {(uintptr_t)(PIPE_HI_BASE), (uintptr_t)(PIPE_HI2_BASE)};
/* the two masks, in the image's data behind a marker word: a placement experiment patches them in the ELF
 * instead of rebuilding (mcpose_work/himask.py) */
#ifndef PIPE_HI_WMASK /* the engines whose weight blob copy sits in the first / second region */
#define PIPE_HI_WMASK 0
#define PIPE_HI2_WMASK 0
#endif
__attribute__((used)) static volatile uint32_t g_hi_cfg[6] = {0xC0DE5EEDu,
                                                              (uint32_t)(PIPE_HI_MASK),
                                                              (uint32_t)(PIPE_HI2_MASK),
                                                              (uint32_t)(PIPE_HI_WMASK),
                                                              (uint32_t)(PIPE_HI2_WMASK),
                                                              0x5EEDC0DEu};
static uintptr_t g_hi_wcur; /* the region cursor the next weight blob comes from (0: the heap) */
static void *pipe_blob_alloc(size_t n) {
    if (!g_hi_wcur)
        return __Runtime_Alloc(n);
    void *p = (void *)g_hi_wcur;
    g_hi_wcur += (n + 0xFFF) & ~(size_t)0xFFF;
    return p;
}
#define YE_BLOB_ALLOC(n) pipe_blob_alloc(n)
/* Engines whose activation buffers are SPLIT: every other buffer in the first / second region, the rest where
 * the engine's buffers are otherwise (heap or its region) -- an engine that shares a controller group with a
 * heavier neighbour gives half of its traffic to another group. Patchable: mcpose_work/splitcfg.py. */
__attribute__((used)) static volatile uint32_t g_split_cfg[4] = {0x5B11C0DEu, 0u, 0u, 0xED0C115Bu};
static uintptr_t g_split_cur; /* the region cursor odd allocations of the engine being initialized come from */
static unsigned g_split_n;
static void *pipe_buf_alloc(size_t n) {
    if (g_split_cur && (g_split_n++ & 1u)) {
        void *p = (void *)g_split_cur;
        g_split_cur += (n + 63) & ~(size_t)63;
        return p;
    }
    if (!g_hi_cur)
        return __Runtime_Alloc(n);
    void *p = (void *)g_hi_cur;
    g_hi_cur += (n + 63) & ~(size_t)63;
    return p;
}
#define YE_BUF_ALLOC(n) pipe_buf_alloc(n)
static uint64_t g_hi_l0[512] __attribute__((aligned(4096))), g_hi_l1[2][512] __attribute__((aligned(4096)));
static void pipe_hi_map(int build) {
    const uint64_t bases[2] = {(uint64_t)(PIPE_HI_BASE), (uint64_t)(PIPE_HI2_BASE)};
    if ((bases[0] >> 42) == 0 && (bases[1] >> 42) == 0) // inside the BSP's own 4 TB map (DDR_LOW1 at 0x8_0000_0000)
        return;
    uint64_t ttbr, tcr;
    __asm__ volatile("mrs %0, ttbr0_el3" : "=r"(ttbr));
    __asm__ volatile("mrs %0, tcr_el3" : "=r"(tcr));
    if (build) {
        const uint64_t *old = (const uint64_t *)(uintptr_t)(ttbr & 0x0000FFFFFFFFF000ULL);
        for (int i = 0; i < 8; i++)
            g_hi_l0[i] = old[i];
        for (int k = 0; k < 2; k++) {
            if ((bases[k] >> 42) == 0)
                continue;
            const uint64_t base = bases[k] & ~((1ULL << 39) - 1);
            for (uint64_t i = 0; i < 512; i++)
                g_hi_l1[k][i] = (base + (i << 30)) | 0x605ULL; /* 1 GB block, the BSP's write-back DDR attributes */
            g_hi_l0[bases[k] >> 39] = (uint64_t)(uintptr_t)g_hi_l1[k] | 3ULL;
        }
        Xil_DCacheFlushRange((INTPTR)g_hi_l0, sizeof g_hi_l0);
        Xil_DCacheFlushRange((INTPTR)g_hi_l1, sizeof g_hi_l1);
    }
    tcr = (tcr & ~0x3FULL & ~(7ULL << 16)) | 20ULL | (4ULL << 16); /* T0SZ 20 (44-bit VA), PS 44 bits */
    __asm__ volatile("msr tcr_el3, %0\n msr ttbr0_el3, %1\n isb\n tlbi alle3\n dsb sy\n isb"
                     :
                     : "r"(tcr), "r"((uint64_t)(uintptr_t)g_hi_l0));
}
#define PIPE_HI_MAP() pipe_hi_map(0)
#else
#define PIPE_HI_MAP() ((void)0)
#endif

#include "pipe_common.h"
#ifdef PIPE_DDRFLOW /* src/tool/ddrflow: the DDR controllers' counters over ticks PIPE_DDRFLOW_T0 .. _T1 */
#include "ddrmc_perf.h"
#ifndef PIPE_DDRFLOW_T0
#define PIPE_DDRFLOW_T0 30
#define PIPE_DDRFLOW_T1 60
#endif
static ddrflow_mc_counts g_ddrflow;
#endif

/* ---- state shared by the tasks ------------------------------------------------------------ */
#ifndef PIPE_SLOTS /* ticks the YOLO side may run ahead of the HRNet engines (boxes / staging / keypoint sets) */
#ifdef PIPE_VCU
#define PIPE_SLOTS 2 /* (a decoded frame is kept for two ticks) */
#else
#define PIPE_SLOTS 3
#endif
#endif
static int8_t g_stage[PIPE_SLOTS][PIPE_NCAM * PIPE_NROI][3 * HSZ * HSZ];
static box_t g_boxes[PIPE_SLOTS][PIPE_NCAM][PIPE_NROI];
static int g_nbox[PIPE_SLOTS][PIPE_NCAM];
static float g_kp[PIPE_SLOTS][PIPE_NCAM * PIPE_NROI][17][3];
static volatile int g_ready = -1;               /* last tick whose crops are staged */
static volatile int g_hr_done[PIPE_HR_ALL];     /* per engine: last tick finished */
static int g_hr_count[PIPE_TICKS], g_bad[PIPE_TICKS];
static double g_ms_yolo[PIPE_TICKS], g_ms_hr[PIPE_TICKS][PIPE_HR_ALL], g_t_done[PIPE_TICKS];
static XTime g_t0;

#ifdef PIPE_SMP /* a third core crops every ROI into the engines' spare image-buffer sets (ping-pong) */
struct hr_alt_t {
    int8_t *buf[PIPE_SHARE]; /* the set the engine does not run on */
    long bytes, off, stride; /* buffer bytes; pixel (0, 0) offset; row pitch */
};
static hr_alt_t g_hr_alt[PIPE_HR_ALL];
static volatile int g_crop_done[PIPE_HR_ALL], g_crop_free[PIPE_HR_ALL];
#ifdef PIPE_TIMELINE /* when an engine entered a tick, saw its boxes, saw its crops; when its crops were claimed, done \
                      */
static double g_ptl[PIPE_TICKS][PIPE_HR_ENGINES][5];
#endif
static int g_crop_claim[PIPE_HR_ALL]; /* PIPE_CROP_DYNAMIC: the last tick a crop worker took engine k for */
static int g_bad_crop[PIPE_TICKS];
#endif
#ifdef PIPE_ENGINE_MS /* where a tick's time goes: per engine idle (no boxes yet) / waiting for its crops; the         \
                         crop core's work and waits; when the boxes were ready; YOLO's waits */
static double g_ms_idle[PIPE_TICKS][PIPE_HR_ALL], g_ms_cwait[PIPE_TICKS][PIPE_HR_ALL];
static double g_ms_net[PIPE_TICKS][PIPE_HR_ALL], g_ms_ynet[PIPE_TICKS]; /* the array runs alone */
static double g_ms_crop[PIPE_TICKS], g_ms_cropwait[PIPE_TICKS], g_t_ready[PIPE_TICKS], g_ms_ywait[PIPE_TICKS][2];
#endif
static void wait_until(volatile int *v, int at_least) {
    while (*v < at_least)
        pipe_yield();
}

/* ---- camera frames: embedded (decoded ahead of time), or decoded by the PL as the pipeline runs -- */
#ifdef PIPE_VCU /* the hard VCU2 decoder (pipe_vcu.h), served by a fourth A78 core: one H.264 session per              \
                 * camera, every session one picture per tick. The 15-picture stream loops and session s               \
                 * runs s pictures ahead, so tick t sees picture k from session (k - t) mod 15: the same               \
                 * 15 pictures in the same order every tick, and every existing check applies. */
#include "pipe_vcu.h"
#include "xil_mmu.h"
#ifndef PIPE_SMP
#error "PIPE_VCU needs PIPE_SMP (the decoder is served by a helper core)"
#endif
#define VCU_NC_BASE 0x40000000ull /* firmware + its memory + the stream: mapped non-cacheable */
#define VCU_NC_SIZE 0x19000000ull
#define VCU_FRM_BASE 0x59000000ull /* frame buffers, cacheable (invalidated per picture), up to netboot */
#define VCU_FRM_SIZE 0x1F000000ull
#define VCU_RING 8
#define VCU_HOLD 3 /* ticks whose pictures the pipeline may hold at once (prep runs ahead, crops behind) */
static const uint8_t *g_vf_y[VCU_RING][PIPE_NCAM], *g_vf_uv[VCU_RING][PIPE_NCAM];
static int g_vf_h[VCU_RING][PIPE_NCAM], g_vf_s[VCU_RING][PIPE_NCAM];
static volatile int g_vcu_ready = -1; /* last tick whose pictures are published */
static volatile int g_vcu_fail;
static int g_vcu_fed[PIPE_NCAM], g_vcu_got[PIPE_NCAM], g_vcu_lat = 2, g_vcu_bad;
static double g_vcu_ms[PIPE_TICKS];
static const uint8_t *tick_y(int t, int c) { return g_vf_y[t % VCU_RING][c]; }
static const uint8_t *tick_uv(int t, int c) { return g_vf_uv[t % VCU_RING][c]; }

/* the session's next picture; pictures are pushed g_vcu_lat ahead of the ones taken (the decoder shows a
 * picture once the next one's data arrives), so the following tick's decode overlaps this tick */
static int vcu_feed_due(int s) {
    while (g_vcu_fed[s] - g_vcu_got[s] < g_vcu_lat) {
        if (pipe_vcu_feed(s) < 0)
            return -1;
        g_vcu_fed[s]++;
    }
    return 0;
}
static int vcu_take(int s, const uint8_t **y, const uint8_t **uv, int *idx) {
    XTime t0;
    XTime_GetTime(&t0);
    for (;;) {
        if (vcu_feed_due(s) < 0 || pipe_vcu_poll() < 0)
            return -1;
        int pitch = 0;
        const int h = pipe_vcu_get(s, y, uv, &pitch, idx, 1);
        if (h >= 0) {
            g_vcu_got[s]++;
            return pitch == FW ? h : -1;
        }
        if (h == -2)
            return -1;
        if (ms_since(t0) > 200) { // no picture: this decoder needs more data ahead
            if (g_vcu_lat >= 12)
                return -1;
            g_vcu_lat++;
            XTime_GetTime(&t0);
        }
    }
}
static int vcu_collect(int tn) {
    for (int s = 0; s < PIPE_NCAM; s++)
        if (vcu_feed_due(s) < 0)
            return -1;
    for (int k = 0; k < PIPE_NCAM; k++) {
        const int s = ((k - tn) % PIPE_NCAM + PIPE_NCAM) % PIPE_NCAM, r = tn % VCU_RING;
        int idx = -1;
        const int h = vcu_take(s, &g_vf_y[r][k], &g_vf_uv[r][k], &idx);
        if (h < 0)
            return -1;
        g_vf_h[r][k] = h;
        g_vf_s[r][k] = s;
        g_vcu_bad += idx % PIPE_NCAM != k;
    }
    return 0;
}
static int vcu_release(int t) {
    for (int k = 0; k < PIPE_NCAM; k++)
        if (pipe_vcu_put(g_vf_s[t % VCU_RING][k], g_vf_h[t % VCU_RING][k]) < 0)
            return -1;
    return 0;
}
static int vcu_cropped() { // last tick every engine's crops are done with (the last readers of its pictures)
    int m = g_crop_done[0];
    for (int e = 1; e < PIPE_HR_ENGINES; e++)
        m = g_crop_done[e] < m ? g_crop_done[e] : m;
    return m;
}
static void vcu_worker(void *) {
    PIPE_HI_MAP();
    __Runtime_core_bind(7);
    int rel = 0, tn = 0, bad = 0;
    while (!bad && rel < PIPE_TICKS) {
        while (!bad && rel < tn && rel <= vcu_cropped())
            bad = vcu_release(rel++) < 0;
        if (bad || tn >= PIPE_TICKS || tn - rel >= VCU_HOLD) {
            bad = bad || pipe_vcu_poll() < 0;
            continue;
        }
        XTime ts;
        XTime_GetTime(&ts);
        bad = vcu_collect(tn) < 0;
        g_vcu_ms[tn] = ms_since(ts);
        if (!bad && tn == 0) // the decoder's pictures against the reference decode of the same stream
            for (int k = 0; k < PIPE_NCAM; k++)
                g_vcu_bad += memcmp(tick_y(0, k), frame_y(k), FW * FH) != 0 ||
                             memcmp(tick_uv(0, k), frame_uv(k), FW * FH / 2) != 0;
        if (!bad) {
            __asm__ volatile("dmb ish" ::: "memory");
            g_vcu_ready = tn++;
        }
    }
    if (bad) { // let the pipeline end: the remaining ticks read the embedded frames, the run reports FAIL
        for (int r = 0; r < VCU_RING; r++)
            for (int k = 0; k < PIPE_NCAM; k++)
                g_vf_y[r][k] = frame_y(k), g_vf_uv[r][k] = frame_uv(k);
        g_vcu_fail = 1;
        __asm__ volatile("dmb ish" ::: "memory");
        g_vcu_ready = PIPE_TICKS;
    }
}
extern "C" {
extern INTPTR MMUTableL2;
extern char __el3_stack;
}
static int vcu_start() {
    if ((uintptr_t)&__el3_stack + 0x10000 > VCU_NC_BASE) {
        printf("PIPE vcu: the image ends at %p, above the decoder memory (build with a smaller HEAP)\n", &__el3_stack);
        return -1;
    }
    for (uint64_t a = VCU_NC_BASE; a < VCU_NC_BASE + VCU_NC_SIZE; a += 0x200000) // 2 MB blocks below 4 GB
        (&MMUTableL2)[a >> 21] = (INTPTR)(a | NORM_NONCACHE);
    Xil_DCacheFlush();
    __asm__ volatile("tlbi alle3; dsb sy; isb" ::: "memory");
    XTime ts;
    XTime_GetTime(&ts);
    int rc = pipe_vcu_init(VCU_NC_BASE, VCU_NC_SIZE, VCU_FRM_BASE, VCU_FRM_SIZE, PIPE_NCAM);
    if (!rc && pipe_vcu_naus() != PIPE_NCAM)
        rc = -3;
    for (int s = 0; !rc && s < PIPE_NCAM; s++) // session s starts s pictures ahead
        for (int i = 0; !rc && i < s; i++) {
            const uint8_t *y, *uv;
            int idx;
            const int h = vcu_take(s, &y, &uv, &idx);
            rc = h < 0 || pipe_vcu_put(s, h) < 0 ? -2 : 0;
        }
    printf("PIPE vcu: decoder up rc %d (error 0x%x) in %.1f ms: firmware boot %u us, %u MB firmware memory, %u "
           "buffers per session, pictures pushed %d ahead\n",
           rc, (unsigned)pipe_vcu_error(), ms_since(ts), (unsigned)pipe_vcu_stat(4), (unsigned)(pipe_vcu_stat(0) >> 20),
           (unsigned)pipe_vcu_stat(3), g_vcu_lat);
    if (rc) {
        printf("PIPE vcu: messages %u events %u shown %u parsed %u decoded %u errors %u last 0x%x width %u buffers %u; "
               "stream pictures %u first %u B; fed/got s1 %d/%d\n",
               (unsigned)pipe_vcu_stat(7), (unsigned)pipe_vcu_stat(8), (unsigned)pipe_vcu_stat(9),
               (unsigned)pipe_vcu_stat(10), (unsigned)pipe_vcu_stat(11), (unsigned)pipe_vcu_stat(1),
               (unsigned)pipe_vcu_stat(2), (unsigned)pipe_vcu_stat(12), (unsigned)pipe_vcu_stat(13),
               (unsigned)pipe_vcu_stat(14), (unsigned)pipe_vcu_stat(15), g_vcu_fed[1], g_vcu_got[1]);
        printf("PIPE vcu firmware text: %.*s\n", (int)pipe_vcu_stat(16), pipe_vcu_log());
    }
    return rc;
}
#elif defined(PIPE_VFRAMES) /* make_pipeline.py --video: PIPE_VFRAMES pictures per camera, tick t shows picture t %    \
                               PIPE_VFRAMES */
static const uint8_t *tick_y(int t, int c) { return frame_y(t % PIPE_VFRAMES * PIPE_NCAM + c); }
static const uint8_t *tick_uv(int t, int c) { return frame_uv(t % PIPE_VFRAMES * PIPE_NCAM + c); }
#else
static const uint8_t *tick_y(int, int c) { return frame_y(c); }
static const uint8_t *tick_uv(int, int c) { return frame_uv(c); }
#endif
#ifdef PIPE_VFRAMES /* the expected results per picture; the board's own results of the last PIPE_VFRAMES ticks are    \
                       printed */
#define PIPE_EXPECT_KP(t) pipe_expect_kp_v[(t) % PIPE_VFRAMES]
#define PIPE_EXPECT_NBOX(t, c) pipe_expect_nbox_v[(t) % PIPE_VFRAMES][c]
#else
#define PIPE_EXPECT_KP(t) pipe_expect_kp
#define PIPE_EXPECT_NBOX(t, c) pipe_expect_nbox[c]
#endif

static int min_hr_done() {
    int m = g_hr_done[0];
    for (int k = 1; k < PIPE_HR_ALL; k++)
        m = g_hr_done[k] < m ? g_hr_done[k] : m;
    return m;
}

static uint64_t g_kp_hash[PIPE_TICKS];
static uint64_t g_bad_rois[PIPE_TICKS];
#ifdef PIPE_DIAG_OUT
static uint64_t g_diag_out[PIPE_TICKS][PIPE_NCAM * PIPE_NROI], g_diag_in[PIPE_TICKS][PIPE_NCAM * PIPE_NROI];
static uint64_t g_diag_buf[PIPE_TICKS][PIPE_NCAM * PIPE_NROI];
static const char *g_diag_msg[PIPE_TICKS][PIPE_HR_ENGINES];
#endif
static uint8_t g_bad_box[PIPE_TICKS];
#ifdef PIPE_VFRAMES
static float g_vid_kp[PIPE_VFRAMES][PIPE_NCAM * PIPE_NROI][17][3];
static box_t g_vid_box[PIPE_VFRAMES][PIPE_NCAM][PIPE_NROI];
static int g_vid_nbox[PIPE_VFRAMES][PIPE_NCAM];
/* "PIPE VID <picture> <camera> <people> <person> <hex of the box> <hex of the 17 keypoints>", one short line per
 * person (a long line loses characters on the console): what tools/render_video.py draws */
static void print_video() {
    for (int v = 0; v < PIPE_VFRAMES; v++)
        for (int c = 0; c < PIPE_NCAM; c++)
            for (int r = 0; r < (g_vid_nbox[v][c] ? g_vid_nbox[v][c] : 1); r++) {
                printf("PIPE VID %d %d %d %d ", v, c, g_vid_nbox[v][c], r);
                const uint8_t *b = (const uint8_t *)&g_vid_box[v][c][r];
                for (size_t i = 0; i < sizeof g_vid_box[0][0][0]; i++)
                    printf("%02x", b[i]);
                printf(" ");
                b = (const uint8_t *)g_vid_kp[v][c * PIPE_NROI + r];
                for (size_t i = 0; i < sizeof g_vid_kp[0][0]; i++)
                    printf("%02x", b[i]);
                printf(" .\n");
            }
}
#endif
static double g_ms_worst[PIPE_TICKS];
static void finish_tick(int k, int t, double ms) {
    g_ms_hr[t][k] = ms;
    __asm__ volatile("dmb ish" ::: "memory"); // (the engines may run on different cores)
    g_hr_done[k] = t;
    if (__atomic_add_fetch(&g_hr_count[t], 1, __ATOMIC_SEQ_CST) < PIPE_HR_ALL)
        return;
    const uint64_t h = fnv(g_kp[t % PIPE_SLOTS], sizeof g_kp[0]);
    g_bad[t] += h != PIPE_EXPECT_KP(t);
#ifdef PIPE_VFRAMES
    if (t >= PIPE_TICKS - PIPE_VFRAMES) {
        memcpy(g_vid_kp[t % PIPE_VFRAMES], g_kp[t % PIPE_SLOTS], sizeof g_vid_kp[0]);
        memcpy(g_vid_box[t % PIPE_VFRAMES], g_boxes[t % PIPE_SLOTS], sizeof g_vid_box[0]);
        memcpy(g_vid_nbox[t % PIPE_VFRAMES], g_nbox[t % PIPE_SLOTS], sizeof g_vid_nbox[0]);
    }
#else
    { // which ROIs of a wrong tick differ from a right one (bit per ROI), and whether its boxes did
        static float ref[PIPE_NCAM * PIPE_NROI][17][3];
        static uint64_t ref_box;
        static int have;
        const uint64_t hb = fnv(g_boxes[t % PIPE_SLOTS], sizeof g_boxes[0]);
        if (h == pipe_expect_kp && !have) {
            memcpy(ref, g_kp[t % PIPE_SLOTS], sizeof ref);
            ref_box = hb;
            have = 1;
        } else if (h != pipe_expect_kp && have) {
            uint64_t m = 0;
            for (int r = 0; r < PIPE_NCAM * PIPE_NROI; r++)
                if (memcmp(ref[r], g_kp[t % PIPE_SLOTS][r], sizeof ref[0]))
                    m |= 1ULL << r;
            g_bad_rois[t] = m;
            g_bad_box[t] = hb != ref_box;
        }
    }
#endif
    g_t_done[t] = ms_since(g_t0);
#ifdef PIPE_DDRFLOW
    if (t == PIPE_DDRFLOW_T0)
        ddrflow_mc_start();
    if (t == PIPE_DDRFLOW_T1)
        ddrflow_mc_stop(&g_ddrflow);
#endif
    double worst = 0;
    for (int i = 0; i < PIPE_HR_ALL; i++)
        worst = g_ms_hr[t][i] > worst ? g_ms_hr[t][i] : worst;
    g_kp_hash[t] = h; // (no console output here: a tick's line takes ~11 ms of UART on the core that prints it)
    g_ms_worst[t] = worst;
}
static void print_tick(int t) {
    const uint64_t h = g_kp_hash[t];
    const double worst = g_ms_worst[t];
    printf("PIPE tick %d: yolo side %.2f ms, slowest hrnet engine %.2f ms, done at %.2f ms | kp hash %016llx %s\n", t,
           g_ms_yolo[t], worst, g_t_done[t], (unsigned long long)h, g_bad[t] ? "FAIL" : "PASS");
    if (g_bad[t])
        printf("PIPE tick %d wrong: ROI mask 0x%015llx, boxes %s\n", t, (unsigned long long)g_bad_rois[t],
               g_bad_box[t] ? "differ" : "same");
#ifdef PIPE_DIAG_OUT
    for (int e = 0; e < PIPE_HR_ENGINES; e++)
        if (g_diag_msg[t][e])
            printf("PIPE tick %d engine %d buffer detail%s\n", t, e, g_diag_msg[t][e]);
    for (int r = 0, g = -1; g_bad[t] && r < PIPE_NCAM * PIPE_NROI; r++) {
        if (g < 0)
            for (int q = 0; q < PIPE_TICKS && g < 0; q++)
                if (!g_bad[q] && g_kp_hash[q] == PIPE_EXPECT_KP(q))
                    g = q;
        if (g < 0 || g_diag_out[t][r] == g_diag_out[g][r])
            continue;
        int same = -1; // does the wrong output equal a right output of another ROI of this engine?
        for (int j = r / PIPE_SHARE * PIPE_SHARE; j < (r / PIPE_SHARE + 1) * PIPE_SHARE; j++)
            if (g_diag_out[t][r] == g_diag_out[g][j])
                same = j;
        printf("PIPE tick %d ROI %d: output differs (equals right ROI %d), input %s, buffers 0x%llx\n", t, r, same,
               g_diag_in[t][r] == g_diag_in[g][r] ? "same" : "differs", (unsigned long long)g_diag_buf[t][r]);
    }
#endif
#ifdef PIPE_TIMELINE
    if (t >= 40 && t < 44)
        for (int e = 0; e < PIPE_HR_ENGINES; e++)
            printf(
                "PIPE timeline tick %d hr%d: entered %.1f, boxes seen %.1f, crops seen %.1f | crops claimed %.1f, done "
                "%.1f | boxes ready %.1f, tick done %.1f\n",
                t, e, g_ptl[t][e][0], g_ptl[t][e][1], g_ptl[t][e][2], g_ptl[t][e][3], g_ptl[t][e][4], g_t_ready[t],
                g_t_done[t]);
#endif
#ifdef PIPE_ENGINE_MS
    printf("PIPE tick %d engines:", t);
    for (int i = 0; i < PIPE_HR_ALL; i++)
        printf(" %.1f (idle %.1f, crop wait %.1f, net %.1f)", g_ms_hr[t][i], g_ms_idle[t][i], g_ms_cwait[t][i],
               g_ms_net[t][i]);
    printf(" ms | boxes at %.1f ms, yolo net %.1f, waited %.1f for hrnet + %.1f for prep", g_t_ready[t], g_ms_ynet[t],
           g_ms_ywait[t][0], g_ms_ywait[t][1]);
#ifdef PIPE_SMP
    printf(" | crops %.1f ms + %.1f waiting for a free set", g_ms_crop[t], g_ms_cropwait[t]);
#endif
    printf("\n");
#endif
}

/* ---- the YOLO engine (partition col 2), weights streamed ------------------------------------ */
#define YE_NO_RESIDENT
#ifdef PIPE_YP_UC /* YOLO's per-image handshakes on its partition's shim uC too (re-arm + GO) */
#define YE_UC_LOOP
#define YE_UC_TXN
#define YE_UC_GO_UC
#define YE_UC_NO_READBACK
#endif
#ifdef PIPE_HR_OWNCOL
extern int ef_fabric_owncol; /* routing.cc (generated by build.sh): which fabric the next partition init routes */
#define EF_FABRIC_MIXED
#endif
#ifdef PIPE_YP_KSW /* the shim uC switches kernels inside a chain (yoloengine YE_UC_KSW), YOLO engine */
#define YE_UC_KSW
#endif
#ifndef PIPE_COL0 /* the YOLO partition's start column; HRNet engine k at PIPE_COL0 + 5 (k + 1) (build.sh passes the   \
                     same value to the kernels, which take their mesh column modulo 5 from it) */
#define PIPE_COL0 2
#endif
#ifndef PIPE_YA_COL /* partition columns (multiples of 5): YOLO A, YOLO B, HRNet engine k at PIPE_HR_COL0 + 5 k. The   \
                       default is the plain order; -DPIPE_YOLO_FAR puts the YOLO engines on the last two partitions:   \
                       HRNet on columns 25..29 ran ~4 ms per tick slower than on 5..9 whatever its buffers' addresses  \
                     */
#ifdef PIPE_YOLO_FAR
#define PIPE_YA_COL (PIPE_COL0 + 5 * PIPE_HR_ENGINES)
#define PIPE_YB_COL (PIPE_COL0 + 5 * (PIPE_HR_ENGINES + 1))
#define PIPE_HR_COL0 PIPE_COL0
#elif defined(                                                                                                         \
    PIPE_HR4_SWAP) /* HRNet engine 4 and YOLO B trade partitions: columns 25..29 are the slow ones for an              \
                      engine without slack (VEK385 RevB: hr4 2-4 ms behind the others whatever its DDR group) */
#define PIPE_YA_COL PIPE_COL0
#define PIPE_YB_COL (PIPE_COL0 + 5 * PIPE_HR_ENGINES)
#define PIPE_HR_COL0 (PIPE_COL0 + 5)
#define PIPE_HR4_COL (PIPE_COL0 + 5 * (PIPE_HR_ENGINES + 1))
#else
#define PIPE_YA_COL PIPE_COL0
#define PIPE_YB_COL (PIPE_COL0 + 5 * (PIPE_HR_ENGINES + 1))
#define PIPE_HR_COL0 (PIPE_COL0 + 5)
#endif
#endif
#ifndef PIPE_HR4_COL
#define PIPE_HR4_COL (PIPE_HR_COL0 + 20)
#endif
#undef EF_PART_START_COL
#define EF_PART_START_COL PIPE_YA_COL
#ifndef PIPE_YP2 /* cameras on a second YOLO engine (its own partition after the HRNet ones); 0: one YOLO engine */
#define PIPE_YP2 0
#endif
#define PIPE_YPA (PIPE_NCAM - PIPE_YP2) /* cameras 0 .. PIPE_YPA-1 on the first YOLO engine */
#ifdef PIPE_CALIB /* src/tool/ddrflow: YE_NOCOMPUTE kernels spin per conv row the measured cycles x g_cal_k / 1000 */
#include "ddrflow_delay.h" /* ddrflow_delay_hr[], ddrflow_delay_yolo[] (calib.py) */
__attribute__((used)) static volatile uint32_t g_cal_k[3] = {0xCA1BCA1Bu, 1000u, 0xB1ACB1ACu}; /* ddrflow/calk.py */
#define YE_DELAY_K (g_cal_k[1])
#endif
namespace yp {
#define YE_BATCH PIPE_YPA
#define YE_BLOB_SYM yp_blob_src
#ifdef PIPE_CALIB
#define YE_DELAY_TAB ddrflow_delay_yolo
#endif
#define YE_GOLD_SYM yp_gold_src
#define main yp_unused_main
#include "yp_net.h"
#include "ye_host.cc"
#undef main
static const int img_buf = YE_IMG_BUF, nlayers = YE_NLAYERS;
static const long img_lead = GUARD + YE_BUF_BASE_OFF; // bytes in front of a buffer pointer
#include "pipe_yp.inc"
} // namespace yp
#if PIPE_YP2 /* the same network again, on its own partition, for cameras PIPE_YPA .. PIPE_NCAM-1 */
#undef YE_BATCH
#undef YE_BLOB_SYM
#undef YE_GOLD_SYM
#include "ye_undef.h"
#undef YE_DELAY_TAB
#undef EF_PART_START_COL
#define EF_PART_START_COL PIPE_YB_COL
#undef YE_MESH_ID
#define YE_MESH_ID (PIPE_HR_ENGINES + 1)
#undef YP_NET_H
#undef YE_NET_H
#define yp yq
namespace yq {
#define YE_BATCH PIPE_YP2
#define YE_BLOB_SYM yq_blob_src
#ifdef PIPE_CALIB
#define YE_DELAY_TAB ddrflow_delay_yolo
#endif
#define YE_GOLD_SYM yq_gold_src
#define main yq_unused_main
#include "yp_net.h"
#include "ye_host.cc"
#undef main
static const int img_buf = YE_IMG_BUF, nlayers = YE_NLAYERS;
static const long img_lead = GUARD + YE_BUF_BASE_OFF;
#include "pipe_yp.inc"
} // namespace yq
#undef yp
#undef YE_MESH_ID
#endif

#include "ye_undef.h"
#undef YE_DELAY_TAB
#undef YE_UC_LOOP
#undef YE_UC_TXN
#undef YE_UC_GO_UC
#undef YE_UC_NO_READBACK
#undef YE_NO_RESIDENT
#undef YE_UC_KSW
#undef YE_BATCH
#undef YE_BLOB_SYM
#undef YE_GOLD_SYM
#undef YE_NRUNS
#undef YE_MODEL
#undef YE_BUF_BASE_OFF
#undef YE_M2B_EMIT
#undef YE_MESH_ID

/* ---- HRNet engines: one namespace per partition (the start column is a compile-time macro) --- */
#ifdef PIPE_HR_OC_LO /* HRNet layers PIPE_HR_OC_LO .. _HI keep their tensors in the MemTiles (YE_FABRIC=owncol) */
#define YE_OC_LO PIPE_HR_OC_LO
#define YE_OC_HI PIPE_HR_OC_HI
#endif
#ifdef PIPE_HR_OWNCOL /* build.sh YE_FABRIC=mixed: the HRNet partitions on fabric/routing_owncol.cc, YOLO on           \
                         routing.cc */
#define EF_OUT_OWN_COL
#undef EF_OUT_SHIM_COL_TABLE
#undef EF_OUT_SHIM_CH_TABLE
#define EF_OUT_SHIM_COL_TABLE {1, 2, 3, 4}
#define EF_OUT_SHIM_CH_TABLE {0, 0, 0, 0}
#endif
#ifdef PIPE_HR_KSW /* ... and for the HRNet engines */
#define YE_UC_KSW
#endif
#ifdef PIPE_HR_UC /* HRNet's per-image re-arms on each partition's shim uC (yoloengine eng/uc/uc_txn.c) */
#define YE_UC_LOOP
#define YE_UC_TXN
#ifdef PIPE_HR_UC_GO /* ... and the uC also releases the cores (GO): no host work per image */
#define YE_UC_GO_UC
#define YE_UC_NO_READBACK /* the uC's array stores are non-posted */
#endif
#endif
#undef EF_PART_START_COL
#define EF_PART_START_COL (PIPE_HR_COL0 + 0)
#define YE_MESH_ID 1
#define YE_BATCH PIPE_SHARE
#define YE_BLOB_SYM hr0_blob_src
#ifdef PIPE_CALIB
#define YE_DELAY_TAB ddrflow_delay_hr
#endif
#define YE_GOLD_SYM hr0_gold_src
#define HR_K 0
#define main hr0_unused_main
namespace hr0 {
#include "hr_net.h"
#include "ye_host.cc"
static const int img_buf = YE_IMG_BUF, nlayers = YE_NLAYERS;
#include "pipe_hr.inc"
} // namespace hr0
#undef main
#undef HR_NET_H
#include "ye_undef.h"
#undef YE_DELAY_TAB
#undef YE_BATCH
#undef YE_BLOB_SYM
#undef YE_GOLD_SYM
#undef YE_NRUNS
#undef YE_MODEL
#undef YE_BUF_BASE_OFF
#undef YE_M2B_EMIT
#undef YE_MESH_ID
#undef HR_K

#if PIPE_HR_ENGINES > 1
#undef EF_PART_START_COL
#define EF_PART_START_COL (PIPE_HR_COL0 + 5)
#define YE_MESH_ID 2
#define YE_BATCH PIPE_SHARE
#define YE_BLOB_SYM hr1_blob_src
#ifdef PIPE_CALIB
#define YE_DELAY_TAB ddrflow_delay_hr
#endif
#define YE_GOLD_SYM hr1_gold_src
#define HR_K 1
#define main hr1_unused_main
namespace hr1 {
#include "hr_net.h"
#include "ye_host.cc"
static const int img_buf = YE_IMG_BUF, nlayers = YE_NLAYERS;
#include "pipe_hr.inc"
} // namespace hr1
#undef main
#undef HR_NET_H
#include "ye_undef.h"
#undef YE_DELAY_TAB
#undef YE_BATCH
#undef YE_BLOB_SYM
#undef YE_GOLD_SYM
#undef YE_NRUNS
#undef YE_MODEL
#undef YE_BUF_BASE_OFF
#undef YE_M2B_EMIT
#undef YE_MESH_ID
#undef HR_K
#endif

#if PIPE_HR_ENGINES > 2
#undef EF_PART_START_COL
#define EF_PART_START_COL (PIPE_HR_COL0 + 10)
#define YE_MESH_ID 3
#define YE_BATCH PIPE_SHARE
#define YE_BLOB_SYM hr2_blob_src
#ifdef PIPE_CALIB
#define YE_DELAY_TAB ddrflow_delay_hr
#endif
#define YE_GOLD_SYM hr2_gold_src
#define HR_K 2
#define main hr2_unused_main
namespace hr2 {
#include "hr_net.h"
#include "ye_host.cc"
static const int img_buf = YE_IMG_BUF, nlayers = YE_NLAYERS;
#include "pipe_hr.inc"
} // namespace hr2
#undef main
#undef HR_NET_H
#include "ye_undef.h"
#undef YE_DELAY_TAB
#undef YE_BATCH
#undef YE_BLOB_SYM
#undef YE_GOLD_SYM
#undef YE_NRUNS
#undef YE_MODEL
#undef YE_BUF_BASE_OFF
#undef YE_M2B_EMIT
#undef YE_MESH_ID
#undef HR_K
#endif

#if PIPE_HR_ENGINES > 3
#undef EF_PART_START_COL
#define EF_PART_START_COL (PIPE_HR_COL0 + 15)
#define YE_MESH_ID 4
#define YE_BATCH PIPE_SHARE
#define YE_BLOB_SYM hr3_blob_src
#ifdef PIPE_CALIB
#define YE_DELAY_TAB ddrflow_delay_hr
#endif
#define YE_GOLD_SYM hr3_gold_src
#define HR_K 3
#define main hr3_unused_main
namespace hr3 {
#include "hr_net.h"
#include "ye_host.cc"
static const int img_buf = YE_IMG_BUF, nlayers = YE_NLAYERS;
#include "pipe_hr.inc"
} // namespace hr3
#undef main
#undef HR_NET_H
#endif

#if PIPE_HR_ENGINES > 4
#include "ye_undef.h"
#undef YE_DELAY_TAB
#undef YE_BATCH
#undef YE_BLOB_SYM
#undef YE_GOLD_SYM
#undef YE_NRUNS
#undef YE_MODEL
#undef YE_BUF_BASE_OFF
#undef YE_M2B_EMIT
#undef YE_MESH_ID
#undef HR_K
#endif

#if PIPE_HR_ENGINES > 4
#undef EF_PART_START_COL
#define EF_PART_START_COL PIPE_HR4_COL
#define YE_MESH_ID 5
#define YE_BATCH PIPE_SHARE
#define YE_BLOB_SYM hr4_blob_src
#ifdef PIPE_CALIB
#define YE_DELAY_TAB ddrflow_delay_hr
#endif
#define YE_GOLD_SYM hr4_gold_src
#define HR_K 4
#define main hr4_unused_main
namespace hr4 {
#include "hr_net.h"
#include "ye_host.cc"
static const int img_buf = YE_IMG_BUF, nlayers = YE_NLAYERS;
#include "pipe_hr.inc"
} // namespace hr4
#undef main
#undef HR_NET_H
#endif

#if PIPE_GUESTS /* guest HRNet engines on the two YOLO partitions: plain fabric, no on-chip runs, the partition's      \
                   uC and control fabric as the YOLO engine set them up (engine_init_from + uc_attach) */
#include "ye_undef.h"
#undef YE_DELAY_TAB
#undef YE_BATCH
#undef YE_BLOB_SYM
#undef YE_GOLD_SYM
#undef YE_NRUNS
#undef YE_MODEL
#undef YE_BUF_BASE_OFF
#undef YE_M2B_EMIT
#undef YE_MESH_ID
#undef HR_K
#undef YE_OC_LO
#undef YE_OC_HI
#undef EF_OUT_OWN_COL
#undef EF_OUT_SHIM_COL_TABLE
#undef EF_OUT_SHIM_CH_TABLE
#define EF_OUT_SHIM_COL_TABLE {4, 4, 3, 3}
#define EF_OUT_SHIM_CH_TABLE {0, 1, 0, 1}
#define HR_GUEST
#ifdef PIPE_GUEST_PLAIN /* (bisect: the guests without kernel switches / control-packet re-arms / chains on the uC) */
#undef YE_UC_KSW
#pragma push_macro("YE_UC_CP")
#pragma push_macro("YE_UC_CHAIN")
#undef YE_UC_CP
#undef YE_UC_CHAIN
#endif
#define YE_NO_RESIDENT /* weights streamed: the MemTiles are the YOLO net's between guest runs */
#undef EF_PART_START_COL
#define EF_PART_START_COL PIPE_YA_COL
#define YE_MESH_ID 0
#define YE_BATCH PIPE_GUEST_A
#define YE_BLOB_SYM hr5_blob_src
#ifdef PIPE_CALIB
#define YE_DELAY_TAB ddrflow_delay_hr
#endif
#define YE_GOLD_SYM hr5_gold_src
#define HR_K PIPE_HR_ENGINES
#define HR_BASE (PIPE_HR_ENGINES * PIPE_SHARE)
#define HR_N PIPE_GUEST_A
#define main hr5_unused_main
namespace hr5 {
#include "hr_net.h"
#include "ye_host.cc"
static const int img_buf = YE_IMG_BUF, nlayers = YE_NLAYERS;
#include "pipe_hr.inc"
} // namespace hr5
#undef main
#undef HR_NET_H
#include "ye_undef.h"
#undef YE_DELAY_TAB
#undef YE_BATCH
#undef YE_BLOB_SYM
#undef YE_GOLD_SYM
#undef YE_NRUNS
#undef YE_MODEL
#undef YE_BUF_BASE_OFF
#undef YE_M2B_EMIT
#undef YE_MESH_ID
#undef HR_K
#undef EF_PART_START_COL
#define EF_PART_START_COL PIPE_YB_COL
#define YE_MESH_ID 0
#define YE_BATCH PIPE_GUEST_B
#define YE_BLOB_SYM hr6_blob_src
#define YE_GOLD_SYM hr6_gold_src
#define HR_K (PIPE_HR_ENGINES + 1)
#define HR_BASE (PIPE_HR_ENGINES * PIPE_SHARE + PIPE_GUEST_A)
#define HR_N PIPE_GUEST_B
#define main hr6_unused_main
namespace hr6 {
#include "hr_net.h"
#include "ye_host.cc"
static const int img_buf = YE_IMG_BUF, nlayers = YE_NLAYERS;
#include "pipe_hr.inc"
} // namespace hr6
#undef main
#undef HR_NET_H
#undef HR_GUEST
#undef YE_NO_RESIDENT
#ifdef PIPE_GUEST_PLAIN
#pragma pop_macro("YE_UC_CP")
#pragma pop_macro("YE_UC_CHAIN")
#endif
/* A guest's tick: the array goes to the guest net and back (kernels, MemTile routes / BD templates, the uC's
 * mailbox caches -- the uC tables of both stay valid). */
template <typename G, typename Y>
static void guest_tick(G *ge, void (*gin)(G *), void (*ginv)(G *), void (*run)(int), Y *ye, void (*yin)(Y *),
                       void (*yinv)(Y *), int t) {
    gin(ge);
    ginv(ge);
    run(t);
    yin(ye);
    yinv(ye);
}
template <typename G, typename Y> static void guest_init(G *g, Y *y) {
    g->ksw = y->ksw;
    for (int kv = 0; kv < (int)(sizeof g->ksw_n / sizeof g->ksw_n[0]); kv++) {
        g->ksw_n[kv] = y->ksw_n[kv];
        memcpy(g->ksw_reg[kv], y->ksw_reg[kv], sizeof g->ksw_reg[kv]);
        memcpy(g->ksw_val[kv], y->ksw_val[kv], sizeof g->ksw_val[kv]);
    }
}
#endif

/* ---- cooperative tasks ---------------------------------------------------------------------- */
typedef struct {
    uint64_t r[22]; /* x19..x30, sp, d8..d15 */
} task_ctx;
extern "C" void pipe_ctx_switch(task_ctx *from, task_ctx *to);
__asm__(".text\n.balign 16\n.global pipe_ctx_switch\npipe_ctx_switch:\n"
        "stp x19, x20, [x0, #0]\nstp x21, x22, [x0, #16]\nstp x23, x24, [x0, #32]\nstp x25, x26, [x0, #48]\n"
        "stp x27, x28, [x0, #64]\nstp x29, x30, [x0, #80]\nmov x9, sp\nstr x9, [x0, #96]\n"
        "stp d8, d9, [x0, #104]\nstp d10, d11, [x0, #120]\nstp d12, d13, [x0, #136]\nstp d14, d15, [x0, #152]\n"
        "ldp x19, x20, [x1, #0]\nldp x21, x22, [x1, #16]\nldp x23, x24, [x1, #32]\nldp x25, x26, [x1, #48]\n"
        "ldp x27, x28, [x1, #64]\nldp x29, x30, [x1, #80]\nldr x9, [x1, #96]\nmov sp, x9\n"
        "ldp d8, d9, [x1, #104]\nldp d10, d11, [x1, #120]\nldp d12, d13, [x1, #136]\nldp d14, d15, [x1, #152]\n"
        "ret\n");

#define TASK_STACK (1 << 20)
/* -DPIPE_MC=<n> (needs PIPE_SMP): the engine tasks run on n A78 cores instead of one. Task i belongs to
 * group i % n; group 0 is the main core, group g > 0 a helper core (smpcore slot PIPE_GROUP_SLOT0 - 1 + g) that binds
 * the runtime's per-core state (__Runtime_core_bind(g)) and runs its own cooperative ring over its tasks. The prep /
 * crop / decode workers bind slots >= 5: they never switch tasks. */
#if defined(PIPE_MC) && defined(PIPE_SMP)
#define PIPE_GROUPS PIPE_MC
#else
#define PIPE_GROUPS 1
#endif
#ifdef PIPE_VCU /* smpcore slots: 0 prep, 1 crops, 2 the decoder (PIPE_VCU), the rest engine groups */
#define PIPE_GROUP_SLOT0 3
#else
#define PIPE_GROUP_SLOT0 2
#endif
static_assert(PIPE_GROUPS >= 1 && PIPE_GROUPS <= 7 - PIPE_GROUP_SLOT0,
              "engine cores: the main core + the free helpers");
static task_ctx g_main_ctx_g[PIPE_GROUPS], g_ctx[PIPE_NTASK];
static void (*g_fn[PIPE_NTASK])(void);
static int g_cur_g[PIPE_GROUPS], g_alive[PIPE_NTASK];
static uint8_t *g_sb[PIPE_NTASK];
static uint8_t g_stack[PIPE_NTASK][TASK_STACK] __attribute__((aligned(64)));
static unsigned long g_yields_g[PIPE_GROUPS];
#if PIPE_GROUPS > 1
static inline int my_group() { return __Runtime_core_slot(); } // (>= PIPE_GROUPS: a worker core)
#else
static inline int my_group() { return 0; }
#endif
#define g_cur (g_cur_g[my_group()])
#define g_main_ctx (g_main_ctx_g[my_group()])
#define g_yields (g_yields_g[my_group()])

static int next_alive(int from) { // the next live task of this task's group
    for (int i = 1; i <= PIPE_NTASK; i++) {
        const int c = (from + i) % PIPE_NTASK;
        if (c % PIPE_GROUPS == from % PIPE_GROUPS && g_alive[c])
            return c;
    }
    return -1;
}

#ifdef PIPE_PROF /* A78 time per task (between its switch-in and switch-out) */
static XTime g_prof_in;
static double g_prof_ms[PIPE_NTASK];
static unsigned long g_prof_sw[PIPE_NTASK];
#endif
static void switch_to(int from, int to) {
#ifdef PIPE_PROF
    XTime tn;
    XTime_GetTime(&tn);
    g_prof_ms[from] += 1e3 * (double)(tn - g_prof_in) / COUNTS_PER_SECOND;
    g_prof_sw[from]++;
    g_prof_in = tn;
#endif
    __Runtime_ctrl_shim_bd_state_save(g_sb[from]);
    __Runtime_ctrl_shim_bd_state_load(g_sb[to]);
    g_cur = to;
    pipe_ctx_switch(&g_ctx[from], &g_ctx[to]);
}

#ifdef PIPE_SMP
static int g_main_core = -1;
#endif
static void pipe_yield() {
#if PIPE_GROUPS > 1
    if (my_group() >= PIPE_GROUPS) // a worker core never switches tasks: it just spins in its wait
        return;
#elif defined(PIPE_SMP)
    if (smp_core_id() != g_main_core)
        return;
#endif
    if (g_cur < 0)
        return;
    const int nx = next_alive(g_cur);
    if (nx < 0 || nx == g_cur)
        return;
    g_yields++;
    switch_to(g_cur, nx);
}

static void task_entry() {
    const int me = g_cur;
    g_fn[me]();
    g_alive[me] = 0;
    const int nx = next_alive(me);
    if (nx >= 0)
        switch_to(me, nx);
    __Runtime_ctrl_shim_bd_state_save(g_sb[me]);
    g_cur = -1;
    pipe_ctx_switch(&g_ctx[me], &g_main_ctx);
}

#if PIPE_GROUPS > 1
static void group_worker(void *arg) { // a helper core's ring: tasks g, g + n, ...
    const int g = (int)(intptr_t)arg;
    PIPE_HI_MAP();
    __Runtime_core_bind(g);
    __Runtime_ctrl_shim_bd_state_load(g_sb[g]);
    g_cur = g;
    pipe_ctx_switch(&g_main_ctx, &g_ctx[g]);
}
#endif

/* ---- the YOLO task ------------------------------------------------------------------------- */
static yp::Engine g_ye;
#if PIPE_YP2
static yq::Engine g_ye2;
static volatile int g_y2_go = -1, g_y2_done = -1; /* tick the second YOLO engine may start / has finished */
#define YP2_TASK (1 + PIPE_HR_ENGINES)            /* its task (and shim-BD state) index */
static int8_t **ycam_buf(int c) {
    return c < PIPE_YPA ? &g_ye.bufs[c][yp::img_buf] : &g_ye2.bufs[c - PIPE_YPA][yq::img_buf];
}
static void task_yolo2() {
    for (int t = 0; t < PIPE_TICKS; t++) {
        wait_until(&g_y2_go, t);
        yq::use_image(&g_ye2, 0);
        yq::run_net_yp(&g_ye2);
        __asm__ volatile("dmb ish" ::: "memory");
        g_y2_done = t;
#if PIPE_GUESTS
        wait_until(&g_ready, t); // this tick's boxes (the YOLO task decodes both engines' outputs)
        guest_tick(&hr6::g_eng, hr6::engine_switch_in, hr6::uc_cache_invalidate, hr6::hr_tick, &g_ye2,
                   yq::engine_switch_in, yq::uc_cache_invalidate, t);
#endif
    }
}
#else
static int8_t **ycam_buf(int c) { return &g_ye.bufs[c][yp::img_buf]; }
#endif
#if PIPE_YP_PP
static int8_t *g_img_alt[PIPE_NCAM]; /* the image buffers YOLO does not run on this tick */
static volatile int g_prep_done = -1, g_prep_free = 0;
static void prep_alloc() { // a second image-buffer set, a copy of the first (padding / guard bytes included)
    const long n = yp::ye_bufs[yp::img_buf].bytes + 2 * 16384;
    for (int c = 0; c < PIPE_NCAM; c++) {
        int8_t *p = (int8_t *)__Runtime_Alloc(n);
        memcpy(p, *ycam_buf(c) - yp::img_lead, n);
        g_img_alt[c] = p + yp::img_lead;
    }
}
static int g_bad_prep[PIPE_TICKS]; /* its own counter: the prep work may run on another core */
static void task_prep() {
    static int8_t ychw[3 * YH * YW];
    for (int t = 0; t < PIPE_TICKS; t++) {
        wait_until(&g_prep_free, t);
#ifdef PIPE_VCU
        wait_until(&g_vcu_ready, t); // this tick's pictures are decoded
#endif
        const int chk = t == 0;
        int bad = 0;
        for (int c = 0; c < PIPE_NCAM; c++)
            bad += yp::preprocess_into(&g_ye, g_img_alt[c], tick_y(t, c), tick_uv(t, c), chk ? ychw : 0) !=
                   (chk ? pipe_expect_yin[c] : 0);
        g_bad_prep[t] = bad;
        __asm__ volatile("dmb ish" ::: "memory");
        g_prep_done = t;
    }
}
#ifdef PIPE_SMP
static void prep_worker(void *) {
    PIPE_HI_MAP();
    __Runtime_core_bind(5);
    task_prep();
}
/* The engines wait for their crops (a tick's boxes exist only once YOLO is done), so the crops are the
 * critical path between the two nets: PIPE_CROP_CORES workers share the engines, last engine first. */
#if !defined(PIPE_VCU) && PIPE_GROUPS <= 4 && !defined(PIPE_ONE_CROP_CORE)
#define PIPE_CROP_CORES 2 /* smpcore slot 5 is free */
#else
#define PIPE_CROP_CORES 1
#endif
static void crop_worker(void *arg) {
    const int w = (int)(intptr_t)arg;
    PIPE_HI_MAP();
    __Runtime_core_bind(w ? 7 : 6);
    static int8_t hchw_w[PIPE_CROP_CORES][3 * HSZ * HSZ];
    int8_t *const hchw = hchw_w[w];
    for (int t = 0; t < PIPE_TICKS; t++) {
        const int slot = t % PIPE_SLOTS, chk = t == 0;
        wait_until(&g_ready, t); // this tick's boxes
        int bad = 0;
#ifdef PIPE_ENGINE_MS
        XTime tc0;
        XTime_GetTime(&tc0);
#endif
#ifdef PIPE_CROP_DYNAMIC /* the workers take whichever engine has freed its spare set first (no head-of-line wait) */
        for (int left = PIPE_HR_ENGINES; left > 0;) {
            int e = -1;
            for (int k = PIPE_HR_ENGINES - 1; k >= 0 && e < 0; k--) {
                int want = t - 1;
                if (g_crop_free[k] >= t && __atomic_load_n(&g_crop_claim[k], __ATOMIC_ACQUIRE) == t - 1 &&
                    __atomic_compare_exchange_n(&g_crop_claim[k], &want, t, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                    e = k;
            }
            if (e < 0) {
                left = 0;
                for (int k = 0; k < PIPE_HR_ENGINES; k++)
                    left += __atomic_load_n(&g_crop_claim[k], __ATOMIC_ACQUIRE) < t;
                continue;
            }
            left--;
#else
        for (int e = PIPE_HR_ENGINES - 1 - w; e >= 0; e -= PIPE_CROP_CORES) {
#ifdef PIPE_ENGINE_MS
            XTime tw;
            XTime_GetTime(&tw);
            wait_until(&g_crop_free[e], t);
            if (!w)
                g_ms_cropwait[t] += ms_since(tw);
#endif
            wait_until(&g_crop_free[e], t);
#endif
            const hr_alt_t *A = &g_hr_alt[e];
#ifdef PIPE_TIMELINE
            g_ptl[t][e][3] = ms_since(g_t0);
#endif
            for (int i = 0; i < PIPE_SHARE; i++) {
                const int k = e * PIPE_SHARE + i, c = k / PIPE_NROI, r = k % PIPE_NROI;
                bad += crop_into(A->buf[i] + A->off, A->stride, 8, tick_y(t, c), tick_uv(t, c),
                                 r < g_nbox[slot][c] ? &g_boxes[slot][c][r] : 0,
                                 chk ? hchw : 0) != (chk ? pipe_expect_hin[k] : 0);
                Xil_DCacheFlushRange((INTPTR)A->buf[i], (INTPTR)A->bytes);
            }
#ifdef PIPE_TIMELINE
            g_ptl[t][e][4] = ms_since(g_t0);
#endif
            __asm__ volatile("dmb ish" ::: "memory");
            g_crop_done[e] = t;
        }
        __atomic_add_fetch(&g_bad_crop[t], bad, __ATOMIC_SEQ_CST);
#ifdef PIPE_ENGINE_MS
        if (!w)
            g_ms_crop[t] = ms_since(tc0) - g_ms_cropwait[t];
#endif
    }
}
#endif
#endif
static void task_yolo() {
    static int8_t ychw[3 * YH * YW], hchw[3 * HSZ * HSZ];
    for (int t = 0; t < PIPE_TICKS; t++) {
        const int slot = t % PIPE_SLOTS, chk = t == 0;
#ifdef PIPE_ENGINE_MS
        XTime tw0;
        XTime_GetTime(&tw0);
#endif
        while (min_hr_done() < t - PIPE_SLOTS) // staging slot free again
            pipe_yield();
        /* YOLO's pass starts g_phase_cfg[1] us after the moment the HRNet engines finished tick t - PIPE_SLOTS
         * (their pass boundary): its DDR-heavy first layers then meet a chosen part of the HRNet pass. Once YOLO
         * is PIPE_SLOTS ticks ahead it starts every pass at that phase; while it is still catching up the moment
         * is already past and nothing is waited for. (A delay after the wait itself, tried first, slows YOLO
         * down until it is no longer ahead.) */
        if (g_phase_cfg[1] && t >= PIPE_SLOTS) { // (the tick's time is stored a moment after its "done" flag)
            while (g_t_done[t - PIPE_SLOTS] == 0)
                pipe_yield();
            while (ms_since(g_t0) < g_t_done[t - PIPE_SLOTS] + (double)g_phase_cfg[1] / 1000.0)
                pipe_yield();
        }
        XTime ts;
        XTime_GetTime(&ts);
#ifdef PIPE_ENGINE_MS
        g_ms_ywait[t][0] = ms_since(tw0);
#endif
        int bad = 0;
#if PIPE_YP_PP
        (void)ychw;
        wait_until(&g_prep_done, t); // this tick's frames are in the other set: swap the sets
#ifdef PIPE_ENGINE_MS
        g_ms_ywait[t][1] = ms_since(ts);
#endif
        for (int c = 0; c < PIPE_NCAM; c++) {
            int8_t *b = *ycam_buf(c);
            *ycam_buf(c) = g_img_alt[c];
            g_img_alt[c] = b;
        }
        yp::use_image(&g_ye, 0);
        g_prep_free = t + 1; // the set tick t - 1 ran on is free for tick t + 1
#else
        for (int c = 0; c < PIPE_NCAM; c++)
            bad += yp::preprocess_into(&g_ye, *ycam_buf(c), tick_y(t, c), tick_uv(t, c), chk ? ychw : 0) !=
                   (chk ? pipe_expect_yin[c] : 0);
#endif
#ifdef PIPE_ENGINE_MS
        XTime tn;
        XTime_GetTime(&tn);
#endif
#if PIPE_YP2
        __asm__ volatile("dmb ish" ::: "memory");
        g_y2_go = t; // the second engine runs its cameras meanwhile
#endif
        yp::run_net_yp(&g_ye);
#if PIPE_YP2
        wait_until(&g_y2_done, t);
#endif
#ifdef PIPE_ENGINE_MS
        g_ms_ynet[t] = ms_since(tn);
#endif
        for (int c = 0; c < PIPE_NCAM; c++) {
#if PIPE_YP2
            g_nbox[slot][c] = c < PIPE_YPA ? yp::decode(&g_ye, c, g_boxes[slot][c])
                                           : yq::decode(&g_ye2, c - PIPE_YPA, g_boxes[slot][c]);
#else
            g_nbox[slot][c] = yp::decode(&g_ye, c, g_boxes[slot][c]);
#endif
            bad += g_nbox[slot][c] != PIPE_EXPECT_NBOX(t, c);
#ifdef PIPE_NO_HR_CROP /* else each HRNet task crops its own ROIs (pipe_hr.inc): off the YOLO chain */
            for (int r = 0; r < PIPE_NROI; r++) {
                const int k = c * PIPE_NROI + r;
                bad += crop_stage(g_stage[slot][k], tick_y(t, c), tick_uv(t, c),
                                  r < g_nbox[slot][c] ? &g_boxes[slot][c][r] : 0,
                                  chk ? hchw : 0) != (chk ? pipe_expect_hin[k] : 0);
            }
#else
            (void)hchw;
#endif
        }
        g_bad[t] += bad;
        g_ms_yolo[t] = ms_since(ts);
#ifdef PIPE_ENGINE_MS
        g_t_ready[t] = ms_since(g_t0);
#endif
        __asm__ volatile("dmb ish" ::: "memory");
        g_ready = t;
#if PIPE_GUESTS
        guest_tick(&hr5::g_eng, hr5::engine_switch_in, hr5::uc_cache_invalidate, hr5::hr_tick, &g_ye,
                   yp::engine_switch_in, yp::uc_cache_invalidate, t);
#endif
    }
}

#ifdef PIPE_TASK_SWAP /* (probe: hr2 and hr4 trade task slots, i.e. A78 core groups -- task i runs in group i %        \
                         groups) */
#define PIPE_T_HR2 5
#define PIPE_T_HR4 3
#else
#define PIPE_T_HR2 3
#define PIPE_T_HR4 5
#endif
/* Per-engine AXI burst length / AxQOS of the shim BDs (0 = the build's default burst): YOLO has slack every tick
 * and moves megabytes per layer, HRNet has none and moves kilobytes. Patchable in the ELF like g_hi_cfg
 * (mcpose_work/axicfg.py): {marker, YOLO burst, YOLO qos, HRNet burst, HRNet qos, marker}. */
#ifndef PIPE_AXI_YOLO_BURST
#define PIPE_AXI_YOLO_BURST 0
#define PIPE_AXI_YOLO_QOS 0
#define PIPE_AXI_HR_BURST 0
#define PIPE_AXI_HR_QOS 0
#endif
__attribute__((used)) static volatile uint32_t g_axi_cfg[6] = {
    0xA51C0DE5u, PIPE_AXI_YOLO_BURST, PIPE_AXI_YOLO_QOS, PIPE_AXI_HR_BURST, PIPE_AXI_HR_QOS, 0x5E0DC1A5u};
extern "C" void rt_seq_shim_axi_override(XAie_DevInst *dev, uint8_t burst, uint8_t qos);
template <typename E> static void init_engine(E *e, void (*init)(E *), void (*load)(E *, int), int slot) {
    __Runtime_ctrl_shim_bd_state_load(g_sb[slot]); // a fresh fabric: its own batch buffers and route
#ifdef PIPE_HI_BASE
    const int hi = g_hi_cfg[1] >> slot & 1 ? 0 : g_hi_cfg[2] >> slot & 1 ? 1 : -1;
    const int hw = g_hi_cfg[3] >> slot & 1 ? 0 : g_hi_cfg[4] >> slot & 1 ? 1 : -1;
    if (hw >= 0) { // (the blob is allocated first: it takes the region's next 32 MB, the buffers follow)
        g_hi_wcur = g_hi_next[hw];
        g_hi_next[hw] += 0x2000000;
    }
    if (hi >= 0)
        g_hi_cur = g_hi_next[hi] + (uintptr_t)slot * (PIPE_HI_SPREAD);
    const int sp = g_split_cfg[1] >> slot & 1 ? 0 : g_split_cfg[2] >> slot & 1 ? 1 : -1;
    if (sp >= 0 && sp != hi) { // (the split half takes 128 MB of its region up front)
        g_split_cur = g_hi_next[sp], g_split_n = 0;
        g_hi_next[sp] += 0x8000000;
        if (hi >= 0)
            g_hi_cur = g_hi_next[hi] + (uintptr_t)slot * (PIPE_HI_SPREAD);
    }
#endif
    init(e);
    {
        const int yolo = slot == 0 || slot == PIPE_HR_ENGINES + 1;
        if (g_axi_cfg[yolo ? 1 : 3] || g_axi_cfg[yolo ? 2 : 4])
            rt_seq_shim_axi_override(e->dev, (uint8_t)g_axi_cfg[yolo ? 1 : 3], (uint8_t)g_axi_cfg[yolo ? 2 : 4]);
    }
    load(e, 0);
#ifdef PIPE_HI_BASE
    if (hi >= 0) {
        printf("PIPE task slot %d: activation buffers at 0x%llx, %.1f MB\n", slot, (unsigned long long)g_hi_next[hi],
               (double)(g_hi_cur - g_hi_next[hi]) / 1e6);
        g_hi_next[hi] = (g_hi_cur + 0x1FFFFF) & ~(uintptr_t)0x1FFFFF;
        g_hi_cur = 0;
    }
    g_hi_wcur = 0;
    if (g_split_cur)
        printf("PIPE task slot %d: every other activation buffer in region %d\n", slot, sp);
    g_split_cur = 0;
#endif
    __Runtime_ctrl_shim_bd_state_save(g_sb[slot]);
}

int main() {
    printf("=== multicampose pipeline: YOLO on col 2 + %d HRNet engines (cols 7..), %d ROIs each, %d ticks ===\n",
           PIPE_HR_ENGINES, PIPE_SHARE, PIPE_TICKS);
    for (int g = 0; g < PIPE_GROUPS; g++)
        g_cur_g[g] = -1; // no task runs yet: yields during initialization return
#ifdef PIPE_HI_BASE
    pipe_hi_map(1);
    printf("PIPE: engines of task-slot mask 0x%x keep their activations at 0x%llx, mask 0x%x at 0x%llx\n",
           (unsigned)g_hi_cfg[1], (unsigned long long)(PIPE_HI_BASE), (unsigned)g_hi_cfg[2],
           (unsigned long long)(PIPE_HI2_BASE));
#endif
    const size_t nsb = __Runtime_ctrl_shim_bd_state_bytes();
    for (int i = 0; i < PIPE_NTASK; i++)
        g_sb[i] = (uint8_t *)calloc(1, nsb);
    for (int k = 0; k < PIPE_HR_ALL; k++)
        g_hr_done[k] = -1;
    init_engine(&g_ye, yp::engine_init, yp::load_state, 0);
#if defined(PIPE_INIT_REVERSE) &&                                                                                      \
    PIPE_HR_ENGINES == 5 /* (probe: does a slow engine follow its buffers' DDR addresses?) */
    init_engine(&hr4::g_eng, hr4::engine_init, hr4::load_state, PIPE_T_HR4);
    init_engine(&hr3::g_eng, hr3::engine_init, hr3::load_state, 4);
    init_engine(&hr2::g_eng, hr2::engine_init, hr2::load_state, PIPE_T_HR2);
    init_engine(&hr1::g_eng, hr1::engine_init, hr1::load_state, 2);
    init_engine(&hr0::g_eng, hr0::engine_init, hr0::load_state, 1);
#else
    init_engine(&hr0::g_eng, hr0::engine_init, hr0::load_state, 1);
#if PIPE_HR_ENGINES > 1
    init_engine(&hr1::g_eng, hr1::engine_init, hr1::load_state, 2);
#endif
#if PIPE_HR_ENGINES > 2
    init_engine(&hr2::g_eng, hr2::engine_init, hr2::load_state, PIPE_T_HR2);
#endif
#if PIPE_HR_ENGINES > 3
    init_engine(&hr3::g_eng, hr3::engine_init, hr3::load_state, 4);
#endif
#if PIPE_HR_ENGINES > 4
    init_engine(&hr4::g_eng, hr4::engine_init, hr4::load_state, PIPE_T_HR4);
#endif
#endif
#if PIPE_YP2
    init_engine(&g_ye2, yq::engine_init, yq::load_state, YP2_TASK);
#endif
#if PIPE_GUESTS
    __Runtime_ctrl_shim_bd_state_load(g_sb[0]); // the guests run inside the YOLO tasks, on their fabrics
    hr5::engine_init_from(&hr5::g_eng, g_ye.dev, g_ye.fab, g_ye.tiles, g_ye.kpkt, g_ye.kpkt_bytes);
    hr5::load_state(&hr5::g_eng, 0);
    hr5::uc_attach(&hr5::g_eng);
    guest_init(&hr5::g_eng, &g_ye);
    yp::engine_switch_in(&g_ye);
    __Runtime_ctrl_shim_bd_state_save(g_sb[0]);
    __Runtime_ctrl_shim_bd_state_load(g_sb[YP2_TASK]);
    hr6::engine_init_from(&hr6::g_eng, g_ye2.dev, g_ye2.fab, g_ye2.tiles, g_ye2.kpkt, g_ye2.kpkt_bytes);
    hr6::load_state(&hr6::g_eng, 0);
    hr6::uc_attach(&hr6::g_eng);
    guest_init(&hr6::g_eng, &g_ye2);
    yq::engine_switch_in(&g_ye2);
    __Runtime_ctrl_shim_bd_state_save(g_sb[YP2_TASK]);
    printf("PIPE guests: %d + %d ROIs on the YOLO partitions, %d on each HRNet engine\n", PIPE_GUEST_A, PIPE_GUEST_B,
           PIPE_SHARE);
#endif
#if PIPE_YP_PP
    prep_alloc();
#if PIPE_PREP_TASK
    memcpy(g_sb[PIPE_NTASK - 1], g_sb[0], nsb); // the prep task never opens a batch: any valid state
#endif
#endif
    printf("PIPE init: %d tasks up\n", PIPE_NTASK);
    g_fn[0] = task_yolo;
    g_fn[1] = hr0::task;
#if PIPE_HR_ENGINES > 1
    g_fn[2] = hr1::task;
#endif
#if PIPE_HR_ENGINES > 2
    g_fn[PIPE_T_HR2] = hr2::task;
#endif
#if PIPE_HR_ENGINES > 3
    g_fn[4] = hr3::task;
#endif
#if PIPE_HR_ENGINES > 4
    g_fn[PIPE_T_HR4] = hr4::task;
#endif
#if PIPE_YP2
    g_fn[YP2_TASK] = task_yolo2;
#endif
#if PIPE_PREP_TASK
    g_fn[PIPE_NTASK - 1] = task_prep;
#endif
    for (int i = 0; i < PIPE_NTASK; i++) {
        g_alive[i] = 1;
        memset(&g_ctx[i], 0, sizeof g_ctx[i]);
        g_ctx[i].r[11] = (uint64_t)(uintptr_t)task_entry;
        g_ctx[i].r[12] = (uint64_t)(uintptr_t)(g_stack[i] + TASK_STACK) & ~15ull;
    }
#ifdef PIPE_SMP
    g_main_core = smp_core_id();
    {
        for (int e = 0; e < PIPE_HR_ENGINES; e++)
            g_crop_done[e] = -1, g_crop_claim[e] = -1;
        hr0::alt_init();
#if PIPE_HR_ENGINES > 1
        hr1::alt_init();
#endif
#if PIPE_HR_ENGINES > 2
        hr2::alt_init();
#endif
#if PIPE_HR_ENGINES > 3
        hr3::alt_init();
#endif
#if PIPE_HR_ENGINES > 4
        hr4::alt_init();
#endif
        int rc = 0;
#ifdef PIPE_VCU
        rc = vcu_start();
        if (!rc) {
            rc = smp_start(2, vcu_worker, 0);
            printf("PIPE smp: PL decode served by a fourth A78 core, start rc %d\n", rc);
        }
        if (rc) {
            pipe_vcu_stop();
            printf("PIPE FAIL (PL decoder)\n");
            return 0;
        }
#endif
        rc = smp_start(0, prep_worker, 0);
        printf("PIPE smp: prep on a second A78 core, start rc %d\n", rc);
        if (!rc) {
            rc = smp_start(1, crop_worker, 0);
#if PIPE_CROP_CORES > 1
            if (!rc)
                rc = smp_start(5, crop_worker, (void *)(intptr_t)1);
#endif
            printf("PIPE smp: crops on a third A78 core, start rc %d\n", rc);
        }
        if (rc) {
            printf("PIPE FAIL (no second core; build without PIPE_SMP)\n");
            return 0;
        }
    }
#endif
    XTime_GetTime(&g_t0);
#ifdef PIPE_ACK_YIELD /* measured slower (878 -> 1000 ms with 3 HRNet engines): the A78 is busy, not idle */
    __Runtime_set_wait_hook(pipe_yield); // also switch while a batch's acks are outstanding
#endif
#if PIPE_GROUPS > 1
    __Runtime_core_bind(0);
    for (int g = 1; g < PIPE_GROUPS; g++) {
        const int rc = smp_start(PIPE_GROUP_SLOT0 - 1 + g, group_worker, (void *)(intptr_t)g);
        printf("PIPE smp: engine tasks %d, %d.. on another A78 core, start rc %d\n", g, g + PIPE_GROUPS, rc);
        if (rc) {
            printf("PIPE FAIL (engine core)\n");
            return 0;
        }
    }
#endif
    __Runtime_ctrl_shim_bd_state_load(g_sb[0]);
    g_cur = 0;
#ifdef PIPE_PROF
    XTime_GetTime(&g_prof_in);
#endif
    pipe_ctx_switch(&g_main_ctx, &g_ctx[0]);
    int fails = 0;
#if PIPE_GROUPS > 1
    for (int g = 1; g < PIPE_GROUPS; g++)
        printf("PIPE smp: engine core %d parked rc %d\n", g, smp_join(PIPE_GROUP_SLOT0 - 1 + g));
#endif
    for (int t = 0; t < PIPE_TICKS; t++)
        print_tick(t);
#ifdef PIPE_LAYER_MS
    hr0::print_layer_ms();
#if PIPE_HR_ENGINES > 4
    hr4::print_layer_ms();
    hr2::print_layer_ms();
#endif
#endif
#if defined(YE_KICK_MS) && defined(PIPE_YP_UC)
    yp::kick_ms_print("yolo engine in the pipeline");
#endif
#ifdef PIPE_SMP
    printf("PIPE smp: helper cores parked rc %d %d\n", smp_join(0), smp_join(1)); // must not outlive this image
#ifdef PIPE_DDRFLOW
    if (PIPE_TICKS > PIPE_DDRFLOW_T1) {
        char tag[48];
        snprintf(tag, sizeof tag, "ticks%d-%d", PIPE_DDRFLOW_T0, PIPE_DDRFLOW_T1);
        ddrflow_mc_print(tag, &g_ddrflow);
    }
#endif
#if PIPE_CROP_CORES > 1
    printf("PIPE smp: second crop core parked rc %d\n", smp_join(5));
#endif
    for (int t = 0; t < PIPE_TICKS; t++)
        fails += g_bad_crop[t] != 0;
#ifdef PIPE_VCU
    {
        const int jr = smp_join(2);
        double ms = 0;
        for (int t = 1; t < PIPE_TICKS; t++)
            ms += g_vcu_ms[t] / (PIPE_TICKS - 1);
        printf("PIPE vcu: worker parked rc %d; %d pictures per tick decoded by the PL in %.2f ms (tick 0: %.2f ms), "
               "%d wrong, decoder errors %u, error 0x%x, longest reply %u us, %u requests\n",
               jr, PIPE_NCAM, ms, g_vcu_ms[0], g_vcu_bad, (unsigned)pipe_vcu_stat(1), (unsigned)pipe_vcu_error(),
               (unsigned)pipe_vcu_stat(5), (unsigned)pipe_vcu_stat(6));
        pipe_vcu_stop();
        fails += g_vcu_fail || g_vcu_bad || pipe_vcu_stat(1);
    }
#endif
#endif
    for (int t = 0; t < PIPE_TICKS; t++)
        fails += g_bad[t] != 0 || g_hr_count[t] != PIPE_HR_ALL;
#if PIPE_YP_PP
    for (int t = 0; t < PIPE_TICKS; t++)
        fails += g_bad_prep[t] != 0;
#endif
    // steady state: between tick 1 and tick T-2 -- tick 0 fills the pipe, and the last tick runs
    // with no YOLO work beside it (once counted, it made the period look ~150 ms shorter)
    const double period = PIPE_TICKS > 3 ? (g_t_done[PIPE_TICKS - 2] - g_t_done[1]) / (PIPE_TICKS - 3) : 0;
#ifdef PIPE_PROF
    {
        const size_t nsb = __Runtime_ctrl_shim_bd_state_bytes();
        XTime a, b;
        XTime_GetTime(&a);
        for (int i = 0; i < 10000; i++) {
            __Runtime_ctrl_shim_bd_state_save(g_sb[0]);
            __Runtime_ctrl_shim_bd_state_load(g_sb[0]);
        }
        XTime_GetTime(&b);
        printf("PIPE PROF shim-BD batch state %u B, save+load %.3f us per switch\n", (unsigned)nsb,
               1e6 * (double)(b - a) / COUNTS_PER_SECOND / 10000.0);
        for (int k = 0; k < PIPE_NTASK; k++)
            printf("PIPE PROF task %d (%s): %.1f ms per tick on the A78, %lu switches per tick\n", k,
                   k == 0                                  ? "yolo"
                   : k == PIPE_NTASK - 1 && PIPE_PREP_TASK ? "prep"
                                                           : "hrnet",
                   g_prof_ms[k] / PIPE_TICKS, g_prof_sw[k] / PIPE_TICKS);
    }
#endif
    printf("PERF SUMMARY multicampose %d hrnet engines: tick period %.2f ms (%.1f fps of %d cameras), %lu task "
           "switches\n",
           PIPE_HR_ENGINES, period, period > 0 ? 1e3 * PIPE_NCAM / period : 0, PIPE_NCAM, g_yields_g[0]);
    __Runtime_set_wait_hook(0);
#ifdef PIPE_VFRAMES
    print_video();
    print_video(); // (twice: the console drops a character now and then)
#endif
    printf("PIPE %s\n", fails ? "FAIL" : "PASS");
    return 0;
}
