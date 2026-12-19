/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
#include "aie_runtime_xaie_seq.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Per-partition AXI burst length / AxQOS for the shim BDs built from now on (an application whose partitions
 * should not be served alike by the NoC: the multicampose pipeline). burst 0 keeps RT_SEQ_SHIM_AXI_BURST. */
static XAie_DevInst *g_rt_seq_axi_dev[8];
static uint8_t g_rt_seq_axi_burst[8], g_rt_seq_axi_qos[8];
static int g_rt_seq_axi_n;
void rt_seq_shim_axi_override(XAie_DevInst *dev, uint8_t burst, uint8_t qos) {
    int i = 0;
    while (i < g_rt_seq_axi_n && g_rt_seq_axi_dev[i] != dev)
        i++;
    if (i == 8)
        return;
    if (i == g_rt_seq_axi_n)
        g_rt_seq_axi_n++;
    g_rt_seq_axi_dev[i] = dev;
    g_rt_seq_axi_burst[i] = burst ? burst : (uint8_t)RT_SEQ_SHIM_AXI_BURST;
    g_rt_seq_axi_qos[i] = qos;
}

int rt_seq_mt_dma_view = 0;
/* Walked footprint of a MemTile BD (AIE-ML / AIE2PS), in bytes from its start address: the
 * highest word the D0..D2 (step+wrap) / D3 (step only) walk of Length words reaches, plus
 * the BD iteration. aie-rt XAie_DmaSetMultiDimAddr checks the field widths but not where the
 * walk ends, so this is the only bound on a MemTile BD running out of the own-tile window
 * [0x80000, 0x100000) into the east neighbour's memory (Amit, same rule as bring-up
 * bu_dma_mt_span_bytes; IterCurr >= Wrap counts to IterCurrMax before the counter rolls). */
static uint64_t rt_seq_walk_max(const uint64_t *st, const uint64_t *wr, int l, uint64_t n) {
    if (l < 0 || n <= 1)
        return 0;
    uint64_t wlow = 1;
    for (int i = 0; i < l; i++)
        wlow *= wr[i];
    uint64_t q = (n - 1) / wlow, r = (n - 1) % wlow;
    uint64_t m = q * st[l] + rt_seq_walk_max(st, wr, l - 1, r + 1);
    if (q > 0) {
        uint64_t alt = (q - 1) * st[l] + rt_seq_walk_max(st, wr, l - 1, wlow);
        if (alt > m)
            m = alt;
    }
    return m;
}

uint64_t rt_seq_mt_span_bytes(const XAie_DmaDesc *desc) {
    const XAie_AieMlMultiDimDesc *m = &desc->MultiDimDesc.AieMlMultiDimDesc;
    const XAie_DmaBdProp *p = desc->DmaMod->BdProp;
    uint64_t st[4], wr[4];
    uint64_t n = (uint64_t)desc->AddrDesc.Length + p->LenActualOffset; /* words */
    if (n == 0)
        n = 1;
    int top = 3;
    for (int i = 0; i < 4; i++) {
        st[i] = m->DimDesc[i].StepSize ? m->DimDesc[i].StepSize : 1U;
        wr[i] = i < 3 ? m->DimDesc[i].Wrap : 0U;
    }
    for (int i = 0; i < 4; i++)
        if (wr[i] == 0) { /* the first never-wrapping dim ends the walk */
            top = i;
            break;
        }
    uint64_t off = rt_seq_walk_max(st, wr, top, n);
    uint64_t im = m->IterDesc.Wrap > 1U ? (uint64_t)m->IterDesc.Wrap - 1U : 0U;
    if ((uint64_t)m->IterCurr > im)
        im = p->IterCurrMax;
    off += im * m->IterDesc.StepSize;
    return (off + 1U) * 4U;
}

unsigned rt_seq_mt_span_errors; /* MemTile BDs whose walk leaves the own-tile window */

