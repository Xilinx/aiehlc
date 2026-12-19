/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * W0 (yolo26m_fabric_plan.md F1): can ONE DDR read feed all 16 cores? A
 * weight-stationary layer splits only output channels, so every core needs the
 * whole input; reading it once per mesh row would quadruple the DDR traffic.
 *   col    every shim (c,0) MM2S ch0 -> its own column only (4 DDR reads)
 *   bcast  shim (1,0) MM2S ch0 -> EAST1 along the shim row (WEST1 -> EAST1 ...)
 *          and NORTH3 in every column (1 DDR read)
 * In every column lane 3 climbs: memtiles (c,1), (c,2) SOUTH3 -> NORTH3, each core
 * (c,3..6) SOUTH3 -> DMA S2MM 0 (a 2 x 16 KB sink ring) and NORTH3 to the next.
 * Lane 3 and shim EAST1 / WEST1 are free in the live engine (F0 inventory).
 * TOTAL bytes reach every core in both modes; no core program runs.
 ******************************************************************************/
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include <stdio.h>

#define TOTAL (4L << 20) /* bytes delivered to every core */
#define SRC_LEN (1L << 20)
#define CBUF 16384u
#define CPING 0x2000u
#define CPONG 0x6000u
#define LANE 3

static double us_since(XTime t0) {
    XTime t1;
    XTime_GetTime(&t1);
    return 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND;
}
static XAie_LocType at(int c, int row) { return XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), (uint8_t)row); }

static void core_sink(XAie_DevInst *dev, XAie_LocType t) {
    for (int b = 0; b < 2; b++) {
        XAie_DmaDesc d;
        XAie_DmaDescInit(dev, &d, t);
        XAie_DmaSetAddrLen(&d, b ? CPONG : CPING, CBUF);
        XAie_DmaSetNextBd(&d, (u16)(1 - b), b ? XAIE_DISABLE : XAIE_ENABLE);
        XAie_DmaEnableBd(&d);
        XAie_DmaWriteBd(dev, &d, t, (u16)b);
    }
    XAie_DmaChannelSetStartQueue(dev, t, 0, DMA_S2MM, 0, (u32)(TOTAL / (2 * CBUF)), 0);
    XAie_DmaChannelEnable(dev, t, 0, DMA_S2MM);
}

// lane 3 up column c from its shim's NORTH3 to all four cores (on = 1) or torn down
static void column(XAie_DevInst *dev, int c, int on) {
    for (int row = 1; row <= EF_FIRST_ROW + EF_MESH_ROWS - 1; row++) {
        XAie_LocType t = at(c, row);
        const int last = row == EF_FIRST_ROW + EF_MESH_ROWS - 1;
        if (!last)
            (on ? XAie_StrmConnCctEnable : XAie_StrmConnCctDisable)(dev, t, SOUTH, LANE, NORTH, LANE);
        if (row >= EF_FIRST_ROW)
            (on ? XAie_StrmConnCctEnable : XAie_StrmConnCctDisable)(dev, t, SOUTH, LANE, DMA, 0);
    }
}

static void route(XAie_DevInst *dev, int bcast, int on) {
    for (int c = 0; c < 4; c++) {
        XAie_LocType s = at(c, 0);
        if (on)
            XAie_EnableShimDmaToAieStrmPort(dev, s, 3);
        auto cct = on ? XAie_StrmConnCctEnable : XAie_StrmConnCctDisable;
        if (!bcast || c == 0)
            cct(dev, s, SOUTH, 3, NORTH, LANE);
        if (bcast && c == 0)
            cct(dev, s, SOUTH, 3, EAST, 1);
        if (bcast && c > 0) {
            cct(dev, s, WEST, 1, NORTH, LANE);
            if (c < 3)
                cct(dev, s, WEST, 1, EAST, 1);
        }
        column(dev, c, on);
    }
}

static void run(XAie_DevInst *dev, int8_t *src, int bcast) {
    route(dev, bcast, 1);
    for (int c = 0; c < 4; c++)
        for (int i = 0; i < EF_MESH_ROWS; i++)
            core_sink(dev, at(c, EF_FIRST_ROW + i));
    XTime t0;
    XTime_GetTime(&t0);
    for (int c = 0; c < (bcast ? 1 : 4); c++) {
        XAie_LocType s = at(c, 0);
        XAie_DmaDesc d = __Runtime_dma_bd_config_multidim_ooo(dev, s, src, 0, (int)SRC_LEN, -1, 0, 0, 0, 0, 0, 0, -1, 3,
                                                             4, 64, 256, 512, 256 * 512, 0, 0, 0);
        __Runtime_startio(dev, __Runtime_dma_createio_4(s, d, 0, 0, DMA_MM2S), 0, (int)(TOTAL / SRC_LEN));
    }
    long spins = 0;
    for (int done = 0; !done && spins < 20000000L; spins++) {
        done = 1;
        for (int c = 0; c < 4 && done; c++)
            for (int i = 0; i < EF_MESH_ROWS && done; i++) {
                u8 n = 0;
                XAie_DmaGetPendingBdCount(dev, at(c, EF_FIRST_ROW + i), 0, DMA_S2MM, &n);
                done = n == 0;
            }
    }
    const double us = us_since(t0);
    printf("W0 %-5s: %8.1f us -> %.2f GB/s into every core, %.2f GB/s delivered, DDR read %.2f GB/s%s\n",
           bcast ? "bcast" : "col", us, TOTAL / us / 1e3, 16 * TOTAL / us / 1e3, (bcast ? 1 : 4) * TOTAL / us / 1e3,
           spins >= 20000000L ? "  TIMEOUT" : "");
    for (int c = 0; c < 4; c++)
        for (int i = 0; i < EF_MESH_ROWS; i++)
        {
            XAie_DmaChannelReset(dev, at(c, EF_FIRST_ROW + i), 0, DMA_S2MM, DMA_CHANNEL_RESET);
            XAie_DmaChannelReset(dev, at(c, EF_FIRST_ROW + i), 0, DMA_S2MM, DMA_CHANNEL_UNRESET);
        }
    route(dev, bcast, 0);
}

int main() {
    printf("=== W0: one DDR read broadcast to all 16 cores (yolo26m fabric plan F1) ===\n");
    XAie_DevInst *dev = __Runtime_init_mesh_partition(0, EF_PART_START_COL, EF_PART_NUM_COLS);
    int8_t *src = (int8_t *)__Runtime_Alloc(SRC_LEN);
    for (long i = 0; i < SRC_LEN; i++)
        src[i] = (int8_t)i;
    __Runtime_sync_for_dev(dev, src, SRC_LEN);
    for (int rep = 0; rep < 2; rep++) {
        run(dev, src, 0);
        run(dev, src, 1);
    }
    printf("W0 DONE\n");
    return 0;
}
