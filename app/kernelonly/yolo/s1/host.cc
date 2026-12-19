/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * S1 host (yolo26m_dataflow_engine.md): core A = (rel col 1, row 3), core B =
 * (rel col 2, row 3), B east of A. The host loads both, writes each one's
 * weights / LUT / role, sets A's and B's locks, programs A's input ring (S2MM
 * ch0, 4 BDs) and B's output ring (MM2S ch0, 2 BDs), connects two circuits
 *   in   shim (1,0) MM2S ch0 -> SOUTH3 -> NORTH0 up col 1 -> core A DMA S2MM 0
 *   out  core B DMA MM2S 0 -> SOUTH1 down col 2 -> shim (2,0) SOUTH1 -> S2MM ch0
 * then streams the 162 bordered input rows in and the 160 output rows out, and
 * checks them against yolo_quant.run_int's golden. Between the two layers there
 * is no DMA and no host: B reads A's rows through its west window.
 ******************************************************************************/
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include "s1_data.h"
#include "s1_layout.h"
#include <stdio.h>
#include <string.h>

#define STEP(s) (printf("S1 step: %s\n", s), fflush(stdout))

extern unsigned char _binary_kernel_s1_start[];

#define S1H_NCB (S1_C / 8)
#define S1H_ROWB (S1H_NCB * S1_WST * 8)
#define S1H_OUTB (S1H_NCB * S1_W * 8)
#define S1H_IN_BYTES ((S1_H + 2) * S1H_ROWB)
#define S1H_OUT_BYTES (S1_H * S1H_OUTB)
#define S1H_PASSB (128 + 9 * S1H_NCB * 128)

static XAie_LocType at(int c, int row) { return XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), (uint8_t)row); }
static u32 dm(u32 addr) { return addr - 0x70000u; }
static double us_since(XTime t0) {
    XTime t1;
    XTime_GetTime(&t1);
    return 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND;
}

// a core-tile BD (as probe f0): ring slot, acquire lock acq (-1), release lock rel (+1)
static void core_bd(XAie_DevInst *dev, XAie_LocType t, int bd, u32 addr, int len, int next, int acq, int rel) {
    XAie_DmaDesc d;
    XAie_DmaDescInit(dev, &d, t);
    if (XAie_DmaSetAddrLen(&d, dm(addr), (u32)len) != XAIE_OK)
        printf("S1 core_bd (%u,%u) bd %d addr 0x%x len %d rejected\n", t.Col, t.Row, bd, dm(addr), len);
    XAie_DmaSetLock(&d, XAie_LockInit((uint8_t)acq, -1), XAie_LockInit((uint8_t)rel, 1));
    XAie_DmaSetNextBd(&d, (u16)next, XAIE_ENABLE);
    XAie_DmaEnableBd(&d);
    XAie_DmaWriteBd(dev, &d, t, (u16)bd);
}

// a contiguous shim transfer of n rows of rb bytes as 2 dims of half rows (a dim wraps at
// 1023 words), as probe d3 does
static struct_ioevent shim_io(XAie_DevInst *dev, XAie_LocType t, void *buf, int rows, int rb, XAie_DmaDirection dir) {
    const int hb = rb / 2;
    XAie_DmaDesc d = __Runtime_dma_bd_config_multidim_ooo(dev, t, buf, 0, rows * rb, -1, 0, 0, -1, 0, -1, 0, -1, 2, 4,
                                                          hb / 4, hb, 2 * rows, 0, 0, 0, 0);
    return __Runtime_startio(dev, __Runtime_dma_createio_4(t, d, 0, 0, dir), 0, 1);
}

static void routes(XAie_DevInst *dev) {
    XAie_EnableShimDmaToAieStrmPort(dev, at(0, 0), 3);
    XAie_StrmConnCctEnable(dev, at(0, 0), SOUTH, 3, NORTH, 0);
    XAie_StrmConnCctEnable(dev, at(0, 1), SOUTH, 0, NORTH, 0);
    XAie_StrmConnCctEnable(dev, at(0, 2), SOUTH, 0, NORTH, 0);
    XAie_StrmConnCctEnable(dev, at(0, 3), SOUTH, 0, DMA, 0);
    XAie_StrmConnCctEnable(dev, at(1, 3), DMA, 0, SOUTH, 1);
    XAie_StrmConnCctEnable(dev, at(1, 2), NORTH, 1, SOUTH, 1);
    XAie_StrmConnCctEnable(dev, at(1, 1), NORTH, 1, SOUTH, 1);
    XAie_StrmConnCctEnable(dev, at(1, 0), NORTH, 1, SOUTH, 1);
    XAie_EnableAieToShimDmaStrmPort(dev, at(1, 0), 1);
}

static void setup_core(XAie_DevInst *dev, XAie_LocType t, int role, const int8_t *w, const int8_t *lut) {
    XAie_DataMemBlockWrite(dev, t, dm(S1_WGT), w, 2 * S1H_PASSB);
    XAie_DataMemBlockWrite(dev, t, dm(S1_LUTRAW), lut, 256);
    XAie_DataMemWrWord(dev, t, dm(S1_HDR), (u32)role);
    XAie_DataMemWrWord(dev, t, dm(S1_HDR) + 4, 0);
}

