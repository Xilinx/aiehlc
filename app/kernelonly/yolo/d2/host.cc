/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * D2: DDR reads (4 input shims -> row-1 memtiles, as D0) and DDR writes (row-1
 * memtiles -> the 4 output channels, as D1) at the same time: is the DDR/NoC
 * limit shared between directions? Reads alone, writes alone, then both.
 ******************************************************************************/
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include <stdio.h>
#include <string.h>

#define TOTAL (4L << 20)
#define MT_SINK 0x80000u
#define RUN 2560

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

// memtile sink: TOTAL bytes as 128 KB BD uses (iteration back to the same area)
static void arm_sink(XAie_DevInst *dev, int c) {
    XAie_LocType m = XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), 1);
    XAie_DmaDesc d;
    XAie_DmaDescInit(dev, &d, m);
    XAie_DmaSetAddrLen(&d, MT_SINK + (256u << 10), 128u << 10);
    XAie_DmaEnableBd(&d);
    XAie_DmaWriteBd(dev, &d, m, 4); /* even channels own BDs 0..23 */
    XAie_DmaChannelSetStartQueue(dev, m, 2, DMA_S2MM, 4, (u32)(TOTAL >> 17), 0);
    XAie_DmaChannelEnable(dev, m, 2, DMA_S2MM);
}

/* per output channel: rel col, shim S2MM ch, lane at memtile (col,1) NORTH n -> SOUTH n, memtile MM2S ch */
static const int k_col[4] = {4, 4, 3, 3}, k_ch[4] = {0, 1, 0, 1}, k_lane[4] = {1, 2, 2, 3}, k_mch[4] = {2, 3, 2, 3};

static void route_wr(XAie_DevInst *dev, int on) {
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
    XAie_DmaSetAddrLen(&d, 0x80000u + (k_mch[i] & 1) * (128u << 10), 128u << 10);
    XAie_DmaEnableBd(&d);
    XAie_DmaWriteBd(dev, &d, m, (u16)bd);
    XAie_DmaChannelSetStartQueue(dev, m, (u8)k_mch[i], DMA_MM2S, (u16)bd, (u32)(TOTAL >> 17), 0);
    XAie_DmaChannelEnable(dev, m, (u8)k_mch[i], DMA_MM2S);
}

static double run(XAie_DevInst *dev, int8_t *src, int8_t *dst, int rd, int wrt) {
    struct_ioevent er[4], ew[4];
    XTime t0;
    XTime_GetTime(&t0);
    const int n = (int)(TOTAL / RUN);
    for (int c = 0; rd && c < 4; c++) {
        arm_sink(dev, c);
        XAie_LocType t = XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), 0);
        XAie_DmaDesc d =
            __Runtime_dma_bd_config_multidim_ooo(dev, t, src + (long)c * TOTAL, 1, (int)TOTAL, -1, 0, 0, 0, 0, 0, 0, -1,
                                                 2, 4, RUN / 4, RUN, n > 1023 ? 1023 : n, 0, 0, 0, 0);
        er[c] = __Runtime_startio(dev, __Runtime_dma_createio_4(t, d, 1, 1, DMA_MM2S), 1, 1);
    }
    for (int i = 0; wrt && i < 4; i++) {
        XAie_LocType t = XAie_TileLoc((uint8_t)k_col[i], 0);
        XAie_DmaDesc d =
            __Runtime_dma_bd_config_multidim_ooo(dev, t, dst + (long)i * TOTAL, 12 + k_ch[i], (int)TOTAL, -1, 0, 0, 0,
                                                 0, 0, 0, -1, 2, 4, RUN / 4, RUN, n > 1023 ? 1023 : n, 0, 0, 0, 0);
        ew[i] =
            __Runtime_startio(dev, __Runtime_dma_createio_4(t, d, k_ch[i], 12 + k_ch[i], DMA_S2MM), 12 + k_ch[i], 1);
        arm_source(dev, i);
    }
    for (int i = 0; i < 4; i++) {
        if (rd)
            __Runtime_wait_io(dev, er[i]);
        if (wrt)
            __Runtime_wait_io(dev, ew[i]);
    }
    return us_since(t0);
}

int main() {
    printf("=== D2: DDR reads and writes together ===\n");
    XAie_DevInst *dev = __Runtime_init_mesh_partition(0, EF_PART_START_COL, EF_PART_NUM_COLS);
    int8_t *src = (int8_t *)__Runtime_Alloc(4 * TOTAL + 4096), *dst = (int8_t *)__Runtime_Alloc(4 * TOTAL + 4096);
    memset(src, 1, 4 * TOTAL);
    __Runtime_sync_for_dev(dev, src, 4 * TOTAL);
    route_to_memtile(dev, 1);
    route_wr(dev, 1);
    const double r = run(dev, src, dst, 1, 0), w = run(dev, src, dst, 0, 1), b = run(dev, src, dst, 1, 1);
    printf("D2 reads only : %.2f GB/s\n", 4.0 * TOTAL / r / 1e3);
    printf("D2 writes only: %.2f GB/s\n", 4.0 * TOTAL / w / 1e3);
    printf("D2 both       : %.2f GB/s reads + %.2f GB/s writes in %.1f us (%.2f GB/s total)\n", 4.0 * TOTAL / b / 1e3,
           4.0 * TOTAL / b / 1e3, b, 8.0 * TOTAL / b / 1e3);
    printf("D2 DONE\n");
    return 0;
}
