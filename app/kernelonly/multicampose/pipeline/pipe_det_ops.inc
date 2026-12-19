/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* Engine op det_net (YOLO26n-pose) and its two host ops, included INSIDE an instance's namespace behind
 * ye_host.cc and engine_op.inc (engine op field `glue`). The work is pipe_yp.inc's, unchanged; the ops are the
 * camera loops pipe_multi.cc had in task_prep and task_yolo, with the interface pose_pipeline.cc declares:
 * `img` = the instance's spare input image set, [first, first + n) = its cameras. */
namespace yp = ::AIE_INST; /* pipe_yp.inc qualifies the engine's names with yp:: */
static const int img_buf = YE_IMG_BUF, nlayers = YE_NLAYERS;
static const long img_lead = GUARD + YE_BUF_BASE_OFF; // bytes in front of a buffer pointer
#include "pipe_yp.inc"

/* the engine op's run entry: all n = YE_BATCH images of the instance */
static void det_run(Engine *e, int n) {
    (void)n;
    run_net_yp(e);
}

/* aieHost det_prep: NV12 frames -> letterbox int8, straight into the image set the engine does not run on */
static int det_prep(const uint8_t *frames, aieImages img, int t, int first, int n) {
    static int8_t ychw[3 * YH * YW];
    const int chk = t == 0;
    int bad = 0;
    for (int i = 0; i < n; i++) {
        const int c = first + i;
        const uint8_t *Y = frames + (size_t)c * (FW * FH * 3 / 2), *UV = Y + FW * FH;
        bad += preprocess_into(&g_eng, img[i], Y, UV, chk ? ychw : 0) != (chk ? pipe_expect_yin[c] : 0);
    }
    return bad;
}

/* aieHost det_post: the top-4 boxes of each camera from the engine's output buffers */
static int det_post(aieImages out, box_t (*boxes)[PIPE_NROI], int *nbox, int t, int first, int n) {
    (void)out; // (the engine's own output buffers: reached through its layout)
    (void)t;
    int bad = 0;
    for (int i = 0; i < n; i++) {
        const int c = first + i;
        nbox[c] = decode(&g_eng, i, boxes[c]);
        bad += nbox[c] != pipe_expect_nbox[c];
    }
    return bad;
}
