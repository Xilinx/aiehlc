/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* The 15-camera pose pipeline on one board (app/kernelonly/multicampose, plan Phase 7):
 *
 *   15 NV12 frames -> [A78] preprocess -> [AIE] YOLO26n-pose x15 -> [A78] top-4 boxes + crops
 *   -> [AIE] HRNet-W32 x60 -> [A78] keypoints
 *
 * Both networks run on the same 4x4 mesh through the yolo engine (app/kernelonly/yolo):
 * its host driver is compiled twice, once per network, each in its own namespace (yp / hr) with
 * its own net header and batch; the second engine shares the first one's partition, control
 * fabric and kernel control packets (engine_init_from), and each takes the array back with
 * engine_switch_in. Every A78 step mirrors pipe_ref.py bit for bit (integer / float32, built
 * with -ffp-contract=off); the run checks every stage's hash against make_pipeline.py. */
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include "yeng_desc.h"
#include "netboot_serve.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void __Runtime_ctrl_high_throughput_enable(int on);
void __Runtime_ctrl_pmap_enable(int on);

#include "pipe_gen.h"

#define YE_NET_EXTERNAL
#define YE_HOST_IN_NAMESPACE
#ifdef PIPE_PARALLEL /* YOLO and HRNet on two partitions, driven by two cooperative tasks */
static void pipe_yield();
#ifdef PIPE_NO_INNER_YIELD /* diagnostic: tasks switch only between ticks, never inside an engine wait */
#define YE_YIELD() ((void)0)
#else
#define YE_YIELD() pipe_yield()
#endif
#ifndef PIPE_HR_START_COL
#define PIPE_HR_START_COL 7 /* partitions at 2 + 5k: the kernel's mesh column is (col - 3) mod 5 */
#endif
#endif

#if defined(PIPE_PARALLEL) && defined(PIPE_YP_NO_RESIDENT) /* diagnostic H4: YOLO streams its weights too */
#define YE_NO_RESIDENT
#endif
namespace yp {
#define YE_BATCH PIPE_NCAM
#define YE_BLOB_SYM yp_blob_src
#define YE_GOLD_SYM yp_gold_src
#define main yp_unused_main
#include "yp_net.h"
#include "ye_host.cc"
#undef main
static const int img_buf = YE_IMG_BUF, nlayers = YE_NLAYERS; // the net's macros do not outlive this block
} // namespace yp

#include "ye_undef.h"
#undef YE_NO_RESIDENT
#undef YE_BATCH
#undef YE_BLOB_SYM
#undef YE_GOLD_SYM
#undef YE_NRUNS
#undef YE_MODEL
#undef YE_BUF_BASE_OFF
#undef YE_M2B_EMIT
#undef YE_MESH_ID

#ifndef PIPE_HR_B
#define PIPE_HR_B 30 /* HRNet images per engine run: 60 per tick needs ~1.5 GB of image buffers */
#endif
#define PIPE_HR_RUNS ((PIPE_NCAM * PIPE_NROI + PIPE_HR_B - 1) / PIPE_HR_B)
#ifdef PIPE_PARALLEL
#undef EF_PART_START_COL
#define EF_PART_START_COL PIPE_HR_START_COL /* textual: only this namespace's code sees it */
#define YE_MESH_ID 1
#ifdef PIPE_HR_NO_YIELD /* diagnostic H2: only the YOLO engine switches tasks inside its waits */
#undef YE_YIELD
#define YE_YIELD() ((void)0)
#endif
#endif
namespace hr {
#define YE_BATCH PIPE_HR_B
#define YE_BLOB_SYM hr_blob_src
#define YE_GOLD_SYM hr_gold_src
#define main hr_unused_main
#include "hr_net.h"
#include "ye_host.cc"
#undef main
static const int img_buf = YE_IMG_BUF, nlayers = YE_NLAYERS;
} // namespace hr