AieRC rt_seq_bd_desc(XAie_DevInst *dev, XAie_LocType tile, uint64_t dma_addr, const rt_seq_bd_args *a,
                     XAie_DmaDesc *desc) {
    AieRC rc = XAie_DmaDescInit(dev, desc, tile);
    if (rc != XAIE_OK)
        return rc;
    /* MemTile BD (mtchain resident tensors): aiehlc gives the tile-local byte offset
     * (or a __Runtime_AllocMemTile handle + offset, whose low 32 bits are that offset).
     * The MemTile DMA sees its own memory at 0x80000 (0x0 is the west neighbour), so a
     * local offset < 0x80000 is moved into the own-tile window. */
    const int is_memtile = dev->DevOps->GetTTypefromLoc(dev, tile) == XAIEGBL_TILE_TYPE_MEMTILE;
    /* __Runtime_memtile_dma_view(1): the caller already gives MemTile DMA-view addresses / lock ids (0x0.. west
     * neighbour, 0x80000.. own, 0x100000.. east; locks 0..63 west, 64..127 own) -- keep them as given */
    const int mt_local = is_memtile && !rt_seq_mt_dma_view;
    if (mt_local) {
        if ((dma_addr >> 48) == 0xA1E3ULL)
            dma_addr &= 0xFFFFFFFFULL;
        if (dma_addr < 0x80000ULL)
            dma_addr |= 0x80000ULL;
    }
    /* ooo == 2 (M1.3.2.1.2 MemTileView): a MemTile BD with up to 4 ADDRESS dims (d3: step only) + the
     * iteration dim from iter_step_size / iter_wrap. Every other BD: 3 address dims (+ dim 3 = iteration). */
    const int mtview = a->ooo == 2 && is_memtile;
    int max_addr_dims = mtview ? 4 : 3;
    int num_dims = a->num_dims > (a->ooo ? max_addr_dims : 4) ? (a->ooo ? max_addr_dims : 4) : a->num_dims;
    int addr_dims = num_dims <= max_addr_dims ? num_dims : max_addr_dims;
    XAie_DmaDimDesc dims[4];
    for (int i = 0; i < addr_dims; i++) {
        /* IR strides are in byte units; XAie expects 32-bit word units. */
        if (a->stride[i] % 4 != 0)
            printf("[aie_runtime] ERROR: dim_stride[%d]=%d not divisible by 4 (must be 32-bit aligned)\n", i,
                   a->stride[i]);
        dims[i].AieMlDimDesc.StepSize = (uint32_t)(a->stride[i] / 4);
        dims[i].AieMlDimDesc.Wrap = (uint16_t)a->wrap[i];
    }
    /* A BD whose addressing dims beyond D0 all have wrap <= 1 and whose D0 is one
     * contiguous 32-bit-word run (step 4 B, wrap*4 == len) is a plain 1-D transfer.
     * When D0's wrap is over the 10-bit field (> 1024 words, e.g. a 5120 B output
     * row of a D=80 flash-attention block), XAie_DmaSetMultiDimAddr rejects it --
     * after it has already stored Address/Length, so the BD silently degrades to a
     * linear one (right only by luck) and aie-rt prints an XAIE_ERROR per BD over
     * UART (~6 ms each: fa14 bdcfg 0.09M -> 149M pmu cycles). Write such BDs as a
     * plain addr/len BD instead; every BD aie-rt accepts keeps its old encoding. */
    int eff_dims = addr_dims;
    if (!a->ooo && num_dims <= 3)
        while (eff_dims > 1 && a->wrap[eff_dims - 1] <= 1)
            eff_dims--;
    const int contig_1d = eff_dims == 1 && a->stride[0] == 4 && a->wrap[0] > 1024 && (int64_t)a->wrap[0] * 4 == a->len;
    AieRC mrc;
    if (contig_1d) {
        mrc = XAie_DmaSetAddrLen(desc, dma_addr, (uint32_t)a->len);
    } else {
        XAie_DmaTensor tensor;
        tensor.NumDim = (uint8_t)addr_dims;
        tensor.Dim = dims;
        mrc = XAie_DmaSetMultiDimAddr(desc, &tensor, dma_addr, (uint32_t)a->len);
    }
    if (mrc != XAIE_OK) {
        printf("[aie_runtime] ERROR: shim/tile (%u,%u) BD %d multi-dim address rejected (rc=%d), len=%d dims=%d "
               "d0=%d/%d d1=%d/%d d2=%d/%d (stride B/wrap) -- BD would move len bytes LINEARLY\n",
               (unsigned)tile.Col, (unsigned)tile.Row, a->bd_id, (int)mrc, a->len, addr_dims, a->stride[0], a->wrap[0],
               a->stride[1], a->wrap[1], a->stride[2], a->wrap[2]);
        rc = mrc;
    }
    if (a->ooo) { /* 1: OOO iteration, 2: MemTileView iteration */
        if (a->iter_wrap > 1)
            XAie_DmaSetBdIteration(desc, a->iter_step_size / 4, a->iter_wrap, 0);
    } else if (num_dims == 4) {
        XAie_DmaSetBdIteration(desc, a->stride[3] / 4, a->wrap[3], 0);
    }
    if (mt_local && a->acquire_lock_id >= 0 && a->release_lock_id >= 0) {
        /* MemTile FULL/EMPTY groups (aiehlc assignMemTileLocks): value 0 means "no
         * acquire/release on this BD". Written as-is the hardware would read an
         * acquire of 0 as acquire-equal-0 and stall the channel. A MemTile BD sees
         * 192 locks (west 0..63, own 64..127, east 128..191): aiehlc's own-tile lock
         * id moves into the own window like the address does. */
        const int acq_id = a->acquire_lock_id < 64 ? a->acquire_lock_id + 64 : a->acquire_lock_id;
        const int rel_id = a->release_lock_id < 64 ? a->release_lock_id + 64 : a->release_lock_id;
        XAie_DmaLockControl(desc, XAie_LockInit(acq_id, a->acquire_lock_val),
                            XAie_LockInit(rel_id, a->release_lock_val),
                            a->acquire_lock_val != 0 ? XAIE_ENABLE : XAIE_DISABLE,
                            a->release_lock_val != 0 ? XAIE_ENABLE : XAIE_DISABLE);
    } else if (a->acquire_lock_id >= 0 && a->release_lock_id >= 0)
        XAie_DmaSetLock(desc, XAie_LockInit(a->acquire_lock_id, a->acquire_lock_val),
                        XAie_LockInit(a->release_lock_id, a->release_lock_val));
    if (a->next_bd >= 0)
        XAie_DmaSetNextBd(desc, (uint8_t)a->next_bd, XAIE_ENABLE);
    if (a->enable_packet)
        XAie_DmaSetPkt(desc, XAie_PacketInit(a->packet_id, 0));
    if (a->out_of_order_bd_id >= 0)
        XAie_DmaSetOutofOrderBdId(desc, (uint8_t)a->out_of_order_bd_id);
    /* Shim BDs move DDR data over the NoC: request long AXI bursts. Left at the
     * zero-initialized default the BD issues 4-beat (64-byte) transactions; on
     * conv2dstem's output gather (4 cores per shim S2MM channel) that made the
     * shim drain the bottleneck the cores stalled on. Only the shim DMA has AXI
     * fields -- core-tile BDs keep none (XAie_DmaSetAxi would reject them). The
     * offline AOT tool links this same function, so precomputed shim-BD packets
     * carry the same words. */
    {
        uint8_t tt = dev->DevOps->GetTTypefromLoc(dev, tile);
        if (tt == XAIEGBL_TILE_TYPE_SHIMNOC) {
            uint8_t burst = RT_SEQ_SHIM_AXI_BURST, qos = RT_SEQ_SHIM_AXI_QOS;
            for (int i = 0; i < g_rt_seq_axi_n; i++) /* a partition's own values (rt_seq_shim_axi_override) */
                if (g_rt_seq_axi_dev[i] == dev)
                    burst = g_rt_seq_axi_burst[i], qos = g_rt_seq_axi_qos[i];
            (void)XAie_DmaSetAxi(desc, 0U, burst, qos, RT_SEQ_SHIM_AXI_CACHE, 0U);
        }
    }
    /* A MemTile BD placed in the own-tile window must end there too: past 0x100000 the walk writes /
     * reads the EAST neighbour's MemTile (silent corruption of another column's data, or of another
     * partition's at the partition edge). An address aiehlc gave outside the own window on purpose
     * (>= 0x100000) is left alone, and so is every BD in __Runtime_memtile_dma_view(1) mode: there the
     * caller gives DMA-view addresses on purpose (west / own / east), so a walk into the east tile may be
     * intended (no check until that mode carries its own buffer bounds). */
    if (mt_local && dma_addr >= 0x80000ULL && dma_addr < 0x100000ULL) {
        uint64_t span = rt_seq_mt_span_bytes(desc);
        if (dma_addr + span > 0x100000ULL) {
            rt_seq_mt_span_errors++;
            printf("[aie_runtime] ERROR: memtile (%u,%u) BD %d: walk 0x%llx + %llu B ends past the own-tile window "
                   "(0x100000) -- len=%d dims=%d d0=%d/%d d1=%d/%d d2=%d/%d d3=%d iter=%d/%d\n",
                   (unsigned)tile.Col, (unsigned)tile.Row, a->bd_id, (unsigned long long)dma_addr,
                   (unsigned long long)span, a->len, addr_dims, a->stride[0], a->wrap[0], a->stride[1], a->wrap[1],
                   a->stride[2], a->wrap[2], a->stride[3], a->iter_step_size, a->iter_wrap);
            if (rc == XAIE_OK)
                rc = XAIE_INVALID_ARGS;
        }
    }
    /* Every MemTile BD (own-window, east, or __Runtime_memtile_dma_view(1)) must end inside the MemTile DMA
     * address space: 0x0..0x17FFFF = west / own / east (aie-rt BdProp AddrMax 0x180000). aie-rt checks
     * Addr + Len for a linear BD, but XAie_DmaSetMultiDimAddr has no bound ("TODO: removed the boundary
     * check"), so a multi-dim walk past 0x180000 would be written as is. */
    /* (own-window BDs already met the tighter 0x100000 bound above) */
    if (is_memtile && !(mt_local && dma_addr >= 0x80000ULL && dma_addr < 0x100000ULL)) {
        uint64_t span = rt_seq_mt_span_bytes(desc);
        if (dma_addr + span > 0x180000ULL) {
            rt_seq_mt_span_errors++;
            printf("[aie_runtime] ERROR: memtile (%u,%u) BD %d: walk 0x%llx + %llu B ends past the MemTile DMA "
                   "address space (0x180000)%s -- len=%d dims=%d d0=%d/%d d1=%d/%d d2=%d/%d d3=%d iter=%d/%d\n",
                   (unsigned)tile.Col, (unsigned)tile.Row, a->bd_id, (unsigned long long)dma_addr,
                   (unsigned long long)span, rt_seq_mt_dma_view ? " [dma_view]" : "", a->len, addr_dims,
                   a->stride[0], a->wrap[0], a->stride[1], a->wrap[1], a->stride[2], a->wrap[2], a->stride[3],
                   a->iter_step_size, a->iter_wrap);
            if (rc == XAIE_OK)
                rc = XAIE_INVALID_ARGS;
        }
    }
    XAie_DmaEnableBd(desc);
    return rc;
}

