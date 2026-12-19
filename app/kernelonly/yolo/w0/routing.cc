/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* W0 fabric: none at load time -- the host sets the circuits per test mode.
 * (lane 3 up every column; shim-row EAST1 / WEST1 for the broadcast) */
#include <xaiengine.h>

void routing(XAie_DevInst *v1) { (void)v1; }