#ifndef PIPE_TICKS
#define PIPE_TICKS 3
#endif
#include "pipe_common.h"
#include "pipe_yp.inc"
/* staging ROI -> HRNet engine image buffer img (P8: 3 channels in lanes 0..2 of block 0) */
static void load_roi(hr::Engine *e, int img, const int8_t *hwc) {
    hr::use_image(e, img);
    for (int v = 0; v < HSZ; v++) {
        int8_t *row = hr::bp(e, hr::img_buf, 0, v + 1, 1);
        const int8_t *src = hwc + (size_t)v * HSZ * 3;
        for (int u = 0; u < HSZ; u++) {
            row[u * 8] = src[u * 3];
            row[u * 8 + 1] = src[u * 3 + 1];
            row[u * 8 + 2] = src[u * 3 + 2];
        }
    }
    __Runtime_sync_for_dev(e->dev, e->buf[hr::img_buf], hr::ye_bufs[hr::img_buf].bytes);
    hr::use_image(e, 0);
}

static uint64_t crop(hr::Engine *e, int img, const uint8_t *Y, const uint8_t *UV, const box_t *b, int8_t *chw) {
    static int8_t hwc[3 * HSZ * HSZ];
    const uint64_t h = crop_stage(hwc, Y, UV, b, chw);
    load_roi(e, img, hwc);
    return h;
}

static void keypoints(hr::Engine *e, int img, const box_t *b, float kp[17][3]) {
    hr::use_image(e, img);
    const int *oh = hr::ye_out[0];
    __Runtime_sync_for_cpu(e->dev, e->buf[oh[0]], hr::ye_bufs[oh[0]].bytes);
    float cx, cy, side;
    roi_geometry(b, &cx, &cy, &side);
    const float u = side / (float)HM;
    for (int j = 0; j < 17; j++) {
        const int blk = oh[1] + j / 8, lane = j % 8;
        int bv = -129, bx = 0, by = 0;
        for (int y = 0; y < HM; y++) {
            const int8_t *row = hr::bp(e, oh[0], blk, y + 1, 1);
            for (int x = 0; x < HM; x++)
                if (row[x * 8 + lane] > bv) {
                    bv = row[x * 8 + lane];
                    bx = x;
                    by = y;
                }
        }
        float px = (float)bx, py = (float)by;
#define HMV(yy, xx) (hr::bp(e, oh[0], blk, (yy) + 1, 1)[(xx) * 8 + lane])
        if (bx > 0 && bx < HM - 1) {
            const int dd = HMV(by, bx + 1) - HMV(by, bx - 1);
            px += 0.25f * (float)((dd > 0) - (dd < 0));
        }
        if (by > 0 && by < HM - 1) {
            const int dd = HMV(by + 1, bx) - HMV(by - 1, bx);
            py += 0.25f * (float)((dd > 0) - (dd < 0));
        }
#undef HMV
        kp[j][0] = px * u + cx - side * 0.5f;
        kp[j][1] = py * u + cy - side * 0.5f;
        kp[j][2] = (float)(bv - pipe_hm_zp) * pipe_hm_scale;
    }
    hr::use_image(e, 0);
}

static void run_net_hr(hr::Engine *e, int B) {
    for (int l = 0; l < hr::nlayers; l++) {
        if (g_trace && (l < 3 || l % 60 == 0))
            printf("PIPE trace hrnet layer %d\n", l);
        (void)(hr::on_aie(&hr::ye_layers[l]) ? hr::run_conv(e, l, B) : hr::run_cpu(e, l, B));
    }
}

#ifdef PIPE_PARALLEL
/* ---- two cooperative tasks: one per engine / partition -------------------------------------
 * A task yields only while its array works (YE_YIELD in the engine's wait loops); the switch also
 * swaps the runtime's shim-BD batch state, so each partition's open batch survives the other's. */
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
static task_ctx g_main_ctx, g_task_ctx[2];
static void (*g_task_fn[2])(void);
static int g_cur = -1, g_alive[2];
static uint8_t *g_sb_slot[2];
static uint8_t g_task_stack[2][TASK_STACK] __attribute__((aligned(64)));
static unsigned long g_yields[2];

