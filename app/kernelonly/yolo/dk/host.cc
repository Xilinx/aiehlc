/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * dk host (yolo26m_dataflow_engine.md): loads the program dk/gen_dk.py generated
 * (dk_prog.h) -- per core the arena blobs (LUT tables, weights, zero rows) and the
 * dk_desc, lock initial values, core BDs and stream circuits -- launches the cores,
 * streams the input rows in and the output rows out through the shim channels in dkp_ios,
 * and checks them against yolo_quant.run_int's golden.
 ******************************************************************************/
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include "dk_desc.h"
#include "dk_prog.h"
#include <stdio.h>
#include <string.h>

extern unsigned char _binary_kernel_dk_start[];

static u32 dm(u32 addr) { return addr - 0x70000u; }
static double us_since(XTime t0) {
    XTime t1;
    XTime_GetTime(&t1);
    return 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND;
}
static StrmSwPortType port(const char *s) {
    return !strcmp(s, "SOUTH") ? SOUTH : !strcmp(s, "NORTH") ? NORTH : !strcmp(s, "EAST") ? EAST : !strcmp(s, "WEST") ? WEST : DMA;
}

static struct_ioevent shim_io(XAie_DevInst *dev, const dkp_io *io, int8_t *buf, int bd) {
    const XAie_LocType t = XAie_TileLoc((uint8_t)io->col, 0);
    XAie_DmaDesc d = __Runtime_dma_bd_config_multidim_ooo(dev, t, buf + io->off, bd, (int32_t)io->len, -1, 0, 0, -1, 0,
                                                          -1, 0, -1, io->ndim, io->stride[0], io->wrap[0],
                                                          io->stride[1], io->wrap[1], io->stride[2], io->wrap[2], 0, 0);
    return __Runtime_startio(dev, __Runtime_dma_createio_4(t, d, io->ch, bd, io->s2mm ? DMA_S2MM : DMA_MM2S), bd, 1);
}

// memtile rings: lock inits, BDs (multi-dim + iteration over the ring's slots), channel starts
static void memtiles(XAie_DevInst *dev) {
    for (int i = 0; i < DKP_NMTLOCK; i++) {
        const dkp_mtlock *l = &dkp_mtlocks[i];
        XAie_LockSetValue(dev, XAie_TileLoc((uint8_t)l->col, (uint8_t)l->row), XAie_LockInit((uint8_t)l->id, l->val));
    }
    for (int i = 0; i < DKP_NMTBD; i++) {
        const dkp_mtbd *b = &dkp_mtbds[i];
        const XAie_LocType m = XAie_TileLoc((uint8_t)b->col, (uint8_t)b->row);
        XAie_DmaDesc d;
        XAie_DmaDescInit(dev, &d, m);
        AieRC rc;
        if (b->ndim) {
            XAie_DmaDimDesc dims[3];
            for (int k = 0; k < b->ndim; k++) {
                dims[k].AieMlDimDesc.StepSize = (u32)b->step[k];
                dims[k].AieMlDimDesc.Wrap = (u16)b->wrap[k];
            }
            XAie_DmaTensor tn = {(u8)b->ndim, dims};
            rc = XAie_DmaSetMultiDimAddr(&d, &tn, b->addr, (u32)b->len);
        } else
            rc = XAie_DmaSetAddrLen(&d, b->addr, (u32)b->len);
        if (b->it_wrap > 1)
            rc = (AieRC)(rc | XAie_DmaSetBdIteration(&d, (u32)b->it_step, (u16)b->it_wrap, 0));
        rc = (AieRC)(rc | XAie_DmaSetLock(&d, XAie_LockInit((uint8_t)(64 + b->acq), -1), XAie_LockInit((uint8_t)(64 + b->rel), 1)));
        XAie_DmaSetNextBd(&d, (u16)b->next, XAIE_ENABLE);
        XAie_DmaEnableBd(&d);
        rc = (AieRC)(rc | XAie_DmaWriteBd(dev, &d, m, (u16)b->bd));
        if (rc != XAIE_OK)
            printf("DK memtile (%d,%d) bd %d rejected (%d)\n", b->col, b->row, b->bd, (int)rc);
    }
    for (int i = 0; i < DKP_NMTBD; i++)
        if (dkp_mtbds[i].start) {
            const dkp_mtbd *b = &dkp_mtbds[i];
            const XAie_LocType m = XAie_TileLoc((uint8_t)b->col, (uint8_t)b->row);
            const XAie_DmaDirection dir = b->s2mm ? DMA_S2MM : DMA_MM2S;
            XAie_DmaChannelSetStartQueue(dev, m, (u8)b->ch, dir, (u16)b->bd, 1, 0);
            XAie_DmaChannelEnable(dev, m, (u8)b->ch, dir);
        }
}