int main() {
    printf("=== S1: two yolo26m 3x3 layers on neighbouring cores, rows in shared memory ===\n");
    XAie_DevInst *dev = __Runtime_init_mesh_partition(0, EF_PART_START_COL, EF_PART_NUM_COLS);
    XAie_LocType cores[2] = {at(0, 3), at(1, 3)};
    STEP("partition up");
    __Runtime_set_kernel_elf(_binary_kernel_s1_start);
    struct_kernel_group kg = __Runtime_load_kernel_group_nt(dev, cores, 2);
    STEP("kernels loaded");
    setup_core(dev, cores[0], 0, s1_wa, s1_luta);
    setup_core(dev, cores[1], 1, s1_wb, s1_lutb);
    STEP("core memory written");
    XAie_LockSetValue(dev, cores[0], XAie_LockInit(S1_LK_IN_EMPTY, S1_NIN));
    XAie_LockSetValue(dev, cores[0], XAie_LockInit(S1_LK_IN_FULL, 0));
    XAie_LockSetValue(dev, cores[0], XAie_LockInit(S1_LK_OUT_EMPTY, S1_NOUT));
    XAie_LockSetValue(dev, cores[0], XAie_LockInit(S1_LK_OUT_FULL, 0));
    XAie_LockSetValue(dev, cores[1], XAie_LockInit(S1_LK_O_EMPTY, S1_NO));
    XAie_LockSetValue(dev, cores[1], XAie_LockInit(S1_LK_O_FULL, 0));
    for (int b = 0; b < S1_NIN; b++) // A: input ring, BD b = slot b, the last one back to 0
        core_bd(dev, cores[0], b, S1_IN + b * S1H_ROWB, S1H_ROWB, (b + 1) % S1_NIN, S1_LK_IN_EMPTY, S1_LK_IN_FULL);
    XAie_DmaChannelSetStartQueue(dev, cores[0], 0, DMA_S2MM, 0, 1, 0);
    XAie_DmaChannelEnable(dev, cores[0], 0, DMA_S2MM);
    for (int b = 0; b < S1_NO; b++) // B: output ring
        core_bd(dev, cores[1], b, S1_O + b * S1H_OUTB, S1H_OUTB, (b + 1) % S1_NO, S1_LK_O_FULL, S1_LK_O_EMPTY);
    XAie_DmaChannelSetStartQueue(dev, cores[1], 0, DMA_MM2S, 0, 1, 0);
    XAie_DmaChannelEnable(dev, cores[1], 0, DMA_MM2S);
    STEP("core DMAs armed");
    routes(dev);
    STEP("routes set");
    int8_t *in = (int8_t *)__Runtime_Alloc(S1H_IN_BYTES);
    int8_t *out = (int8_t *)__Runtime_Alloc(S1H_OUT_BYTES);
    if (!in || !out) {
        printf("S1 FAIL: out of heap\n");
        return 1;
    }
    STEP("allocated");
    memcpy(in, s1_in, S1H_IN_BYTES);
    memset(out, 0x5A, S1H_OUT_BYTES);
    STEP("copied");
    __Runtime_sync_for_dev(dev, in, S1H_IN_BYTES);
    __Runtime_sync_for_dev(dev, out, S1H_OUT_BYTES);
    STEP("synced");
    struct_ioevent eout = shim_io(dev, at(1, 0), out, S1_H, S1H_OUTB, DMA_S2MM);
    STEP("output armed");
    __Runtime_launch_kernel_group(dev, kg);
    XTime t0;
    XTime_GetTime(&t0);
    shim_io(dev, at(0, 0), in, S1_H + 2, S1H_ROWB, DMA_MM2S);
    STEP("input started");
    __Runtime_wait_io(dev, eout);
    const double us = us_since(t0);
    u32 st[2][8] = {{0}};
    for (int c = 0; c < 2; c++)
        for (int i = 0; i < 8; i++)
            XAie_DataMemRdWord(dev, cores[c], dm(S1_HDR) + 4 * i, &st[c][i]);
    __Runtime_sync_for_cpu(dev, out, S1H_OUT_BYTES);
    long bad = 0, first = -1;
    for (long i = 0; i < S1H_OUT_BYTES; i++)
        if (out[i] != s1_gold[i] && bad++ == 0)
            first = i;
    if (first >= 0) { // [row][cb][px][8]
        const long row = first / S1H_OUTB, r = first % S1H_OUTB;
        printf("S1 first mismatch: row %ld cb %ld px %ld lane %ld: got %d want %d\n", row, r / (S1_W * 8),
               (r % (S1_W * 8)) / 8, r % 8, out[first], s1_gold[first]);
    }
    const double macs = 2.0 * S1_H * S1_W * S1_C * S1_C * 9;
    for (int c = 0; c < 2; c++)
        printf("S1 core %c: magic %s, %u cycles total, %u busy (%.1f %% of total; %.1f cycles per output row)\n",
               "AB"[c], st[c][1] == S1_MAGIC ? "ok" : "MISSING", st[c][2], st[c][3],
               st[c][2] ? 100.0 * st[c][3] / st[c][2] : 0.0, st[c][3] / (double)S1_H);
    printf("S1 core A per row: conv+requant %.0f, LUT %.0f cycles (ideal MAC %d)\n", st[0][4] / (double)S1_H,
           st[0][5] / (double)S1_H, S1_W * S1_C * S1_C * 9 / 512);
    printf("S1 wall %.1f us for 2 layers x 160 rows; %.1f %% of 2 cores' 512 MAC/cycle peak\n", us,
           100.0 * macs / (us * 998.0) / (2 * 512));
    printf("S1 %s: %ld of %d output bytes differ\n", bad ? "FAIL" : "PASS", bad, S1H_OUT_BYTES);
    return bad ? 1 : 0;
}