static void switch_task(int from, task_ctx *from_ctx, int to) {
    __Runtime_ctrl_shim_bd_state_save(g_sb_slot[from]);
    __Runtime_ctrl_shim_bd_state_load(g_sb_slot[to]);
    g_cur = to;
    pipe_ctx_switch(from_ctx, &g_task_ctx[to]);
}

static void pipe_yield() {
    if (g_cur < 0)
        return;
    const int other = g_cur ^ 1;
    if (!g_alive[other])
        return;
    g_yields[g_cur]++;
    switch_task(g_cur, &g_task_ctx[g_cur], other);
}

static void task_entry() {
    const int me = g_cur;
    g_task_fn[me]();
    g_alive[me] = 0;
    if (g_alive[me ^ 1])
        switch_task(me, &g_task_ctx[me], me ^ 1);
    __Runtime_ctrl_shim_bd_state_save(g_sb_slot[me]);
    g_cur = -1;
    pipe_ctx_switch(&g_task_ctx[me], &g_main_ctx); // both done
}

static void run_tasks(void (*a)(void), void (*b)(void)) {
    for (int i = 0; i < 2; i++) {
        g_task_fn[i] = i ? b : a;
        g_alive[i] = 1;
        memset(&g_task_ctx[i], 0, sizeof g_task_ctx[i]);
        g_task_ctx[i].r[11] = (uint64_t)(uintptr_t)task_entry;                              /* x30 */
        g_task_ctx[i].r[12] = (uint64_t)(uintptr_t)(g_task_stack[i] + TASK_STACK) & ~15ull; /* sp */
    }
    // slots were filled around the two engine_inits (main_parallel): each fabric keeps the batch
    // state -- packet buffers, return route, armed chain -- its own init set up
    __Runtime_ctrl_shim_bd_state_save(g_sb_slot[1]); // HRNet's: the state its engine_init left
    __Runtime_ctrl_shim_bd_state_load(g_sb_slot[0]); // YOLO's, saved right after its engine_init
    g_cur = 0;
    pipe_ctx_switch(&g_main_ctx, &g_task_ctx[0]);
}

/* ---- the two tasks, tick-pipelined through a double-buffered staging area ------------------- */
static yp::Engine g_ye;
static hr::Engine g_he;
static int8_t g_stage[2][PIPE_NCAM * PIPE_NROI][3 * HSZ * HSZ];
static box_t g_boxes[2][PIPE_NCAM][PIPE_NROI];
static int g_nbox[2][PIPE_NCAM];
static volatile int g_ready = -1, g_done = -1; /* last tick whose crops are staged / keypoints done */
static double g_ms_yolo_side[PIPE_TICKS], g_ms_hr_side[PIPE_TICKS], g_t_done[PIPE_TICKS];
static int g_bad[PIPE_TICKS];
static XTime g_t0;

static void wait_until(volatile int *v, int at_least) {
    while (*v < at_least)
        pipe_yield();
}

