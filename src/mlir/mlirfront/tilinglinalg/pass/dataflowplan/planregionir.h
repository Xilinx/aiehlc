/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

// MemTile regions kept across launch groups as IR: the op dfschedule.memtile_region (dfscheduleop.td), printed from
// the compiler facts AIEHLC_PLAN_RESIDENT / AIEHLC_PLAN_KEEP (planresidentfact.h, "MemTile regions") and read back.
//
// Printed at module level beside dfschedule.program in program_dfschedule.mlir, and alone in
// program_memtile_regions.mlir (both in the output directory and aout/ir). Read back from AIEHLC_PROGRAM_IR_IN (either
// file, or any module holding the ops) before the first member is lowered: `base` is the editable field -- a moved
// region's facts get the new address (resident / transit: key base of every port of the region; zero: key zsrc;
// keep: key base), the members are lowered from the edited facts. kind, owner, row, part, bytes, live and users are
// derived from the facts; a written value that differs, a region missing or added, and an edit the table's checks
// refuse (capacity, overlap in time and address, a user outside the lifetime, a region read before it is written)
// stop the build naming the line of the op.

#ifndef TILINGLINALG_PLANREGIONIR_H
#define TILINGLINALG_PLANREGIONIR_H

#include "planresidentfact.h"

#include "mlir/IR/BuiltinOps.h"

#include <functional>
#include <string>

namespace dfplan {

struct RegionContext {
    std::function<int(const std::string &)> meshColsOf; // mesh columns of a member (by kernel name)
    PortDirection isOutput;                             // 1 output, 0 input, -1 not known
};

// Before the members are lowered. given: AIEHLC_PROGRAM_IR_IN (null: none). Takes the edited `base` of its regions
// into the facts (setenv of AIEHLC_PLAN_RESIDENT / AIEHLC_PLAN_KEEP), then checks the table. False: refused (the
// message is printed). Without an edit a failed check of the table is a warning (the members' own checks decide as
// before).
bool memTileRegionsIn(mlir::ModuleOp given, const RegionContext &rc);

// The regions of the facts as dfschedule.memtile_region ops at the end of module m; returns how many.
unsigned appendMemTileRegions(mlir::ModuleOp m, const RegionContext &rc);

} // namespace dfplan

#endif
