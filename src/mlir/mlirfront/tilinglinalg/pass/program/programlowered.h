/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Lowered override regions (IR-expressiveness plan, section 3.2 first row; tutorial/understandcompiler/escapehatch.md
// section 1): an op of a higher level carries `lowered { builtin.module ... }`, the dfschedule host module of a kernel
// written by hand (a printed ir/dfschedule/NN_DfscheduleExternPass.mlir, edited). The kernel's lowering takes it
// in place of the host module it derives, at the point AIEHLC_DFSCHEDULE_IR_IN is read, and checks it the same way
// (checkEditedResources, checkDfscheduleExterns). The region lives in the IR file, so every build fed that file
// replays it (pinned); a refusal names the line of the IR file (the region's ops keep their locations).
//
// Ops that carry one and where the region is taken from:
//   routing.run      in routing.program  (AIEHLC_PROGRAM_IR_IN, routing level)  the callee kernel
//   routing.run      in a pipeline program (aiehlc program pipeline --ir-in)    a copy of the op in an instance
//   routing.launch   in routing.program_pipeline                               a member kernel of the instance
//   routing.tape     in routing.program_pipeline                               a member kernel of the instance
// A module names its kernel with the attribute routing.kernel = "<kernel>" (as the build names it, conv_P0L0);
// in the pipeline it is required, on a routing.run of a program IR / a plan op optional (the callee / the kernel).
//   dmaphop.plan*    in a dmaphop module (AIEHLC_DMAPHOP_IR_IN)                the kernel being lowered
// The pipeline's regions are written by `aiehlc program pipeline` as <dir>/lowered/<kernel>.mlir; the member build
// reads them with AIEHLC_LOWERED_IN=<dir>/lowered (pp/lowered.env -> build.env).

#ifndef AIEHLC_PROGRAM_LOWERED_H
#define AIEHLC_PROGRAM_LOWERED_H

#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/MLIRContext.h"
#include "mlir/IR/OwningOpRef.h"

#include <string>

namespace program {
namespace pipeline {
struct Desc;
}
namespace lowered {

// One region taken for a kernel: the module as text with its locations, the op that carried it and its line.
struct Region {
    std::string kernel, text, plain; // plain: the text without locations (two regions for one kernel must agree)
    std::string via;                 // e.g. "routing.run @layer_add"
    std::string at;                  // "<file>:<line>" of that op
};

// The routing.run regions of a program read with AIEHLC_PROGRAM_IR_IN (routing level): registered for the callee
// kernels and cleared in `given` (the program's own read-back compares the rest). false: refused (the reason is
// printed with the line). keepProgramRegions then moves them into the rebuilt program (the one the build dumps), so
// the dump keeps them and the next build fed the dump replays them.
bool takeProgramRegions(mlir::ModuleOp given);
void keepProgramRegions(mlir::ModuleOp rebuilt);

// The regions of a pipeline IR (routing.launch / routing.tape / routing.run of a program of kernel launches):
// checked against the instances' member kernels and written as <dir>/<kernel>.mlir. Returns the number written
// (0: none, the directory is removed), -1: refused (printed with the line).
int writePipelineRegions(mlir::ModuleOp ir, const pipeline::Desc &d, const std::string &dir);

// The dmaphop.plan* regions of a dmaphop module (AIEHLC_DMAPHOP_IR_IN): registered for `kernel` and cleared in the
// module (the passes below the dmaphop level do not see them). false: refused.
bool takeDmaphopRegions(mlir::ModuleOp dmaphop, const std::string &kernel);

// The region for `kernel`: a registered one, else AIEHLC_LOWERED_IN=<dir> with <dir>/<kernel>.mlir. false: none.
bool find(const std::string &kernel, Region &r);

// The region's module parsed into `ctx` (the ops keep the IR file's locations; `routing.kernel` is dropped).
// null + why: it does not parse / verify (the message above names the line).
mlir::OwningOpRef<mlir::ModuleOp> parse(mlir::MLIRContext *ctx, const Region &r, std::string &why);

} // namespace lowered
} // namespace program

#endif // AIEHLC_PROGRAM_LOWERED_H
