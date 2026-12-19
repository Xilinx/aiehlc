/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * S3a host (yolo26m_dataflow_engine.md): cores (rel col 1..4, row 3) run the four
 * layers of s3a_layout.h. Circuits:
 *   in   shim (1,0) MM2S ch0 -> SOUTH3 -> NORTH0 up col 1 -> core 0 DMA S2MM 0
 *   out  core 3 DMA MM2S 0 -> SOUTH1 down col 4 -> shim (4,0) SOUTH1 -> S2MM ch0
 * Between the layers: shared memory only. Checks the output against yolo_quant.run_int.
 ******************************************************************************/
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include "s3a_data.h"
#include "s3a_layout.h"
#include <stdio.h>
#include <string.h>

extern unsigned char _binary_kernel_s3a_start[];

#define S3H_IN_BYTES ((S3_H + 2) * S3_ROWB)
#define S3H_OUT_BYTES (S3_H * S3_OUTB)
#define S3H_PASSB (128 + 9 * (S3_C / 8) * 128)

static XAie_LocType at(int c, int row) { return XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), (uint8_t)row); }
static u32 dm(u32 addr) { return addr - 0x70000u; }
static double us_since(XTime t0) {
    XTime t1;
    XTime_GetTime(&t1);
    return 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND;
}

static void core_bd(XAie_DevInst *dev, XAie_LocType t, int bd, u32 addr, int len, int next, int acq, int rel) {
    XAie_DmaDesc d;
    XAie_DmaDescInit(dev, &d, t);
    if (XAie_DmaSetAddrLen(&d, dm(addr), (u32)len) != XAIE_OK)
        printf("S3 core_bd (%u,%u) bd %d addr 0x%x len %d rejected\n", t.Col, t.Row, bd, dm(addr), len);
    XAie_DmaSetLock(&d, XAie_LockInit((uint8_t)acq, -1), XAie_LockInit((uint8_t)rel, 1));
    XAie_DmaSetNextBd(&d, (u16)next, XAIE_ENABLE);
    XAie_DmaEnableBd(&d);
    XAie_DmaWriteBd(dev, &d, t, (u16)bd);
}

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
    XAie_StrmConnCctEnable(dev, at(3, 3), DMA, 0, SOUTH, 1);
    XAie_StrmConnCctEnable(dev, at(3, 2), NORTH, 1, SOUTH, 1);
    XAie_StrmConnCctEnable(dev, at(3, 1), NORTH, 1, SOUTH, 1);
    XAie_StrmConnCctEnable(dev, at(3, 0), NORTH, 1, SOUTH, 1);
    XAie_EnableAieToShimDmaStrmPort(dev, at(3, 0), 1);
}

