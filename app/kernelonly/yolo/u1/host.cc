/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * U1 (host-free loop, H1 gate): time N uC stores to array registers through the
 * uC's ARRAY_AXI_MM window (uC address 0x80000000 + tile address), against the
 * A78's own MMIO writes to the same register. Target: a word of the memtile
 * data memory in the uC's column (row 1, offset 0x40000); the window's column
 * base (partition-relative vs absolute) is found by reading the word back.
 ******************************************************************************/
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include "uc_elf.h"
#include <stdio.h>

#define SH 0xD0000u
#define N 100000u

static double us_since(XTime t0) {
    XTime t1;
    XTime_GetTime(&t1);
    return 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND;
}

int main() {
    printf("=== U1: shim uC store cost to array registers (host-free loop H1 gate) ===\n");
    XAie_DevInst *dev = __Runtime_init_mesh_partition(0, EF_PART_START_COL, EF_PART_NUM_COLS);
    const int c = 2; // a partition column whose uC ran in U0
    const u64 sa = XAie_GetTileAddr(dev, 0, (u8)c), ma = XAie_GetTileAddr(dev, 1, (u8)c);
    for (int i = 0; i < 6; i++)
        XAie_Write32(dev, sa + SH + 4 * i, 0);
    printf("U1 load rc %d wake rc %d\n", (int)XAie_LoadUcMem(dev, XAie_TileLoc((u8)c, 0), u1_uc_elf),
           (int)XAie_CoreUcWakeUp(dev, XAie_TileLoc((u8)c, 0)));
    u32 magic = 0;
    for (int i = 0; i < 100000 && magic != 0xC0FFEE02u; i++)
        XAie_Read32(dev, sa + SH, &magic);
    printf("U1 magic 0x%08x\n", (unsigned)magic);
    const u32 off = 0x40000u; // memtile data memory word (host and tile view: own DM 0x0..0x7FFFF)
    // tile-address candidates in the uC's window: partition-relative and absolute column
    const u32 rel = ((u32)c << 25) | (1u << 20) | off, absl = ((u32)(c + EF_PART_START_COL) << 25) | (1u << 20) | off;
    const u32 cand[2] = {rel, absl};
    const char *const cname[2] = {"partition-relative", "absolute"};
    u32 seq = 0;
    for (int k = 0; k < 2; k++) {
        XAie_Write32(dev, ma + off, 0xDEADBEEFu);
        XAie_Write32(dev, sa + SH + 8, 0x80000000u + cand[k]);
        XAie_Write32(dev, sa + SH + 12, N);
        XTime t0;
        XTime_GetTime(&t0);
        XAie_Write32(dev, sa + SH + 16, ++seq);
        u32 done = 0;
        long spins = 0;
        while (done != seq && spins++ < 50000000L)
            XAie_Read32(dev, sa + SH + 20, &done);
        const double us = us_since(t0);
        u32 v = 0;
        XAie_Read32(dev, ma + off, &v);
        printf("U1 %-18s window 0x%08x: %u stores in %.1f us = %.1f ns each; memtile word now 0x%08x (%s)%s\n",
               cname[k], (unsigned)(0x80000000u + cand[k]), N, us, 1e3 * us / N, (unsigned)v,
               v == N - 1 ? "HIT" : "not this mapping", done == seq ? "" : "  TIMEOUT");
    }
    // the A78's own MMIO to the same register, for comparison
    XTime t0;
    XTime_GetTime(&t0);
    for (u32 i = 0; i < 10000; i++)
        XAie_Write32(dev, ma + off, i);
    printf("U1 A78 MMIO: 10000 writes in %.1f us = %.1f ns each\n", us_since(t0), 1e3 * us_since(t0) / 10000);
    printf("U1 DONE\n");
    return 0;
}