static void task_yolo() {
    static int8_t ychw[3 * YH * YW], hchw[3 * HSZ * HSZ];
    for (int t = 0; t < PIPE_TICKS; t++) {
        const int slot = t & 1, chk = t == 0;
        wait_until(&g_done, t - 2); // staging slot free again
        XTime ts;
        XTime_GetTime(&ts);
        int bad = 0;
        for (int c = 0; c < PIPE_NCAM; c++)
            bad += preprocess(&g_ye, c, frame_y(c), frame_uv(c), chk ? ychw : 0) != (chk ? pipe_expect_yin[c] : 0);
        run_net_yp(&g_ye);
        for (int c = 0; c < PIPE_NCAM; c++) {
            g_nbox[slot][c] = decode(&g_ye, c, g_boxes[slot][c]);
            bad += g_nbox[slot][c] != pipe_expect_nbox[c];
            for (int r = 0; r < PIPE_NROI; r++) {
                const int k = c * PIPE_NROI + r;
                bad += crop_stage(g_stage[slot][k], frame_y(c), frame_uv(c),
                                  r < g_nbox[slot][c] ? &g_boxes[slot][c][r] : 0,
                                  chk ? hchw : 0) != (chk ? pipe_expect_hin[k] : 0);
            }
        }
        g_bad[t] += bad;
        g_ms_yolo_side[t] = ms_since(ts);
        if (t == 0)
            printf("PIPE trace yolo side of tick 0 done (%.2f ms)\n", g_ms_yolo_side[t]);
        g_ready = t;
    }
}

#ifdef PIPE_DUMMY_HR /* diagnostic H1: the second task never touches the array -- does switching                       \
                      * inside a YOLO engine wait (open shim-BD batch) work on its own? */
static void task_hrnet() {
    volatile unsigned long spin = 0;
    while (g_ready < PIPE_TICKS - 1 || g_alive[0]) {
        for (int i = 0; i < 20000; i++)
            spin += i;
        if (g_ready >= 0 && g_done < g_ready) {
            g_t_done[g_done + 1] = ms_since(g_t0);
            printf("PIPE tick %d: yolo side %.2f ms (dummy hrnet task) | %s\n", g_done + 1, g_ms_yolo_side[g_done + 1],
                   g_bad[g_done + 1] ? "FAIL" : "PASS");
            g_done = g_done + 1;
        }
        if (g_done >= PIPE_TICKS - 1)
            break;
        pipe_yield();
    }
}
#else
static void task_hrnet() {
    static float kp[PIPE_NCAM * PIPE_NROI][17][3];
    for (int t = 0; t < PIPE_TICKS; t++) {
        const int slot = t & 1;
        wait_until(&g_ready, t);
        XTime ts;
        XTime_GetTime(&ts);
        memset(kp, 0, sizeof kp);
        for (int run = 0; run < PIPE_HR_RUNS; run++) {
            const int k0 = run * PIPE_HR_B,
                      n = PIPE_NCAM * PIPE_NROI - k0 < PIPE_HR_B ? PIPE_NCAM * PIPE_NROI - k0 : PIPE_HR_B;
            for (int i = 0; i < n; i++)
                load_roi(&g_he, i, g_stage[slot][k0 + i]);
            run_net_hr(&g_he, n);
            for (int i = 0; i < n; i++) {
                const int k = k0 + i, c = k / PIPE_NROI, r = k % PIPE_NROI;
                if (r < g_nbox[slot][c])
                    keypoints(&g_he, i, &g_boxes[slot][c][r], kp[k]);
            }
        }
        const uint64_t h = fnv(kp, sizeof kp);
        g_bad[t] += h != pipe_expect_kp;
        g_ms_hr_side[t] = ms_since(ts);
        g_t_done[t] = ms_since(g_t0);
        printf("PIPE tick %d: yolo side %.2f ms, hrnet side %.2f ms, done at %.2f ms | kp hash %016llx %s\n", t,
               g_ms_yolo_side[t], g_ms_hr_side[t], g_t_done[t], (unsigned long long)h, g_bad[t] ? "FAIL" : "PASS");
        g_done = t;
        g_trace = 0;
    }
}
#endif

