/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* The multicampose pipeline of pipe_multi.cc (the 406 fps configuration) in the source form of the program /
 * program-pipeline framework (README "Proposal: programs and a program pipeline" + the extensions E1..E6).
 * This file is the INPUT of `aiehlc program pipeline pose_pipeline.cc -o <dir>`, which writes
 * <dir>/program_pipeline.mlir and <dir>/host.cc (the host that build_gen.sh builds). pose_pipeline.mlir and
 * pipe_gen_host.cc beside this file are the golden copies of the two for the tests (compiler output, never
 * built). This file is not compiled itself.
 *
 * 15 cameras -> det (YOLO26n-pose, 2 instances: 8 + 7 cameras) -> 60 ROIs -> kp (HRNet-W32, 5 instances x 12)
 * -> keypoints. 7 AIE partitions of 5 columns, 7 A78 cores. */
#include "aie_pipeline.h" /* aieProgram, aieHost, aieEngine, aieImages, aieMesh, aieCpu, aieMem (stubs for editors) */
#include "pipe_gen.h"     /* PIPE_NCAM 15, PIPE_NROI 4, expected hashes (make_pipeline.py) */
#include "pose_ops.h"     /* box_t, pipe_frames (pipe_common.h); pose_check, pose_finish, pose_bad (plain C) */

/* ---- E1: engine ops. An engine op is a hand-implemented AIE launch: one instance of app/kernelonly/yolo/eng/
 * host.cc per partition (a namespace), with an init entry, a load entry, a per-tick run entry `run(engine, n)`
 * and its shim-uC firmware. Ports: `aieImages` = the engine's per-image buffers of one tensor (allocated by
 * the engine's init, in the engine's layout). The qualifier gives the interface; the pragma binds it to the
 * implementation: `config` / `unconfig` = the user's headers around an instance's namespace, `net` / `host` /
 * `ports` / `glue` = what the namespace includes, in this order. ---- */
aieEngine void det_net(aieImages img, aieImages out, int n);
#pragma aie_engine(det_net, host = "ye_host.cc", net = "yp_net.h", ports = "engine_op.inc", glue = "pipe_det_ops.inc", \
                   config = "pipe_yp_cfg.h", unconfig = "pipe_yp_uncfg.h", init = "engine_init", load = "load_state",  \
                   run = "det_run", firmware = "uc_txn_elf", in = "YE_IMG_BUF", host_ops = "det_prep det_post")
aieEngine void kp_net(aieImages rois, aieImages heat, int n);
#pragma aie_engine(kp_net, host = "ye_host.cc", net = "hr_net.h", ports = "engine_op.inc", glue = "pipe_kp_ops.inc",   \
                   config = "pipe_hr_cfg.h", unconfig = "pipe_hr_uncfg.h", init = "engine_init", load = "load_state",  \
                   run = "kp_run", firmware = "uc_txn_elf", in = "YE_IMG_BUF", host_ops = "kp_crop kp_post")

/* ---- APU ops (`aieHost`): plain C on an A78 core. The four named in `host_ops` are compiled inside their
 * engine's namespace (they use its buffer layout: bp(), ye_out); their bodies are in the engine's glue:
 *   det_prep = the camera loop around preprocess_into (pipe_yp.inc)      det_post = ... around decode
 *   kp_crop  = the ROI loop around crop_into (pipe_common.h)             kp_post  = ... around keypoints
 * `t` is the tick (the stage hashes are checked on tick 0), [first, first + n) the cameras / ROIs of the
 * instance. Each returns the number of failed stage checks; the pipeline adds them to the tick's result. ---- */
aieHost int det_prep(const uint8_t *frames, aieImages img, int t, int first, int n);
aieHost int det_post(aieImages out, box_t (*boxes)[PIPE_NROI], int *nbox, int t, int first, int n);
aieHost int kp_crop(const uint8_t *frames, const box_t (*boxes)[PIPE_NROI], const int *nbox, aieImages rois, int t,
                    int first, int n);
aieHost int kp_post(aieImages heat, const box_t (*boxes)[PIPE_NROI], const int *nbox, float (*kps)[17][3], int t,
                    int first, int n);
/* one hash over the 60 ROIs' keypoints (body: pose_ops.h) */
aieHost int pose_check(const float (*kps)[17][3], const box_t (*boxes)[PIPE_NROI], int t);

/* ---- the detector program. Resources: its partition, the core that preprocesses, the core that drives the
 * partition (E2: `op<<<mesh, cpu>>>` names the driving core of an AIE run) and decodes. ---- */
aieProgram det(aieMesh mesh, aieCpu prep, aieCpu drv, const uint8_t *frames, box_t (*boxes)[PIPE_NROI], int *nbox,
               int t, int first, int n) {
    det_prep<<<prep>>>(frames, det_img, t, first, n);     // APU, core `prep`
    det_net<<<mesh, drv>>>(det_img, det_out, n);          // AIE engine op, driven by `drv`
    det_post<<<drv>>>(det_out, boxes, nbox, t, first, n); // APU, core `drv`
}
#pragma aie_program_counts(det, 8, 7)

