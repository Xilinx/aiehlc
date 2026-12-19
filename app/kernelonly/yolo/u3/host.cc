/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * U3: register write / read cost to AIE array registers from the APU (A78, XAie_Write32 /
 * XAie_Read32 over the NoC) and from the shim microcontroller (stores / loads through its
 * ARRAY_AXI_MM window), both timed by the same clock: the shim tile's Timer_Low (0x340F8,
 * AIE clock). Targets: a shim BD word, a memtile data word, a near and a far core data-memory
 * word, and (APU only) the uC's shared data memory. uC firmware: uc_main.c.
 ******************************************************************************/
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include "uc_elf.h"
#include <stdio.h>

#define SH 0xD0000u      /* uC shared data memory, host view (uC 0x20000) */
#define TIMER_LOW 0x340F8u /* shim (PL module) Timer_Low */
#define N_UC 20000u
#define N_APU 2000u

static XAie_DevInst *dev;
static u64 g_sa;   /* the uC's shim tile */
static u32 g_seq;
static int g_c;    /* partition column of the uC */

static u32 tlo(void) {
    u32 v = 0;
    XAie_Read32(dev, g_sa + TIMER_LOW, &v);
    return v;
}
static u32 uc_win(int col, int row, u32 off) { // aie-rt uc_driver: absolute column
    return 0x80000000u + ((u32)(col + EF_PART_START_COL) << 25) + ((u32)row << 20) + off;
}

// APU: n accesses to tile (col,row) + off, timed by Timer_Low (one Timer_Low read subtracted)
static void apu(const char *what, int col, int row, u32 off) {
    const u64 a = XAie_GetTileAddr(dev, (u8)row, (u8)col) + off;
    const u32 r0 = tlo(), r1 = tlo(), rd = r1 - r0; // cost of the timer read itself
    u32 t0 = tlo();
    for (u32 i = 0; i < N_APU; i++)
        XAie_Write32(dev, a, i);
    u32 t1 = tlo();
    const double w = (double)(t1 - t0 - rd) / N_APU;
    u32 v = 0, sink = 0;
    t0 = tlo();
    for (u32 i = 0; i < N_APU; i++) {
        XAie_Read32(dev, a, &v);
        sink += v;
    }
    t1 = tlo();
    const double r = (double)(t1 - t0 - rd) / N_APU;
    printf("U3 APU %-26s write %7.1f cyc  read %7.1f cyc  (timer read %u cyc; last %u)\n", what, w, r, (unsigned)rd,
           (unsigned)v);
    (void)sink;
}

// uC: op on n accesses to its window address, timed on the uC by the same Timer_Low
static double uc_run(u32 target, u32 n, u32 op, u32 *tread) {
    XAie_Write32(dev, g_sa + SH + 12, target);
    XAie_Write32(dev, g_sa + SH + 16, n);
    XAie_Write32(dev, g_sa + SH + 20, op);
    XAie_Write32(dev, g_sa + SH + 24, uc_win(g_c, 0, TIMER_LOW));
    XAie_Write32(dev, g_sa + SH + 4, ++g_seq);
    u32 done = 0;
    for (long i = 0; done != g_seq && i < 20000000L; i++)
        XAie_Read32(dev, g_sa + SH + 8, &done);
    if (done != g_seq)
        return -1;
    u32 t0 = 0, t1 = 0;
    XAie_Read32(dev, g_sa + SH + 32, &t0);
    XAie_Read32(dev, g_sa + SH + 36, &t1);
    XAie_Read32(dev, g_sa + SH + 44, tread);
    return (double)(t1 - t0) / n;
}
static void uc(const char *what, u32 target) {
    u32 tr = 0;
    const double w = uc_run(target, N_UC, 0, &tr), r = uc_run(target, N_UC, 1, &tr),
                 wr = uc_run(target, N_UC, 2, &tr), wc = uc_run(target, N_UC, 3, &tr);
    printf("U3 uC  %-26s store %6.1f cyc (issue)  %6.1f (+ final read-back)  load %6.1f cyc  store+load %6.1f "
           "(timer read %u cyc)\n",
           what, w, wc, r, wr, (unsigned)tr);
}

int main() {
    printf("=== U3: register write / read cost, APU vs shim uC, timed by shim Timer_Low (AIE clock) ===\n");
    dev = __Runtime_init_mesh_partition(0, EF_PART_START_COL, EF_PART_NUM_COLS);
    g_c = 2;
    g_sa = XAie_GetTileAddr(dev, 0, (u8)g_c);
    for (int i = 0; i < 16; i++)
        XAie_Write32(dev, g_sa + SH + 4 * i, 0);
    printf("U3 uC in shim col %d (absolute %d): load rc %d wake rc %d\n", g_c, g_c + EF_PART_START_COL,
           (int)XAie_LoadUcMem(dev, XAie_TileLoc((u8)g_c, 0), u3_uc_elf),
           (int)XAie_CoreUcWakeUp(dev, XAie_TileLoc((u8)g_c, 0)));
    u32 magic = 0;
    for (int i = 0; i < 100000 && magic != 0xC0FFEE03u; i++)
        XAie_Read32(dev, g_sa + SH, &magic);
    printf("U3 magic 0x%08x\n", (unsigned)magic);
    // AIE clock vs the APU's XTime, so cycles convert to ns
    XTime x0, x1;
    const u32 c0 = tlo();
    XTime_GetTime(&x0);
    do
        XTime_GetTime(&x1);
    while ((double)(x1 - x0) / COUNTS_PER_SECOND < 0.002);
    const u32 c1 = tlo();
    const double mhz = (double)(c1 - c0) / (1e6 * (double)(x1 - x0) / COUNTS_PER_SECOND);
    printf("U3 Timer_Low clock: %.1f MHz (1 cycle = %.3f ns)\n", mhz, 1e3 / mhz);
    const int fc = 4; // a far column (partition-relative) for the distance effect
    apu("shim BD15 word0 (own col)", g_c, 0, 0x92D0u);
    apu("memtile data 0x40000", g_c, 1, 0x40000u);
    apu("core DM 0x8000 (row 3)", g_c, 3, 0x8000u);
    apu("core DM 0x8000 (far c4 r6)", fc, 6, 0x8000u);
    apu("uC shared DM (shim 0xD0100)", g_c, 0, SH + 0x100u);
    uc("shim BD15 word0 (own col)", uc_win(g_c, 0, 0x92D0u));
    uc("memtile data 0x40000", uc_win(g_c, 1, 0x40000u));
    uc("core DM 0x8000 (row 3)", uc_win(g_c, 3, 0x8000u));
    uc("core DM 0x8000 (far c4 r6)", uc_win(fc, 6, 0x8000u));
    uc("own shared DM (local 0x20100)", 0x20100u);
    printf("U3 DONE\n");
    return 0;
}
