// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
// The IR `aiehlc program pipeline pose_pipeline.cc -o <dir>` writes as <dir>/program_pipeline.mlir, as the
// compiler prints it (golden of script/test/program_scope_test.sh, PP-T2: byte for byte below these comment
// lines). Not written by hand: after a change of pose_pipeline.cc or of the scanner, replace everything below
// by the new program_pipeline.mlir. Ops and fields: `aiehlc program describe`; how the host follows from this
// IR (stages, waits, slots): src/mlir/mlirfront/tilinglinalg/pass/program/README.md, "Emitted host".
module {
  routing.program @det derived {counts = [8, 7], params = ["frames", "boxes", "nbox", "t", "first", "n"], resources = ["mesh:aie", "prep:apu", "drv:apu"], source = "pose_pipeline.cc"} {
    routing.opdecl @det_prep derived {ports = [{arg = 0 : i64, dir = "in", name = "frames"}, {arg = 1 : i64, dir = "out", name = "img"}], returns = "bad", scope = "engine:det_net", target = "apu"}
    routing.opdecl @det_net derived {engine = {config = "pipe_yp_cfg.h", firmware = "uc_txn_elf", glue = "pipe_det_ops.inc", host = "ye_host.cc", in = "YE_IMG_BUF", init = "engine_init", load = "load_state", net = "yp_net.h", ports = "engine_op.inc", run = "det_run", unconfig = "pipe_yp_uncfg.h"}, impl = "engine", mesh = [4, 4], ports = [{arg = 0 : i64, dir = "in", name = "img"}, {arg = 1 : i64, dir = "out", name = "out"}], target = "aie"}
    routing.opdecl @det_post derived {ports = [{arg = 0 : i64, dir = "in", name = "out"}, {arg = 1 : i64, dir = "out", name = "boxes"}, {arg = 2 : i64, dir = "out", name = "nbox"}], returns = "bad", scope = "engine:det_net", target = "apu"}
    %0 = routing.param "frames" derived {domain = "ddr"} : memref<?xi8>
    %1 = routing.param "boxes" derived {domain = "ddr"} : memref<?xi8>
    %2 = routing.param "nbox" derived {domain = "ddr"} : memref<?xi8>
    %3 = routing.buffer "det_img" derived {domain = "engine", port = "det_net.img", slots = 2 : i64} : memref<?xi8>
    %4 = routing.buffer "det_out" derived {domain = "engine", port = "det_net.out"} : memref<?xi8>
    %5 = routing.run @det_prep(%0, %3) derived {extra = ["t", "first", "n"], on = "prep", site = "r0", stage = "s0"} : (memref<?xi8>, memref<?xi8>) -> memref<?xi8>
    %6 = routing.run @det_net(%5, %4) derived {driver = "drv", extra = ["n"], on = "mesh", site = "r1", stage = "s1"} : (memref<?xi8>, memref<?xi8>) -> memref<?xi8>
    %7:2 = routing.run @det_post(%6, %1, %2) derived {extra = ["t", "first", "n"], on = "drv", site = "r2", stage = "s1"} : (memref<?xi8>, memref<?xi8>, memref<?xi8>) -> (memref<?xi8>, memref<?xi8>)
  }
  routing.program @kp derived {counts = [12], params = ["frames", "boxes", "nbox", "kps", "t", "first", "n"], resources = ["mesh:aie", "crop:apu", "drv:apu"], source = "pose_pipeline.cc"} {
    routing.opdecl @kp_crop derived {ports = [{arg = 0 : i64, dir = "in", name = "frames"}, {arg = 1 : i64, dir = "in", name = "boxes"}, {arg = 2 : i64, dir = "in", name = "nbox"}, {arg = 3 : i64, dir = "out", name = "rois"}], returns = "bad", scope = "engine:kp_net", target = "apu"}
    routing.opdecl @kp_net derived {engine = {config = "pipe_hr_cfg.h", firmware = "uc_txn_elf", glue = "pipe_kp_ops.inc", host = "ye_host.cc", in = "YE_IMG_BUF", init = "engine_init", load = "load_state", net = "hr_net.h", ports = "engine_op.inc", run = "kp_run", unconfig = "pipe_hr_uncfg.h"}, impl = "engine", mesh = [4, 4], ports = [{arg = 0 : i64, dir = "in", name = "rois"}, {arg = 1 : i64, dir = "out", name = "heat"}], target = "aie"}
    routing.opdecl @kp_post derived {ports = [{arg = 0 : i64, dir = "in", name = "heat"}, {arg = 1 : i64, dir = "in", name = "boxes"}, {arg = 2 : i64, dir = "in", name = "nbox"}, {arg = 3 : i64, dir = "out", name = "kps"}], returns = "bad", scope = "engine:kp_net", target = "apu"}
    %0 = routing.param "frames" derived {domain = "ddr"} : memref<?xi8>
    %1 = routing.param "boxes" derived {domain = "ddr"} : memref<?xi8>
    %2 = routing.param "nbox" derived {domain = "ddr"} : memref<?xi8>
    %3 = routing.param "kps" derived {domain = "ddr"} : memref<?xi8>
    %4 = routing.buffer "kp_rois" derived {domain = "engine", port = "kp_net.rois", slots = 2 : i64} : memref<?xi8>
    %5 = routing.buffer "kp_heat" derived {domain = "engine", port = "kp_net.heat"} : memref<?xi8>
    %6 = routing.run @kp_crop(%0, %1, %2, %4) derived {extra = ["t", "first", "n"], on = "crop", site = "r0", stage = "s0"} : (memref<?xi8>, memref<?xi8>, memref<?xi8>, memref<?xi8>) -> memref<?xi8>
    %7 = routing.run @kp_net(%6, %5) derived {driver = "drv", extra = ["n"], on = "mesh", site = "r1", stage = "s1"} : (memref<?xi8>, memref<?xi8>) -> memref<?xi8>
    %8 = routing.run @kp_post(%7, %1, %2, %3) derived {extra = ["t", "first", "n"], on = "drv", site = "r2", stage = "s1"} : (memref<?xi8>, memref<?xi8>, memref<?xi8>, memref<?xi8>) -> memref<?xi8>
  }
  routing.program_pipeline @pose_tick derived {entry = {after = ["aie_pipeline_print(pose_tick);", "return pose_finish(pose_bad, aie_pipeline_done_ms(pose_tick), PIPE_TICKS);"], args = ["pipe_frames", "pose_bad"], ticks = "PIPE_TICKS"}, includes = ["pipe_gen.h", "pose_ops.h"], schedule = "stream", source = "pose_pipeline.cc", tick = "t"} {
    routing.opdecl @pose_check derived {ports = [{arg = 0 : i64, dir = "in", name = "kps"}, {arg = 1 : i64, dir = "in", name = "boxes"}], returns = "bad", target = "apu"}
    routing.resource @ya derived {cols = [0, 4], kind = "aie", mesh_id = 0 : i64}
    routing.resource @h0 derived {cols = [5, 9], kind = "aie", mesh_id = 1 : i64}
    routing.resource @h1 derived {cols = [10, 14], kind = "aie", mesh_id = 2 : i64}
    routing.resource @h2 derived {cols = [15, 19], kind = "aie", mesh_id = 3 : i64}
    routing.resource @h3 derived {cols = [20, 24], kind = "aie", mesh_id = 4 : i64}
    routing.resource @h4 derived {cols = [25, 29], kind = "aie", mesh_id = 5 : i64}
    routing.resource @yb derived {cols = [30, 34], kind = "aie", mesh_id = 6 : i64}
    routing.resource @g1 derived {base = 5497558138880 : i64, kind = "ddr"}
    routing.resource @g2 derived {base = 6597069766656 : i64, kind = "ddr"}
    routing.resource @c0 derived {core = 0 : i64, kind = "apu", role = "driver"}
    routing.resource @cp derived {core = 1 : i64, kind = "apu", role = "worker"}
    routing.resource @ca derived {core = 2 : i64, kind = "apu", role = "worker"}
    routing.resource @c1 derived {core = 3 : i64, kind = "apu", role = "driver"}
    routing.resource @c2 derived {core = 4 : i64, kind = "apu", role = "driver"}
    routing.resource @c3 derived {core = 5 : i64, kind = "apu", role = "driver"}
    routing.resource @cb derived {core = 6 : i64, kind = "apu", role = "worker"}
    routing.instance @det_0 = @det derived {bind = {drv = @c0, mesh = @ya, prep = @cp}, count = 8 : i64}
    routing.instance @det_1 = @det derived {bind = {drv = @c2, mesh = @yb, prep = @cp}, count = 7 : i64, mem = {activations = @g2}}
    routing.instance @kp_0 = @kp derived {bind = {crop = @ca, drv = @c3, mesh = @h4}, count = 12 : i64, mem = {activations = @g1, weights = @g2}}
    routing.instance @kp_1 = @kp derived {bind = {crop = @cb, drv = @c0, mesh = @h3}, count = 12 : i64, mem = {activations = @g1, weights = @g1}}
    routing.instance @kp_2 = @kp derived {bind = {crop = @ca, drv = @c1, mesh = @h2}, count = 12 : i64, mem = {activations = @g1, weights = @g1}}
    routing.instance @kp_3 = @kp derived {bind = {crop = @cb, drv = @c2, mesh = @h1}, count = 12 : i64, mem = {activations = @g1, weights = @g2}}
    routing.instance @kp_4 = @kp derived {bind = {crop = @ca, drv = @c1, mesh = @h0}, count = 12 : i64, mem = {weights = @g2}}
    %0 = routing.param "frames" derived {ctype = "const uint8_t *", domain = "ddr"} : memref<?xi8>
    %1 = routing.param "bad" derived {ctype = "int *", domain = "tick"} : memref<?xi8>
    %2 = routing.buffer "boxes" derived {ctype = "box_t", domain = "ddr", shape = "[PIPE_NCAM][PIPE_NROI]", slots = 3 : i64} : memref<?xi8>
    %3 = routing.buffer "nbox" derived {ctype = "int", domain = "ddr", shape = "[PIPE_NCAM]", slots = 3 : i64} : memref<?xi8>
    %4 = routing.buffer "kps" derived {ctype = "float", domain = "ddr", shape = "[PIPE_NCAM * PIPE_NROI][17][3]", slots = 3 : i64} : memref<?xi8>
    %5:2 = routing.launch @det_0(%0, %2, %3) derived {count = 8 : i64, first = 0 : i64, group = "g0", site = "l0"} : (memref<?xi8>, memref<?xi8>, memref<?xi8>) -> (memref<?xi8>, memref<?xi8>)
    %6:2 = routing.launch @det_1(%0, %2, %3) derived {count = 7 : i64, first = 8 : i64, group = "g0", site = "l1"} : (memref<?xi8>, memref<?xi8>, memref<?xi8>) -> (memref<?xi8>, memref<?xi8>)
    %7 = routing.launch @kp_0(%0, %6#0, %6#1, %4) derived {count = 12 : i64, first = 48 : i64, group = "g1", site = "l2"} : (memref<?xi8>, memref<?xi8>, memref<?xi8>, memref<?xi8>) -> memref<?xi8>
    %8 = routing.launch @kp_1(%0, %6#0, %6#1, %4) derived {count = 12 : i64, first = 36 : i64, group = "g1", site = "l3"} : (memref<?xi8>, memref<?xi8>, memref<?xi8>, memref<?xi8>) -> memref<?xi8>
    %9 = routing.launch @kp_2(%0, %6#0, %6#1, %4) derived {count = 12 : i64, first = 24 : i64, group = "g1", site = "l4"} : (memref<?xi8>, memref<?xi8>, memref<?xi8>, memref<?xi8>) -> memref<?xi8>
    %10 = routing.launch @kp_3(%0, %6#0, %6#1, %4) derived {count = 12 : i64, first = 12 : i64, group = "g1", site = "l5"} : (memref<?xi8>, memref<?xi8>, memref<?xi8>, memref<?xi8>) -> memref<?xi8>
    %11 = routing.launch @kp_4(%0, %6#0, %6#1, %4) derived {count = 12 : i64, first = 0 : i64, group = "g1", site = "l6"} : (memref<?xi8>, memref<?xi8>, memref<?xi8>, memref<?xi8>) -> memref<?xi8>
    %12 = routing.run @pose_check(%11, %6#0) derived {extra = ["t"], on = "c0", result = "bad", site = "r0", stage = "s0"} : (memref<?xi8>, memref<?xi8>) -> memref<?xi8>
  }
}

