/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * D3: is the shared read+write cap per shim (NoC port) or global (DDR)?
 * Reads on input shims of rel cols 3, 4 (into row-1 memtiles) while writes go
 * out through shims of rel cols 1, 2 (row-1 memtile DMA -> SOUTH 1 -> shim
 * S2MM ch0) -- no shim does both. Compare with both directions on cols 3, 4.
 ******************************************************************************/
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include <stdio.h>
#include <string.h>

#define TOTAL (4L << 20)
#define RUN 2560

static double us_since(XTime t0) {
    XTime t1;
    XTime_GetTime(&t1);
    return 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND;
}
static const int k_in_lane[5] = {0, 1, 1, 1, 3}; /* by rel col */

static void rd_arm(XAie_DevInst *dev, int col, int8_t *src, struct_ioevent *ev) {
    XAie_LocType m = XAie_TileLoc((uint8_t)col, 1);
    XAie_StrmConnCctDisable(dev, m, SOUTH, k_in_lane[col], NORTH, k_in_lane[col]);
    XAie_StrmConnCctEnable(dev, m, SOUTH, k_in_lane[col], DMA, 2);
    XAie_DmaDesc d;
    XAie_DmaDescInit(dev, &d, m);
    XAie_DmaSetAddrLen(&d, 0x80000u, 128u << 10);
    XAie_DmaEnableBd(&d);
    XAie_DmaWriteBd(dev, &d, m, 4);
    XAie_DmaChannelSetStartQueue(dev, m, 2, DMA_S2MM, 4, (u32)(TOTAL >> 17), 0);
    XAie_DmaChannelEnable(dev, m, 2, DMA_S2MM);
    XAie_LocType t = XAie_TileLoc((uint8_t)col, 0);
    XAie_DmaDesc b = __Runtime_dma_bd_config_multidim_ooo(dev, t, src, 1, (int)TOTAL, -1, 0, 0, 0, 0, 0, 0, -1, 2, 4,
                                                          RUN / 4, RUN, 1023, 0, 0, 0, 0);
    *ev = __Runtime_startio(dev, __Runtime_dma_createio_4(t, b, 1, 1, DMA_MM2S), 1, 1);
}

// memtile (col,1) MM2S ch3 -> SOUTH 1 -> shim (col,0) NORTH 1 -> SOUTH 1 (S2MM ch0)
static void wr_arm(XAie_DevInst *dev, int col, int8_t *dst, struct_ioevent *ev) {
    XAie_LocType m = XAie_TileLoc((uint8_t)col, 1), t = XAie_TileLoc((uint8_t)col, 0);
    XAie_StrmConnCctEnable(dev, m, DMA, 3, SOUTH, 1);
    XAie_StrmConnCctEnable(dev, t, NORTH, 1, SOUTH, 1);
    XAie_EnableAieToShimDmaStrmPort(dev, t, 1);
    XAie_DmaDesc b = __Runtime_dma_bd_config_multidim_ooo(dev, t, dst, 12, (int)TOTAL, -1, 0, 0, 0, 0, 0, 0, -1, 2, 4,
                                                          RUN / 4, RUN, 1023, 0, 0, 0, 0);
    *ev = __Runtime_startio(dev, __Runtime_dma_createio_4(t, b, 0, 12, DMA_S2MM), 12, 1);
    XAie_DmaDesc d;
    XAie_DmaDescInit(dev, &d, m);
    XAie_DmaSetAddrLen(&d, 0x80000u + (256u << 10), 128u << 10);
    XAie_DmaEnableBd(&d);
    XAie_DmaWriteBd(dev, &d, m, 28);
    XAie_DmaChannelSetStartQueue(dev, m, 3, DMA_MM2S, 28, (u32)(TOTAL >> 17), 0);
    XAie_DmaChannelEnable(dev, m, 3, DMA_MM2S);
}

int main() {
    printf("=== D3: read+write cap, per shim or global? ===\n");
    XAie_DevInst *dev = __Runtime_init_mesh_partition(0, EF_PART_START_COL, EF_PART_NUM_COLS);
    int8_t *src = (int8_t *)__Runtime_Alloc(4 * TOTAL + 4096), *dst = (int8_t *)__Runtime_Alloc(4 * TOTAL + 4096);
    memset(src, 1, 4 * TOTAL);
    __Runtime_sync_for_dev(dev, src, 4 * TOTAL);
    struct_ioevent ev[4];
    XTime t0;
    // A: 2 reads (cols 3, 4) alone
    XTime_GetTime(&t0);
    rd_arm(dev, 3, src, &ev[0]);
    rd_arm(dev, 4, src + TOTAL, &ev[1]);
    __Runtime_wait_io(dev, ev[0]);
    __Runtime_wait_io(dev, ev[1]);
    const double a = us_since(t0);
    // B: 2 writes (cols 1, 2) alone
    XTime_GetTime(&t0);
    wr_arm(dev, 1, dst, &ev[2]);
    wr_arm(dev, 2, dst + TOTAL, &ev[3]);
    __Runtime_wait_io(dev, ev[2]);
    __Runtime_wait_io(dev, ev[3]);
    const double b = us_since(t0);
    // C: both together, disjoint shims
    XTime_GetTime(&t0);
    rd_arm(dev, 3, src, &ev[0]);
    rd_arm(dev, 4, src + TOTAL, &ev[1]);
    wr_arm(dev, 1, dst, &ev[2]);
    wr_arm(dev, 2, dst + TOTAL, &ev[3]);
    for (int i = 0; i < 4; i++)
        __Runtime_wait_io(dev, ev[i]);
    const double c = us_since(t0);
    printf("D3 2 reads alone : %.2f GB/s\n", 2.0 * TOTAL / a / 1e3);
    printf("D3 2 writes alone: %.2f GB/s\n", 2.0 * TOTAL / b / 1e3);
    printf("D3 2+2 together  : %.2f GB/s total (%.1f us; alone would be max %.1f)\n", 4.0 * TOTAL / c / 1e3, c,
           a > b ? a : b);
    printf("D3 DONE\n");
    return 0;
}
