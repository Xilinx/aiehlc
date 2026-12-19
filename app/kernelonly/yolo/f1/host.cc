/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * F1 (fused-engine M2b gate): can ONE DDR read feed all four columns? With a
 * row-band layout every column needs every weight, so weights must be read
 * once and broadcast (four separate reads = 4x the DDR traffic).
 *   bcast  shim (1,0) MM2S ch0 -> SOUTH3 -> NORTH2 (memtile (1,1)) and EAST0 ->
 *          shim (2,0) WEST0 -> NORTH2 + EAST0 -> ... -> shim (4,0) WEST0 -> NORTH2;
 *          each memtile (c,1): SOUTH2 -> DMA S2MM 0 (a 256 KB sink ring)
 *   own    every shim (c,0) MM2S ch0 -> SOUTH3 -> NORTH2 -> its memtile only
 * TOTAL bytes reach every column in both modes; DDR reads TOTAL (bcast) or
 * 4 x TOTAL (own). No core program runs.
 ******************************************************************************/
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include <stdio.h>

#define TOTAL (4L << 20) /* bytes delivered to every column */
#define SRC_LEN (1L << 20)
#define MT_SINK 0x80000u
#define MT_LEN (256u << 10)

static double us_since(XTime t0) {
    XTime t1;
    XTime_GetTime(&t1);
    return 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND;
}
static XAie_LocType shim(int c) { return XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), 0); }
static XAie_LocType mt(int c) { return XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), 1); }

static void sinks(XAie_DevInst *dev) {
    for (int c = 0; c < 4; c++) {
        XAie_DmaDesc d;
        XAie_DmaDescInit(dev, &d, mt(c));
        XAie_DmaSetAddrLen(&d, MT_SINK, MT_LEN);
        XAie_DmaEnableBd(&d);
        XAie_DmaWriteBd(dev, &d, mt(c), 0);
        XAie_StrmConnCctEnable(dev, mt(c), SOUTH, 2, DMA, 0);
        XAie_DmaChannelSetStartQueue(dev, mt(c), 0, DMA_S2MM, 0, (u32)(TOTAL / MT_LEN), 0);
        XAie_DmaChannelEnable(dev, mt(c), 0, DMA_S2MM);
    }
}

static void route(XAie_DevInst *dev, int bcast, int on) {
    for (int c = 0; c < 4; c++) {
        XAie_LocType s = shim(c);
        if (on)
            XAie_EnableShimDmaToAieStrmPort(dev, s, 3);
        if (!bcast || c == 0) {
            if (on)
                XAie_StrmConnCctEnable(dev, s, SOUTH, 3, NORTH, 2);
            else
                XAie_StrmConnCctDisable(dev, s, SOUTH, 3, NORTH, 2);
        }
        if (bcast && c == 0) {
            if (on)
                XAie_StrmConnCctEnable(dev, s, SOUTH, 3, EAST, 0);
            else
                XAie_StrmConnCctDisable(dev, s, SOUTH, 3, EAST, 0);
        }
        if (bcast && c > 0) {
            if (on) {
                XAie_StrmConnCctEnable(dev, s, WEST, 0, NORTH, 2);
                if (c < 3)
                    XAie_StrmConnCctEnable(dev, s, WEST, 0, EAST, 0);
            } else {
                XAie_StrmConnCctDisable(dev, s, WEST, 0, NORTH, 2);
                if (c < 3)
                    XAie_StrmConnCctDisable(dev, s, WEST, 0, EAST, 0);
            }
        }
    }
}

static void run(XAie_DevInst *dev, int8_t *src, int bcast) {
    route(dev, bcast, 1);
    sinks(dev);
    XTime t0;
    XTime_GetTime(&t0);
    for (int c = 0; c < (bcast ? 1 : 4); c++) {
        XAie_LocType s = shim(c);
        XAie_DmaDesc d = __Runtime_dma_bd_config_multidim_ooo(dev, s, src, 0, (int)SRC_LEN, -1, 0, 0, 0, 0, 0, 0, -1, 3,
                                                             4, 64, 256, 512, 256 * 512, 0, 0, 0);
        __Runtime_startio(dev, __Runtime_dma_createio_4(s, d, 0, 0, DMA_MM2S), 0, (int)(TOTAL / SRC_LEN));
    }
    long spins = 0;
    for (int done = 0; !done && spins < 20000000L; spins++) {
        done = 1;
        for (int c = 0; c < 4 && done; c++) {
            u8 n = 0;
            XAie_DmaGetPendingBdCount(dev, mt(c), 0, DMA_S2MM, &n);
            done = n == 0;
        }
    }
    const double us = us_since(t0);
    printf("F1 %-5s: %8.1f us -> %.2f GB/s into every column, %.2f GB/s delivered, DDR read %.2f GB/s%s\n",
           bcast ? "bcast" : "own", us, TOTAL / us / 1e3, 4 * TOTAL / us / 1e3,
           (bcast ? 1 : 4) * TOTAL / us / 1e3, spins >= 20000000L ? "  TIMEOUT" : "");
    route(dev, bcast, 0);
}

int main() {
    printf("=== F1: one DDR read broadcast to four columns (fused-engine M2b gate) ===\n");
    XAie_DevInst *dev = __Runtime_init_mesh_partition(0, EF_PART_START_COL, EF_PART_NUM_COLS);
    int8_t *src = (int8_t *)__Runtime_Alloc(SRC_LEN);
    for (long i = 0; i < SRC_LEN; i++)
        src[i] = (int8_t)i;
    __Runtime_sync_for_dev(dev, src, SRC_LEN);
    for (int rep = 0; rep < 2; rep++) {
        run(dev, src, 0);
        run(dev, src, 1);
    }
    printf("F1 DONE\n");
    return 0;
}
