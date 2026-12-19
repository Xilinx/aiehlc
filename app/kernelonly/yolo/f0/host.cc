/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * F0 (fused-engine milestone M1): memtile <-> core stream bandwidth with one
 * circuit per core (routing.cc), all cores of 1 or 4 columns at once:
 *   up    memtile (c,2) MM2S ch i -> core (c,3+i) S2MM   (core sinks, no locks)
 *   down  core MM2S -> memtile (c,2) S2MM ch i           (core sources, no locks)
 *   loop  up + down together, the core DMA hands each 16 KB buffer from S2MM
 *         to MM2S through locks (ping / pong): what a fused layer needs
 * No core program runs (the kernel spins); every transfer is a finite task.
 ******************************************************************************/
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include <stdio.h>

#define TOTAL (4L << 20) /* bytes per core and direction */
#define MT_SRC 0x80000u  /* memtile own memory: source 256 KB, sink 256 KB */
#define MT_DST 0xC0000u
#define MT_LEN (256u << 10)
#define CBUF 16384u /* core ping / pong buffers at DMA address 0x2000, 0x6000 */
#define CPING 0x2000u
#define CPONG 0x6000u

static double us_since(XTime t0) {
    XTime t1;
    XTime_GetTime(&t1);
    return 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND;
}
static XAie_LocType mt(int c) { return XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), 2); }
static XAie_LocType core(int c, int i) {
    return XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), (uint8_t)(EF_FIRST_ROW + i));
}

static void bd(XAie_DevInst *dev, XAie_LocType t, int id, uint32_t addr, uint32_t len, int next, int acq, int rel) {
    XAie_DmaDesc d;
    XAie_DmaDescInit(dev, &d, t);
    XAie_DmaSetAddrLen(&d, addr, len);
    if (acq >= 0)
        XAie_DmaSetLock(&d, XAie_LockInit((uint8_t)acq, -1), XAie_LockInit((uint8_t)rel, 1));
    if (next >= 0)
        XAie_DmaSetNextBd(&d, (u16)next, XAIE_ENABLE);
    XAie_DmaEnableBd(&d);
    XAie_DmaWriteBd(dev, &d, t, (u16)id);
}

// memtile channel i of column c: MM2S (up) and / or S2MM (down), TOTAL bytes
// as MT_LEN uses. Even channels own BDs 0..23, odd 24..47.
static void arm_mt(XAie_DevInst *dev, int c, int i, int up, int down) {
    const int b0 = (i & 1) ? 24 + 2 * i : 2 * i;
    if (up) {
        bd(dev, mt(c), b0, MT_SRC, MT_LEN, -1, -1, -1);
        XAie_DmaChannelSetStartQueue(dev, mt(c), (u8)i, DMA_MM2S, (u8)b0, (u32)(TOTAL / MT_LEN), 0);
        XAie_DmaChannelEnable(dev, mt(c), (u8)i, DMA_MM2S);
    }
    if (down) {
        bd(dev, mt(c), b0 + 1, MT_DST, MT_LEN, -1, -1, -1);
        XAie_DmaChannelSetStartQueue(dev, mt(c), (u8)i, DMA_S2MM, (u8)(b0 + 1), (u32)(TOTAL / MT_LEN), 0);
        XAie_DmaChannelEnable(dev, mt(c), (u8)i, DMA_S2MM);
    }
}

