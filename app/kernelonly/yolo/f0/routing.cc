/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* F0 fabric (fused-engine probe): per mesh column c (partition-relative 1..4)
 *   up    memtile (c,2) MM2S ch i -> NORTH lane i -> core (c,3+i) S2MM ch0
 *   down  core (c,3+i) MM2S ch0 -> SOUTH lane i -> memtile (c,2) S2MM ch i
 * Circuit-switched only; the control plane is configured by the runtime. */
#include <xaiengine.h>

void routing(XAie_DevInst *v1) {
    for (uint8_t c = 1; c <= 4; c++) {
        const XAie_LocType m = XAie_TileLoc(c, 2);
        for (uint8_t i = 0; i < 4; i++) {
            XAie_StrmConnCctEnable(v1, m, DMA, i, NORTH, i);
            XAie_StrmConnCctEnable(v1, m, NORTH, i, DMA, i);
            for (uint8_t r = 3; r < 3 + i; r++) { // cores below core i pass both lanes through
                XAie_StrmConnCctEnable(v1, XAie_TileLoc(c, r), SOUTH, i, NORTH, i);
                XAie_StrmConnCctEnable(v1, XAie_TileLoc(c, r), NORTH, i, SOUTH, i);
            }
            const XAie_LocType t = XAie_TileLoc(c, (uint8_t)(3 + i));
            XAie_StrmConnCctEnable(v1, t, SOUTH, i, DMA, 0);
            XAie_StrmConnCctEnable(v1, t, DMA, 0, SOUTH, i);
        }
    }
}