int main() {
    printf("=== S3a: four yolo26m 3x3 layers on a mesh row, rows in shared memory ===\n");
    XAie_DevInst *dev = __Runtime_init_mesh_partition(0, EF_PART_START_COL, EF_PART_NUM_COLS);
    XAie_LocType cores[4];
    for (int c = 0; c < 4; c++)
        cores[c] = at(c, 3);
    __Runtime_set_kernel_elf(_binary_kernel_s3a_start);
    struct_kernel_group kg = __Runtime_load_kernel_group_nt(dev, cores, 4);
    const int8_t *w[4] = {s3_w0, s3_w1, s3_w2, s3_w3}, *lut[4] = {s3_lut0, s3_lut1, s3_lut2, s3_lut3};
    for (int c = 0; c < 4; c++) {
        XAie_DataMemBlockWrite(dev, cores[c], dm(S3_WGT), w[c], 2 * S3H_PASSB);
        XAie_DataMemBlockWrite(dev, cores[c], dm(S3_LUTRAW), lut[c], 256);
        XAie_DataMemWrWord(dev, cores[c], dm(S3_HDR), (u32)c);
        XAie_DataMemWrWord(dev, cores[c], dm(S3_HDR) + 4, 0);
    }
    XAie_LockSetValue(dev, cores[0], XAie_LockInit(S3_LK_IN_EMPTY, S3_NIN));
    XAie_LockSetValue(dev, cores[0], XAie_LockInit(S3_LK_IN_FULL, 0));
    for (int c = 0; c < 3; c++) {
        XAie_LockSetValue(dev, cores[c], XAie_LockInit(S3_LK_OUT_EMPTY, S3_NOUT));
        XAie_LockSetValue(dev, cores[c], XAie_LockInit(S3_LK_OUT_FULL, 0));
    }
    XAie_LockSetValue(dev, cores[3], XAie_LockInit(S3_LK_O_EMPTY, S3_NO));
    XAie_LockSetValue(dev, cores[3], XAie_LockInit(S3_LK_O_FULL, 0));
    for (int b = 0; b < S3_NIN; b++)
        core_bd(dev, cores[0], b, S3_IN + b * S3_ROWB, S3_ROWB, (b + 1) % S3_NIN, S3_LK_IN_EMPTY, S3_LK_IN_FULL);
    XAie_DmaChannelSetStartQueue(dev, cores[0], 0, DMA_S2MM, 0, 1, 0);
    XAie_DmaChannelEnable(dev, cores[0], 0, DMA_S2MM);
    for (int b = 0; b < S3_NO; b++)
        core_bd(dev, cores[3], b, S3_O + b * S3_OUTB, S3_OUTB, (b + 1) % S3_NO, S3_LK_O_FULL, S3_LK_O_EMPTY);
    XAie_DmaChannelSetStartQueue(dev, cores[3], 0, DMA_MM2S, 0, 1, 0);
    XAie_DmaChannelEnable(dev, cores[3], 0, DMA_MM2S);
    routes(dev);
    int8_t *in = (int8_t *)__Runtime_Alloc(S3H_IN_BYTES);
    int8_t *out = (int8_t *)__Runtime_Alloc(S3H_OUT_BYTES);
    if (!in || !out) {
        printf("S3 FAIL: out of heap\n");
        return 1;
    }
    memcpy(in, s3_in, S3H_IN_BYTES);
    memset(out, 0x5A, S3H_OUT_BYTES);
    __Runtime_sync_for_dev(dev, in, S3H_IN_BYTES);
    __Runtime_sync_for_dev(dev, out, S3H_OUT_BYTES);
    struct_ioevent eout = shim_io(dev, at(3, 0), out, S3_H, S3_OUTB, DMA_S2MM);
    __Runtime_launch_kernel_group(dev, kg);
    XTime t0;
    XTime_GetTime(&t0);
    shim_io(dev, at(0, 0), in, S3_H + 2, S3_ROWB, DMA_MM2S);
    __Runtime_wait_io(dev, eout);
    const double us = us_since(t0);
    u32 st[4][6] = {{0}};
    for (int c = 0; c < 4; c++)
        for (int i = 0; i < 6; i++)
            XAie_DataMemRdWord(dev, cores[c], dm(S3_HDR) + 4 * i, &st[c][i]);
    __Runtime_sync_for_cpu(dev, out, S3H_OUT_BYTES);
    long bad = 0, first = -1;
    for (long i = 0; i < S3H_OUT_BYTES; i++)
        if (out[i] != s3_gold[i] && bad++ == 0)
            first = i;
    if (first >= 0) {
        const long row = first / S3_OUTB, r = first % S3_OUTB;
        printf("S3 first mismatch: row %ld cb %ld px %ld lane %ld: got %d want %d\n", row, r / (S3_W * 8),
               (r % (S3_W * 8)) / 8, r % 8, out[first], s3_gold[first]);
    }
    for (int c = 0; c < 4; c++)
        printf("S3 core %d: magic %s, %u cycles total, busy %u (conv %u, post %u) = %.0f cycles per row\n", c,
               st[c][1] == S3_MAGIC ? "ok" : "MISSING", st[c][2], st[c][3], st[c][4], st[c][5], st[c][3] / (double)S3_H);
    const double macs = 4.0 * S3_H * S3_W * S3_C * S3_C * 9;
    printf("S3 wall %.1f us for 4 layers x 160 rows; %.1f %% of 4 cores' 512 MAC/cycle peak\n", us,
           100.0 * macs / (us * 998.0) / (4 * 512));
    printf("S3 %s: %ld of %d output bytes differ\n", bad ? "FAIL" : "PASS", bad, S3H_OUT_BYTES);
    return bad ? 1 : 0;
}