/* ---- the keypoint program ---- */
aieProgram kp(aieMesh mesh, aieCpu crop, aieCpu drv, const uint8_t *frames, const box_t (*boxes)[PIPE_NROI],
              const int *nbox, float (*kps)[17][3], int t, int first, int n) {
    kp_crop<<<crop>>>(frames, boxes, nbox, kp_rois, t, first, n); // APU, core `crop`
    kp_net<<<mesh, drv>>>(kp_rois, kp_heat, n);                   // AIE engine op
    kp_post<<<drv>>>(kp_heat, boxes, nbox, kps, t, first, n);     // APU
}
#pragma aie_program_counts(kp, 12)

/* ---- the pipeline: one call = one tick. E3: a stream pipeline -- every stage (the consecutive runs of a
 * launch that one core executes) runs tick t as soon as its inputs of tick t exist and its output has a free
 * slot, so stages of neighbouring ticks overlap. E4: the last two arguments of a launch are its image range.
 * The buffers between the programs live in the pipeline (rings of `slots` ticks). ---- */
static box_t boxes[PIPE_NCAM][PIPE_NROI];
static int nbox[PIPE_NCAM];
static float kps[PIPE_NCAM * PIPE_NROI][17][3];
#pragma aie_pipeline_stream(pose_tick)
#pragma aie_buffer_slots(boxes, 3) // the detector may be three ticks ahead of the keypoint programs
#pragma aie_buffer_slots(nbox, 3)
#pragma aie_buffer_slots(kps, 3)
void pose_tick(aieMesh ya, aieMesh h0, aieMesh h1, aieMesh h2, aieMesh h3, aieMesh h4, aieMesh yb, //
               aieCpu c0, aieCpu c1, aieCpu c2, aieCpu c3, aieCpu cp, aieCpu ca, aieCpu cb,        //
               const uint8_t *frames, int *bad, int t) {
    aieParallel {
        det<<<ya, cp, c0>>>(frames, boxes, nbox, t, 0, 8);
        det<<<yb, cp, c2>>>(frames, boxes, nbox, t, 8, 7);
    }
    aieParallel { // source order = the order a crop core serves them: last engine first
        kp<<<h4, ca, c3>>>(frames, boxes, nbox, kps, t, 48, 12);
        kp<<<h3, cb, c0>>>(frames, boxes, nbox, kps, t, 36, 12);
        kp<<<h2, ca, c1>>>(frames, boxes, nbox, kps, t, 24, 12);
        kp<<<h1, cb, c2>>>(frames, boxes, nbox, kps, t, 12, 12);
        kp<<<h0, ca, c1>>>(frames, boxes, nbox, kps, t, 0, 12);
    }
    *bad = pose_check<<<c0>>>(kps, boxes, t);
}

int main() {
    aieArray device;
    /* partitions in set-up order (ascending columns): each 5 columns, a 4 x 4 mesh on rows 3..6 */
    aieMesh ya = device.partition({0, 4, 0, 3}, 4, 4);
    aieMesh h0 = device.partition({5, 9, 0, 3}, 4, 4);
    aieMesh h1 = device.partition({10, 14, 0, 3}, 4, 4);
    aieMesh h2 = device.partition({15, 19, 0, 3}, 4, 4);
    aieMesh h3 = device.partition({20, 24, 0, 3}, 4, 4);
    aieMesh h4 = device.partition({25, 29, 0, 3}, 4, 4);
    aieMesh yb = device.partition({30, 34, 0, 3}, 4, 4);
    /* E5: where an instance's buffers live (DDR controller groups of the VEK385 all-GMIO PDI) */
    aieMem g1 = device.ddr(0x50000000000ULL); // C2C3
    aieMem g2 = device.ddr(0x60000000000ULL); // C4
#pragma aie_place(h0, weights = g2)
#pragma aie_place(h1, activations = g1, weights = g2)
#pragma aie_place(h2, activations = g1, weights = g1)
#pragma aie_place(h3, activations = g1, weights = g1)
#pragma aie_place(h4, activations = g1, weights = g2)
#pragma aie_place(yb, activations = g2)
    /* cores: 0 = the boot core; k > 0 = helper core k (smp slot k - 1) */
    aieCpu c0 = device.cpu(0); // drives ya + h3, pose_check
    aieCpu cp = device.cpu(1); // preprocess of both detector instances
    aieCpu ca = device.cpu(2); // crops of h4, h2, h0
    aieCpu c1 = device.cpu(3); // drives h0 + h2
    aieCpu c2 = device.cpu(4); // drives h1 + yb
    aieCpu c3 = device.cpu(5); // drives h4
    aieCpu cb = device.cpu(6); // crops of h3, h1

    /* the tick loop: becomes ONE call of the generated stream entry (all ticks, stages overlapping) */
    for (int t = 0; t < PIPE_TICKS; t++)
        pose_tick(ya, h0, h1, h2, h3, h4, yb, c0, c1, c2, c3, cp, ca, cb, pipe_frames, &pose_bad[t], t);

    /* after the loop: plain C, copied into the generated main (IR `entry.after`) */
    aie_pipeline_print(pose_tick); // per tick: every stage's wait and run ms, the time the tick was done (generated)
    return pose_finish(pose_bad, aie_pipeline_done_ms(pose_tick), PIPE_TICKS); // hashes, PERF SUMMARY, PIPE PASS / FAIL
}
