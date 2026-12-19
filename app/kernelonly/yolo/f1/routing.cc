/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* F1 fabric: none at load time -- the host sets the circuits per test mode
 * (one shim broadcasting to every column's row-1 memtile, or each shim to its own). */
#include <xaiengine.h>

void routing(XAie_DevInst *v1) { (void)v1; }
