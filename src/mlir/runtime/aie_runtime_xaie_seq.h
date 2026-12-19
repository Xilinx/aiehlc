/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
#ifndef AIE_RUNTIME_XAIE_SEQ_H
#define AIE_RUNTIME_XAIE_SEQ_H

#include <stdint.h>
#include <xaiengine.h>

#include "aie_runtime_control_plan.h"
#include "aie_runtime_device.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int32_t bd_id, len, next_bd, enable_packet, packet_id;
    int32_t acquire_lock_id, acquire_lock_val, release_lock_id, release_lock_val;
    int32_t out_of_order_bd_id, num_dims;
    int32_t stride[4], wrap[4];
    int32_t iter_step_size, iter_wrap;
    int ooo;
} rt_seq_bd_args;

/* AXI burst length (beats) for every shim BD built by rt_seq_bd_desc.
 * AIE2PS also accepts 32; override with -DRT_SEQ_SHIM_AXI_BURST=... */
#ifndef RT_SEQ_SHIM_AXI_BURST
#define RT_SEQ_SHIM_AXI_BURST RT_DEV_SHIM_AXI_BURST
#endif
/* AxCACHE / AxQOS for the same BDs (XAie_DmaSetAxi). 0 = device
 * non-bufferable, the driver default; override with -DRT_SEQ_SHIM_AXI_CACHE=... */
#ifndef RT_SEQ_SHIM_AXI_CACHE
#define RT_SEQ_SHIM_AXI_CACHE RT_DEV_SHIM_AXI_CACHE
#endif
#ifndef RT_SEQ_SHIM_AXI_QOS
#define RT_SEQ_SHIM_AXI_QOS RT_DEV_SHIM_AXI_QOS
#endif

void rt_seq_shim_axi_override(XAie_DevInst *dev, uint8_t burst, uint8_t qos);

/* 1: MemTile BD addresses / lock ids are DMA-view values (no own-window remap); __Runtime_memtile_dma_view */
extern int rt_seq_mt_dma_view;
AieRC rt_seq_bd_desc(XAie_DevInst *dev, XAie_LocType tile, uint64_t dma_addr, const rt_seq_bd_args *a,
                     XAie_DmaDesc *desc);

/* Walked footprint (bytes) of a built MemTile BD descriptor; rt_seq_bd_desc rejects (ERROR, rc
 * XAIE_INVALID_ARGS) an own-window MemTile BD whose walk ends past 0x100000 and counts it here. */
uint64_t rt_seq_mt_span_bytes(const XAie_DmaDesc *desc);
extern unsigned rt_seq_mt_span_errors;

AieRC rt_seq_channel_ooo_desc(XAie_DevInst *dev, XAie_LocType tile, XAie_DmaChannelDesc *desc);

AieRC rt_seq_start_queue(XAie_DevInst *dev, XAie_LocType tile, uint8_t channel, XAie_DmaDirection dir, uint8_t bd_id,
                         int32_t repeat);

#define RT_SEQ_SHIM_BD_ADDR_W0 1U
#define RT_SEQ_SHIM_BD_ADDR_W1 2U
#define RT_SEQ_SHIM_BD_ADDR_W2 8U
AieRC rt_seq_shim_bd_addr_fields(XAie_DevInst *dev, XAie_LocType tile, uint64_t addr, uint32_t f[3]);
AieRC rt_seq_shim_bd_len_update(XAie_DevInst *dev, XAie_LocType tile, uint8_t bd, uint32_t len_bytes);
AieRC rt_seq_shim_bd_addr_update(XAie_DevInst *dev, XAie_LocType tile, uint8_t bd, uint64_t addr, uint64_t old);
AieRC rt_seq_shim_bd_iter_update(XAie_DevInst *dev, XAie_LocType tile, uint8_t bd, int32_t step_bytes, int32_t wrap);
AieRC rt_seq_shim_bd_iter_current(XAie_DevInst *dev, XAie_LocType tile, uint8_t bd, uint32_t *cur);

StrmSwPortType rt_seq_acr_port(acr_port p);
uint8_t rt_seq_acr_chan(acr_port p, int is_master, uint8_t idx);

AieRC rt_seq_row_op(XAie_DevInst *dev, const acr_op *op);

/* Register shadow (aie_runtime_xaie_seq.c, "Register shadow"): a filter in front of the device's IO backend that
 * drops register writes of the value the register holds (BD words of shim / MemTile DMAs, stream-switch ports)
 * and turns their masked writes into plain ones. Opt-in (__Runtime_reg_shadow_enable). */
enum {
    RT_SEQ_SHADOW_WRITTEN = 0, /* register writes issued while attached (shadowed or not) */
    RT_SEQ_SHADOW_SKIPPED,     /* writes dropped: the register holds the value */
    RT_SEQ_SHADOW_READS_SAVED, /* masked writes served from the shadow (no register read) */
    RT_SEQ_SHADOW_REPLAYS,     /* route deltas replayed as recorded writes */
    RT_SEQ_SHADOW_FORGETS,     /* the shadow was cleared (attach, partition reset, backend operation) */
    RT_SEQ_SHADOW_STATS
};
int rt_seq_shadow_attach(XAie_DevInst *dev); /* 1: the device's writes go through the shadow (idempotent) */
void rt_seq_shadow_lean(int on);             /* also the shim DMA mux and channel control registers (default off) */
void rt_seq_shadow_forget(void);             /* the registers were reset behind the backend */
void rt_seq_shadow_stats(unsigned long *v);  /* RT_SEQ_SHADOW_STATS counters */
int rt_seq_shadow_route(XAie_DevInst *dev, void (*xfer)(XAie_DevInst *));

#ifdef __cplusplus
}
#endif

#endif