int main() {
    printf("=== dk: %d yolo26m layers on %d cores, rows core to core in shared memory ===\n", DKP_NCORE, DKP_NCORE);
    XAie_DevInst *dev = __Runtime_init_mesh_partition(0, EF_PART_START_COL, EF_PART_NUM_COLS);
    XAie_LocType cores[DKP_NCORE];
    for (int c = 0; c < DKP_NCORE; c++)
        cores[c] = XAie_TileLoc((uint8_t)dkp_cores[c].col, (uint8_t)dkp_cores[c].row);
    __Runtime_set_kernel_elf(_binary_kernel_dk_start);
    struct_kernel_group kg = __Runtime_load_kernel_group_nt(dev, cores, DKP_NCORE);
    for (int i = 0; i < DKP_NBLOB; i++)
        XAie_DataMemBlockWrite(dev, cores[dkp_blobs[i].core], dm(dkp_blobs[i].addr), dkp_blobs[i].data,
                               (u32)dkp_blobs[i].len);
    for (int c = 0; c < DKP_NCORE; c++)
        XAie_DataMemBlockWrite(dev, cores[c], dm(DK_DESC), dkp_cores[c].desc, sizeof(dkp_cores[c].desc));
    for (int i = 0; i < DKP_NLOCK; i++)
        XAie_LockSetValue(dev, cores[dkp_locks[i].core], XAie_LockInit((uint8_t)dkp_locks[i].id, dkp_locks[i].val));
    for (int i = 0; i < DKP_NBD; i++) {
        const dkp_bd *b = &dkp_bds[i];
        XAie_DmaDesc d;
        XAie_DmaDescInit(dev, &d, cores[b->core]);
        if (XAie_DmaSetAddrLen(&d, dm(b->addr), (u32)b->len) != XAIE_OK)
            printf("DK core %d bd %d addr 0x%x len %d rejected\n", b->core, b->bd, dm(b->addr), b->len);
        XAie_DmaSetLock(&d, XAie_LockInit((uint8_t)b->acq, -1), XAie_LockInit((uint8_t)b->rel, 1));
        XAie_DmaSetNextBd(&d, (u16)b->next, XAIE_ENABLE);
        XAie_DmaEnableBd(&d);
        XAie_DmaWriteBd(dev, &d, cores[b->core], (u16)b->bd);
    }
    for (int i = 0; i < DKP_NBD; i++) // one start per channel: the BD ring runs on by itself
        if (dkp_bds[i].start) {
            const XAie_DmaDirection dir = dkp_bds[i].s2mm ? DMA_S2MM : DMA_MM2S;
            XAie_DmaChannelSetStartQueue(dev, cores[dkp_bds[i].core], (u8)dkp_bds[i].ch, dir, (u16)dkp_bds[i].bd, 1, 0);
            XAie_DmaChannelEnable(dev, cores[dkp_bds[i].core], (u8)dkp_bds[i].ch, dir);
        }
    memtiles(dev);
    for (int i = 0; i < DKP_NIO; i++) {
        const XAie_LocType t = XAie_TileLoc((uint8_t)dkp_ios[i].col, 0);
        if (dkp_ios[i].s2mm)
            XAie_EnableAieToShimDmaStrmPort(dev, t, (u8)(dkp_ios[i].ch ? 3 : 1));
        else
            XAie_EnableShimDmaToAieStrmPort(dev, t, (u8)(dkp_ios[i].ch ? 7 : 3));
    }
    for (int i = 0; i < DKP_NROUTE; i++) {
        const dkp_route *r = &dkp_routes[i];
        if (XAie_StrmConnCctEnable(dev, XAie_TileLoc((uint8_t)r->col, (uint8_t)r->row), port(r->slv), (u8)r->sp,
                                   port(r->mst), (u8)r->mp) != XAIE_OK)
            printf("DK route %d (%d,%d) %s%d -> %s%d rejected\n", i, r->col, r->row, r->slv, r->sp, r->mst, r->mp);
    }
    const long inb = DKP_IN_BYTES, outb = DKP_OUT_BYTES;
    int8_t *in = (int8_t *)__Runtime_Alloc(inb), *out = (int8_t *)__Runtime_Alloc(outb);
    if (!in || !out) {
        printf("DK FAIL: out of heap\n");
        return 1;
    }
    memcpy(in, dkp_in, inb);
    memset(out, 0x5A, outb);
    __Runtime_sync_for_dev(dev, in, inb);
    __Runtime_sync_for_dev(dev, out, outb);
    struct_ioevent ev[DKP_NIO];
    for (int i = 0; i < DKP_NIO; i++) // outputs armed before the launch
        if (dkp_ios[i].s2mm)
            ev[i] = shim_io(dev, &dkp_ios[i], out, i);
    __Runtime_launch_kernel_group(dev, kg);
    XTime t0;
    XTime_GetTime(&t0);
    for (int i = 0; i < DKP_NIO; i++)
        if (!dkp_ios[i].s2mm)
            ev[i] = shim_io(dev, &dkp_ios[i], in, i);
    for (int i = 0; i < DKP_NIO; i++)
        if (dkp_ios[i].s2mm)
            __Runtime_wait_io(dev, ev[i]);
    const double us = us_since(t0);
#if DKP_BENCH
    {
        u32 done = 0;
        for (long i = 0; done != DK_MAGIC && i < 100000000L; i++)
            XAie_DataMemRdWord(dev, cores[0], dm(DK_DESC) + 4, &done);
        for (int i = 0; i < DKP_BENCH; i++) {
            u32 w[4];
            for (int k = 0; k < 4; k++)
                XAie_DataMemRdWord(dev, cores[0], dm(0x7F000u) + 16 * i + 4 * k, &w[k]);
            printf("DK bench ab 0x%05x (bank %u) cd 0x%05x (bank %u) data 0x%05x (bank %u): %u cycles = %.3f cycles/B\n",
                   w[0], (w[0] - 0x70000u) >> 13, w[1], (w[1] - 0x70000u) >> 13, w[2], (w[2] - 0x70000u) >> 13, w[3],
                   w[3] / (8.0 * 640));
        }
    }
#endif
    __Runtime_sync_for_cpu(dev, out, outb);
    for (int c = 0; c < DKP_NCORE; c++) {
        u32 w[8];
        for (int i = 0; i < 8; i++)
            XAie_DataMemRdWord(dev, cores[c], dm(DK_DESC) + 4 * i, &w[i]);
        printf("DK core %d (%d,%d): %s, %u cycles total, busy %u (conv %u, post %u) = %.0f cycles per row; at row %u step %u\n",
               c, dkp_cores[c].col, dkp_cores[c].row, w[1] == DK_MAGIC ? "done" : "NOT DONE", w[2], w[3], w[4], w[5],
               w[3] / (double)dkp_cores[c].desc[8], w[6], w[7]);
    }
    long bad = 0, first = -1;
    for (long i = 0; i < outb; i++)
        if (out[i] != dkp_gold[i] && bad++ == 0)
            first = i;
    if (first >= 0)
        printf("DK first mismatch at byte %ld (row %ld): got %d want %d\n", first, first / (DKP_OUT_BYTES / 160), out[first],
               dkp_gold[first]);
    printf("DK wall %.1f us for 160 rows (%d cores)\n", us, DKP_NCORE);
    printf("DK %s: %ld of %ld output bytes differ\n", bad ? "FAIL" : "PASS", bad, outb);
    return bad ? 1 : 0;
}
