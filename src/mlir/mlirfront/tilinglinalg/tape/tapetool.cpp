/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* aiehlc-tape: the command line of the `tape` dialect (tapecli.h). */
#include "tapecli.h"

int main(int argc, const char **argv) { return tape::tapeCli(argc - 1, argv + 1); }
