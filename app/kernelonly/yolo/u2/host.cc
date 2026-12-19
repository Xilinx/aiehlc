/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * U2 (host-free loop): can the shim uC pull its work from DDR? The uC copies a
 * DDR buffer into its shared data memory with its own DMA (MM2DM); the host
 * times go -> done and checks the bytes over MMIO.
 ******************************************************************************/
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include "uc_elf.h"
#include <stdio.h>

#define SH 0xD0000u

static double us_since(XTime t0) {
    XTime t1;
    XTime_GetTime(&t1);
    return 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND;
}

int main() {
    printf("=== U2: shim uC DMA, DDR -> shared data memory (host-free loop) ===\n");
    XAie_DevInst *dev = __Runtime_init_mesh_partition(0, EF_PART_START_COL, EF_PART_NUM_COLS);
    const int c = 2;
    const u64 sa = XAie_GetTileAddr(dev, 0, (u8)c);
    for (int i = 0; i < 8; i++)
        XAie_Write32(dev, sa + SH + 4 * i, 0);
    printf("U2 load rc %d wake rc %d\n", (int)XAie_LoadUcMem(dev, XAie_TileLoc((u8)c, 0), u2_uc_elf),
           (int)XAie_CoreUcWakeUp(dev, XAie_TileLoc((u8)c, 0)));
    u32 magic = 0;
    for (int i = 0; i < 100000 && magic != 0xC0FFEE03u; i++)
        XAie_Read32(dev, sa + SH, &magic);
    printf("U2 magic 0x%08x\n", (unsigned)magic);
    uint32_t *src = (uint32_t *)__Runtime_Alloc(16384);
    for (int i = 0; i < 4096; i++)
        src[i] = 0xA5000000u ^ ((uint32_t)i * 2654435761u);
    __Runtime_sync_for_dev(dev, src, 16384);
    const uint64_t pa = (uint64_t)(uintptr_t)src;
    const int sizes[3] = {64, 4096, 16384};
    u32 seq = 0;
    int allok = 1;
    for (int k = 0; k < 3; k++) {
        XAie_Write32(dev, sa + SH + 8, (u32)pa);
        XAie_Write32(dev, sa + SH + 12, (u32)(pa >> 32));
        XAie_Write32(dev, sa + SH + 16, (u32)sizes[k]);
        XTime t0;
        XTime_GetTime(&t0);
        XAie_Write32(dev, sa + SH + 20, ++seq);
        u32 done = 0;
        long spins = 0;
        while (done != seq && spins++ < 20000000L)
            XAie_Read32(dev, sa + SH + 24, &done);
        const double us = us_since(t0);
        u32 resp = 0;
        XAie_Read32(dev, sa + SH + 28, &resp);
        int bad = 0;
        for (int i = 0; i < sizes[k] / 4; i++) {
            u32 v = 0;
            XAie_Read32(dev, sa + SH + 0x1000 + 4 * i, &v);
            bad += v != src[i];
        }
        allok &= !bad && done == seq;
        printf("U2 %5d B: %.1f us (incl. host MMIO polling), response 0x%08x, %d of %d words differ%s\n", sizes[k], us,
               (unsigned)resp, bad, sizes[k] / 4, done == seq ? "" : "  TIMEOUT");
    }
    printf("U2 %s\n", allok ? "PASS" : "FAIL");
    return allok ? 0 : 1;
}