AieRC rt_seq_channel_ooo_desc(XAie_DevInst *dev, XAie_LocType tile, XAie_DmaChannelDesc *desc) {
    AieRC rc = XAie_DmaChannelDescInit(dev, desc, tile);
    if (rc == XAIE_OK)
        rc = XAie_DmaChannelEnOutofOrder(desc, XAIE_ENABLE);
    return rc;
}

AieRC rt_seq_start_queue(XAie_DevInst *dev, XAie_LocType tile, uint8_t channel, XAie_DmaDirection dir, uint8_t bd_id,
                         int32_t repeat) {
    return XAie_DmaChannelSetStartQueue(dev, tile, channel, dir, bd_id, (uint32_t)repeat, XAIE_DISABLE);
}

AieRC rt_seq_shim_bd_addr_fields(XAie_DevInst *dev, XAie_LocType tile, uint64_t addr, uint32_t f[3]) {
    uint8_t tt = dev->DevOps->GetTTypefromLoc(dev, tile);
    if (tt >= XAIEGBL_TILE_TYPE_MAX || !dev->DevProp.DevMod[tt].DmaMod)
        return XAIE_INVALID_TILE;
    const XAie_ShimDmaBuffer *b = &dev->DevProp.DevMod[tt].DmaMod->BdProp->Buffer->ShimDmaBuff;
    f[0] = XAie_SetField(addr >> b->AddrLow.Lsb, b->AddrLow.Lsb, b->AddrLow.Mask);
    f[1] = XAie_SetField(addr >> 32U, b->AddrHigh.Lsb, b->AddrHigh.Mask);
    f[2] = XAie_SetField(addr >> b->AddrExtHigh.Lsb, b->AddrExtHigh.Lsb, b->AddrExtHigh.Mask);
    return XAIE_OK;
}