// core (c,i): S2MM BD 0/1 into ping/pong, MM2S BD 2/3 from them; with locks
// (loop) lock 0/1 = ping empty/full, 2/3 = pong empty/full
static void arm_core(XAie_DevInst *dev, int c, int i, int up, int down, int loop) {
    const XAie_LocType t = core(c, i);
    if (loop) {
        XAie_LockSetValue(dev, t, XAie_LockInit(0, 1));
        XAie_LockSetValue(dev, t, XAie_LockInit(1, 0));
        XAie_LockSetValue(dev, t, XAie_LockInit(2, 1));
        XAie_LockSetValue(dev, t, XAie_LockInit(3, 0));
    }
    const u32 reps = (u32)(TOTAL / (2 * CBUF));
    if (up) {
        bd(dev, t, 0, CPING, CBUF, 1, loop ? 0 : -1, loop ? 1 : -1);
        bd(dev, t, 1, CPONG, CBUF, -1, loop ? 2 : -1, loop ? 3 : -1);
        XAie_DmaChannelSetStartQueue(dev, t, 0, DMA_S2MM, 0, reps, 0);
        XAie_DmaChannelEnable(dev, t, 0, DMA_S2MM);
    }
    if (down) {
        bd(dev, t, 2, CPING, CBUF, 3, loop ? 1 : -1, loop ? 0 : -1);
        bd(dev, t, 3, CPONG, CBUF, -1, loop ? 3 : -1, loop ? 2 : -1);
        XAie_DmaChannelSetStartQueue(dev, t, 0, DMA_MM2S, 2, reps, 0);
        XAie_DmaChannelEnable(dev, t, 0, DMA_MM2S);
    }
}

static int busy(XAie_DevInst *dev, XAie_LocType t, int ch, XAie_DmaDirection dir) {
    u8 n = 0;
    XAie_DmaGetPendingBdCount(dev, t, (u8)ch, dir, &n);
    return n;
}

static void run(XAie_DevInst *dev, const char *what, int ncols, int up, int down, int loop) {
    for (int c = 0; c < ncols; c++)
        for (int i = 0; i < 4; i++)
            arm_core(dev, c, i, up, down, loop);
    XTime t0;
    XTime_GetTime(&t0);
    for (int c = 0; c < ncols; c++)
        for (int i = 0; i < 4; i++)
            arm_mt(dev, c, i, up, down);
    long spins = 0;
    for (int done = 0; !done && spins < 20000000L; spins++) {
        done = 1;
        for (int c = 0; c < ncols && done; c++)
            for (int i = 0; i < 4 && done; i++)
                if ((up && busy(dev, mt(c), i, DMA_MM2S)) || (down && busy(dev, mt(c), i, DMA_S2MM)) ||
                    (up && busy(dev, core(c, i), 0, DMA_S2MM)))
                    done = 0;
    }
    const double us = us_since(t0);
    const double per_core = TOTAL / us / 1e3; // GB/s per core per direction
    printf("F0 %-5s %d col x 4 cores: %8.1f us -> %.2f GB/s per core per direction, %.2f GB/s total%s\n", what, ncols,
           us, per_core, per_core * 4 * ncols * ((up && down) ? 2 : 1), spins >= 20000000L ? "  TIMEOUT" : "");
    for (int c = 0; c < ncols; c++)
        for (int i = 0; i < 4; i++) {
            XAie_DmaChannelReset(dev, core(c, i), 0, DMA_S2MM, DMA_CHANNEL_RESET);
            XAie_DmaChannelReset(dev, core(c, i), 0, DMA_S2MM, DMA_CHANNEL_UNRESET);
            XAie_DmaChannelReset(dev, core(c, i), 0, DMA_MM2S, DMA_CHANNEL_RESET);
            XAie_DmaChannelReset(dev, core(c, i), 0, DMA_MM2S, DMA_CHANNEL_UNRESET);
        }
}

int main() {
    printf("=== F0: memtile <-> core per-core stream bandwidth (fused-engine M1) ===\n");
    XAie_DevInst *dev = __Runtime_init_mesh_partition(0, EF_PART_START_COL, EF_PART_NUM_COLS);
    for (int ncols = 1; ncols <= 4; ncols += 3) {
        run(dev, "up", ncols, 1, 0, 0);
        run(dev, "down", ncols, 0, 1, 0);
        run(dev, "loop", ncols, 1, 1, 1);
    }
    printf("F0 DONE\n");
    return 0;
}
