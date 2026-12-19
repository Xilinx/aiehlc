/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// The program scope at the aiegraph level (plan L1x):
//
//   aiegraph.func @net          -- the fused graph as the front end builds it
//   aiegraph.program @net       -- the same ops + the decisions about the launch sequence (`want`)
//   routing.program @app        -- one routing.opdecl + routing.run per op, the SSA edges kept (order = "graph")
//   dfschedule.program @app     -- after every op's pipeline run: derived facts, checks (program::)
//
// Each op is still lowered by its own pipeline run (run_aie_pipeline, called per launch by the Python flow): the
// program names the ops, the runs carry the dataflow, and the edge predicates (P1.3 / P1.4) are decided on real
// edges instead of launch-site text. doc/design/program_scope.md

#ifndef __AIEGRAPH_PROGRAM__
#define __AIEGRAPH_PROGRAM__

#include "AiegraphLowerDriver.h"
#include "../../../tilinglinalg/pass/program/program.h"

#include "mlir/IR/OwningOpRef.h"

namespace aiegraph {

struct ProgramWant {
    std::string executor = "none"; // none | host_replay | uc_replay
    int64_t batch = 1;
    std::string order = "image_major"; // image_major | layer_major
};

// aiegraph.func -> aiegraph.program (a module that already holds a program is returned as it is, verified)
mlir::OwningOpRef<mlir::ModuleOp> toProgram(mlir::ModuleOp module, const ProgramWant &want);

// aiegraph.program -> the ops, launch sites (with the dataflow as buffer names) and the batch of the routing
// level, plus the per-launch descriptors (as AiegraphLowerDriver::lower gives). false: no program / not verified.
bool programToApp(mlir::ModuleOp programModule, program::AppDesc &app, std::vector<AiegraphLaunch> &launches);

// both steps + routing.program; texts are the printed modules. false on a parse / verify error (`error` says what)
struct LoweredProgram {
    std::string aiegraphText, routingText;
    std::vector<AiegraphLaunch> launches;
    program::AppDesc app;
};
bool lowerToRoutingProgram(mlir::MLIRContext &ctx, const std::string &mlirText, const ProgramWant &want,
                           LoweredProgram &out, std::string &error);

} // namespace aiegraph

#endif