static int main_parallel() {
    printf("=== multicampose pipeline (parallel): YOLO on partition {2,5}, HRNet on {%d,5}, %d ticks ===\n",
           PIPE_HR_START_COL, PIPE_TICKS);
    const size_t nsb = __Runtime_ctrl_shim_bd_state_bytes();
    g_sb_slot[0] = (uint8_t *)calloc(1, nsb);
    g_sb_slot[1] = (uint8_t *)calloc(1, nsb);
    yp::engine_init(&g_ye);
    yp::load_state(&g_ye, 0);
    __Runtime_ctrl_shim_bd_state_save(g_sb_slot[0]); // YOLO's fabric: its buffers, route, armed chain
    __Runtime_ctrl_shim_bd_state_load(g_sb_slot[1]); // HRNet's fabric starts from nothing (own buffers)
    printf("PIPE init: yolo engine up (batch %d, partition col 2)\n", PIPE_NCAM);
    hr::engine_init(&g_he);
    hr::load_state(&g_he, 0);
    printf("PIPE init: hrnet engine up (batch %d x %d runs, partition col %d)\n", PIPE_HR_B, PIPE_HR_RUNS,
           PIPE_HR_START_COL);
    XTime_GetTime(&g_t0);
    g_trace = 1;
    run_tasks(task_yolo, task_hrnet);
    int fails = 0;
    for (int t = 0; t < PIPE_TICKS; t++)
        fails += g_bad[t] != 0;
    // steady state between tick 1 and tick T-2 (the last tick has no YOLO work beside it)
    const double period = PIPE_TICKS > 3 ? (g_t_done[PIPE_TICKS - 2] - g_t_done[1]) / (PIPE_TICKS - 3) : 0;
    printf(
        "PERF SUMMARY multicampose parallel tick period %.2f ms (%.1f fps of %d cameras), yields yolo %lu hrnet %lu\n",
        period, period > 0 ? 1e3 * PIPE_NCAM / period : 0, PIPE_NCAM, g_yields[0], g_yields[1]);
    printf("PIPE %s\n", fails ? "FAIL" : "PASS");
    __Runtime_device_teardown(g_he.dev);
    __Runtime_device_teardown(g_ye.dev);
    printf("device_teardown done\n");
    return 0;
}
#endif

