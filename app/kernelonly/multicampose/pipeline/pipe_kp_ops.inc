/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* Engine op kp_net (HRNet-W32) and its two host ops, included INSIDE an instance's namespace behind ye_host.cc
 * and engine_op.inc (engine op field `glue`). The work is pipe_hr.inc's (keypoints, run_net) and
 * pipe_common.h's (crop_into), unchanged; the ops are the ROI loops pipe_multi.cc had in crop_worker and
 * hr_tick, with the interface pose_pipeline.cc declares: `rois` = the instance's spare input image set,
 * [first, first + n) = its ROIs; ROI k = camera k / PIPE_NROI, box k % PIPE_NROI (no box: a blank crop, zero
 * keypoints). */
static const int img_buf = YE_IMG_BUF, nlayers = YE_NLAYERS;
#define PIPE_ENGINE_OP /* pipe_hr.inc: the glue only, not pipe_multi.cc's tick */
#include "pipe_hr.inc"
#undef PIPE_ENGINE_OP

/* the engine op's run entry: n images */
static void kp_run(Engine *e, int n) { run_net(e, n); }

/* aieHost kp_crop: fixed-point crops of the tick's boxes, straight into the image set the engine does not run on */
static int kp_crop(const uint8_t *frames, const box_t (*boxes)[PIPE_NROI], const int *nbox, aieImages rois, int t,
                   int first, int n) {
    static int8_t hchw[3 * HSZ * HSZ];
    const int chk = t == 0;
    int bad = 0;
    for (int i = 0; i < n; i++) {
        const int k = first + i, c = k / PIPE_NROI, r = k % PIPE_NROI;
        const uint8_t *Y = frames + (size_t)c * (FW * FH * 3 / 2), *UV = Y + FW * FH;
        bad += crop_into(rois[i] + aie_port_off, aie_port_stride, 8, Y, UV, r < nbox[c] ? &boxes[c][r] : 0,
                         chk ? hchw : 0) != (chk ? pipe_expect_hin[k] : 0);
        Xil_DCacheFlushRange((INTPTR)rois[i], (INTPTR)aie_port_bytes);
    }
    return bad;
}

/* aieHost kp_post: 17 keypoints per ROI from the engine's heat maps */
static int kp_post(aieImages heat, const box_t (*boxes)[PIPE_NROI], const int *nbox, float (*kps)[17][3], int t,
                   int first, int n) {
    (void)heat; // (the engine's own output buffers: reached through its layout)
    for (int i = 0; i < n; i++) {
        const int k = first + i, c = k / PIPE_NROI, r = k % PIPE_NROI;
        if (r < nbox[c])
            keypoints(&g_eng, i, &boxes[c][r], kps[k]);
        else
            memset(kps[k], 0, sizeof kps[k]);
    }
    pose_rois_done(t, n); // (pose_ops.h: pose_finish fails a tick that was checked before all ROIs arrived)
    return 0;
}
