/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Declared external calls above dfschedule (plan phase 6, tutorial/understandcompiler/escapehatch.md):
// routing.extern_decl / extern_call in the routing module (AIEHLC_ROUTING_IR_IN) and dmaphop.extern_decl /
// extern_call in the dmaphop module (AIEHLC_DMAPHOP_IR_IN). Same fields as the dfschedule ops. The build
//   1. takes them out of the level's module (take) before that level's lowering passes run, so no pass of the
//      routing / dmaphop path ever sees them; the level's dump keeps them (restore puts copies back into it);
//   2. hands them to DfscheduleExternPass, which lowers each one to the dfschedule op of the same name (same
//      attributes, same location = the line of the IR file), places the calls by `at` and runs the claim / need
//      checks of the dfschedule level on them.
// Without such ops nothing changes (no output, no dump differs).
#ifndef __UPPER_EXTERN_H__
#define __UPPER_EXTERN_H__

#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/OwningOpRef.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace upperextern {

// Moves every `<level>.extern_decl` / `<level>.extern_call` of `m` into `held` (created on first use, in m's
// context; ops of several levels may share it). Refuses, printing the IR line, a call that names no declaration of
// the same level in `m`, a call without `at`, and a declaration with n_operands != 0 (the levels above dfschedule
// have no tile values to pass). Returns false on a refusal.
bool take(mlir::ModuleOp m, llvm::StringRef level, mlir::OwningOpRef<mlir::ModuleOp> &held);

// Copies of the held ops of `level` appended to `m` (the module a level's dump is written from). Returns the count.
unsigned restore(mlir::ModuleOp m, llvm::StringRef level, mlir::ModuleOp held);

// The held ops as dfschedule.extern_decl / extern_call appended to `into` (same context), declarations first.
// Every op keeps its attributes and its location (the line of the IR file it was read from).
void lower(mlir::ModuleOp held, mlir::ModuleOp into);

// " (file:line)" of an op read from a file, "" otherwise.
std::string lineOf(mlir::Location loc);

// A tile claim of a declared external call of the program IR (routing.extern_* in program_routing.mlir,
// AIEHLC_PROGRAM_IR_IN; pass/program/programextern.cpp), checked by DfscheduleExternPass against every BD, lock and
// channel of the kernel it is registered for (the kernels of the runs the call is placed at). Nothing is printed
// into the kernel's host function: the call itself is printed at its launch site.
struct ProgramClaim {
    std::string kind, what, who, where; // who: "extern_call @x (callee)"; where: " (file:line)"
    int64_t col = -1, row = -1, lo = -1, hi = -1;
};
void addProgramClaim(const std::string &kernel, const ProgramClaim &c);
const std::vector<ProgramClaim> &programClaims(const std::string &kernel);

} // namespace upperextern

#endif
