/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * D1: AIE -> DDR write bandwidth vs DDR run length, on the engine's four
 * output channels (shim rel cols 3, 4, S2MM ch0/ch1). Their lanes through the
 * row-1 memtiles are re-pointed at memtile DMA MM2S ch2/ch3, which stream a
 * 256 KB area repeatedly; the shim writes runs of RUN bytes (contiguous or
 * 8 RUN apart).
 ******************************************************************************/
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include <stdio.h>
#include <string.h>

#define TOTAL (2L << 20)

static double us_since(XTime t0) {
    XTime t1;
    XTime_GetTime(&t1);
    return 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND;
}

/* per output channel: rel col, shim S2MM ch, lane at memtile (col,1) NORTH n -> SOUTH n, memtile MM2S ch */
static const int k_col[4] = {4, 4, 3, 3}, k_ch[4] = {0, 1, 0, 1}, k_lane[4] = {1, 2, 2, 3}, k_mch[4] = {2, 3, 2, 3};

static void route(XAie_DevInst *dev, int on) {
    for (int i = 0; i < 4; i++) {
        XAie_LocType m = XAie_TileLoc((uint8_t)k_col[i], 1);
        if (on) {
            XAie_StrmConnCctDisable(dev, m, NORTH, k_lane[i], SOUTH, k_lane[i]);
            XAie_StrmConnCctEnable(dev, m, DMA, k_mch[i], SOUTH, k_lane[i]);
        } else {
            XAie_StrmConnCctDisable(dev, m, DMA, k_mch[i], SOUTH, k_lane[i]);
            XAie_StrmConnCctEnable(dev, m, NORTH, k_lane[i], SOUTH, k_lane[i]);
        }
    }
}

static void arm_source(XAie_DevInst *dev, int i) {
    XAie_LocType m = XAie_TileLoc((uint8_t)k_col[i], 1);
    const int bd = k_mch[i] & 1 ? 28 : 4;
    XAie_DmaDesc d;
    XAie_DmaDescInit(dev, &d, m);
    XAie_DmaSetAddrLen(&d, 0x80000u + (k_mch[i] & 1) * (256u << 10), 256u << 10);
    XAie_DmaEnableBd(&d);
    XAie_DmaWriteBd(dev, &d, m, (u16)bd);
    XAie_DmaChannelSetStartQueue(dev, m, (u8)k_mch[i], DMA_MM2S, (u16)bd, (u32)(TOTAL >> 18), 0);
    XAie_DmaChannelEnable(dev, m, (u8)k_mch[i], DMA_MM2S);
}

int main() {
    printf("=== D1: memtile -> DDR write bandwidth vs run length ===\n");
    XAie_DevInst *dev = __Runtime_init_mesh_partition(0, EF_PART_START_COL, EF_PART_NUM_COLS);
    int8_t *dst = (int8_t *)__Runtime_Alloc(8 * TOTAL * 4 + 4096);
    route(dev, 1);
    const int runs[] = {160, 320, 640, 1280, 2560, 8192};
    for (int gap = 0; gap < 2; gap++)
        for (unsigned j = 0; j < sizeof(runs) / sizeof(runs[0]); j++) {
            const int run = runs[j], n = (int)(TOTAL / run), stride = gap ? 8 * run : run;
            struct_ioevent ev[4];
            XTime t0;
            XTime_GetTime(&t0);
            for (int i = 0; i < 4; i++) {
                XAie_LocType t = XAie_TileLoc((uint8_t)k_col[i], 0);
                int8_t *base = dst + (long)i * (gap ? 8 * TOTAL : TOTAL);
                XAie_DmaDesc d =
                    run / 4 <= 1023
                        ? __Runtime_dma_bd_config_multidim_ooo(dev, t, base, 12 + k_ch[i], (int)TOTAL, -1, 0, 0, 0, 0,
                                                               0, 0, -1, 2, 4, run / 4, stride, n > 1023 ? 1023 : n, 0,
                                                               0, 0, 0)
                        : __Runtime_dma_bd_config_multidim_ooo(dev, t, base, 12 + k_ch[i], (int)TOTAL, -1, 0, 0, 0, 0,
                                                               0, 0, -1, 3, 4, 1024, 4096, run / 4096, stride, n, 0, 0);
                ev[i] = __Runtime_startio(dev, __Runtime_dma_createio_4(t, d, k_ch[i], 12 + k_ch[i], DMA_S2MM),
                                          12 + k_ch[i], 1);
            }
            for (int i = 0; i < 4; i++)
                arm_source(dev, i);
            for (int i = 0; i < 4; i++)
                __Runtime_wait_io(dev, ev[i]);
            const double us = us_since(t0);
            printf("D1 run %6d B %s: 4 x %ld KB in %8.1f us -> %.2f GB/s total, %.2f per channel\n", run,
                   gap ? "gappy " : "contig", TOTAL >> 10, us, 4.0 * TOTAL / us / 1e3, TOTAL / us / 1e3);
        }
    route(dev, 0);
    printf("D1 DONE\n");
    return 0;
}
