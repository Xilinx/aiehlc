/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* pose_ops.h -- the plain C of the pose pipeline at pipeline level (pose_pipeline.cc includes it; so does the
 * host generated from it): the helpers shared with pipe_multi.cc (pipe_common.h), the body of the `aieHost`
 * op pose_check, the per-tick result and what main does with it after the tick loop. Include after
 * aie_pipeline_rt.h (or aie_pipeline.h) and pipe_gen.h. */
#pragma once
#ifndef PIPE_TICKS
#define PIPE_TICKS 96
#endif
#define PIPE_CPU_YIELD() aie_prt_yield() /* inside the long CPU loops of pipe_common.h / pipe_yp.inc */
#include <math.h>
#include "pipe_common.h"

static int pose_bad[PIPE_TICKS];          /* per tick: failed checks (the pipeline's result) */
static uint64_t pose_kp_hash[PIPE_TICKS]; /* per tick: the hash pose_check saw */
/* Diagnostics of a wrong tick, as pipe_multi.cc has them (finish_tick / print_tick / the g_hr_count check): */
static int pose_roi_count[PIPE_TICKS];     /* ROIs whose keypoints kp_post delivered for the tick (all instances) */
static int pose_roi_seen[PIPE_TICKS];      /* that count when pose_check ran: every instance must have finished */
static uint64_t pose_bad_rois[PIPE_TICKS]; /* a wrong tick: bit per ROI whose keypoints differ from a right tick's */
static int pose_bad_box[PIPE_TICKS];       /* a wrong tick: its boxes differ from a right tick's */
#define POSE_NROI_ALL (PIPE_NCAM * PIPE_NROI)

/* called by kp_post (every keypoint instance, on its driving core) with the ROIs it delivered */
static inline void pose_rois_done(int t, int n) { __atomic_add_fetch(&pose_roi_count[t], n, __ATOMIC_SEQ_CST); }

/* aieHost pose_check: one hash over the keypoints of all ROIs of tick t, against pipe_ref.py's. A right tick
 * costs the hash and two compares (the first right tick also one copy of the keypoints and a hash of the boxes:
 * the reference of the diagnosis); a wrong tick behind it is compared ROI by ROI. */
static int pose_check(const float (*kps)[17][3], const box_t (*boxes)[PIPE_NROI], int t) {
    static float ref[POSE_NROI_ALL][17][3];
    static uint64_t ref_box;
    static int have;
    const uint64_t h = fnv(kps, sizeof ref);
    pose_kp_hash[t] = h;
    pose_roi_seen[t] = __atomic_load_n(&pose_roi_count[t], __ATOMIC_SEQ_CST);
    if (h == pipe_expect_kp && !have) {
        memcpy(ref, kps, sizeof ref);
        ref_box = fnv(boxes, sizeof(box_t[PIPE_NCAM][PIPE_NROI]));
        have = 1;
    } else if (h != pipe_expect_kp && have) {
        uint64_t m = 0;
        for (int r = 0; r < POSE_NROI_ALL; r++)
            if (memcmp(ref[r], kps[r], sizeof ref[0]))
                m |= 1ULL << r;
        pose_bad_rois[t] = m;
        pose_bad_box[t] = fnv(boxes, sizeof(box_t[PIPE_NCAM][PIPE_NROI])) != ref_box;
    }
    return h != pipe_expect_kp;
}

/* after the tick loop: every tick's hash and verdict (a wrong tick: which ROIs and whether the boxes differ
 * from a right tick; a tick checked before all ROIs were delivered fails too), the steady-state period (between
 * tick 1 and tick T - 2: tick 0 fills the pipe, the last tick runs with no detector work beside it), the run's
 * verdict */
static int pose_finish(const int *bad, const double *done_ms, int ticks) {
    int fails = 0;
    for (int t = 0; t < ticks; t++) {
        const int short_t = pose_roi_seen[t] != POSE_NROI_ALL;
        printf("PIPE tick %d: done at %.2f ms | kp hash %016llx %s\n", t, done_ms[t],
               (unsigned long long)pose_kp_hash[t], bad[t] || short_t ? "FAIL" : "PASS");
        if (bad[t])
            printf("PIPE tick %d wrong: ROI mask 0x%015llx, boxes %s\n", t, (unsigned long long)pose_bad_rois[t],
                   pose_bad_box[t] ? "differ" : "same");
        if (short_t)
            printf("PIPE tick %d wrong: checked with the keypoints of %d of %d ROIs delivered\n", t, pose_roi_seen[t],
                   POSE_NROI_ALL);
        fails += bad[t] != 0 || short_t;
    }
    const double period = ticks > 3 ? (done_ms[ticks - 2] - done_ms[1]) / (ticks - 3) : 0;
    printf("PERF SUMMARY multicampose pipeline: tick period %.2f ms (%.1f fps of %d cameras)\n", period,
           period > 0 ? 1e3 * PIPE_NCAM / period : 0, PIPE_NCAM);
    printf("PIPE %s\n", fails ? "FAIL" : "PASS");
    return 0;
}
