/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * D0: DDR -> AIE read bandwidth vs DDR run length. The four input shims (rel
 * cols 1..4, MM2S ch1) stream into their column's row-1 memtile (re-routed
 * SOUTH1 -> DMA S2MM 2, a 256 KB sink ring), all four at once, 2 MB each,
 * read as runs of RUN bytes RUN apart (contiguous) or 8 * RUN apart (gappy).
 ******************************************************************************/
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include <stdio.h>
#include <string.h>

#define TOTAL (2L << 20)
#define MT_SINK 0x80000u

static double us_since(XTime t0) {
    XTime t1;
    XTime_GetTime(&t1);
    return 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND;
}

/* the input circuit's lane through the row-1 memtile, per mesh column (routing.cc) */
static const int k_in_lane[EF_MESH_COLS] = {1, 1, 1, 3};

static void route_to_memtile(XAie_DevInst *dev, int on) {
    for (int c = 0; c < EF_MESH_COLS; c++) {
        XAie_LocType m = XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), 1);
        const int n = k_in_lane[c];
        if (on) {
            XAie_StrmConnCctDisable(dev, m, SOUTH, n, NORTH, n);
            XAie_StrmConnCctEnable(dev, m, SOUTH, n, DMA, 2);
        } else {
            XAie_StrmConnCctDisable(dev, m, SOUTH, n, DMA, 2);
            XAie_StrmConnCctEnable(dev, m, SOUTH, n, NORTH, n);
        }
    }
}

// memtile sink: TOTAL bytes as 256 KB BD uses (iteration back to the same area)
static void arm_sink(XAie_DevInst *dev, int c) {
    XAie_LocType m = XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), 1);
    XAie_DmaDesc d;
    XAie_DmaDescInit(dev, &d, m);
    XAie_DmaSetAddrLen(&d, MT_SINK, 256u << 10);
    XAie_DmaEnableBd(&d);
    XAie_DmaWriteBd(dev, &d, m, 4); /* even channels own BDs 0..23 */
    XAie_DmaChannelSetStartQueue(dev, m, 2, DMA_S2MM, 4, (u32)(TOTAL >> 18), 0);
    XAie_DmaChannelEnable(dev, m, 2, DMA_S2MM);
}

int main() {
    printf("=== D0: DDR -> memtile read bandwidth vs run length ===\n");
    XAie_DevInst *dev = __Runtime_init_mesh_partition(0, EF_PART_START_COL, EF_PART_NUM_COLS);
    int8_t *src = (int8_t *)__Runtime_Alloc(8 * TOTAL * 4 + 4096);
    memset(src, 1, 8 * TOTAL * 4);
    __Runtime_sync_for_dev(dev, src, 8 * TOTAL * 4);
    route_to_memtile(dev, 1);
    const int runs[] = {160, 320, 640, 1280, 2560, 8192, 65536};
    for (int gap = 0; gap < 2; gap++)
        for (unsigned i = 0; i < sizeof(runs) / sizeof(runs[0]); i++) {
            const int run = runs[i], n = (int)(TOTAL / run), stride = gap ? 8 * run : run;
            for (int c = 0; c < EF_MESH_COLS; c++)
                arm_sink(dev, c);
            struct_ioevent ev[EF_MESH_COLS];
            XTime t0;
            XTime_GetTime(&t0);
            for (int c = 0; c < EF_MESH_COLS; c++) {
                XAie_LocType t = XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), 0);
                int8_t *base = src + (long)c * (gap ? 8 * TOTAL : TOTAL);
                // d0 = one run, d1 = runs (stride), as the engine's input BDs do
                const int w0 = run / 4 > 1023 ? 1023 : run / 4;
                XAie_DmaDesc d =
                    run / 4 <= 1023
                        ? __Runtime_dma_bd_config_multidim_ooo(dev, t, base, 1, (int)TOTAL, -1, 0, 0, 0, 0, 0, 0, -1, 2,
                                                               4, run / 4, stride, n > 1023 ? 1023 : n, 0, 0, 0, 0)
                        : __Runtime_dma_bd_config_multidim_ooo(dev, t, base, 1, (int)TOTAL, -1, 0, 0, 0, 0, 0, 0, -1, 3,
                                                               4, 1024, 4096, run / 4096, stride, n, 0, 0);
                (void)w0;
                ev[c] = __Runtime_startio(dev, __Runtime_dma_createio_4(t, d, 1, 1, DMA_MM2S), 1, 1);
            }
            for (int c = 0; c < EF_MESH_COLS; c++)
                __Runtime_wait_io(dev, ev[c]);
            const double us = us_since(t0);
            printf("D0 run %6d B %s: 4 x %ld KB in %8.1f us -> %.2f GB/s total, %.2f per channel, %.0f ns per run\n",
                   run, gap ? "gappy " : "contig", TOTAL >> 10, us, 4.0 * TOTAL / us / 1e3, TOTAL / us / 1e3,
                   us * 1e3 / n);
        }
    route_to_memtile(dev, 0);
    printf("D0 DONE\n");
    return 0;
}
