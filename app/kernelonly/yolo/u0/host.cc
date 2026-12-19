/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * U0 (host-free layer loop, milestone H0): load a MicroBlaze program into the
 * AIE2PS shim microcontroller (uC) of each partition column, wake it, and read
 * back its magic word and loop counter from the uC module's shared data memory
 * (host offset 0xD0000 of the shim tile). uc_elf.h is uc_main.c + uc_start.S
 * built with Vitis gnu/microblaze mb-gcc (see uc.ld for the memory map).
 ******************************************************************************/
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include "uc_elf.h"
#include <stdio.h>

#define UC_SHARED 0xD0000u

static double us_since(XTime t0) {
    XTime t1;
    XTime_GetTime(&t1);
    return 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND;
}

int main() {
    printf("=== U0: AIE2PS shim microcontroller hello (host-free loop H0) ===\n");
    XAie_DevInst *dev = __Runtime_init_mesh_partition(0, EF_PART_START_COL, EF_PART_NUM_COLS);
    int ok = 0;
    for (int c = 0; c < EF_PART_NUM_COLS; c++) {
        XAie_LocType s = XAie_TileLoc((uint8_t)c, 0);
        const u64 ta = XAie_GetTileAddr(dev, 0, (u8)c);
        XAie_Write32(dev, ta + UC_SHARED, 0);
        XAie_Write32(dev, ta + UC_SHARED + 4, 0);
        AieRC rl = XAie_LoadUcMem(dev, s, u0_uc_elf);
        AieRC rw = rl == XAIE_OK ? XAie_CoreUcWakeUp(dev, s) : rl;
        XTime t0;
        XTime_GetTime(&t0);
        u32 magic = 0, n0 = 0, n1 = 0;
        for (int i = 0; i < 100000 && magic != 0xC0FFEE01u; i++)
            XAie_Read32(dev, ta + UC_SHARED, &magic);
        XAie_Read32(dev, ta + UC_SHARED + 4, &n0);
        XTime_GetTime(&t0);
        while (us_since(t0) < 1000.0) {
        }
        const double dt = us_since(t0);
        XAie_Read32(dev, ta + UC_SHARED + 4, &n1);
        printf("U0 col %d: load rc %d wake rc %d magic 0x%08x counter %u -> %u in %.0f us (%.1f M iter/s)\n", c,
               (int)rl, (int)rw, (unsigned)magic, (unsigned)n0, (unsigned)n1, dt, (n1 - n0) / dt);
        ok |= magic == 0xC0FFEE01u;
    }
    printf("U0 %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