/* Move a written shim BD to another DDR address. The low address word is a register of its own: when the
 * upper bits stay (blocks of one tensor), that is one write; else the driver's update (it rewrites the shared
 * high-address register by read-modify-write). */
AieRC rt_seq_shim_bd_addr_update(XAie_DevInst *dev, XAie_LocType tile, uint8_t bd, uint64_t addr, uint64_t old) {
    uint8_t tt = dev->DevOps->GetTTypefromLoc(dev, tile);
    if (tt >= XAIEGBL_TILE_TYPE_MAX || !dev->DevProp.DevMod[tt].DmaMod)
        return XAIE_INVALID_TILE;
    const XAie_DmaMod *m = dev->DevProp.DevMod[tt].DmaMod;
    const XAie_ShimDmaBuffer *b = &m->BdProp->Buffer->ShimDmaBuff;
    if ((addr >> 32U) != (old >> 32U))
        return XAie_DmaUpdateBdAddr(dev, tile, addr, bd);
    const u64 reg =
        (u64)(m->BaseAddr + bd * m->IdxOffset) + XAie_GetTileAddr(dev, tile.Row, tile.Col) + b->AddrLow.Idx * 4U;
    return XAie_Write32(dev, reg, XAie_SetField(addr >> b->AddrLow.Lsb, b->AddrLow.Lsb, b->AddrLow.Mask));
}

/* Give a written shim BD another length (bytes): one write when the length field is a register of its own
 * (XAIE_ERR else -- the caller then rewrites the whole BD). */
AieRC rt_seq_shim_bd_len_update(XAie_DevInst *dev, XAie_LocType tile, uint8_t bd, uint32_t len_bytes) {
    uint8_t tt = dev->DevOps->GetTTypefromLoc(dev, tile);
    if (tt >= XAIEGBL_TILE_TYPE_MAX || !dev->DevProp.DevMod[tt].DmaMod)
        return XAIE_INVALID_TILE;
    const XAie_DmaMod *m = dev->DevProp.DevMod[tt].DmaMod;
    const XAie_RegBdFldAttr *f = &m->BdProp->BufferLen;
    if (f->Mask != 0xFFFFFFFFU)
        return XAIE_ERR;
    const u64 reg = (u64)(m->BaseAddr + bd * m->IdxOffset) + XAie_GetTileAddr(dev, tile.Row, tile.Col) + f->Idx * 4U;
    return XAie_Write32(dev, reg, XAie_SetField(len_bytes >> 2U, f->Lsb, f->Mask));
}

/* Give a written shim BD another iteration (step in bytes, wrap): its iteration word alone, current count 0 (as a
 * whole-BD write leaves it). XAIE_ERR when the iteration fields do not share one register or the values do not fit
 * (the caller then rewrites the whole BD). */
AieRC rt_seq_shim_bd_iter_update(XAie_DevInst *dev, XAie_LocType tile, uint8_t bd, int32_t step_bytes, int32_t wrap) {
    uint8_t tt = dev->DevOps->GetTTypefromLoc(dev, tile);
    if (tt >= XAIEGBL_TILE_TYPE_MAX || !dev->DevProp.DevMod[tt].DmaMod)
        return XAIE_INVALID_TILE;
    const XAie_DmaMod *m = dev->DevProp.DevMod[tt].DmaMod;
    const XAie_AieMlAddressMode *am = &m->BdProp->AddrMode->AieMlMultiDimAddr;
    const u32 sw = (u32)step_bytes / 4U - 1U, ww = (u32)wrap - 1U;
    if (am->Iter.StepSize.Idx != am->Iter.Wrap.Idx || am->IterCurr.Idx != am->Iter.Wrap.Idx || wrap < 1 ||
        step_bytes < 4 || step_bytes % 4 || (sw << am->Iter.StepSize.Lsb) & ~am->Iter.StepSize.Mask ||
        (ww << am->Iter.Wrap.Lsb) & ~am->Iter.Wrap.Mask)
        return XAIE_ERR;
    const u64 reg = (u64)(m->BaseAddr + bd * m->IdxOffset) + XAie_GetTileAddr(dev, tile.Row, tile.Col) +
                    am->Iter.Wrap.Idx * 4U;
    return XAie_Write32(dev, reg,
                        XAie_SetField(ww, am->Iter.Wrap.Lsb, am->Iter.Wrap.Mask) |
                            XAie_SetField(sw, am->Iter.StepSize.Lsb, am->Iter.StepSize.Mask));
}

/* Read a written shim BD's current iteration count (the executions since the count last wrapped): one read. */
AieRC rt_seq_shim_bd_iter_current(XAie_DevInst *dev, XAie_LocType tile, uint8_t bd, uint32_t *cur) {
    uint8_t tt = dev->DevOps->GetTTypefromLoc(dev, tile);
    if (tt >= XAIEGBL_TILE_TYPE_MAX || !dev->DevProp.DevMod[tt].DmaMod)
        return XAIE_INVALID_TILE;
    const XAie_DmaMod *m = dev->DevProp.DevMod[tt].DmaMod;
    const XAie_AieMlAddressMode *am = &m->BdProp->AddrMode->AieMlMultiDimAddr;
    const u64 reg = (u64)(m->BaseAddr + bd * m->IdxOffset) + XAie_GetTileAddr(dev, tile.Row, tile.Col) +
                    am->IterCurr.Idx * 4U;
    u32 v = 0;
    const AieRC rc = XAie_Read32(dev, reg, &v);
    *cur = XAie_GetField(v, am->IterCurr.Lsb, am->IterCurr.Mask);
    return rc;
}

