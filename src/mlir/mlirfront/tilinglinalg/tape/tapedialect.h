/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* The `tape` dialect (td/tapeattr.td, td/tapeop.td; README.md): a launch tape as MLIR. The word form and the `T|`
 * text stay those of src/mlir/runtime/aie_tape_ir.h and uc/tape_text.h; tapeconvert.h moves a tape between them
 * and the IR, tapepasses.h holds the passes and the cost model. */
#ifndef AIEHLC_TAPE_DIALECT_H
#define AIEHLC_TAPE_DIALECT_H

#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/Dialect.h"
#include "mlir/IR/DialectImplementation.h"
#include "mlir/IR/OpDefinition.h"
#include "mlir/IR/OpImplementation.h"

#include <cstdint>
#include <optional>
#include <string>

#include "../../../runtime/aie_tape_limits.h" // the run time's tape limits, one source (H16)

#include "tapedialect.h.inc"
#include "tapeenum.h.inc"
#define GET_ATTRDEF_CLASSES
#include "tapeattr.h.inc"
#define GET_OP_CLASSES
#include "tapeop.h.inc"

namespace tape {

/* the run time's tape limits (target facts; aie_runtime.c RT_TAPE_MAX / SEGS / ALT / KEYS, programpipeline.h
 * kTape*; unitest/run_tape_dialect_test.sh holds the three equal). A tape.tape without `limits` is held to these. */
enum : int64_t { kLimitMax = RT_TAPE_MAX, kLimitSegs = RT_TAPE_SEGS, kLimitAlt = RT_TAPE_ALT, kLimitKeys = RT_TAPE_KEYS };

/* one operation of a segment as the passes and the word form see it */
struct RegOpView {
    uint32_t kind = 0; /* TIR_W, TIR_MW, TIR_POLL */
    uint32_t reg = 0;  /* partition relative (without the window) */
    uint32_t w1 = 0;   /* word 1 (W: the value; MW / POLL: the mask) */
    uint32_t w2 = 0;   /* word 2 (MW / POLL: the value) */
    RegClass cls = RegClass::action;
    bool patched = false; /* a further pass holds another value in word 1 or 2 */
};
/* @op: write / mask_write / poll / ctrl_packet / scratch -> its view; nullopt for any other op or a bad register */
std::optional<RegOpView> regOpView(mlir::Operation *op);
/* the class aie_tape_ir.h tir_class gives @reg on a tape whose control spine is shim column @ctrlCol */
RegClass derivedClass(uint32_t reg, int ctrlCol);
/* the strength of a class for the passes: 0 bd (dropped when redundant), 1 bditer (free, never dropped), 2 barrier */
int classRank(RegClass c);
/* the limits a tape is held to (its `limits` attribute, else the run time's) */
void tapeLimits(TapeOp t, int64_t &max, int64_t &segs, int64_t &alt, int64_t &keys);

} // namespace tape

#endif
