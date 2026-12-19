/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* A tape between its forms: the `T|` text and the word form (src/mlir/runtime/uc/tape_text.h TapeText, which reads
 * and writes the text of __Runtime_tape_export) and the `tape` dialect. importTape builds a tape.tape from a
 * TapeText; exportTape prints the IR back to the word form (TapeText::w / seg, the relocations, the per-pass words),
 * and tapeTextWrite of that is the text again, byte for byte. */
#ifndef AIEHLC_TAPE_CONVERT_H
#define AIEHLC_TAPE_CONVERT_H

#include "tapedialect.h"
#include "uc/tape_text.h"

#include <string>

namespace tape {

/* @t -> a tape.tape at the builder's insertion point; nullptr with @err when the words are not a tape (an end word
 * inside a segment, a segment without one, a per-pass word on an operation's first word) */
TapeOp importTape(mlir::OpBuilder &b, mlir::Location loc, const TapeText &t, std::string &err);
/* @op -> @t (the word form and what the text holds besides); false with @err when an op cannot be printed */
bool exportTape(TapeOp op, TapeText &t, std::string &err);

} // namespace tape

#endif