StrmSwPortType rt_seq_acr_port(acr_port p) {
    switch (p) {
    case ACR_WEST:
        return WEST;
    case ACR_EAST:
        return EAST;
    case ACR_NORTH:
        return NORTH;
    case ACR_SOUTH:
        return SOUTH;
    case ACR_CTRL:
    default:
        return CTRL;
    }
}

/* a vertical port's planner index is the control lane (RT_RES_LANE_*) */
uint8_t rt_seq_acr_chan(acr_port p, int is_master, uint8_t idx) {
    if (p == ACR_NORTH)
        return (uint8_t)(is_master ? RT_RES_VFWD_PORT_LANE(idx) : RT_RES_VRET_PORT_LANE(idx));
    if (p == ACR_SOUTH)
        return (uint8_t)(is_master ? RT_RES_VRET_PORT_LANE(idx) : RT_RES_VFWD_PORT_LANE(idx));
    return idx;
}

AieRC rt_seq_row_op(XAie_DevInst *dev, const acr_op *op) {
    XAie_LocType loc = XAie_TileLoc(op->col, op->row);
    uint8_t sidx = rt_seq_acr_chan(op->sport, 0, op->sidx);
    uint8_t midx = rt_seq_acr_chan(op->mport, 1, op->midx);
    switch (op->kind) {
    case ACR_OP_SLOT:
        return XAie_StrmPktSwSlaveSlotEnable(dev, loc, rt_seq_acr_port(op->sport), sidx, op->slot,
                                             XAie_PacketInit(op->pkt_id, 0U), op->mask, op->msel, op->arbiter);
    case ACR_OP_SLAVE_EN:
        return XAie_StrmPktSwSlavePortEnable(dev, loc, rt_seq_acr_port(op->sport), sidx);
    case ACR_OP_MASTER_EN:
        return XAie_StrmPktSwMstrPortEnable(dev, loc, rt_seq_acr_port(op->mport), midx,
                                            op->keep_header ? XAIE_SS_PKT_DONOT_DROP_HEADER : XAIE_SS_PKT_DROP_HEADER,
                                            op->arbiter, op->mselen);
    case ACR_OP_CCT:
        return XAie_StrmConnCctEnable(dev, loc, rt_seq_acr_port(op->sport), sidx, rt_seq_acr_port(op->mport), midx);
    default:
        return XAIE_INVALID_ARGS;
    }
}

/* ---------------------------------------------------------------------------------------------------------------
 * Register shadow (opt-in: __Runtime_reg_shadow_enable, attached by __Runtime_plan_select of a kernel program).
 *
 * A member switch of a kernel program rewrites MemTile BDs, shim BDs and stream-switch ports over the config bus,
 * ~0.6 us per 32-bit word (measured: 350-800 words per switch). Most of the words a BD write issues hold what the
 * register already holds (two members' BDs differ in the length / address / lock words, not in all 8 or 9), and a
 * masked write reads the register first. The shadow is a filter in front of the device's IO backend: for the
 * registers that only the host writes and the hardware never changes -- the BD words of shim and MemTile DMAs and
 * the stream-switch port / slot configuration of every tile -- it remembers the last value written, drops a write
 * of the same value, and turns a masked write into one plain write (no read). Everything else passes through
 * untouched: locks, channel control and start queues, core control. The BD word that holds the hardware's
 * iteration count is dropped only when the value written before has no iteration. Core-tile DMA registers are not shadowed (the core programs its own DMA under
 * KERNELCONFIGOFFLOAD). Every register write of the runtime goes through the backend, so the shadow sees them all;
 * a backend operation other than the shim BD write (partition / column requests and resets) forgets it.
 * One device at a time; the baremetal backend only. Not with shim BDs sent as control packets
 * (control_plan_shim_bd_ctrl): those writes do not pass the backend.
 * --------------------------------------------------------------------------------------------------------------- */
#include "xaiengine/xaie_io.h"

#define RT_SH_TAB 32768U /* open addressing, a power of two; the shadowed registers of a 5-column partition: ~9000 */
#define RT_SH_ROWS 16
typedef struct {
    uint32_t bd_lo, bd_hi, bd_stride, iter_idx; /* BD registers of the row's DMA (0, 0: none shadowed) */
    uint32_t iter_wrap_mask;                    /* the iteration wrap field of BD word iter_idx (0: unknown) */
    uint32_t ss_lo, ss_hi;                      /* stream-switch port / slot configuration */
} rt_sh_row;
static rt_sh_row s_sh_row[RT_SH_ROWS];
static struct {
    uint32_t key, val; /* key = register offset | 1 (0: empty) */
} s_sh[RT_SH_TAB];
static uint32_t s_sh_used, s_sh_row_shift, s_sh_row_mask;
static XAie_Backend s_sh_backend;
static const XAie_Backend *s_sh_orig;
static XAie_DevInst *s_sh_dev;
static void *s_sh_io;
static unsigned long s_sh_stat[RT_SEQ_SHADOW_STATS];
/* recorder of a route delta (rt_seq_shadow_route): the plain writes one call issues */
static uint32_t *s_sh_rec;
static uint32_t s_sh_rec_n, s_sh_rec_cap;
static int s_sh_rec_bad;

void rt_seq_shadow_forget(void) {
    if (s_sh_used)
        memset(s_sh, 0, sizeof(s_sh));
    s_sh_used = 0U;
    s_sh_stat[RT_SEQ_SHADOW_FORGETS]++;
}

