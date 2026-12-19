/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// The `lowered { ... }` region of routing.run / routing.launch / routing.tape and dmaphop.plan* (assembly format
// `(`lowered` custom<LoweredRegion>($lowered)^)?`; pass/program/programlowered.h). The ops are IsolatedFromAbove and
// the region is parsed with name shadowing: a host module pasted in from a dump keeps its own SSA names (%0, %arg0)
// although the enclosing program uses the same ones.

#ifndef AIEHLC_LOWERED_REGION_H
#define AIEHLC_LOWERED_REGION_H

#include "mlir/IR/OpImplementation.h"

static inline mlir::ParseResult parseLoweredRegion(mlir::OpAsmParser &p, mlir::Region &r) {
    return p.parseRegion(r, /*arguments=*/{}, /*enableNameShadowing=*/true);
}

static inline void printLoweredRegion(mlir::OpAsmPrinter &p, mlir::Operation *, mlir::Region &r) {
    p.printRegion(r, /*printEntryBlockArgs=*/false, /*printBlockTerminators=*/false);
}

#endif // AIEHLC_LOWERED_REGION_H
