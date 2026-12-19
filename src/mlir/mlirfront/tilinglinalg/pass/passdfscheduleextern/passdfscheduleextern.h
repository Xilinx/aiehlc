/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// DfscheduleExternPass: hardware behaviour the dfschedule ops do not model, in the IR (host module, before
// DfscheduleToApiPass).
//   1. Places the kernel program's run-time selection as declared external calls (was text patched into
//      host.cc by aiehlc.cc): __Runtime_plan_select at the entry of a persistent plan member,
//      __Runtime_set_core_mode before every launch of a fused member. Driven by the module attributes
//      routing.kernel_program_{mode,plan,members} that aiehlc --single-elf sets.
//   2. Merges AIEHLC_DFSCHEDULE_EXTERN_IN=<file.mlir> (dfschedule.extern_decl / extern_call / reg.* ops at
//      the file's top level, placed by their `at`): new hardware behaviour without editing generated code.
//   2b. Places the extern ops of the levels above (routing.extern_* / dmaphop.extern_*, upperextern.h), lowered
//      to the dfschedule ops of the same name, the same way.
//   3. Checks every extern_call (declared, site, operand / argument count, requires) and every claim and
//      reg.* op against the BDs, locks and channels the compiler's own program uses.
// The checks of 3 are callable on any host module (checkDfscheduleExterns); the whole-module read-back
// (AIEHLC_DFSCHEDULE_IR_IN, tilinglinalg_pipeline.cpp) runs them on the edited module, after
// checkEditedResources.
#ifndef __DFSCHEDULE_EXTERN_PASS__
#define __DFSCHEDULE_EXTERN_PASS__

#include "mlir/IR/BuiltinOps.h"
#include "mlir/Pass/Pass.h"

#include <string>

using namespace mlir;

struct DfscheduleExternPass : public PassWrapper<DfscheduleExternPass, OperationPass<ModuleOp>> {
    MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(DfscheduleExternPass)
    // plan: this run synthesized a dataflow plan; planPersistent: ... with a go lock (#pragma persistent_kernel);
    // kernel: the host function suffix (multi-kernel build), "" otherwise; target: "aie2ps" | "aie2"
    // upper: the routing / dmaphop extern ops upperextern::take moved out of their modules (null: none)
    DfscheduleExternPass(bool plan, bool planPersistent, std::string kernel, std::string target,
                         ModuleOp upper = ModuleOp())
        : plan(plan), planPersistent(planPersistent), kernel(std::move(kernel)), target(std::move(target)),
          upper(upper) {}
    StringRef getArgument() const final { return "dfschedule-extern"; }
    StringRef getDescription() const final {
        return "Place and check declared external operations and raw register ops";
    }
    void runOnOperation() override;

  private:
    bool plan, planPersistent;
    std::string kernel, target;
    ModuleOp upper;
};

// Step 3 on `mod`: every extern_call, claim, reg.* and hw.* op against the BDs, locks and channels of the
// module's own DMA ops (and the cores' plan). Prints each failure (with file:line for an op read from a file)
// and the summary line; false when any check (or failedBefore) failed.
bool checkDfscheduleExterns(ModuleOp mod, bool plan, bool planPersistent, const std::string &kernel,
                            const std::string &target, bool failedBefore = false);

// An edited host module (AIEHLC_DFSCHEDULE_IR_IN) against the module the build generated. The ops that use
// a BD / lock / channel are aligned (op name + tile, in order); an op whose resources differ from its
// generated one, or that is new, is an edit. Every resource an edit uses that its generated op did not must
// not be one the compiler's program still uses (an op the edit left as it was, or the cores' plan): each such
// collision is printed with the edited op's file:line and the op that holds the resource. Returns the number
// of collisions; `changed` = the number of edited ops.
unsigned checkEditedResources(ModuleOp generated, ModuleOp edited, const std::string &target, unsigned &changed);

#endif