/* 0: not shadowed; 1: shadowed; 2: the BD word with the iteration fields -- the hardware counts executions in it
 * while the BD iterates, so a write of the value written before is dropped only when that value has no iteration
 * (wrap field 0: one execution, the count stays 0); *wrap_mask is that field */
/* Lean level (rt_seq_shadow_lean, default off): also the shim's DMA mux / demux selection and the control
 * register of each shim DMA channel (out-of-order mode, controller id; NOT its start queue). A member's host
 * function sets both again with masked writes at each of its first launches (a read and a write per register),
 * always to the value they hold. Only the host writes them. */
static int s_sh_lean;
static uint32_t s_sh_mux_lo, s_sh_mux_hi, s_sh_cc_lo, s_sh_cc_hi, s_sh_cc_stride;
void rt_seq_shadow_lean(int on) { s_sh_lean = on ? 1 : 0; }
static int rt_sh_class(u64 reg, uint32_t *wrap_mask) {
    if (reg >> 32U)
        return 0;
    const uint32_t row = ((uint32_t)reg >> s_sh_row_shift) & s_sh_row_mask;
    if (row >= RT_SH_ROWS)
        return 0;
    const rt_sh_row *r = &s_sh_row[row];
    const uint32_t off = (uint32_t)reg & ((1U << s_sh_row_shift) - 1U);
    if (s_sh_lean && row == 0U) {
        if (off >= s_sh_mux_lo && off < s_sh_mux_hi)
            return 1;
        if (off >= s_sh_cc_lo && off < s_sh_cc_hi && (off - s_sh_cc_lo) % s_sh_cc_stride == 0U)
            return 1;
    }
    if (off >= r->bd_lo && off < r->bd_hi) {
        if ((off - r->bd_lo) % r->bd_stride / 4U != r->iter_idx)
            return 1;
        *wrap_mask = r->iter_wrap_mask;
        return 2;
    }
    return off >= r->ss_lo && off < r->ss_hi;
}

/* the slot of a register (its own, or the empty one it may take); -1 when the table is full */
static int rt_sh_slot(uint32_t key) {
    uint32_t i = (key * 2654435761U) >> 17U; /* 15 bits */
    for (uint32_t n = 0U; n < RT_SH_TAB; n++, i = (i + 1U) & (RT_SH_TAB - 1U)) {
        if (s_sh[i].key == key)
            return (int)i;
        if (s_sh[i].key == 0U)
            return s_sh_used < RT_SH_TAB / 4U * 3U ? (int)i : -1;
    }
    return -1;
}

#ifdef AIEHLC_SHADOW_HIST
/* debug (-DAIEHLC_SHADOW_HIST): where the register writes of a run go. Per tile row and register group -- a BD
 * word index, the stream-switch block, or the 256-byte block of any other register (locks, channel control) --
 * the writes issued to a register the shadow did not know, issued with a new value, issued with the value it
 * holds (the iteration word), dropped, and the reads of masked writes. Printed by rt_seq_shadow_stats. */
#define RT_SHH_N 512
enum { RT_SHH_FIRST, RT_SHH_CHANGED, RT_SHH_SAME, RT_SHH_DROPPED, RT_SHH_READ, RT_SHH_K };
static struct {
    uint32_t key; /* (row + 1) << 24 | kind << 20 | index; kind 1: BD word, 2: stream switch, 0: other */
    uint32_t n[RT_SHH_K];
} s_shh[RT_SHH_N];
static void rt_shh(u64 reg, int what) {
    if (reg >> 32U)
        return;
    const uint32_t row = ((uint32_t)reg >> s_sh_row_shift) & s_sh_row_mask;
    const uint32_t off = (uint32_t)reg & ((1U << s_sh_row_shift) - 1U);
    uint32_t kind = 0U, idx = off >> 8U;
    if (row < RT_SH_ROWS) {
        const rt_sh_row *r = &s_sh_row[row];
        if (off >= r->bd_lo && off < r->bd_hi)
            kind = 1U, idx = (off - r->bd_lo) % r->bd_stride / 4U;
        else if (off >= r->ss_lo && off < r->ss_hi)
            kind = 2U, idx = (off - r->ss_lo) >> 8U;
    }
    const uint32_t key = ((row + 1U) << 24U) | (kind << 20U) | (idx & 0xFFFFFU);
    for (int i = 0; i < RT_SHH_N; i++) {
        if (s_shh[i].key == 0U)
            s_shh[i].key = key;
        if (s_shh[i].key == key) {
            s_shh[i].n[what]++;
            return;
        }
    }
}
static void rt_shh_print(void) {
    for (int i = 0; i < RT_SHH_N && s_shh[i].key; i++) {
        const uint32_t k = s_shh[i].key, kind = (k >> 20U) & 0xFU;
        printf("SHH row %u %s %u first %u changed %u same %u dropped %u reads %u\n", (unsigned)((k >> 24U) - 1U),
               kind == 1U ? "bdword" : kind == 2U ? "ss" : "reg256", (unsigned)(k & 0xFFFFFU),
               (unsigned)s_shh[i].n[RT_SHH_FIRST], (unsigned)s_shh[i].n[RT_SHH_CHANGED],
               (unsigned)s_shh[i].n[RT_SHH_SAME], (unsigned)s_shh[i].n[RT_SHH_DROPPED],
               (unsigned)s_shh[i].n[RT_SHH_READ]);
    }
    memset(s_shh, 0, sizeof(s_shh)); /* the next print covers what follows */
}
#define RT_SHH(reg, what) rt_shh(reg, what)
#else
#define RT_SHH(reg, what) ((void)0)
#endif

