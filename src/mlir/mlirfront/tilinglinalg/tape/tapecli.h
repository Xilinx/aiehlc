/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* The command line of the `tape` dialect (tapecli.cpp): read a tape text or the dialect, run passes, print the
 * dialect / text / words / cost. The tool aiehlc-tape is this; aiehlc may call it as a subcommand. */
#ifndef AIEHLC_TAPE_CLI_H
#define AIEHLC_TAPE_CLI_H

#include "mlir/IR/DialectRegistry.h"

namespace tape {

/* @argv: the arguments after the tool / subcommand name; returns the exit code */
int tapeCli(int argc, const char **argv);
/* adds the `tape` dialect to @r */
void registerTapeDialect(mlir::DialectRegistry &r);

} // namespace tape

#endif
