/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* The passes of a launch tape (src/mlir/runtime/aie_tape_ir.h tir_passes, TapeText::optimize) and its cost model
 * (tir_cost) on the `tape` dialect. Same rules, same result: the words exportTape prints after a pass are the words
 * tir_passes gives (unitest/test_tape_dialect.cpp).
 *   tape-dead   a `bd` write of the value the register holds, or overwritten unread before an action or a wait,
 *               leaves (TIR_OPT_DEAD)
 *   tape-order  inside a window without barriers the `bd` / `bditer` writes sink behind the window's waits
 *               (TIR_OPT_ORDER)
 *   tape-hoist  tape-dead with the entry state of the pass: what every replay leaves in a `bd` word at the end of
 *               the pass is there at its begin (TIR_OPT_DEAD | TIR_OPT_HOIST)
 *   tape-opt    one run with a mask of TIR_OPT_* (option mask=<n>), as the run time / tape_tool --opt apply them
 *   tape-cost   the cost model: `cost_us` on every segment and on the tape (the first pass, without the kicks and
 *               what the waits wait) */
#ifndef AIEHLC_TAPE_PASSES_H
#define AIEHLC_TAPE_PASSES_H

#include "tapedialect.h"

#include "aie_tape_ir.h"
#include "mlir/Pass/Pass.h"

#include <memory>

namespace tape {

/* the passes of @mask (TIR_OPT_*) on @t; @st as tir_stats. Fails (nothing changed) where TapeText::optimize does:
 * an operation with per-pass words would leave. Hoist is dropped when the tape keeps segments whole. */
mlir::LogicalResult runTapePasses(TapeOp t, unsigned mask, tir_stats &st);
/* the cost model of segment @s of a tape with window @win; @runs: the image holds runs of writes */
tir_cost_t segmentCost(SegmentOp s, bool runs);
/* the cost of the first pass of @t (sum over its first `base` segments) */
double tapeCost(TapeOp t, bool runs, tir_cost_t *sum = nullptr);

std::unique_ptr<mlir::Pass> createTapeDeadPass();
std::unique_ptr<mlir::Pass> createTapeOrderPass();
std::unique_ptr<mlir::Pass> createTapeHoistPass();
std::unique_ptr<mlir::Pass> createTapeOptPass(unsigned mask);
std::unique_ptr<mlir::Pass> createTapeCostPass();
/* registers the passes for textual pipelines (tape-dead, tape-order, tape-hoist, tape-opt{mask=}, tape-cost) */
void registerTapePasses();

} // namespace tape

#endif