static AieRC rt_sh_put(void *io, u64 reg, u32 v) {
    uint32_t wrap_mask = 0U;
    const int cls = io == s_sh_io ? rt_sh_class(reg, &wrap_mask) : 0;
    if (cls) {
        const uint32_t key = (uint32_t)reg | 1U;
        const int s = rt_sh_slot(key);
        if (s >= 0) {
            if (s_sh[s].key == key && s_sh[s].val == v && (cls == 1 || (wrap_mask && !(v & wrap_mask)))) {
                s_sh_stat[RT_SEQ_SHADOW_SKIPPED]++;
                RT_SHH(reg, RT_SHH_DROPPED);
                return XAIE_OK;
            }
            RT_SHH(reg, s_sh[s].key == 0U ? RT_SHH_FIRST : s_sh[s].val == v ? RT_SHH_SAME : RT_SHH_CHANGED);
            if (s_sh[s].key == 0U)
                s_sh_used++;
            s_sh[s].key = key, s_sh[s].val = v;
        }
    } else if (io == s_sh_io) {
        RT_SHH(reg, RT_SHH_FIRST);
    }
    s_sh_stat[RT_SEQ_SHADOW_WRITTEN]++;
    return s_sh_orig->Ops.Write32(io, reg, v);
}

static AieRC rt_sh_write32(void *io, u64 reg, u32 v) {
    if (s_sh_rec) {
        if (s_sh_rec_n < s_sh_rec_cap && !(reg >> 32U))
            s_sh_rec[2U * s_sh_rec_n] = (uint32_t)reg, s_sh_rec[2U * s_sh_rec_n + 1U] = v, s_sh_rec_n++;
        else
            s_sh_rec_bad = 1;
    }
    return rt_sh_put(io, reg, v);
}

static AieRC rt_sh_block_write32(void *io, u64 reg, const u32 *data, u32 n) {
    AieRC rc = XAIE_OK;
    s_sh_rec_bad = 1; /* a recorded call holds plain writes only */
    for (u32 i = 0U; i < n && rc == XAIE_OK; i++)
        rc = rt_sh_put(io, reg + (u64)(i * 4U), data[i]);
    return rc;
}

static AieRC rt_sh_mask_write32(void *io, u64 reg, u32 mask, u32 v) {
    s_sh_rec_bad = 1;
    uint32_t wrap_mask = 0U;
    const int cls = io == s_sh_io ? rt_sh_class(reg, &wrap_mask) : 0;
    if (!cls) {
        if (io == s_sh_io) {
            RT_SHH(reg, RT_SHH_READ);
            RT_SHH(reg, RT_SHH_FIRST);
        }
        return s_sh_orig->Ops.MaskWrite32(io, reg, mask, v);
    }
    const uint32_t key = (uint32_t)reg | 1U;
    const int s = rt_sh_slot(key);
    u32 cur = 0U;
    if (cls == 1 && s >= 0 && s_sh[s].key == key) { /* the iteration word is read: the hardware may have counted */
        cur = s_sh[s].val;
        s_sh_stat[RT_SEQ_SHADOW_READS_SAVED]++;
    } else {
        const AieRC rc = s_sh_orig->Ops.Read32(io, reg, &cur);
        RT_SHH(reg, RT_SHH_READ);
        if (rc != XAIE_OK)
            return rc;
    }
    return rt_sh_put(io, reg, (cur & ~mask) | v); /* as the backend's masked write: value | the kept bits */
}

static AieRC rt_sh_run_op(void *io, XAie_DevInst *dev, XAie_BackendOpCode op, void *arg) {
    if (op == XAIE_BACKEND_OP_CONFIG_SHIMDMABD && io == s_sh_io) { /* the baremetal backend: a block write */
        const XAie_ShimDmaBdArgs *a = (const XAie_ShimDmaBdArgs *)arg;
        return rt_sh_block_write32(io, a->Addr, a->BdWords, a->NumBdWords);
    }
    s_sh_rec_bad = 1;
    if (io == s_sh_io)
        rt_seq_shadow_forget(); /* tile requests, resets, privileged writes: nothing is known after them */
    return s_sh_orig->Ops.RunOp(io, dev, op, arg);
}

