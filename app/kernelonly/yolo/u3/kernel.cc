/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* u3 needs no core program; hostcompile wants one. */
#include <stdint.h>
#include <adf.h>
// kernel_decl u3
int32_t main() {
    for (;;) {
    }
    return 0;
}