int main() {
#ifdef PIPE_PARALLEL
    return main_parallel();
#endif
    printf("=== multicampose pipeline: %d cameras x (YOLO26n-pose + %d x HRNet-W32) per tick ===\n", PIPE_NCAM,
           PIPE_NROI);
    static yp::Engine ye;
    static hr::Engine he;
    yp::engine_init(&ye);
    yp::load_state(&ye, 0);
    printf("PIPE init: yolo engine up (batch %d)\n", PIPE_NCAM);
    hr::engine_init_from(&he, ye.dev, ye.fab, ye.tiles, ye.kpkt, ye.kpkt_bytes);
    hr::load_state(&he, 0);
    printf("PIPE init: hrnet engine up on the same array (batch %d, %d runs per tick)\n", PIPE_HR_B, PIPE_HR_RUNS);
    static int8_t ychw[3 * YH * YW], hchw[3 * HSZ * HSZ];
    static box_t boxes[PIPE_NCAM][PIPE_NROI];
    static int nbox[PIPE_NCAM];
    static float kp[PIPE_NCAM * PIPE_NROI][17][3];
    int fails = 0;
    double best[6] = {1e30, 1e30, 1e30, 1e30, 1e30, 1e30};
    for (int t = 0; t < PIPE_TICKS; t++) {
        XTime t0, t1, t2, t3, t4;
        XTime_GetTime(&t0);
        int bad_yin = 0, bad_hin = 0, bad_nbox = 0;
        const int chk = t == 0; // stage hashes on the first tick; later ticks are timed without them
        for (int c = 0; c < PIPE_NCAM; c++)
            bad_yin += preprocess(&ye, c, frame_y(c), frame_uv(c), chk ? ychw : 0) != (chk ? pipe_expect_yin[c] : 0);
        const double ms_pre = ms_since(t0);
        if (t == 0)
            printf("PIPE tick 0: preprocess done (%d bad), yolo next\n", bad_yin);
        XTime_GetTime(&t1);
        if (t > 0)
            yp::engine_switch_in(&ye);
        run_net_yp(&ye);
        const double ms_yolo = ms_since(t1);
        if (t == 0)
            printf("PIPE tick 0: yolo done (%.2f ms)\n", ms_yolo);
        XTime_GetTime(&t2);
        for (int c = 0; c < PIPE_NCAM; c++) {
            nbox[c] = decode(&ye, c, boxes[c]);
            bad_nbox += nbox[c] != pipe_expect_nbox[c];
        }
        double ms_crop = ms_since(t2), ms_hr = 0, ms_kp = 0;
        memset(kp, 0, sizeof(kp));
        for (int run = 0; run < PIPE_HR_RUNS; run++) { // HRNet in runs of PIPE_HR_B ROIs (ROI k = camera * 4 + slot)
            const int k0 = run * PIPE_HR_B,
                      n = PIPE_NCAM * PIPE_NROI - k0 < PIPE_HR_B ? PIPE_NCAM * PIPE_NROI - k0 : PIPE_HR_B;
            XTime_GetTime(&t2);
            for (int i = 0; i < n; i++) {
                const int k = k0 + i, c = k / PIPE_NROI, r = k % PIPE_NROI;
                bad_hin += crop(&he, i, frame_y(c), frame_uv(c), r < nbox[c] ? &boxes[c][r] : 0, chk ? hchw : 0) !=
                           (chk ? pipe_expect_hin[k] : 0);
            }
            ms_crop += ms_since(t2);
            XTime_GetTime(&t3);
            hr::engine_switch_in(&he);
            run_net_hr(&he, n);
            ms_hr += ms_since(t3);
            if (t == 0)
                printf("PIPE tick 0: hrnet run %d done (%d ROIs, %.2f ms)\n", run, n, ms_since(t3));
            XTime_GetTime(&t4);
            for (int i = 0; i < n; i++) {
                const int k = k0 + i, c = k / PIPE_NROI, r = k % PIPE_NROI;
                if (r < nbox[c])
                    keypoints(&he, i, &boxes[c][r], kp[k]);
            }
            ms_kp += ms_since(t4);
        }
        const double ms_tick = ms_since(t0);
        const uint64_t h = fnv(kp, sizeof(kp));
        const int ok = h == pipe_expect_kp && !bad_yin && !bad_hin && !bad_nbox;
        fails += !ok;
        const double ms[6] = {ms_pre, ms_yolo, ms_crop, ms_hr, ms_kp, ms_tick};
        for (int i = 0; i < 6; i++)
            best[i] = ms[i] < best[i] ? ms[i] : best[i];
        printf(
            "PIPE tick %d: preprocess %.2f ms, yolo x%d %.2f ms, decode+crop %.2f ms, hrnet x%d (runs of %d) %.2f ms, "
            "keypoints %.2f ms, tick %.2f ms | stage checks yin %d hin %d nbox %d bad | kp hash %016llx %s\n",
            t, ms_pre, PIPE_NCAM, ms_yolo, ms_crop, PIPE_NCAM * PIPE_NROI, PIPE_HR_B, ms_hr, ms_kp, ms_tick, bad_yin,
            bad_hin, bad_nbox, (unsigned long long)h, ok ? "PASS" : "FAIL");
    }
    printf("PERF SUMMARY multicampose best tick %.2f ms (%.1f fps of %d cameras): preprocess %.2f yolo %.2f "
           "crop %.2f hrnet %.2f keypoints %.2f (ms)\n",
           best[5], 1e3 * PIPE_NCAM / best[5], PIPE_NCAM, best[0], best[1], best[2], best[3], best[4]);
    printf("PIPE %s\n", fails ? "FAIL" : "PASS");
    __Runtime_device_teardown(ye.dev);
    printf("device_teardown done\n");
    return 0;
}