static void rt_sh_rows(XAie_DevInst *dev) {
    memset(s_sh_row, 0, sizeof(s_sh_row));
    s_sh_mux_lo = s_sh_mux_hi = s_sh_cc_lo = s_sh_cc_hi = 0U, s_sh_cc_stride = 1U;
    if (dev->DevProp.DevGen == XAIE_DEV_GEN_AIE2PS) { /* NOC_MODULE_MUX_CONFIG .. NORTH_DEMUX_CONFIG */
        s_sh_mux_lo = 0x2104U, s_sh_mux_hi = 0x2114U;
        const XAie_DmaMod *sd = dev->DevProp.DevMod[XAIEGBL_TILE_TYPE_SHIMNOC].DmaMod;
        if (sd && sd->ChIdxOffset) /* S2MM 0 / 1, MM2S 0 / 1: control at ChCtrlBase + k * ChIdxOffset */
            s_sh_cc_lo = sd->ChCtrlBase, s_sh_cc_hi = sd->ChCtrlBase + 4U * sd->ChIdxOffset,
            s_sh_cc_stride = sd->ChIdxOffset;
    }
    for (uint32_t row = 0U; row < dev->NumRows && row < RT_SH_ROWS; row++) {
        /* row 0: the shim DMA module (a PL shim column has none; its BD range is then never addressed) */
        const uint8_t tt = row == 0U ? (uint8_t)XAIEGBL_TILE_TYPE_SHIMNOC
                                     : dev->DevOps->GetTTypefromLoc(dev, XAie_TileLoc(0U, (u8)row));
        if (tt >= XAIEGBL_TILE_TYPE_MAX)
            continue;
        rt_sh_row *r = &s_sh_row[row];
        const XAie_DmaMod *dm = dev->DevProp.DevMod[tt].DmaMod;
        if (dm && tt != XAIEGBL_TILE_TYPE_AIETILE && dm->BdProp && dm->BdProp->AddrMode && dm->IdxOffset) {
            r->bd_lo = (uint32_t)dm->BaseAddr, r->bd_stride = dm->IdxOffset;
            r->bd_hi = r->bd_lo + (uint32_t)dm->NumBds * dm->IdxOffset;
            const XAie_AieMlAddressMode *am = &dm->BdProp->AddrMode->AieMlMultiDimAddr;
            r->iter_idx = am->IterCurr.Idx;
            r->iter_wrap_mask = am->Iter.Wrap.Idx == am->IterCurr.Idx ? am->Iter.Wrap.Mask : 0U;
        }
        const XAie_StrmMod *sm = dev->DevProp.DevMod[tt].StrmSw;
        if (sm) { /* master ports, slave ports and slave slots sit in the first 2 KiB of the module's block */
            const uint32_t lo = sm->MstrConfigBaseAddr & ~0xFFFU;
            if ((sm->SlvConfigBaseAddr & ~0x7FFU) == lo && (sm->MstrConfigBaseAddr & ~0x7FFU) == lo)
                r->ss_lo = lo, r->ss_hi = lo + 0x800U;
        }
    }
}

int rt_seq_shadow_attach(XAie_DevInst *dev) {
    if (!dev || !dev->Backend)
        return 0;
    if (dev->Backend == &s_sh_backend && dev == s_sh_dev && dev->IOInst == s_sh_io)
        return 1;
    if (dev->Backend != &s_sh_backend) {
        if (dev->Backend->Type != XAIE_IO_BACKEND_BAREMETAL || dev->DevProp.DevGen == XAIE_DEV_GEN_AIE)
            return 0;
        s_sh_orig = dev->Backend;
        s_sh_backend = *dev->Backend;
        s_sh_backend.Ops.Write32 = rt_sh_write32;
        s_sh_backend.Ops.BlockWrite32 = rt_sh_block_write32;
        s_sh_backend.Ops.MaskWrite32 = rt_sh_mask_write32;
        s_sh_backend.Ops.RunOp = rt_sh_run_op;
        dev->Backend = &s_sh_backend;
    }
    /* a device set up (again): its registers are as the set-up left them, not as the shadow says */
    s_sh_dev = dev, s_sh_io = dev->IOInst;
    s_sh_row_shift = dev->DevProp.RowShift;
    s_sh_row_mask = (1U << (dev->DevProp.ColShift - dev->DevProp.RowShift)) - 1U;
    rt_sh_rows(dev);
    rt_seq_shadow_forget();
    return 1;
}

void rt_seq_shadow_stats(unsigned long *v) {
    for (int i = 0; i < RT_SEQ_SHADOW_STATS; i++)
        v[i] = s_sh_stat[i];
#ifdef AIEHLC_SHADOW_HIST
    rt_shh_print();
#endif
}

/* A route delta (generated: a list of aie-rt stream-switch calls, ~1.1 us each) as the plain register writes it
 * issues: recorded on its first run, replayed through the shadow afterwards. 1: done (run or replayed); 0: the
 * caller runs xfer itself (no shadow on this device, the table is full, or the delta is not plain writes). */
#define RT_SH_RR_MAX 512
#define RT_SH_RR_WORDS 2048U
static struct {
    void (*fn)(XAie_DevInst *);
    uint32_t *w; /* (register, value) pairs; NULL: not replayable */
    uint32_t n;
} s_sh_rr[RT_SH_RR_MAX];
static int s_sh_rr_n;
int rt_seq_shadow_route(XAie_DevInst *dev, void (*xfer)(XAie_DevInst *)) {
    if (!xfer || dev != s_sh_dev || !dev || dev->Backend != &s_sh_backend || dev->IOInst != s_sh_io)
        return 0;
    for (int i = 0; i < s_sh_rr_n; i++)
        if (s_sh_rr[i].fn == xfer) {
            if (!s_sh_rr[i].w)
                return 0;
            for (uint32_t k = 0U; k < s_sh_rr[i].n; k++)
                (void)rt_sh_put(s_sh_io, (u64)s_sh_rr[i].w[2U * k], s_sh_rr[i].w[2U * k + 1U]);
            s_sh_stat[RT_SEQ_SHADOW_REPLAYS]++;
            return 1;
        }
    if (s_sh_rr_n >= RT_SH_RR_MAX)
        return 0;
    static uint32_t buf[2U * RT_SH_RR_WORDS];
    s_sh_rec = buf, s_sh_rec_n = 0U, s_sh_rec_cap = RT_SH_RR_WORDS, s_sh_rec_bad = 0;
    xfer(dev);
    s_sh_rec = NULL;
    s_sh_rr[s_sh_rr_n].fn = xfer, s_sh_rr[s_sh_rr_n].n = s_sh_rec_n, s_sh_rr[s_sh_rr_n].w = NULL;
    if (!s_sh_rec_bad) {
        uint32_t *w = (uint32_t *)malloc((size_t)(s_sh_rec_n ? s_sh_rec_n : 1U) * 2U * sizeof(uint32_t));
        if (w)
            memcpy(w, buf, (size_t)s_sh_rec_n * 2U * sizeof(uint32_t));
        s_sh_rr[s_sh_rr_n].w = w;
    }
    s_sh_rr_n++;
    return 1;
}
