/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

#ifndef AIE_RUNTIME_H
#define AIE_RUNTIME_H

#include "xaiengine.h"
#ifndef XAIE_ROUTING_H
#ifdef __cplusplus
extern "C" {
#endif
#include <aie_codegen_inc/xaie_routing.h>
#ifdef __cplusplus
}
#endif
#endif
#include <stdio.h>
#include <string.h>
// #include <stdint.h>
#include "aie_runtime_control_plan.h"

// Runtime structures wrapping XAie types
typedef struct {
    XAie_DmaDesc desc;
    XAie_LocType tile_loc;
    uint8_t channel_id;
    uint8_t bd_id;
    XAie_DmaDirection direction;
    XAie_MemInst *mem;
} struct_io;

typedef struct {
    struct_io io;
    uint32_t timeout_us;
} struct_ioevent;

typedef struct {
    XAie_LocType *tiles;
    uint32_t num_tiles;
    unsigned char **elf_buffers;
} struct_kernel_group;

typedef struct {
    XAie_LocType *tiles;
    uint32_t num_tiles;
    uint32_t timeout_us;
} struct_event;

typedef struct __Runtime_CtrlRowFabric_s __Runtime_CtrlRowFabric;

// Global routing instance (kept for legacy path)
extern XAie_RoutingInstance *g_RoutingInst;

extern XAie_DevInst *g_DevInst;
XAie_DevInst *getOrCreateDeviceInstance(void);

// Debug level: bits 0-3 = verbosity (0-15), bits 4-31 = feature flags
// Use AIE_DEBUG_LEVEL(v) to extract verbosity, AIE_DEBUG_HAS_FLAG(v, flag) to test flags
#define AIE_DEBUG_LEVEL(v) ((v) & 0xF)
#define AIE_DEBUG_FLAG_DISABLE_MULTID_DIM_DMA (1 << 4)
#define AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN (1 << 5)
// When set, device init arms our own MM2S BD-finished perf counters (MEM
// module counters 0/1) across the whole partition via
// __Runtime_perfcnt_setup_mm2s_bd_finished_partition(); teardown reads them
// back. These are the same counters aiegdb.py "dma counter" reads (0x11020/24).
#define AIE_DEBUG_FLAG_MM2SBDFINISH_COUNTER (1 << 6)
#define AIE_DEBUG_FLAG_CORE_PERF_COUNTER (1 << 8)
// bit 7 reserved
// bit 8 reserved
/* When set, enable informational runtime log output (AIEHLC_LOG).
 * Usage: #pragma aie_debug_level(AIE_DEBUG_LOG) */
#define AIE_DEBUG_LOG (1 << 9)
/* Kernel klog (#pragma aie_debug_level(AIE_KERNEL_CONFIG_TRACE)): kc.sh compiles
 * klog() into the kernel, and the host prints every launched core's klog region
 * after the launch. Without AIE_DEBUG_LOG that is the ONLY dump printed; with it,
 * the klog is part of the full AieRt_DebugSnapshot instead. */
#define AIE_DEBUG_FLAG_KERNEL_CONFIG_TRACE (1 << 10)
#define AIE_DEBUG_HAS_FLAG(v, flag) (((v) & (flag)) != 0)
extern int g_runtime_debug_level;

/* Gate for informational runtime logs.
 * Enable with: #pragma aie_debug_level(AIE_DEBUG_LOG)
 * Errors/failures print unconditionally regardless of this flag.
 * Usage:  AIEHLC_LOG(printf("...", args)); */
#define AIEHLC_LOG_ENABLED() AIE_DEBUG_HAS_FLAG(g_runtime_debug_level, AIE_DEBUG_LOG)
#define AIEHLC_KLOG_ENABLED() AIE_DEBUG_HAS_FLAG(g_runtime_debug_level, AIE_DEBUG_FLAG_KERNEL_CONFIG_TRACE)
/* clang-format off */
#define AIEHLC_LOG(stmt) do { if (AIEHLC_LOG_ENABLED()) { stmt; } } while (0)
/* clang-format on */

// Type aliases for emitted host code (uses "io", "event", etc. without "struct" prefix)
typedef struct_io io;
typedef struct_ioevent ioevent;
typedef struct_kernel_group kernel_group;
typedef struct_event event;

// ---------------------------------------------------------------------------
// PartitionTensor: data partitioning for multi-tile tensor distribution
// ---------------------------------------------------------------------------

#define PARTITION_MAX_DIMS 8

typedef struct {
    void *data;
    size_t elem_size;
    int ndim;
    int64_t original_shape[PARTITION_MAX_DIMS];
    int64_t partition_shape[PARTITION_MAX_DIMS];
    int partition_dim;
    int num_partitions;
    int hw_axis_owner; /* 0=row, 1=col */
    int replicate_on;  /* 0=row, 1=col, -1=none */
} PartitionTensor;

/* Pass a raw void* buffer through as a void* argument (used by ScheduleCanonicalize
 * DDR init chain lowering: bind_core_buffer emits L1 offsets as raw void* values). */
#define __runtime_buffer_arg(p) ((void *)(p))

/* Compute a byte offset into a DDR buffer (used by dfschedule.buffer_view lowering) */
static inline void *__runtime_buffer_offset(void *base, int64_t offset) { return (void *)((char *)base + offset); }

/* Plain malloc/free/memcpy for DDR buffers allocated by the host init chain.
 * These wrap the standard C library so host.cc does not need to include <stdlib.h>. */
void *__Runtime_malloc(size_t bytes);
void __Runtime_free(void *ptr);
void __Runtime_memcpy(void *dst, const void *src, size_t bytes);

/* 64-byte aligned allocation for DDR buffers requiring alignment. */
void *__Runtime_Alloc(size_t bytes);

/* Legacy stub (no-op in VAddr mode; kept for backward compat) */
void __Runtime_free_all_allocs(void);

static inline void __Runtime_Partition_Print(void *data, size_t elem_size, int ndim,
        const int64_t *original_shape,
        const int64_t *partition_shape, int partition_dim,
        int num_partitions, int hw_axis_owner, int replicate_on) {
    if (AIE_DEBUG_LEVEL(g_runtime_debug_level) > 0) {
        size_t total_elems = 1;
        printf("[__Runtime_init_PartitionTensor] data=%p elem_size=%zu ndim=%d "
               "partition_dim=%d num_partitions=%d hw_axis_owner=%d replicate_on=%d\n",
               data, elem_size, ndim, partition_dim, num_partitions, hw_axis_owner, replicate_on);
        printf("  original_shape=[");
        for (int i = 0; i < ndim; i++) {
            printf("%s%lld", i ? "," : "", (long long)original_shape[i]);
            total_elems *= (size_t)original_shape[i];
        }
        printf("] partition_shape=[");
        for (int i = 0; i < ndim; i++)
            printf("%s%lld", i ? "," : "", (long long)partition_shape[i]);
        printf("]\n");
        if (data) {
            elem_size = 4;
            printf("  data[%zu elems, %zu bytes each]:", total_elems, elem_size);
            for (size_t i = 0; i < total_elems; i++) {
                if (i % 16 == 0)
                    printf("\n    [%4zu]", i);
                if (elem_size == 1)
                    printf(" %4d", (int)((int8_t *)data)[i]);
                else if (elem_size == 2)
                    printf(" %6d", (int)((int16_t *)data)[i]);
                else if (elem_size == 4)
                    printf(" %11d", ((int32_t *)data)[i]);
                else
                    printf(" 0x%llx", (unsigned long long)((uint64_t *)data)[i]);
            }
            printf("\n");
        }
    }
}

static inline PartitionTensor __Runtime_init_PartitionTensor(void *data, size_t elem_size, int ndim,
                                                             const int64_t *original_shape,
                                                             const int64_t *partition_shape, int partition_dim,
                                                             int num_partitions, int hw_axis_owner, int replicate_on) {
    PartitionTensor pt;
    pt.data = data;
    pt.elem_size = elem_size;
    pt.ndim = ndim;
    for (int i = 0; i < ndim && i < PARTITION_MAX_DIMS; i++) {
        pt.original_shape[i] = original_shape[i];
        pt.partition_shape[i] = partition_shape[i];
    }
    pt.partition_dim = partition_dim;
    pt.num_partitions = num_partitions;
    pt.hw_axis_owner = hw_axis_owner;
    pt.replicate_on = replicate_on;
    __Runtime_Partition_Print(data, elem_size, ndim, original_shape, partition_shape, partition_dim, num_partitions, hw_axis_owner, replicate_on);
    return pt;
}

static inline void *__Runtime_get_partition_slice(PartitionTensor *pt, int partition_idx) {
    if (partition_idx < 0 || partition_idx >= pt->num_partitions)
        return NULL;
    size_t slice_size = pt->elem_size;
    for (int i = 0; i < pt->ndim; i++) {
        slice_size *= pt->partition_shape[i];
    }
    return (void *)((char *)pt->data + partition_idx * slice_size);
}

static inline PartitionTensor __Runtime_extract_slice_contiguous_2d(PartitionTensor src, int off0, int off1, int size0,
                                                                    int size1) {
    PartitionTensor result;
    result.elem_size = src.elem_size;
    result.ndim = 2;
    result.partition_dim = -1;
    result.num_partitions = 1;
    result.hw_axis_owner = src.hw_axis_owner;
    result.replicate_on = src.replicate_on;
    result.original_shape[0] = size0;
    result.original_shape[1] = size1;
    result.partition_shape[0] = size0;
    result.partition_shape[1] = size1;
    size_t byte_offset = (off0 * src.original_shape[1] + off1) * src.elem_size;
    result.data = (void *)((char *)src.data + byte_offset);
    return result;
}

static inline PartitionTensor __Runtime_extract_slice_strided_2d(XAie_DevInst *dev_inst, PartitionTensor src, int off0,
                                                                 int off1, int size0, int size1) {
    PartitionTensor result;
    result.elem_size = src.elem_size;
    result.ndim = 2;
    result.partition_dim = -1;
    result.num_partitions = 1;
    result.hw_axis_owner = src.hw_axis_owner;
    result.replicate_on = src.replicate_on;
    result.original_shape[0] = size0;
    result.original_shape[1] = size1;
    result.partition_shape[0] = size0;
    result.partition_shape[1] = size1;
    size_t dst_size = (size_t)size0 * size1 * src.elem_size;
    void *dst = (void *)malloc(dst_size);
    result.data = dst;
    if (!dst)
        return result;
    char *d = (char *)dst;
    char *s = (char *)src.data;
    int elem_size = src.elem_size;
    int src_dim1 = src.original_shape[1];
    for (int i = 0; i < size0; i++) {
        int src_idx = ((off0 + i) * src_dim1 + off1) * elem_size;
        int dst_idx = (i * size1) * elem_size;
        memcpy(d + dst_idx, s + src_idx, size1 * elem_size);
    }
    return result;
}

// ---------------------------------------------------------------------------
// Runtime API declarations
// Reference: aieml_perf.cc for XAie API usage patterns
// ---------------------------------------------------------------------------

// Routing init (takes explicit dev pointer)
void __Runtime_routing_init(XAie_DevInst *dev);
// Device teardown (takes explicit dev pointer)
AieRC __Runtime_device_teardown(XAie_DevInst *dev);
/* swap the shim-BD control-packet batch state (one copy per cooperatively scheduled engine) */
size_t __Runtime_ctrl_shim_bd_state_bytes(void);
void __Runtime_ctrl_shim_bd_state_save(void *dst);
void __Runtime_ctrl_shim_bd_state_load(const void *src);
/* called inside the shim-BD batch ack wait (a cooperative app yields there); NULL = spin */
void __Runtime_set_wait_hook(void (*hook)(void));
/* Several host cores (bare metal): a core that drives its own partition calls __Runtime_core_bind(slot),
 * slot 1 .. 7, once before its first runtime call; the run-phase state (shim-BD batches, kernel loads, the
 * cached GO packet, the wait hook) is then that core's own. Unbound cores are slot 0. Initialization
 * (partitions, control plans) must run on one core. */
/* A shim-BD batch sent by someone else (the shim uC): export the open batch's packets instead of kicking
 * it, and start an exported copy with plain driver calls (recordable in an XAie transaction). */
int __Runtime_ctrl_shim_bd_export(uint32_t *dst, uint32_t cap, uint32_t *seg_words);
int __Runtime_ctrl_shim_bd_start_exported(__Runtime_CtrlRowFabric *f, const uint32_t *src, const uint32_t *seg_words);
void __Runtime_ctrl_shim_bd_disarm(void);
AieRC __Runtime_ctrl_row_broadcast_arm(__Runtime_CtrlRowFabric *f, uint32_t tile_addr, const uint32_t *data,
                                       uint32_t nwords, int32_t bd_id, int32_t mm2s_ch, uint32_t *queue_reg,
                                       uint32_t *queue_val);
int __Runtime_ctrl_shim_bd_ack_channel(void);
int __Runtime_ctrl_kernel_pkt_stage(__Runtime_CtrlRowFabric *f, const unsigned char *elf, int32_t bd_id,
                                    int32_t mm2s_ch, uint32_t *regs, uint32_t *vals, int cap);
void __Runtime_core_bind(int slot);
int __Runtime_core_slot(void);

// Enable each AIE core tile's processor bus so the core can write its own
// memory-module DMA/lock registers (required for KERNELCONFIGOFFLOAD, where
// kernel.cc self-programs its DMA via MMIO). Iterates the partition's core
// tiles calling XAie_CoreProcessorBusEnable. Gen2 + Gen5 baremetal; no-op
// elsewhere. Safe to call unconditionally (only enables bus access).
AieRC __Runtime_enable_core_proc_bus(XAie_DevInst *dev);

// ---------------------------------------------------------------------------
// Explicit init/teardown: heap-allocates XAie_DevInst, returns pointer.
// Caller owns the returned pointer and must call __Runtime_explicit_teardown().
// ---------------------------------------------------------------------------
XAie_DevInst *__Runtime_explicit_init(void);
XAie_DevInst *__Runtime_explicit_init_partition(int startCol, int numCols);
void __Runtime_explicit_teardown(XAie_DevInst *dev);

// ---------------------------------------------------------------------------
// Partition registry: init-once, get-existing, teardown-all.
// Used by the multi-kernel/multi-partition programming model.
// Each aieMesh carries a meshId; the runtime tracks which meshIds have been
// initialized. If already initialized, skip re-init and return the existing
// XAie_DevInst*. aieArray::synchronize() calls __Runtime_teardown_all().
// ---------------------------------------------------------------------------
int __Runtime_partition_is_initialized(int meshId);
XAie_DevInst *__Runtime_get_partition_dev(int meshId);
void __Runtime_register_partition(int meshId, XAie_DevInst *dev);
void __Runtime_teardown_all(void);

// Convenience: check-init-register in one call.
// If meshId is already initialized, returns the existing XAie_DevInst*.
// Otherwise calls __Runtime_explicit_init_partition() and registers it.
XAie_DevInst *__Runtime_init_mesh_partition(int meshId, int startCol, int numCols);
// The same, with the calling library's own routing function (generated
// aieArray::partition passes &routing). A meshId set up with a different
// routing -- another aiehlc library in the same ELF -- is torn down and
// re-initialized, so several user-kernel libraries can coexist in one ELF.
XAie_DevInst *__Runtime_init_mesh_partition_with(int meshId, int startCol, int numCols, void (*route)(XAie_DevInst *));
// One-shot hint: the NEXT __Runtime_init_mesh_partition_with call returns the
// partition registered for its meshId whatever routing set it up (initializing
// one as usual if none is). Generated aieArray::partition() always passes the
// first kernel's routing, so a multi-kernel app (aiednn eager) calls this right
// before it; the exact-routing check in __aie_launch then re-initializes only
// when the launched kernel's routing is not the one on the partition.
void __Runtime_partition_reuse_next(void);

// DMA and data movement
XAie_DmaDesc __Runtime_dma_bd_config(XAie_DevInst *dev, XAie_LocType tile, void *buffer, int32_t bd_id, int32_t len,
                                     int32_t next_bd, int32_t enable_packet, int32_t packet_id, int32_t acquire_lock_id,
                                     int32_t acquire_lock_val, int32_t release_lock_id, int32_t release_lock_val,
                                     int32_t out_of_order_bd_id);

// Multi-dimensional BD addressing for DMA-driven transpose/reshape.
// Uses XAie_DmaSetMultiDimAddr with stride/wrap descriptors instead of
// simple XAie_DmaSetAddrLen. num_dims controls how many dim pairs are active
// (max 4). Unused dims should have stride=0, wrap=0.
XAie_DmaDesc __Runtime_dma_bd_config_multidim(XAie_DevInst *dev, XAie_LocType tile, void *buffer, int32_t bd_id,
                                              int32_t len, int32_t next_bd, int32_t enable_packet, int32_t packet_id,
                                              int32_t acquire_lock_id, int32_t acquire_lock_val,
                                              int32_t release_lock_id, int32_t release_lock_val,
                                              int32_t out_of_order_bd_id, int32_t num_dims, int32_t dim_stride0,
                                              int32_t dim_wrap0, int32_t dim_stride1, int32_t dim_wrap1,
                                              int32_t dim_stride2, int32_t dim_wrap2, int32_t dim_stride3,
                                              int32_t dim_wrap3);

// Multi-dimensional BD with OOO iteration support.
// Configures D0-D2 address dimensions plus a separate iteration dimension
// for out-of-order packet reception where the BD re-executes iter_wrap times
// with address advancing by iter_step_size bytes between each OOO packet.
XAie_DmaDesc __Runtime_dma_bd_config_multidim_ooo(XAie_DevInst *dev, XAie_LocType tile, void *buffer, int32_t bd_id,
                                                  int32_t len, int32_t next_bd, int32_t enable_packet,
                                                  int32_t packet_id, int32_t acquire_lock_id, int32_t acquire_lock_val,
                                                  int32_t release_lock_id, int32_t release_lock_val,
                                                  int32_t out_of_order_bd_id, int32_t num_dims, int32_t dim_stride0,
                                                  int32_t dim_wrap0, int32_t dim_stride1, int32_t dim_wrap1,
                                                  int32_t dim_stride2, int32_t dim_wrap2, int32_t iter_step_size,
                                                  int32_t iter_wrap);

// Enable out-of-order BD execution on a DMA channel.
// When enabled, the DMA engine selects BDs based on the out_of_order_bd_id
// field in incoming packet headers, bypassing normal sequential BD chaining.
// Used on shim S2MM channels for gathering output data from multiple core tiles.
void __Runtime_dma_channel_enable_ooo(XAie_DevInst *dev, XAie_LocType tile, int32_t channel, XAie_DmaDirection dir);
// Memtile output join (doc/design/memtile_staging.md stage 1): program the memtile
// above @shim to collect a core row's @n packet-merged C tiles of @tile_bytes each and
// re-emit them row-major; then one linear shim S2MM BD. Variadic tail of setup: n pairs
// (int32_t out-of-order BD id, void *DDR target of that core's tile); of shim_bd: n DDR targets.
// @c_blocked: the core writes C in mmul<4,8,8> block order; the memtile S2MM lands it row-major.
void __Runtime_memtile_join_setup(XAie_DevInst *dev, XAie_LocType shim, int32_t shim_ch, int32_t n, int32_t tile_bytes,
                                  int32_t c_blocked, ...);
XAie_DmaDesc __Runtime_memtile_join_shim_bd(XAie_DevInst *dev, XAie_LocType shim, int32_t bd, int32_t n,
                                            int32_t tile_bytes, ...);
// Diagnosis: print each joined memtile's locks and pending BDs, plus its shim S2MM.
void __Runtime_memtile_join_report(XAie_DevInst *dev);
// Memtile input staging (stages 2-3): terminate a shim MM2S input stream in the memtile
// above it and re-send it packed into the mmul<4,8,8> block layout; @kind 0 = A, 1 = B^T.
void __Runtime_memtile_stage_input_setup(XAie_DevInst *dev, XAie_LocType shim, int32_t shim_ch, int32_t kind);
// Memtile-resident weights (#pragma memtile_staging(weights)): call before a launch to name
// the B block it uses (0 = no caching); tail_rows = rows at the end of every window that
// change on every call (refreshed from DDR even on a hit).
void __Runtime_memtile_weights_key(uint64_t key, int32_t tail_rows);
/* after the key: only the first head_rows rows (+ the tail rows) of each window are read by the cores,
 * so a miss transfers head + tail rows from DDR instead of the whole window (head == tail only;
 * 0 = whole window). Reset to 0 by every __Runtime_memtile_weights_key. */
void __Runtime_memtile_weights_head(int32_t head_rows);
// 1 if a launch with this key will hit on every weight channel (two blocks per channel, LRU):
// the app may then skip rewriting the static rows; 0 = copy the whole block.
int __Runtime_memtile_weights_cached(uint64_t key);
// Forget every memtile weight slot (their BDs are reprogrammed and the next launch misses): a reloaded
// kernel ELF's first launch (persist_transform: megakernel switch) reconfigures the memtiles from its
// own host_first, so the slots' BDs and contents can no longer be trusted.
void __Runtime_memtile_weights_invalidate(void);
// One-shot: skip the next deferred device sync of exactly this buffer (caller flushed what it wrote).
void __Runtime_sync_skip_next(const void *ptr);
struct_ioevent __Runtime_memtile_weights_start(XAie_DevInst *dev, XAie_LocType shim, void *buffer, int32_t bd_id,
                                               int32_t len, int32_t next_bd, int32_t enable_packet, int32_t packet_id,
                                               int32_t acq_id, int32_t acq_val, int32_t rel_id, int32_t rel_val,
                                               int32_t ooo, int32_t num_dims, int32_t s0, int32_t w0, int32_t s1,
                                               int32_t w1, int32_t s2, int32_t w2, int32_t iter_step, int32_t iter_wrap,
                                               int32_t shim_ch, int32_t repeat);
struct_ioevent __Runtime_memtile_weights_start_n(XAie_DevInst *dev, XAie_LocType shim, void *buffer, int32_t bd_id,
                                                 int32_t len, int32_t next_bd, int32_t enable_packet, int32_t packet_id,
                                                 int32_t acq_id, int32_t acq_val, int32_t rel_id, int32_t rel_val,
                                                 int32_t ooo, int32_t num_dims, int32_t s0, int32_t w0, int32_t s1,
                                                 int32_t w1, int32_t s2, int32_t w2, int32_t iter_step,
                                                 int32_t iter_wrap, int32_t shim_ch, int32_t repeat, int32_t n,
                                                 int64_t b_step, int32_t b_period);
/* n GEMM tiles per launch (persist_transform host_tile_n_start; aie_runtime.c) */
XAie_DmaDesc __Runtime_ntile_bd_a(XAie_DevInst *dev, XAie_LocType tile, void *buffer, int32_t bd_id, int32_t len,
                                  int32_t next_bd, int32_t enable_packet, int32_t packet_id, int32_t acq_id,
                                  int32_t acq_val, int32_t rel_id, int32_t rel_val, int32_t ooo, int32_t num_dims,
                                  int32_t s0, int32_t w0, int32_t s1, int32_t w1, int32_t s2, int32_t w2,
                                  int32_t iter_step, int32_t iter_wrap, int32_t n, int64_t a_step);
XAie_DmaDesc __Runtime_ntile_bd_c(XAie_DevInst *dev, XAie_LocType tile, void *buffer, int32_t bd_id, int32_t len,
                                  int32_t next_bd, int32_t enable_packet, int32_t packet_id, int32_t acq_id,
                                  int32_t acq_val, int32_t rel_id, int32_t rel_val, int32_t ooo, int32_t num_dims,
                                  int32_t s0, int32_t w0, int32_t s1, int32_t w1, int32_t s2, int32_t w2, int32_t s3,
                                  int32_t w3, int32_t n, int64_t c_step);

struct_io __Runtime_dma_createio(XAie_LocType tile_loc, XAie_DmaDesc dma_desc, int32_t channel_id, int32_t bd_id,
                                 XAie_DmaDirection direction, XAie_MemInst *mem);
/* 4-arg version for emitted host code (mem = NULL) */
struct_io __Runtime_dma_createio_4(XAie_LocType tile_loc, XAie_DmaDesc dma_desc, int32_t channel_id, int32_t bd_id,
                                   XAie_DmaDirection direction);

struct_ioevent __Runtime_startio(XAie_DevInst *dev, struct_io io, int32_t bd_id, int32_t repeat);
struct_ioevent _Runtime_startio_ooo(XAie_DevInst *dev, struct_io io, int32_t bd_id, int32_t repeat);

// Set the active kernel ELF binary for the next load_kernel_group call.
// In multi-kernel mode, host code calls this before each host_canonicalized_<name>().
void __Runtime_set_kernel_elf(unsigned char *elf_start);

// Kernel management (all take explicit XAie_DevInst*)
struct_kernel_group __Runtime_load_kernel_group(XAie_DevInst *dev, XAie_LocType *tiles, int32_t num_tiles,
                                                unsigned char **elf_buffers);
struct_kernel_group __Runtime_load_kernel_group_nt(XAie_DevInst *dev, XAie_LocType *tiles, int n);
struct_kernel_group __Runtime_load_kernel_group_4t(XAie_DevInst *dev, XAie_LocType t0, XAie_LocType t1, XAie_LocType t2,
                                                   XAie_LocType t3, int n);
struct_kernel_group __Runtime_load_kernel_group_8t(XAie_DevInst *dev, XAie_LocType t0, XAie_LocType t1, XAie_LocType t2,
                                                   XAie_LocType t3, XAie_LocType t4, XAie_LocType t5, XAie_LocType t6,
                                                   XAie_LocType t7, int n);
struct_kernel_group __Runtime_load_kernel_group_16t(XAie_DevInst *dev, XAie_LocType t0, XAie_LocType t1,
                                                    XAie_LocType t2, XAie_LocType t3, XAie_LocType t4, XAie_LocType t5,
                                                    XAie_LocType t6, XAie_LocType t7, XAie_LocType t8, XAie_LocType t9,
                                                    XAie_LocType t10, XAie_LocType t11, XAie_LocType t12,
                                                    XAie_LocType t13, XAie_LocType t14, XAie_LocType t15, int n);
struct_kernel_group __Runtime_load_kernel_group_32t(
    XAie_DevInst *dev, XAie_LocType t0, XAie_LocType t1, XAie_LocType t2, XAie_LocType t3, XAie_LocType t4,
    XAie_LocType t5, XAie_LocType t6, XAie_LocType t7, XAie_LocType t8, XAie_LocType t9, XAie_LocType t10,
    XAie_LocType t11, XAie_LocType t12, XAie_LocType t13, XAie_LocType t14, XAie_LocType t15, XAie_LocType t16,
    XAie_LocType t17, XAie_LocType t18, XAie_LocType t19, XAie_LocType t20, XAie_LocType t21, XAie_LocType t22,
    XAie_LocType t23, XAie_LocType t24, XAie_LocType t25, XAie_LocType t26, XAie_LocType t27, XAie_LocType t28,
    XAie_LocType t29, XAie_LocType t30, XAie_LocType t31, int n);
struct_kernel_group __Runtime_load_kernel_group_64t(
    XAie_DevInst *dev, XAie_LocType t0, XAie_LocType t1, XAie_LocType t2, XAie_LocType t3, XAie_LocType t4,
    XAie_LocType t5, XAie_LocType t6, XAie_LocType t7, XAie_LocType t8, XAie_LocType t9, XAie_LocType t10,
    XAie_LocType t11, XAie_LocType t12, XAie_LocType t13, XAie_LocType t14, XAie_LocType t15, XAie_LocType t16,
    XAie_LocType t17, XAie_LocType t18, XAie_LocType t19, XAie_LocType t20, XAie_LocType t21, XAie_LocType t22,
    XAie_LocType t23, XAie_LocType t24, XAie_LocType t25, XAie_LocType t26, XAie_LocType t27, XAie_LocType t28,
    XAie_LocType t29, XAie_LocType t30, XAie_LocType t31, XAie_LocType t32, XAie_LocType t33, XAie_LocType t34,
    XAie_LocType t35, XAie_LocType t36, XAie_LocType t37, XAie_LocType t38, XAie_LocType t39, XAie_LocType t40,
    XAie_LocType t41, XAie_LocType t42, XAie_LocType t43, XAie_LocType t44, XAie_LocType t45, XAie_LocType t46,
    XAie_LocType t47, XAie_LocType t48, XAie_LocType t49, XAie_LocType t50, XAie_LocType t51, XAie_LocType t52,
    XAie_LocType t53, XAie_LocType t54, XAie_LocType t55, XAie_LocType t56, XAie_LocType t57, XAie_LocType t58,
    XAie_LocType t59, XAie_LocType t60, XAie_LocType t61, XAie_LocType t62, XAie_LocType t63, int n);
struct_kernel_group __Runtime_load_kernel_group_4t_ctrl(XAie_DevInst *dev, __Runtime_CtrlRowFabric *fab,
                                                        XAie_LocType t0, XAie_LocType t1, XAie_LocType t2,
                                                        XAie_LocType t3, int n, int32_t bd_id, int32_t mm2s_ch);
struct_kernel_group __Runtime_load_kernel_group_8t_ctrl(
    XAie_DevInst *dev, __Runtime_CtrlRowFabric *fab, XAie_LocType t0, XAie_LocType t1, XAie_LocType t2,
    XAie_LocType t3, XAie_LocType t4, XAie_LocType t5, XAie_LocType t6, XAie_LocType t7, int n, int32_t bd_id,
    int32_t mm2s_ch);
struct_kernel_group __Runtime_load_kernel_group_16t_ctrl(
    XAie_DevInst *dev, __Runtime_CtrlRowFabric *fab, XAie_LocType t0, XAie_LocType t1, XAie_LocType t2,
    XAie_LocType t3, XAie_LocType t4, XAie_LocType t5, XAie_LocType t6, XAie_LocType t7, XAie_LocType t8,
    XAie_LocType t9, XAie_LocType t10, XAie_LocType t11, XAie_LocType t12, XAie_LocType t13, XAie_LocType t14,
    XAie_LocType t15, int n, int32_t bd_id, int32_t mm2s_ch);
/* 17..32 cores (a 4 x 6 or 4 x 8 mesh): the positional variant the pipeline emits for them */
struct_kernel_group __Runtime_load_kernel_group_32t(
    XAie_DevInst *dev, XAie_LocType t0, XAie_LocType t1, XAie_LocType t2, XAie_LocType t3, XAie_LocType t4,
    XAie_LocType t5, XAie_LocType t6, XAie_LocType t7, XAie_LocType t8, XAie_LocType t9, XAie_LocType t10,
    XAie_LocType t11, XAie_LocType t12, XAie_LocType t13, XAie_LocType t14, XAie_LocType t15, XAie_LocType t16,
    XAie_LocType t17, XAie_LocType t18, XAie_LocType t19, XAie_LocType t20, XAie_LocType t21, XAie_LocType t22,
    XAie_LocType t23, XAie_LocType t24, XAie_LocType t25, XAie_LocType t26, XAie_LocType t27, XAie_LocType t28,
    XAie_LocType t29, XAie_LocType t30, XAie_LocType t31, int n);
struct_kernel_group __Runtime_load_kernel_group_32t_ctrl(
    XAie_DevInst *dev, __Runtime_CtrlRowFabric *fab, XAie_LocType t0, XAie_LocType t1, XAie_LocType t2, XAie_LocType t3,
    XAie_LocType t4, XAie_LocType t5, XAie_LocType t6, XAie_LocType t7, XAie_LocType t8, XAie_LocType t9,
    XAie_LocType t10, XAie_LocType t11, XAie_LocType t12, XAie_LocType t13, XAie_LocType t14, XAie_LocType t15,
    XAie_LocType t16, XAie_LocType t17, XAie_LocType t18, XAie_LocType t19, XAie_LocType t20, XAie_LocType t21,
    XAie_LocType t22, XAie_LocType t23, XAie_LocType t24, XAie_LocType t25, XAie_LocType t26, XAie_LocType t27,
    XAie_LocType t28, XAie_LocType t29, XAie_LocType t30, XAie_LocType t31, int n, int32_t bd_id, int32_t mm2s_ch);

/* 33..MAX_KERNEL_TILES (144: the full 36 x 4 array) cores: n tiles follow as XAie_LocType varargs.
 * The pipeline emits these past 32 tiles; the positional variants above stay for <= 32. */
struct_kernel_group __Runtime_load_kernel_group_va(XAie_DevInst *dev, int n, ...);
struct_kernel_group __Runtime_load_kernel_group_va_ctrl(XAie_DevInst *dev, __Runtime_CtrlRowFabric *fab, int n,
                                                        int32_t bd_id, int32_t mm2s_ch, ...);

struct_event __Runtime_launch_kernel_group(XAie_DevInst *dev, struct_kernel_group kg);
/* M1.4.2 single-ELF chain: a fused kernel ELF exports a u32 global AIEHLC_CORE_MODE_SYM ("__aiehlc_mode") its
 * main() branches on. __Runtime_set_core_mode records @mode for @group; every following launch
 * (__Runtime_launch_kernel_group / _ctrl) writes it into each core tile's data memory after the load and before
 * core enable. Returns the number of core tiles whose ELF exports the symbol (0 = unfused ELF: a no-op).
 * The ELF blob pointer does not change with the mode, so PM warm-skip still hits across mode switches. */
#ifndef AIEHLC_CORE_MODE_SYM
#define AIEHLC_CORE_MODE_SYM "__aiehlc_mode"
#endif
int __Runtime_set_core_mode(struct_kernel_group group, uint32_t mode);
void __Runtime_core_mode_stats(unsigned *writes, unsigned *launches);
/* Host code that writes AIE program memory outside this runtime's loaders: the next load of every tile is cold. */
void __Runtime_pm_note_foreign_write(void);
struct_event __Runtime_launch_kernel_group_ctrl(XAie_DevInst *dev, __Runtime_CtrlRowFabric *fab,
                                                struct_kernel_group kg, int32_t bd_id, int32_t mm2s_ch);

void __Runtime_phase_cycles(unsigned long long *cyc, unsigned int *calls);
// M1.1 cumulative launch words (AIEHLC_PROFILING, zeros otherwise): MMIO words, control-packet words,
// words per phase [PH_KLOAD, PH_BDCFG, PH_COREEN, PH_STARTIO], BD configs, core resets, ring misses
void __Runtime_launch_words(unsigned long long *mmio_w, unsigned long long *cp_w, unsigned long long *ph_w,
                            unsigned int *bd_n, unsigned int *rst_n, unsigned long long *miss);
void __Runtime_wait_io_cycles(unsigned long long *cycles, unsigned int *calls);
// GAP-RT1: always-on wait_io time in generic-timer ticks (the XTime counter; aie_host_split.h ahs_now)
void __Runtime_host_split_wait_ticks(unsigned long long *ticks, unsigned int *calls);
void __Runtime_ctrl_kernel_pkt_set(const void *blob, unsigned int bytes);
void __Runtime_ctrl_kernel_pkt_post(const unsigned int *off, const unsigned int *val, unsigned int n);
void __Runtime_ctrl_core_enable_write(XAie_DevInst *dev, unsigned int *off, unsigned int *val);
void __Runtime_ctrl_core_status_reg(XAie_DevInst *dev, unsigned int *off, unsigned int *en_mask);
// Encode a kernel ELF once into the blob __Runtime_ctrl_kernel_pkt_set takes
// (malloc'd; NULL on failure) -- for callers that reload one kernel often.
void *__Runtime_ctrl_kernel_pkt_build(__Runtime_CtrlRowFabric *fab, const unsigned char *elf, unsigned int *bytes);
/* Control-packet ELF loads zero-fill each segment's .bss tail (default on, as XAie_LoadElfMem).
 * A persistent engine that swaps kernel ELFs mid-run and keeps state in .bss passes 0. */
void __Runtime_ctrl_elf_zero_bss(int on);
/* MemTile BD addressing (default 0): a MemTile BD address below 0x80000 is a tile-local offset (aiehlc
 * MemTile-resident tensors) and is moved into the own-tile window, lock ids 0..63 into 64..127. 1: the caller
 * gives DMA-view values -- 0x0.. is the WEST neighbour's memory, 0x100000.. the east one's -- kept as given
 * (a hand-written engine that reads its neighbours' MemTiles, e.g. yoloengine's on-chip layers). */
void __Runtime_memtile_dma_view(int on);
// Warm ctrl-plane ELF reload (program memory not resent when unchanged); default on.
void __Runtime_ctrl_elf_warm_enable(int on);
/* Lean kernel load through control packets: no zero fill of the kernel's DMA port buffers when they share a .bss
 * segment with other statics (default off; -DAIEHLC_KLOAD_LEAN=1 turns it on for a build). */
void __Runtime_ctrl_kload_lean(int on);
void __Runtime_ctrl_kload_lean_stats(unsigned long *bodies, unsigned long *words, unsigned long *loads);
/* The load options of ONE kernel group load (dfschedule.config.load_kernel_group {lean, skip_bss}): set in front of
 * the load, (-1, -1) behind it = the run time's own setting again. lean 0 / 1, skip_bss 0 / 1 / 2. */
void __Runtime_kload_opts(int lean, int skip_bss);
void __Runtime_ctrl_aot_register(const void *table);
void __Runtime_ctrl_aot_window(XAie_DevInst *dev, __Runtime_CtrlRowFabric *f, int nbuf, ...);
struct_ioevent __Runtime_ioevent_make(XAie_LocType tile, int32_t channel, int32_t bd_id, XAie_DmaDirection dir);
void __Runtime_kload_fill_cycles(unsigned long long *fill_cyc, unsigned int *fill_n, int *aot);
void __Runtime_kload_split_cycles(unsigned long long *elf_cyc, unsigned int *elf_n, unsigned long long *rst_cyc,
                                  unsigned int *rst_n);
void __Runtime_setup_split_cycles(unsigned long long *plan_cyc, unsigned int *plan_n, unsigned long long *sync_cyc,
                                  unsigned int *sync_n);
void __Runtime_pmap_print_cycles(unsigned long long *cyc, unsigned int *lines);

// Core enable (reference: aeg_runtime_api.cpp graph_api::run)
void __Runtime_core_run(XAie_DevInst *dev, XAie_LocType *tiles, uint32_t num_tiles);

// Synchronization
void __Runtime_wait_event(XAie_DevInst *dev, struct_event ev);
/* dataflow plan (dmaphop.plan): skip identical BD / ooo-channel rewrites; persistent kernel (go lock >= 0) */
void __Runtime_plan_setup(int bd_once, int persistent_go_lock);
void __Runtime_plan_context(int k); /* several persistent plans in one process: the plan the next launch belongs to (0..3) */
void __Runtime_plan_suspend(void); /* plan state off until the next plan launch (another partition is driven in between) */
/* Kernel program (aiehlc --single-elf, dataflow-plan kernels, #pragma persistent_kernel): which member's plan
 * the next launch runs. A change of plan resets the DMA channels of the tiles the previous plan programmed
 * and makes the next launch that plan's first; no effect while the plan stays the same. */
void __Runtime_plan_select(XAie_DevInst *dev, int plan_id);
/* the same for a member with its own (disjoint) plan resources: resumes at the member's own launch count */
void __Runtime_plan_select_own(XAie_DevInst *dev, int plan_id);
void __Runtime_plan_rearm(void); /* the current plan's next launch counts as its first (kept operands, restored locks) */
/* Kept operands across member switches (compiler fact AIEHLC_PLAN_KEEP; emitted behind the plan selection of every
 * member of such a program): the member at program position pos runs next; its first-launch-only operands (the
 * weights in its MemTiles) have bytes of their own that the members at positions t0..t1 leave alone (-1, -1: it
 * keeps none). A launch after a switch back loads nothing when only such members ran since the member's load.
 * __Runtime_plan_keep_enable(0) (or a build with -DAIEHLC_PLAN_KEEP_OFF): every switch loads again. */
void __Runtime_plan_keep(XAie_DevInst *dev, int pos, int t0, int t1);
void __Runtime_plan_keep_enable(int on);
void __Runtime_plan_keep_stats(unsigned *hits, unsigned *loads);
int __Runtime_plan_keep_probe(int what); /* unit test hook (unitest/test_plan_keep.cpp) */
unsigned __Runtime_plan_switches(void);
unsigned __Runtime_plan_reloads(void); /* launches that needed another core program (cores loaded again) */
unsigned __Runtime_plan_kg_loads(void); /* loads of a persistent plan's kernel group after its first one (any context) */
/* Write-once shim BDs: a BD that differs from what the register holds in its address only (the next image of a
 * batch, another tensor of the same shape) is updated with XAie_DmaUpdateBdAddr instead of rewritten whole. */
unsigned __Runtime_plan_bd_addr_only(void);
void __Runtime_plan_bd_addr_only_enable(int on);
/* Launch batches (aie_runtime.c "launch batches"): after one normal launch of a persistent dataflow-plan kernel,
 * record the following launches (begin; call the kernel as usual, nothing reaches the array) and replay them
 * without the host launch path (run) -- on the host, or on the partition's shim microcontroller. */
int __Runtime_batch_begin(XAie_DevInst *dev);
int __Runtime_batch_recorded(void);
int __Runtime_batch_uc_init(XAie_DevInst *dev, const unsigned char *uc_elf);
int __Runtime_batch_run(XAie_DevInst *dev, int use_uc);
/* The scope form behind the generated `aieBatch b(mesh[, uc_elf]);`: launches between begin and end run as a
 * batch (the first as usual, the rest recorded and replayed at the end). */
void __Runtime_batch_scope_begin(int meshId, const unsigned char *uc_elf);
int __Runtime_batch_scope_end(void);
/* Launch tapes (aie_runtime.c, "launch tapes"): the launches of a program recorded while they run -- register
 * writes, the conditions waited for, the control packets sent -- and replayed on the host or on the partition's
 * shim microcontroller. Default off. */
void __Runtime_tape_enable(int on); /* before the partition is set up */
void __Runtime_tape_runs(int on);   /* images built from now on: runs of writes for the uC (default off) */
int __Runtime_tape_begin(XAie_DevInst *dev, int ctrl_col);
void __Runtime_tape_mark(void);
int __Runtime_tape_end(void);
void __Runtime_tape_pause(int on); /* host work on the partition that is not part of the recorded launches */
void __Runtime_tape_free(int id);
int __Runtime_tape_stats(int id, int seg, unsigned long *v, int n);
int __Runtime_tape_run_host(int id, int seg0, int nseg);
void __Runtime_tape_host_settle(int on); /* 0: a host replay ends with its own last waits (default 1: settle) */
int __Runtime_tape_uc_init(XAie_DevInst *dev, const unsigned char *uc_elf);
/* ... the uC of shim column @col of the partition, mailbox at host offset @mailbox, firmware features required */
int __Runtime_tape_uc_init_at(XAie_DevInst *dev, const unsigned char *uc_elf, int col, unsigned mailbox,
                              unsigned features);
int __Runtime_tape_uc_kick(int id, int seg0, int nseg);
int __Runtime_tape_uc_wait(int id, int block);
void __Runtime_tape_settle(int id, int seg);
void __Runtime_tape_dump(int id, int seg, int from, int n);
int __Runtime_tape_verify(int id, int max);
void __Runtime_tape_resync(void);
int __Runtime_tape_test_traffic(XAie_DevInst *dev, int n, int bad_poll); /* test: register-only ops */
int __Runtime_tape_test_ops(XAie_DevInst *dev, int nw, int nmw, int np); /* test: the cost of an op at replay */
void __Runtime_tape_full(int on); /* segments recorded from now on: self-contained (after a resync each) */
int __Runtime_tape_pass(int key); /* a pass of the tape's launches for another image count (@key) */
int __Runtime_tape_pass_stats(int id, int key, int *v);
int __Runtime_tape_run_host_key(int id, int seg0, int nseg, int key);
int __Runtime_tape_uc_kick_key(int id, int seg0, int nseg, int key);
void __Runtime_tape_uc_poll_limit(unsigned long reads);
void __Runtime_tape_uc_poll_limit_of(int id, long reads); /* ... of one tape's kicks (< 0: the common limit) */
void __Runtime_tape_capacity(int segments, int kept); /* room of the tapes begun from now on (<= 0 / < 0: default) */
int __Runtime_tape_limits(int tapes, int segments, int kept, int keys); /* a pipeline's limits (aie_tape_limits.h) */
void __Runtime_tape_opt(int mask);             /* passes of aie_tape_ir.h on the tapes ended from now on (default 0) */
void __Runtime_tape_export(int id, int flags); /* the tape as IR text on the console (`T|` lines; uc/tape_tool) */
/* a built tape (tapebuild/README.md): load it instead of recording (returns the id), or check a recording against
 * it word for word (returns the differences, 0 = recorded = built); @blob: a tir_blob of `aiehlc tape --emit header` */
int __Runtime_tape_load(XAie_DevInst *dev, int ctrl_col, const void *blob);
int __Runtime_tape_check(int id, const void *blob);
int __Runtime_alloc_log(int cls, int n, uint64_t *base, uint64_t *bytes); /* the run time's own buffers in order */
double __Runtime_tape_cost(int id, int seg, unsigned long *v); /* the cost model's us of a segment */
int __Runtime_tape_measure(int id, int key, double (*now)(void), const char *name); /* `[Tape]`: model / board */
int __Runtime_tape_uc_poll_log(int id, uint32_t *reads, int cap); /* measurement firmware: reads per wait */
void __Runtime_tape_profile(int id, int seg, const uint32_t *reads, int nreads); /* measurement: a segment's parts */
void __Runtime_tape_resync_parts(unsigned parts);
void __Runtime_tape_auto_resync(int on); /* default on: the A78's first launch after a replay resyncs */
int __Runtime_tape_snapshot(int id, int slot);
int __Runtime_tape_snapshot_diff(int a, int b, int max);
unsigned __Runtime_route_ctx_restores(void);
void __Runtime_plan_prog_stats(unsigned *bd_writes, unsigned *bd_skips);
/* launches a persistent plan prepares at once (go locks, tile channel starts); 1 = each launch on its own */
void __Runtime_plan_ahead(int launches);
/* AXI burst (beats; 0: the build's RT_SEQ_SHIM_AXI_BURST) and AxQOS of the shim BDs built from host BD records
 * from now on for @dev (aie_runtime_xaie_seq.c); host.cc calls it for the IR fact dfschedule.device */
#ifdef __cplusplus
extern "C" { /* as aie_runtime_xaie_seq.h declares it */
#endif
void rt_seq_shim_axi_override(XAie_DevInst *dev, uint8_t burst, uint8_t qos);
#ifdef __cplusplus
}
#endif
/* an output buffer as a ring of n launches ([BD area][launch][block]): see aie_runtime.c */
void __Runtime_plan_out_ring(void *base, size_t bytes, int n);
/* the next launch runs n launches back to back on the grouped argument at `base` (aiehlc_plan_arrange_group
 * layout; `image` bytes per launch, AIEHLC_PLAN_GROUP_REGION bytes per column region); n = 0: plain launches */
void __Runtime_plan_group(int n, void *base, size_t image, size_t region);
/* the next launch runs n launches on n images back to back at `base`, `image` bytes apart (each one launch's
 * argument as a plain launch reads it); n = 0: plain launches. Outputs: __Runtime_plan_out_group */
void __Runtime_plan_group_stride(int n, void *base, size_t image);
/* the output argument `base` (one launch: `bytes`) of a strided group: the group buffer holds n x bytes, each BD
 * area's n launches back to back ([BD area][launch][block]), launch i of every call in slot i (chunked when a
 * BD's iteration count x n exceeds 64) */
void __Runtime_plan_out_group(void *base, size_t bytes);
/* batch buffers of one image stride (#pragma aie_layout ports, e.g. P8 tensors): register image 0 of each
 * ([base, base + stride), images stride bytes apart; base = NULL clears), then __Runtime_plan_image_group(n):
 * the next launch runs n launches, every shim BD on a registered buffer iterating over the images (n <= 64);
 * n <= 1 ends it */
/* Register shadow for the member switches of a kernel program (default off): BD / stream-switch register writes of
 * the value a register already holds are dropped, masked writes of those registers need no read, route deltas are
 * replayed as recorded register writes. Call before the first launch. Stats: writes issued, writes dropped,
 * register reads saved, route deltas replayed, shadow resets (aie_runtime_xaie_seq.h RT_SEQ_SHADOW_*). */
void __Runtime_reg_shadow_enable(int on);
void __Runtime_reg_shadow_stats(unsigned long *v, int n);
/* lean level (bit 1 of __Runtime_reg_shadow_enable, or a runtime built with -DAIEHLC_SHADOW_LEAN): restored
 * MemTile lock writes issued / skipped because the lock still holds the value */
void __Runtime_lock_shadow_stats(unsigned *writes, unsigned *skips);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
int __Runtime_plan_group_n(void); /* the launch group's size as the starts and go locks take it (>= 1) */
/* MemTile-resident tensors (aie_runtime_memres.h): a tile channel no go lock paces is started once per launch group
 * (@per_image runs of the BD chain at @bd per image) and waited for by a busy poll; launch tapes hold both. */
int __Runtime_tile_group_start(XAie_DevInst *dev, XAie_LocType t, int ch, int mm2s, int bd, int per_image);
int __Runtime_hw_channel_wait_busy(XAie_DevInst *dev, XAie_LocType t, int ch, int mm2s, uint32_t timeout_us);
/* shims of the columns in `cols` (bit c = array column c) read [base, base + bytes) at + delta: a second copy of
 * the range behind another memory-controller group; cols = 0 ends it */
void __Runtime_plan_ddr_alt(void *base, size_t bytes, int64_t delta, uint64_t cols);
/* PLIO (doc/plan/qwen_plio.md): a PDI's PL data mover stream k of column `col` (allplio_table.h,
 * include/aiehlc_plio.h); a plan's shim (column, BD) fed by PL (column, channel) -- registered by the generated
 * aiehlc_plan.h */
void __Runtime_plio_mover(int col, int ch, uint64_t base, int mem, int addr, int words, int word_bytes, uint64_t lo0,
                          uint64_t size0, uint64_t lo1, uint64_t size1);
void __Runtime_plan_pl(int shim_col, int bd, int pl_col, int pl_ch);
void __Runtime_plan_pl_at(XAie_LocType t, int bd, int pl_ch);
int __Runtime_plio_wait(void);
int __Runtime_plio_play(int col, int ch, int play_words, int mode_off, int passes_off);
void __Runtime_plio_remap(int col, uint64_t lo, uint64_t hi, uint64_t launch_bytes, uint64_t col_off, uint64_t dst_base,
                          uint64_t dst_stride);
int __Runtime_plan_first(void);
void __Runtime_tile_bd_config(XAie_DevInst *dev, XAie_LocType t, int bd, int addr, int len, int nd, int s0, int w0,
                              int s1, int w1, int s2, int w2, int iter_step, int iter_wrap, int acq, int acqv, int rel,
                              int relv, int next);
/* Raw register access (dfschedule.reg.*: write / masked write / block write / masked poll), for hardware
 * behaviour the other dfschedule ops do not model. t: partition-relative tile; off: byte offset in the tile.
 * __Runtime_reg_mask_poll returns 0, or -1 after timeout_us (and prints the register). */
void __Runtime_reg_write(XAie_DevInst *dev, XAie_LocType t, uint32_t off, uint32_t val);
void __Runtime_reg_mask_write(XAie_DevInst *dev, XAie_LocType t, uint32_t off, uint32_t mask, uint32_t val);
void __Runtime_reg_block_write(XAie_DevInst *dev, XAie_LocType t, uint32_t off, const uint32_t *vals, uint32_t n);
void __Runtime_reg_block_write_v(XAie_DevInst *dev, XAie_LocType t, uint32_t off, uint32_t n, ...); /* n values */
int __Runtime_reg_mask_poll(XAie_DevInst *dev, XAie_LocType t, uint32_t off, uint32_t mask, uint32_t val,
                            uint32_t timeout_us);
/* dfschedule.hw.*: named tile operations (channel reset / wait, accumulator cascade, core reset). mm2s: 1 = MM2S. */
void __Runtime_hw_channel_reset(XAie_DevInst *dev, XAie_LocType t, int ch, int mm2s);
int __Runtime_hw_channel_wait(XAie_DevInst *dev, XAie_LocType t, int ch, int mm2s, uint32_t timeout_us);
void __Runtime_hw_cascade(XAie_DevInst *dev, XAie_LocType t, int in_dir, int out_dir);
void __Runtime_hw_core_reset(XAie_DevInst *dev, XAie_LocType t, int reset);
void __Runtime_tile_lock_set(XAie_DevInst *dev, XAie_LocType t, int id, int value, int later);
/* a lock the dataflow hands back at its launch-start value: written only when that value changes */
void __Runtime_tile_lock_set_restored(XAie_DevInst *dev, XAie_LocType t, int id, int value, int later);
void __Runtime_dma_channel_enable(XAie_DevInst *dev, XAie_LocType t, int ch, int mm2s);
void __Runtime_dma_channel_start(XAie_DevInst *dev, XAie_LocType t, int ch, int mm2s, int bd, int repeat,
                                 int first_only);
struct_ioevent __Runtime_startio_first(XAie_DevInst *dev, struct_io io, int32_t bd_id, int32_t repeat);
void __Runtime_wait_io(XAie_DevInst *dev, struct_ioevent io_ev);
/* Time-bounded DMA wait (megak M1.3.2). Polls XAie_DmaGetPendingBdCount until 0 or
 * @timeout_ms elapsed (CNTVCT on aarch64, CLOCK_MONOTONIC elsewhere); @step (may be NULL)
 * runs once per poll. On timeout prints "[aie_runtime] HANG tile(c,r) ch= dir= pending=
 * after_ms=", increments __Runtime_hang_count (and the mtchain hangs). Returns 0 drained,
 * 1 timeout, -1 pending-count read error; *after_ms (may be NULL) = elapsed ms.
 * __Runtime_wait_io uses it only when built with -DAIEHLC_WAIT_IO_TIMEOUT_MS=<ms>;
 * without that the 50M-iteration poll is unchanged. */
int __Runtime_wait_io_timed(XAie_DevInst *dev, XAie_LocType tile, uint8_t channel, XAie_DmaDirection dir,
                            uint32_t timeout_ms, void (*step)(void), uint32_t *after_ms);
extern unsigned int __Runtime_hang_count;
/* Stall dump of a stuck wait_io: the tile, its shim (c,0) and MemTile; every DMA channel
 * status (decoded), the current BD of busy channels, lock values. Lines "[STALL_DUMP] ...". */
void __Runtime_wait_io_stall_dump(XAie_DevInst *dev, XAie_LocType tile);
#ifdef AIEHLC_WAIT_IO_FAILFAST
/* -DAIEHLC_WAIT_IO_FAILFAST: __Runtime_wait_io_timed; on timeout stall dump +
 * "AIE_FAILFAST kind=wait_io tile=(c,r) ch= dir= after_ms=" + _exit(3). __Runtime_wait_io
 * uses it when also built with -DAIEHLC_WAIT_IO_TIMEOUT_MS. */
int __Runtime_wait_io_failfast(XAie_DevInst *dev, XAie_LocType tile, uint8_t channel, XAie_DmaDirection dir,
                               uint32_t timeout_ms, void (*step)(void));
#endif
/* Number of wait_io timeouts (HANG lines) so far. */
unsigned int __Runtime_hangs(void);
// Wait-idle hook (GHL): host work that is independent of the running launch (e.g. the
// post-processing of a PREVIOUS launch's output) stepped from __Runtime_wait_io's
// DMA poll, one fn(arg) call per poll iteration while the array computes. fn does a
// bounded chunk and returns nonzero when it has nothing left; the slot is then
// cleared. The caller owns fn/arg: it clears the slot (fn = NULL) after the launch
// and finishes any remainder itself. fn must not touch the launch's own buffers.
// The hook is also stepped from __Runtime_wait_event's poll (board: Core_Done, only while a hook is set;
// with no hook wait_event makes no device read, as before).
#ifndef AIE_RUNTIME_WAIT_HOOK_FN_DEFINED
#define AIE_RUNTIME_WAIT_HOOK_FN_DEFINED
typedef int (*Runtime_wait_hook_fn)(void *arg);
#endif
void __Runtime_set_wait_hook(Runtime_wait_hook_fn fn, void *arg);
// io-only scope (default off): the hook is stepped in __Runtime_wait_io's polls only -- not in wait_event (which then
// makes no device read, as with no hook) nor in the control-path waits. For persistent kernels (Core_Done never set):
// there wait_event would run the hook until it has no work left, on the critical path.
void __Runtime_set_wait_hook_io_only(int on);
// Tick (XTime counter on the board) of the first poll that observed the launch complete in the last
// __Runtime_wait_io / __Runtime_wait_event; 0 if no poll observed completion. Resolution = one hook step.
unsigned long long __Runtime_wait_done_tick(void);
/* C only: single name for emitted host. */
#ifndef __cplusplus
#define __Runtime_wait(dev, x)                                                                                         \
    _Generic((x), struct_event: __Runtime_wait_event, struct_ioevent: __Runtime_wait_io)(dev, x)
#else
/* C++ overloads so emitted host can call __Runtime_wait(dev, event_or_ioevent) */
inline void __Runtime_wait(XAie_DevInst *dev, struct_event ev) { __Runtime_wait_event(dev, ev); }
inline void __Runtime_wait(XAie_DevInst *dev, struct_ioevent ev) { __Runtime_wait_io(dev, ev); }

inline struct_kernel_group __Runtime_load_kernel_group_4t(XAie_LocType t0, XAie_LocType t1, XAie_LocType t2,
                                                          XAie_LocType t3, int n) {
    return __Runtime_load_kernel_group_4t(g_DevInst, t0, t1, t2, t3, n);
}
inline struct_kernel_group __Runtime_load_kernel_group_8t(XAie_LocType t0, XAie_LocType t1, XAie_LocType t2,
                                                          XAie_LocType t3, XAie_LocType t4, XAie_LocType t5,
                                                          XAie_LocType t6, XAie_LocType t7, int n) {
    return __Runtime_load_kernel_group_8t(g_DevInst, t0, t1, t2, t3, t4, t5, t6, t7, n);
}
inline struct_event __Runtime_launch_kernel_group(struct_kernel_group kg) {
    return __Runtime_launch_kernel_group(g_DevInst, kg);
}
inline struct_ioevent __Runtime_startio(struct_io io, int32_t repeat) {
    return __Runtime_startio(g_DevInst, io, io.bd_id, repeat);
}
inline void __Runtime_wait(struct_event ev) { __Runtime_wait_event(g_DevInst, ev); }
inline void __Runtime_wait(struct_ioevent ev) { __Runtime_wait_io(g_DevInst, ev); }
#endif

// Kernel log reader (reads log entries from core tile data memory). Prints
// unconditionally -- calling it is the request.
void __Runtime_read_kernel_log(XAie_DevInst *dev, XAie_LocType tile);
// Same for n core tiles given as parallel (col, row) arrays.
void __Runtime_read_kernel_logs(XAie_DevInst *dev, const uint8_t *cols, const uint8_t *rows, uint32_t n);
// Always-on host time spent dumping logs (kernel klog + AIE_DEBUG_LOG snapshot), in the
// same generic-timer ticks as __Runtime_host_split_wait_ticks / XTime. aiehlc emits the
// dump at the end of the generated launch function, so a caller timing the launch can
// subtract this delta: real_ticks = (t1 - t0) - (log_ticks_after - log_ticks_before).
void __Runtime_log_dump_ticks(unsigned long long *ticks, unsigned int *calls);
void __Runtime_log_dump_account(unsigned long long ticks);
unsigned long long __Runtime_log_dump_now(void);

// ---------------------------------------------------------------------------
// Performance counter APIs for core tile memory module
// ---------------------------------------------------------------------------

// Generic: configure perf counter on a core tile.
// Sets start_event = stop_event so the counter counts occurrences of that event.
// Uses memory module (XAIE_MEM_MOD) perf counter 0 by default.
AieRC __Runtime_perfcnt_setup(XAie_DevInst *dev, XAie_LocType tile, uint8_t counter_id, XAie_Events event);

// Read a perf counter value from a core tile memory module.
AieRC __Runtime_perfcnt_read(XAie_DevInst *dev, XAie_LocType tile, uint8_t counter_id, uint32_t *value);

// Read the free-running core timer of `tile` (XAIE_CORE_MOD) — the same clock
// domain as the core event trace. Lets the host anchor AIE cycles against the
// ARM host clock (XTime) so both land on one time axis. Portable wrapper only.
AieRC __Runtime_read_aie_timer(XAie_DevInst *dev, XAie_LocType tile, uint64_t *val);

// Set perf counters for MM2S channel 0 BD finished (counter 0) and
// MM2S channel 1 BD finished (counter 1) on a single core tile.
AieRC __Runtime_perfcnt_setup_mm2s_bd_finished(XAie_DevInst *dev, XAie_LocType tile);

// Set MM2S BD finished perf counters on all core tiles in a rectangular
// partition [start_col..end_col] x [start_row..end_row] (inclusive).
AieRC __Runtime_perfcnt_setup_mm2s_bd_finished_partition(XAie_DevInst *dev, uint8_t start_col, uint8_t end_col,
                                                         uint8_t start_row, uint8_t end_row);

// Read and print all MM2S BD finished perf counters across a partition.
void __Runtime_perfcnt_read_mm2s_bd_finished_partition(XAie_DevInst *dev, uint8_t start_col, uint8_t end_col,
                                                       uint8_t start_row, uint8_t end_row);

// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------

AieRC __Runtime_core_perf_setup(XAie_DevInst *dev, XAie_LocType tile);
AieRC __Runtime_core_perf_read(XAie_DevInst *dev, XAie_LocType tile, uint32_t *active, uint32_t *vec_instr,
                               uint32_t *stream_stall, uint32_t *lock_stall);
int __Runtime_core_perf_probe_valid(void);
/* M3.1 site-perf: slowest core's io_active / lock_stall / stream_stall of the last launch (counters 0/3/2 summed
 * over the launch's wait windows: snapshot after rt_sb_ack_wait, read after wait_io); returns 1 once per launch
 * with a window reading, else 0. _win adds pre_io_act_cyc (ACTIVE outside the windows) and snap_gap_cyc. */
int __Runtime_core_perf_last_launch(unsigned long long *io_act_cyc, unsigned long long *lock_stall_cyc,
                                    unsigned long long *stream_stall_cyc);
int __Runtime_core_perf_last_launch_win(unsigned long long *io_act_cyc, unsigned long long *lock_stall_cyc,
                                        unsigned long long *stream_stall_cyc, unsigned long long *pre_io_act_cyc,
                                        unsigned long long *snap_gap_cyc);
/* compute_cyc / ovl_cyc / dact_cyc of the tile the last successful _win call handed out (1 = valid) */
int __Runtime_core_perf_last_launch_ovl(unsigned long long *compute_cyc, unsigned long long *ovl_cyc,
                                        unsigned long long *dact_cyc);
void __Runtime_core_perf_report(int tag);
void __Runtime_core_perf_read_probe(uint32_t *active, uint32_t *vec_instr, uint32_t *stream_stall,
                                    uint32_t *lock_stall);
void __Runtime_perfcnt_read_mm2s_probe(uint32_t *ch0, uint32_t *ch1);

// ---------------------------------------------------------------------------
// Core event trace: capture an ACTIVE/stall timeline from a core tile and drain
// it DOWN through the intervening core tiles into the same-column top MemTile's
// memory via a circuit-switched TRACE -> (SOUTH/NORTH hops) -> S2MM DMA path.
// The MemTile's larger memory (512 KB on AIE2PS) lets the trace run deep without
// stealing core data memory.
// ---------------------------------------------------------------------------

// DMA direction selector for the memory-module trace unit (see
// __Runtime_mem_trace_setup / the mem_dma_kind param of core_trace_setup).
enum { AIE_TRACE_DMA_NONE = 0, AIE_TRACE_DMA_S2MM = 1, AIE_TRACE_DMA_MM2S = 2 };

// Configure the core trace unit on `tile`: capture window ACTIVE_CORE..
// DISABLED_CORE, EVENT_TIME mode (delta-cycle timestamps), trace slots 0..3 =
// ACTIVE / LOCK_STALL / STREAM_STALL / MEMORY_STALL and slots 4..6 =
// PORT_IDLE_0 / PORT_RUNNING_0 / PORT_STALLED_0 (the stream-switch port-0 event
// group), then route the TRACE stream down to the top MemTile in the same column
// and land it via the MemTile's S2MM channel `s2mm_ch` into
// [buf_addr, buf_addr+buf_len) of MemTile memory.
//   strm_ch  physical stream channel (0..3) used for every SOUTH/NORTH hop from
//            the core down to the MemTile; caller must ensure it is free.
//   s2mm_ch  the MemTile's S2MM DMA channel the trace drains into.
//   buf_addr/buf_len are bytes into MemTile memory; buf_addr is the DMA-view
//            address (same value __Runtime_core_trace_read passes to
//            XAie_DataMemBlockRead for the MemTile loc).
// Call BEFORE enabling the core; the caller must reserve the MemTile buffer
// region and the strm_ch/s2mm_ch so they do not clash with data traffic.
//
// The PORT_*_0 events only fire once the core's stream-switch event port 0 is
// bound to a physical port; port_intf/port/port_num pick which one (default
// core MASTER port 0 = the core's outgoing stream). Pass XAIE_STRMSW_SLAVE /
// a different StrmSwPortType / index to watch another port.
//
// When a generated routing resource map is passed (resmap != NULL && count > 0),
// the trace route's stream channel, MemTile S2MM channel and packet id are
// re-selected to avoid the data-plane ports the map records for this column;
// strm_ch/s2mm_ch/bdnum are then treated as fallbacks. NULL/0 (raw/single-kernel
// flow) keeps the convention values the caller passed in.
//
// mem_dma_kind/mem_dma_ch additionally arm the tile's MEMORY-module trace unit
// (packet id 2) capturing a DMA channel's BD/stall/lock events; it rides the
// SAME TRACE->SOUTH->MemTile drain and lands in the SAME buffer as the core
// stream (pkt id 1), demuxed by packet id on read. AIE_TRACE_DMA_NONE disables
// it; the default is S2MM channel 0. See __Runtime_mem_trace_setup.
struct AieResourceEntry; /* generated in aie_resource_map.h; opaque here */
AieRC __Runtime_core_trace_setup(XAie_DevInst *dev, XAie_LocType tile, uint32_t buf_addr, uint32_t buf_len,
                                 uint8_t strm_ch, uint8_t s2mm_ch, uint8_t bdnum = 0,
                                 const struct AieResourceEntry *resmap = 0, int resmap_count = 0,
                                 XAie_StrmPortIntf port_intf = XAIE_STRMSW_SLAVE, StrmSwPortType port = SOUTH,
                                 uint8_t port_num = 0, int mem_dma_kind = AIE_TRACE_DMA_S2MM, uint8_t mem_dma_ch = 0);

// Arm the compute tile's MEMORY-module trace unit and merge its packet stream
// (packet id 2) onto the core trace's shared TRACE->SOUTH->MemTile drain.
//   dma_kind  AIE_TRACE_DMA_S2MM / _MM2S selects which DMA direction to trace
//             (AIE_TRACE_DMA_NONE is a no-op that returns XAIE_OK).
//   dma_ch    DMA channel index (0 or 1) whose BD/stall/lock events are traced.
//   arbiter   the packet-switch arbiter the core stream already claimed on this
//             tile's SOUTH master (both streams share ONE arbiter).
//   msel      the MASTER-select line for THIS (mem) stream; must differ from the
//             core stream's msel so the shared SOUTH master's MSelEn bitmask can
//             round-robin between the two packet ids.
// Programs the MEM_MOD trace unit (8 slots: DMA start/finish/stall/lock),
// installs packet id 2, and enables the MEM_TRACE stream-switch slave port
// (TRACE port index 1; TRACE:0 is the core AIE_TRACE port). The caller
// (__Runtime_core_trace_setup) must have already enabled the SOUTH master with
// an MSelEn covering both msels. Call BEFORE enabling the core.
AieRC __Runtime_mem_trace_setup(XAie_DevInst *dev, XAie_LocType tile, int dma_kind, uint8_t dma_ch, uint8_t arbiter,
                                uint8_t msel);

// Read raw trace words back from the MemTile buffer. Pass the MemTile loc (the
// same-column top MemTile, row XAIE_AIE_TILE_ROW_START-1) and buf_addr used in
// setup. Call AFTER the core has disabled (XAie_CoreWaitForDone +
// XAie_CoreDisable) so the trace is flushed. Loc-generic: XAie_DataMemBlockRead
// dispatches on tile type, so a MemTile loc reads MemTile memory.
AieRC __Runtime_core_trace_read(XAie_DevInst *dev, XAie_LocType tile, uint32_t buf_addr, uint32_t *dst,
                                uint32_t len_words);

// ---------------------------------------------------------------------------
// Trace profile: capture decoded intervals instead of only printing them.
// ---------------------------------------------------------------------------
// One coalesced trace interval: cycles [start_cycle, end_cycle] all carried the
// identical 8-bit event mask. Cycles are raw AIE core-timer cycles (the same
// domain as the Start-frame timer); cycle->us correlation is done off-device
// from the [TIMESYNC] anchors.
typedef struct {
    uint8_t col, row; // tile that produced it (set by attach)
    uint32_t mask;    // 8-bit event mask (ACTIVE/*_STALL/...)
    uint64_t start_cycle, end_cycle;
    const char *const *names; // 8-slot name table of the producing stream
                              // (core vs mem); set by the decoder on flush so
                              // the dump labels each pkt-id stream correctly.
} AieTraceInterval;

// One host<->AIE anchor pair for a tile: the tile's free-running AIE core-timer
// value sampled before (aie0) and after (aie1) the run loop. The matching host
// counts are shared across tiles (single host clock) and live in host0/host1.
typedef struct {
    uint8_t col, row;
    uint64_t aie0, aie1;
} AieTraceAnchor;

// One host-side phase event: the host clock count (XTime) at a named boundary
// of iteration `iter` (e.g. "dma_in_done", "run", "wait_done"). `phase` points
// to a string literal, so it is stored by pointer (no copy).
typedef struct {
    int iter;
    const char *phase;
    uint64_t host;
} AieTraceHostEvt;

#define AIE_TRACE_PROFILE_CAP 4096u
// Per-stream reservation: when the shared buffer holds several demuxed streams
// (core pkt-1 + mem pkt-2), each stream still not yet decoded is guaranteed at
// least this many interval slots so a chatty earlier stream (the core port
// toggles) cannot starve a later one (the mem DMA events). See the reserve
// bookkeeping in __Runtime_core_trace_decode / __core_trace_flush.
#define AIE_TRACE_PROFILE_MIN_PER_STREAM 1024u
#define AIE_TRACE_ANCHOR_CAP 8u
#define AIE_TRACE_EVENT_CAP 64u
// Fixed-capacity, no-malloc collector (baremetal-safe). One container for a run:
// the decoded AIE core-trace intervals AND the host<->AIE time-sync record
// (clock, anchors, phase events). __core_trace_decode appends intervals; the
// host-side helpers below record the rest; __..._dump emits everything as one
// [TIMESYNC] block so external tools parse a single artifact.
typedef struct {
    AieTraceInterval iv[AIE_TRACE_PROFILE_CAP];
    uint32_t count;           // valid intervals in iv[]
    uint32_t dropped;         // intervals discarded past CAP
    uint32_t reserve;         // slots held back for not-yet-decoded streams
                              // (set per stream by __Runtime_core_trace_decode)
    uint8_t cur_col, cur_row; // tag applied to appended intervals
    int attached;             // nonzero after attach()
    // --- host<->AIE time-sync ---
    uint64_t cps;          // host COUNTS_PER_SECOND (0 = unset)
    uint64_t host0, host1; // host anchor counts (midpoint), 0 = unset
    AieTraceAnchor anchor[AIE_TRACE_ANCHOR_CAP];
    uint32_t nanchor; // valid entries in anchor[]
    AieTraceHostEvt evt[AIE_TRACE_EVENT_CAP];
    uint32_t nevt;                // valid entries in evt[]
    uint32_t evt_dropped;         // host events discarded past CAP
    uint8_t words_col, words_row; // tile whose raw-trace word count is recorded
    uint32_t nwords;              // raw trace words read (0 = unset)
} AieTraceProfile;

// Zero the profile (no allocation).
void __Runtime_aie_trace_profile_init(AieTraceProfile *p);

// Set the tile the next decode's intervals are tagged with.
void __Runtime_aie_trace_profile_attach(AieTraceProfile *p, XAie_LocType tile);

// Record the host clock frequency (COUNTS_PER_SECOND) for the time-sync block.
void __Runtime_aie_trace_profile_set_clock(AieTraceProfile *p, uint64_t cps);

// Record one anchor sample: which=0 (before loop) or 1 (after loop), the tile's
// AIE core-timer value `aie`, and the shared host count `host`. Finds/creates
// the per-tile anchor slot and also stores host into host0 (which=0) / host1.
void __Runtime_aie_trace_profile_anchor(AieTraceProfile *p, int which, XAie_LocType tile, uint64_t aie, uint64_t host);

// Append one host phase event (iter, phase name, host count). Bounded; silently
// counts drops past AIE_TRACE_EVENT_CAP into evt_dropped.
void __Runtime_aie_trace_profile_event(AieTraceProfile *p, int iter, const char *phase, uint64_t host);

// Record how many raw trace words were read for `tile` (count only; the words
// themselves are already decoded into intervals and are not stored).
void __Runtime_aie_trace_profile_set_trace_words(AieTraceProfile *p, XAie_LocType tile, uint32_t nwords);

// Emit the whole run as one [TIMESYNC] block: an interval-count summary, then
// (when present) cps / anchor0 / anchor1 / hostevt / aiehz / trace-word count,
// then one "[TIMESYNC] trace tile=c,r <start> -- <end> EVENT (N cyc)" line per
// captured interval. Host lines are skipped when their fields are unset, so a
// decode-only profile dumps just the interval lines.
void __Runtime_aie_trace_profile_dump(AieTraceProfile *p);

// Decode+print the ACTIVE/*_STALL timeline from raw trace words (host-side).
// If prof is non-NULL, each coalesced interval is also appended into it.
void __Runtime_core_trace_decode(const uint32_t *buf, uint32_t nwords, AieTraceProfile *prof);

// ---------------------------------------------------------------------------
// Declarative core-trace session (auto-injected by #pragma aie_trace).
// ---------------------------------------------------------------------------
// A thin session layer over __Runtime_core_trace_setup/read/decode that hides
// the MemTile drain-resource bookkeeping so the compiler-injected host code is
// just two opaque calls. The fixed-reserved MemTile convention (S2MM channel,
// BD parity, high buffer offset) lives entirely inside these two functions.
//
// Arm the core trace unit on the compute tile at mesh/partition-relative
// (col,row) BEFORE the core runs. Reserves this column's trace drain resources
// by a fixed convention, routes the TRACE stream DOWN into the same-column top
// MemTile's S2MM DMA, and records the tile in a small static registry (cap
// AIE_TRACE_SESSION_CAP). Multiple tiles in the SAME column each take a distinct
// strm_ch/s2mm_ch/BD slot. Silently caps/warns past the registry or per-column
// slot limits. Idempotent-safe: a repeated (col,row) is ignored.
void __Runtime_core_trace_begin(XAie_DevInst *dev, uint8_t col, uint8_t row);

// Same as __Runtime_core_trace_begin but PINS the physical stream channel the
// core->MemTile trace route rides (every hop; 0..3). Pass AIE_TRACE_STRM_CH_AUTO
// for the default (= per-column slot, what the 3-arg form uses). Pin an explicit
// channel when a data-plane DMA shares this tile's SOUTH egress: the trace route
// is programmed directly, outside the routing engine's resource manager, so an
// auto strm_ch that collides with a data flow on the same SOUTH channel deadlocks
// that DMA (e.g. example/perf/aieml_perf.cc pins ch 1 to clear its output DMA).
// Independent of the MemTile S2MM channel/BD (still slot-derived).
#define AIE_TRACE_STRM_CH_AUTO 0xFFu
void __Runtime_core_trace_begin_ch(XAie_DevInst *dev, uint8_t col, uint8_t row, uint8_t strm_ch);

// Same as __Runtime_core_trace_begin but additionally selects which tile DMA the
// MEMORY-module trace unit watches (see __Runtime_core_trace_setup /
// __Runtime_mem_trace_setup). mem_dma_kind is AIE_TRACE_DMA_S2MM/_MM2S (or
// _NONE to disable), mem_dma_ch is the DMA channel index (0/1). The physical
// stream channel is AUTO (per-column slot). Emitted by CoreTraceInsertPass for
// `#pragma aie_trace((col,row),(STREAM,...))` / `(PARAMETER,...)`; the default
// (no second tuple) is still S2MM ch0, so plain __Runtime_core_trace_begin is
// equivalent to __Runtime_core_trace_begin_dma(dev,col,row,AIE_TRACE_DMA_S2MM,0).
void __Runtime_core_trace_begin_dma(XAie_DevInst *dev, uint8_t col, uint8_t row, int mem_dma_kind, uint8_t mem_dma_ch);

void __Runtime_core_trace_app_begin(XAie_DevInst *dev);

// Start host<->AIE time correlation for the tiles armed by
// __Runtime_core_trace_begin. Inits a process-global AieTraceProfile (unless
// __Runtime_core_trace_app_begin already opened it), records
// the host clock (cps) and anchor0 (host time + each armed tile's AIE core
// timer). Call AFTER all __Runtime_core_trace_begin calls and just BEFORE the
// cores run (before __Runtime_launch_kernel_group). When present, the paired
// __Runtime_core_trace_end captures anchor1 and dumps the FULL [TIMESYNC] block
// (cps/anchor0/anchor1/trace) that host_aie_timeline.correlate() needs; when
// absent, __Runtime_core_trace_end stays decode-only (trace lines only). No-op
// when no tile was armed, or (cps=0, so still decode-only) under the simulator.
void __Runtime_core_trace_sync_begin(XAie_DevInst *dev);

// Record one host phase event (iter, phase name) into the auto-injected
// core-trace session's process-global profile. Captures the session clock now.
// No-op unless __Runtime_core_trace_app_begin or _sync_begin opened the
// correlated session (so it is safe to call unconditionally from generated host code).
void __Runtime_core_trace_event(XAie_DevInst *dev, int iter, const char *phase);

// Read back, decode and dump every tile armed by __Runtime_core_trace_begin.
// Owns a static AieTraceProfile; for each registered tile reads the MemTile
// trace buffer, attaches the (col,row) tag, decodes into the profile, then
// emits one [TIMESYNC] block via __Runtime_aie_trace_profile_dump. Clears the
// registry. Call AFTER the cores have finished (post kernel-group wait), before
// device teardown. No-op when no tile was armed. If __Runtime_core_trace_sync_begin
// ran this session, uses that correlated profile (adds anchor1) instead.
void __Runtime_core_trace_end(XAie_DevInst *dev);

// Same read+decode as __Runtime_core_trace_end, but decodes every armed tile
// into a CALLER-supplied profile and does NOT init or dump it. Use this when the
// core trace must be unified with other timeline data (host clock, TS_ANCHOR
// host<->AIE anchors, TS_EVT phase events) inside ONE AieTraceProfile so a single
// __Runtime_aie_trace_profile_dump emits one coherent [TIMESYNC] block (e.g.
// example/perf/aieml_perf.cc). Clears the registry. No-op when no tile was armed.
void __Runtime_core_trace_end_into(XAie_DevInst *dev, AieTraceProfile *prof);

// ---------------------------------------------------------------------------
// DMA-capable buffer allocation with cache sync support
// ---------------------------------------------------------------------------

// Allocate a DMA-capable buffer via XAie_MemAllocate.
// dev must not be NULL — call partition() before alloc().
void *__Runtime_alloc_buffer(XAie_DevInst *dev, size_t size_bytes);

// Free a buffer allocated by __Runtime_alloc_buffer.
void __Runtime_free_buffer(XAie_DevInst *dev, void *ptr);

// ---------------------------------------------------------------------------
// Control-packet register/config write helpers.
// Build a control-packet payload (two in-band headers per <=4-word chunk) and
// push it via a SHIM MM2S BD so the target tile's CTRL stream-switch port
// performs the register/memory writes. Stream-switch routes are set up
// separately (routing.cc CTRL sink). Mirrors _XAie_CtrlPktizeElfPkt /
// _XAie_LoadElfStrmSwStartDma in the aie-rt driver.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Control-packet transaction capture (design:
// 2026-... runtime-control-packet-transaction).
//
// An XAie-transaction-like flow that captures WRITE-ONLY register ops and
// exports them as a BROADCAST/MULTICAST control-packet-format word buffer:
//
//   __Runtime_control_start_transaction(dev, fab, /*row=*/-1)
//       XAie_Write32(dev, RegOff, Value)
//       XAie_BlockWrite32(dev, RegOff, Data, N)
//       ...
//   __Runtime_control_write_pkt_commit_transaction(dev, fab, out, cap, &nwords)
//   __Runtime_control_push(fab, out, nwords, bd_id, mm2s_ch, block, log)
//
// start wraps XAie_StartTransaction(DISABLE_AUTO_FLUSH) so nothing touches HW,
// and records the cast target @row into @fab->txn_row. commit is stateless w.r.t.
// the caller: it reads @fab->txn_row back, calls XAie_ExportSerializedTransaction,
// then translates every Write32/BlockWrite32 into control packets via
// __Runtime_ctrl_pktize_write. Routing is a row-control cast against @fab (see
// __Runtime_CtrlRowFabric):
//   txn_row <  0 => whole-array BROADCAST (stream id ACR_ID_BCAST, id[4]=1); every
//               captured op MUST target a CORE tile (broadcast reaches cores).
//   txn_row >= 0 => row-MULTICAST to that physical row (stream id
//               (ACR_CLASS_WHOLE_ROW<<2)|rowidx, id[4]=0, rowidx = the row's
//               add-order index in @fab); every captured op MUST target that row.
// MaskWrite32 / MaskPoll are rejected (no native masked control-packet write).
// The commit output is a plain word buffer; __Runtime_control_push DMAs it to HW
// (copies it into a device buffer, arms the shim entry, and pushes via the same
// SHIM MM2S BD path as __Runtime_ctrl_row_*_write).
// ---------------------------------------------------------------------------

// Begin capturing write-only register ops into the XAie transaction buffer
// WITHOUT applying them to hardware (XAIE_TRANSACTION_DISABLE_AUTO_FLUSH), and
// record the cast target @row into @fab->txn_row (read back by commit / push).
// @row < 0 => whole-array broadcast; @row >= 0 => row-multicast to that physical
// row. @fab must be non-NULL. Returns 0 on success, nonzero on error.
int __Runtime_control_start_transaction(XAie_DevInst *dev, __Runtime_CtrlRowFabric *fab, int row);

// Export the captured transaction, translate every Write32/BlockWrite32 into
// broadcast/multicast control-packet words, and clear the transaction. Stateless
// w.r.t. the caller: the cast target is read from @fab->txn_row (set by
// __Runtime_control_start_transaction). txn_row < 0 broadcasts to the whole array
// (every op must target a CORE tile); txn_row >= 0 multicasts to that physical row
// of @fab (every op must target that row, and it must be a configured row of
// @fab). Every captured op MUST be a write op (Write32/BlockWrite32); any other op
// (MaskWrite32/MaskPoll/unknown) is rejected. Only the LAST emitted write packet
// is turned into a WRITE-WITH-RETURN (write-ack) so a single header-only response
// acks the whole batch. Writes at most @out_cap words into @out; the total word
// count is returned via *@nwords_out. Returns 0 on success; nonzero on error
// (overflow, tile-type mismatch, unconfigured row, non-write op, or export
// failure).
int __Runtime_control_write_pkt_commit_transaction(XAie_DevInst *dev, __Runtime_CtrlRowFabric *fab, uint32_t *out,
                                                   uint32_t out_cap, uint32_t *nwords_out);

// Push a committed control-packet word buffer @out (@nwords words, as produced by
// __Runtime_control_write_pkt_commit_transaction) to HW. Reads the cast target from
// @fab->txn_row to resolve the diagnostic destination tile (broadcast => last-added
// row head + ACR_ID_BCAST; multicast => that row's chain col_lo + the whole-row
// stream id). Copies @out into a device DMA buffer, arms the shim spine entry, and
// pushes via a SHIM MM2S BD (@bd_id / @mm2s_ch). @block!=0 waits for the MM2S
// drain; @log enables the per-send log. Fire-and-forget writes (no response
// buffer). Returns XAIE_OK on success. Requires a prior
// __Runtime_ctrl_plan_init that configured at least one row.
AieRC __Runtime_control_push(__Runtime_CtrlRowFabric *fab, const uint32_t *out, uint32_t nwords, int32_t bd_id,
                             int32_t mm2s_ch, int block, int log);

// Translation core of the commit step: parse the serialized-transaction byte
// buffer @buf (a XAie_TxnHeader followed by NumOps ops) and emit a WRITE control
// packet per Write32/BlockWrite32 into @out, stamping every packet with the
// broadcast/multicast stream id @sid. Every op MUST be a write op; MaskWrite/
// MaskPoll/unknown ops are rejected. Each op's tile is validated against
// @target_row (< 0 => must be a CORE tile via XAie_GetTileTypefromLoc; >= 0 =>
// must land on that physical row). @dev->DevProp.RowShift/.ColShift drive the
// RegOff decode. When @lastwriteack is nonzero, ONLY the LAST emitted write packet
// is a WRITE-WITH-RETURN (write-ack, return stream id @ret_sid); all earlier ops
// stay fire-and-forget. Returns 0 on success (writing *@nwords_out) or nonzero on
// overflow / tile-type mismatch / non-write op.
int rt_ctrl_txn_translate(XAie_DevInst *dev, const uint8_t *buf, uint8_t sid, int target_row, uint32_t *out,
                          uint32_t out_cap, uint32_t *nwords_out, int lastwriteack, uint32_t ret_sid);

// Build WRITE control-packet words for a contiguous block of @nwords 32-bit
// values targeting tile byte address @tile_addr onward, routed by @stream_id
// (two in-band headers per <=4-word chunk). When @lastwriteack is nonzero and
// @nwords>0, the LAST written word (tile_addr + (nwords-1)*4) is re-emitted as
// its own single-word WRITE-WITH-RETURN access (control-info operation=0b10,
// return stream id @ret_stream_id); because the dest CTRL port processes
// accesses in order, that ack's response is a completion barrier for all
// preceding writes. The response is a single AIE packet-switched stream header
// word (per doc/controlpkt.txt Table 3-32), and the return route keeps the
// header, so on success *@resp_words_out (may be NULL) gets 1 when the ack is
// appended, 0 otherwise. Returns words written (0 on capacity overflow).
uint32_t __Runtime_ctrl_pktize_write(uint32_t *out, uint32_t out_cap, uint32_t stream_id, uint32_t tile_addr,
                                     const uint32_t *data, uint32_t nwords, int lastwriteack, uint32_t ret_stream_id,
                                     uint32_t *resp_words_out);

// Build READ control-packet words for a contiguous @nwords block of tile
// registers/memory at byte address @tile_addr, following the AIE2ps Control-
// Packet word format (doc/controlpkt.txt Table 3-31/3-32): per access the
// control-info word carries [19:0]=byte addr, [21:20]=beats-1, [23:22]=01
// (read with return), [28:24]=@ret_stream_id (response routing), [31]=odd
// parity. The stream packet header uses @req_stream_id (routes the request to
// the dest CTRL master port). No data payload is emitted. Accesses are split
// to <=4 words and never cross a 128-bit boundary. On success *@resp_words_out
// (may be NULL) gets the expected response length in 32-bit words (per access:
// 1 stream header + beats data words). Returns request words written (0 on
// capacity overflow).
uint32_t __Runtime_ctrl_pktize_read(uint32_t *out, uint32_t out_cap, uint32_t req_stream_id, uint32_t ret_stream_id,
                                    uint32_t tile_addr, uint32_t nwords, uint32_t *resp_words_out);

// Parse a control-info word (the word after the stream packet header) per the
// AIE2ps Control-Packet format (doc/controlpkt.txt Table 3-31/3-32):
// [19:0]=local byte address, [21:20]=beats-1, [23:22]=operation
// (00=write, 01=read w/return, 10=write w/return), [28:24]=return stream id,
// [31]=odd parity over [30:0]. Any out pointer may be NULL. @beats_out gets the
// decoded beat count (field+1, i.e. 1..4). Returns 1 if the parity bit is
// consistent, 0 otherwise.
int __Runtime_ctrl_parse_ctrl_hdr(uint32_t ctrl_hdr, uint32_t *addr_out, uint32_t *op_out, uint32_t *beats_out,
                                  uint32_t *ret_sid_out);

// Parse an AIE packet-switched stream header word (the first word of a control
// packet / response packet): [4:0]=packet id (stream id), [14:12]=packet type
// (7=SLVERR on a control-packet response), [20:16]=source row, [27:21]=source
// column, [31]=odd parity over [30:0]. Any out pointer may be NULL. Returns 1 if
// the parity bit is consistent, 0 otherwise.
int __Runtime_ctrl_parse_pkt_hdr(uint32_t pkt_hdr, uint32_t *id_out, uint32_t *type_out, uint32_t *src_row_out,
                                 uint32_t *src_col_out);

// Control-packet send context. Identifies the shim source column, the
// destination tile (same column as the shim), the packet stream id, and the
// shim DMA channels / BD used for the forward send and the response return.
// Fill the input fields (dev..s2mm_ch, resp_words), then drive it in three steps:
//   __Runtime_ctrl_setup_routing(&c) - program the shim MM2S -> dest CTRL
//       forward route and the dest CTRL slave -> shim S2MM response return
//       route, alloc the response buffer, arm the shim S2MM drain;
//   __Runtime_ctrl_push(&c, buf, nwords, block, log) - send (block!=0 also
//                                       waits for the response via ctrl_tct_poll);
//   __Runtime_ctrl_ack_poll(&c, print) - wait for the response drain, return
//       its first word.
// The return path is the control-packet response (read-with-return / write-
// with-return): the dest CTRL slave port emits the response, which is circuit-
// switched down to the shim S2MM. Completion is the S2MM drain landing
// @resp_words words. __Runtime_ctrl_read_target composes all steps around a
// register read. `token` is an internal DDR response buffer allocated by
// setup_routing; release it with __Runtime_free_buffer(c.dev, c.token).
typedef struct {
    XAie_DevInst *dev; // partitioned device instance
    uint8_t shim_col;  // shim (row 0) source column
    uint8_t dest_col;  // destination column (must equal shim_col)
    uint8_t dest_row;  // destination row (>0)
    uint8_t stream_id; // request packet id; must match the header encoded in the buffer
    int32_t bd_id; // shim MM2S BD for the send (response S2MM uses an adjacent in-range slot: bd_id+1, or bd_id-1 when
                   // bd_id is the top slot)
    int32_t mm2s_ch;     // shim MM2S channel (forward send)
    int32_t s2mm_ch;     // shim S2MM channel (response return)
    uint32_t *token;     // internal DDR response buffer (set by setup_routing)
    uint32_t resp_words; // expected response length in 32-bit words (0 => treated as 1)
} __Runtime_CtrlInstance;

// Push a control-packet buffer (from __Runtime_alloc_buffer) through the SHIM
// MM2S channel described by @inst and wait for the MM2S send to drain. The send
// context (dev, shim_col, bd_id, mm2s_ch) comes from @inst; buf/nwords are the
// packet payload for this call. If @block is nonzero, also waits for the TCT
// return token via __Runtime_ctrl_ack_poll (requires @inst routing armed by
// __Runtime_ctrl_setup_routing). @log (nonzero) prints the per-send log line and
// the polled TCT value. @inst is not mutated.
AieRC __Runtime_ctrl_push(const __Runtime_CtrlInstance *inst, uint32_t *buf, uint32_t nwords, int block, int log);

// Program the forward (shim MM2S -> dest CTRL master) and response return (dest
// CTRL slave -> shim S2MM) routes for @inst, allocate its internal response
// buffer (@inst->resp_words words, min 1), and arm the shim S2MM to drain the
// response. Same-column only (dest_col must equal shim_col). On success
// @inst->token holds a freshly allocated DDR buffer.
AieRC __Runtime_ctrl_setup_routing(__Runtime_CtrlInstance *inst, int port_evt = 0);

// Enable (on!=0) or disable per-port control-plan provenance logging. When on,
// the aie_ctrl* routing setup prints one `CONTROLPAN-PMAP ...` line per stream
// port it programs (tile location, port type/idx, direction, master/slave, id,
// switch type pkt|circuit, slot) to stdout (the applog). Call once before the
// first setup_routing / plan_init. If this is never called, logging auto-enables
// when the AIE_CTRL_PMAP environment variable is set to a non-empty, non-"0"
// value.
void __Runtime_ctrl_pmap_enable(int on);

void __Runtime_ctrl_high_throughput_enable(int on);

void __Runtime_ctrl_shim_bd_begin(__Runtime_CtrlRowFabric *f);
void __Runtime_ctrl_shim_bd_commit(void);
int __Runtime_ctrl_shim_bd_sync(void);
void __Runtime_ctrl_shim_bd_ctrl_stats_print(void);
/* AOT shim-BD calls that fell back to JIT since boot (= [SHIM_BD_CTRL] aot_fallbacks) */
unsigned long long __Runtime_ctrl_aot_fallbacks(void);
void __Runtime_ctrl_resident_stats(unsigned long long *reset_loads, unsigned long long *noreset_loads,
                                   unsigned long long *fallback, unsigned long long *patched_blobs);

// Poll the shim S2MM drain until the response lands, sync it for the CPU, and
// return the first response word. Uses @inst->token armed by
// __Runtime_ctrl_setup_routing. If @print is nonzero, prints the observed word.
// @inst is not mutated.
uint32_t __Runtime_ctrl_ack_poll(const __Runtime_CtrlInstance *inst, int print);

// Self-contained control-packet send: builds a __Runtime_CtrlInstance, programs
// the forward + response return routes, pushes the packet buffer via
// __Runtime_ctrl_push, waits for the response drain, then frees the buffer.
// buf/nwords are the packetized control words (from __Runtime_ctrl_pktize_write
// / __Runtime_ctrl_pktize_read);
// stream_id must match the packet id encoded in buf so the dest CTRL slave slot
// accepts it. On success writes the first response word to *tct_value_out (may
// be NULL). dev must be partitioned first; dest_col must equal shim_col.
AieRC __Runtime_ctrl_push_target(XAie_DevInst *dev, uint8_t shim_col, uint8_t dest_col, uint8_t dest_row,
                                 uint8_t stream_id, uint32_t *buf, uint32_t nwords, int32_t bd_id, int32_t mm2s_ch,
                                 int32_t s2mm_ch, uint32_t *tct_value_out);

// Self-contained control-packet register READ: builds READ control packets for
// @nwords 32-bit words at tile byte address @tile_addr on the dest tile
// (@dest_col must equal @shim_col), programs the forward + response-return
// routes, pushes the request via the shim MM2S, waits for the CTRL response to
// drain into the shim S2MM, and copies the @nwords read values into @out_data
// (skipping the per-access response headers). @req_stream_id routes the request
// to the dest CTRL master; @ret_stream_id is encoded in the response header.
// dev must be partitioned first. Returns XAIE_OK on success.
//
// NOTE: each control-packet response is its own AXI-stream packet (TLAST at end)
// and the single shim S2MM drain BD completes on the first TLAST. This reliably
// captures a SINGLE response packet, i.e. a read whose @nwords fit one access
// (<=4 words and not crossing a 128-bit boundary from @tile_addr). Larger reads
// span multiple response packets and would need one shim S2MM BD per packet
// (not yet implemented).
AieRC __Runtime_ctrl_read_target(XAie_DevInst *dev, uint8_t shim_col, uint8_t dest_col, uint8_t dest_row,
                                 uint8_t req_stream_id, uint8_t ret_stream_id, uint32_t tile_addr, uint32_t nwords,
                                 uint32_t *out_data, int32_t bd_id, int32_t mm2s_ch, int32_t s2mm_ch);

// Flush dirty cache lines for the buffer to DDR (before DMA reads it).
void __Runtime_sync_for_dev(XAie_DevInst *dev, void *ptr, size_t size);

// Invalidate cache lines for the buffer from DDR (after DMA wrote it).
void __Runtime_sync_for_cpu(XAie_DevInst *dev, void *ptr, size_t size);
// The same after the replay of the recorded batch the launch is in (dfschedule.cache_invalidate ... after_replay):
// inside a recording only noted, outside one issued at once.
void __Runtime_sync_for_cpu_after_replay(XAie_DevInst *dev, void *ptr, size_t size);

// Deferred variant used by the emitted __aie_launch for kernel arguments: queues
// the range; the runtime performs it inside its poll loops and completes every
// CPU-written range before any data-plane DMA starts (see aie_runtime.c).
void __Runtime_sync_for_dev_deferred(XAie_DevInst *dev, void *ptr, size_t size);
// Complete all deferred maintenance (emitted after host_canonicalized).
void __Runtime_dsync_drain(void);

// AIE-ML shim BD template counters (aie_runtime.c "AIE-ML shim BD templates"): hits are
// template + per-BD fields, misses go through the driver; bad = VERIFY-build mismatches.
void __Runtime_bd_template_stats(unsigned long long *hits, unsigned long long *misses, unsigned long long *bad);
// Shim BD config calls between begin/end only build their shape's template (no write).
void __Runtime_bd_template_prepare_begin(void);
void __Runtime_bd_template_prepare_end(void);
// Diagnosis: why BD configs bypassed the template path.
void __Runtime_bd_template_report(void);
// Contract: the array writes [ptr, ptr+size) and the CPU does not write it
// between launches (it only reads it after a launch returns). Flushes it once;
// afterwards its deferred maintenance is invalidate-only and may overlap the
// launch's own DMA. ptr/size not 64 B aligned: ignored (keeps clean+invalidate).
void __Runtime_buffer_device_written(void *ptr, size_t size);
// Contract: after this call the CPU neither writes NOR reads [ptr, ptr+size)
// until __Runtime_buffer_forget(ptr): the array is its only user (weights after
// load, device-written/device-read activation arenas). Cleans+invalidates it
// ONCE now; afterwards __Runtime_sync_for_dev_deferred does no maintenance at
// all for a launch arg contained in it. Call AFTER the last CPU write (calling
// it again on the same range = "I wrote it again", cleans again). Explicit
// __Runtime_sync_for_dev/_for_cpu still do their work (debug reads, reloads).
// ptr and size must be 64 B (cache-line) multiples -- a whole __Runtime_alloc
// block is; a range sharing a line with CPU data could be overwritten by that
// line's write-back.
// Returns 0, or -1 (bad args / unaligned / table full: the range keeps
// per-launch CIVAC).
int __Runtime_buffer_device_only(void *ptr, size_t size);
int __Runtime_buffer_device_virtual(void *ptr, size_t size);
void __Runtime_plio_replicated(int col, int n);
/* PLIO: col's copies hold each image n times (repeat <= n: one transfer) */ /* DMA-only address range: never
                                                                                cache-maintained */
// Bytes of launch-arg maintenance skipped because of device_only (stats).
unsigned long long __Runtime_buffer_device_only_skipped(void);
// Drop a __Runtime_buffer_device_written or _device_only registration whose
// range starts at ptr (call before freeing it or handing it back to the CPU).
void __Runtime_buffer_forget(void *ptr);
// Allocate a CPU-written DMA buffer (<= 2 MB) mapped Normal Non-cacheable: the
// CPU's stores reach DDR directly and launches skip its cache maintenance. Falls
// back to a normal cached __Runtime_Alloc where that is not possible (Linux,
// simulator, above 4 GB). Free with __Runtime_free_uncached.
void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_free_uncached(void *ptr);
// DMA buffer in a chosen DDR zone (one memory controller's address window from the board
// profile, e.g. DDR_CH_1 0x500_0000_0000), mapped Normal Non-cacheable; the zone must hold
// nothing else. NULL when full / not supported. Zone buffers live for the whole run.
void *__Runtime_alloc_zone(uint64_t zone_base, uint64_t zone_size, size_t bytes);
/* The calling core takes the translation regime the runtime built for zones above the BSP's map (a no-op when
 * there is none, or the core has it). __Runtime_core_bind calls it; a core started before the first such zone and
 * not bound again calls it before it touches a zone buffer. */
void __Runtime_xlat_adopt(void);

// Data movement wrappers (wraps XAie routing APIs)
void __Runtime_move_data_to_tile(XAie_RoutingInstance *routing, XAie_LocType shim_tile, XAie_LocType dest_tile,
                                 XAie_MemInst *mem, uint32_t size, uint32_t tile_offset);

void __Runtime_move_data_from_tile(XAie_RoutingInstance *routing, XAie_LocType src_tile, XAie_LocType shim_tile,
                                   XAie_MemInst *mem, uint32_t tile_offset, uint32_t size);

// ---------------------------------------------------------------------------
// Row-based control connection (design: 2026-09-08-row-control-connection).
//
// A stateful fabric that configures a control connection across a horizontal
// row of AIE tiles: a control packet climbs a shared vertical spine (column
// @shim_col) to the row's left tile, then daisy-chains EAST tile-to-tile. Each
// tile can consume at CTRL, forward EAST, or both (broadcast). Single-target
// read / write-with-return responses drain down the shared vertical spine to the
// shim S2MM (a MemTile S2MM will not commit a sub-beat control response — see the
// row-control ADR). Adding a new row reuses the shared spine. Initial tile
// support: core and memtile only.
//
// The per-tile packet-switch derivation and the shared-spine/idempotent
// row-add logic live in the pure planner (aie_runtime_control_plan.c). This
// struct pairs that planner state (@spine + @book) with the XAie device and the
// shim S2MM response channel.
// ---------------------------------------------------------------------------

// One configured EAST chain (design §3 RowChain).
typedef struct {
    uint8_t row;            // AIE row of this chain
    uint8_t col_lo, col_hi; // inclusive column span built on this row
} __Runtime_CtrlRowChain;

#define RT_CTRL_RET_BCAST_MAX 16U

typedef struct __Runtime_CtrlRowFabric_s {
    XAie_DevInst *dev; // partitioned device instance
    uint8_t shim_col;  // vertical spine column: the rows' left edge, or the column east of their right edge
    uint8_t dedicated_shim;
    uint8_t ctrl_id;   // 5-bit stream id used for consume-matching
    uint32_t fwd_vc;   // control lane (RT_RES_LANE_*) of the forward spine: 1 when the rows are west of shim_col
    uint32_t ret_vc;   // the same for the return spine (== fwd_vc)

    int32_t resp_s2mm_ch; // shim S2MM channel that drains single-target responses

    acr_state spine;                           // shared spine + configured rows
    acr_portbook book;                         // per-tile port booking (req #7)
    __Runtime_CtrlRowChain rows[ACR_MAX_ROWS]; // configured EAST chains
    uint8_t nrows;

    // Pending control-packet transaction cast target, set by
    // __Runtime_control_start_transaction and read back by
    // __Runtime_control_write_pkt_commit_transaction / __Runtime_control_push (so commit is
    // stateless w.r.t. the caller). @txn_row < 0 => whole-array broadcast;
    // @txn_row >= 0 => row-multicast to that physical row.
    int txn_row;
    uint8_t pmap_shim_seen;

    // Return-route register writes identical on every consumer tile, withheld
    // from ctrl_plan_init (high-throughput mode only) and broadcast at the front
    // of the next packed ELF payload. Any response-arming send that runs first
    // writes them over MMIO instead; @ret_bcast_pending is cleared either way.
    uint32_t ret_bcast_off[RT_CTRL_RET_BCAST_MAX];
    uint32_t ret_bcast_val[RT_CTRL_RET_BCAST_MAX];
    uint8_t ret_bcast_n;
    uint8_t ret_bcast_pending;
} __Runtime_CtrlRowFabric;

// Translate a planner op list into XAie stream-switch calls on @dev. Returns the
// first non-XAIE_OK result, logging the offending tile. Pure-planner ops carry
// abstract port tags (acr_port) mapped here to StrmSwPortType.
AieRC __Runtime_ctrl_row_emit(XAie_DevInst *dev, const acr_oplist *ops);

// One-shot fabric init: record the device, spine column @shim_col, control
// stream id @ctrl_id, and shim S2MM response channel @resp_s2mm_ch, then plan +
// emit every EAST chain in @rows[0..nrows). @rows may be given in any row order (bottom-up
// preferred); the static planner computes the top row so its return head omits
// the idle RET_NORTH slot. Responses drain via @resp_s2mm_ch.
// Rows that all lie WEST of @shim_col (col_hi < shim_col) are built as WEST chains on the second control lane of
// the spine column (aie_runtime_resource.h, RT_RES_LANE_WEST): the caller then passes that lane's shim channels
// and send BDs (@resp_s2mm_ch = 1, mm2s_ch = 1, bd_id = RT_RES_CTRL_BD_LO_LANE(1)). A fabric whose rows are east
// of the same column can run beside it from another partition that contains the column.
AieRC __Runtime_ctrl_plan_init(__Runtime_CtrlRowFabric *f, XAie_DevInst *dev, uint8_t shim_col, int32_t resp_s2mm_ch,
                               uint8_t ctrl_id, const __Runtime_CtrlRowChain *rows, uint8_t nrows);

AieRC __Runtime_ctrl_plan_release(__Runtime_CtrlRowFabric *f, int32_t mm2s_ch);

void __Runtime_ctrl_plan_set_exclusive(__Runtime_CtrlRowFabric *f, int on);

// Tear down fabric state. Best-effort route teardown (partition reset clears the
// stream switches).
AieRC __Runtime_ctrl_row_close(__Runtime_CtrlRowFabric *f);

// Broadcast a WRITE control packet (@nwords words to tile byte address
// @tile_addr) to every tile of every configured row (stream id ACR_ID_BCAST,
// id[4]=1). Fire-and-forget (no ack, non-blocking). @bd_id / @mm2s_ch select the
// shim send BD + channel; @log enables the per-send log. Requires a prior
// __Runtime_ctrl_plan_init that configured at least one row.
AieRC __Runtime_ctrl_row_broadcast_write(__Runtime_CtrlRowFabric *f, uint32_t tile_addr, const uint32_t *data,
                                         uint32_t nwords, int32_t bd_id, int32_t mm2s_ch, int log);
/* As above for a write repeated many times (<= 4 words): packet, shim entry and
 * BD are built once and later calls only re-queue the BD. @rearm = 1 rebuilds
 * them -- pass it whenever something else may have used @bd_id since. */
AieRC __Runtime_ctrl_row_broadcast_write_cached(__Runtime_CtrlRowFabric *f, uint32_t tile_addr, const uint32_t *data,
                                                uint32_t nwords, int32_t bd_id, int32_t mm2s_ch, int rearm);

// Column-subset row-multicast WRITE control packets (@nwords words to tile byte
// address @tile_addr on the target @row). The stream id is (class<<2)|rowidx with
// id[4]=0, where rowidx is @row's add-order index (id[1:0], up to 4 rows). The
// packet climbs the shared spine (intervening heads forward it via their transit-
// north slot) to reach any configured row, where the class-selected slots deliver
// to the intended column subset. Fire-and-forget (block=0). @bd_id / @mm2s_ch
// select the shim send BD + channel; @log enables the per-send log. Each requires
// a prior __Runtime_ctrl_plan_init row for @row (add-order index <= ACR_MAX_ROW_IDX).
//   all_but_last: every column EXCEPT col_hi.   only_last: only col_hi.
//   whole_row:    every column incl. col_hi.
AieRC __Runtime_ctrl_row_all_but_last_write(__Runtime_CtrlRowFabric *f, uint8_t row, uint32_t tile_addr,
                                            const uint32_t *data, uint32_t nwords, int32_t bd_id, int32_t mm2s_ch,
                                            int log);
AieRC __Runtime_ctrl_row_only_last_write(__Runtime_CtrlRowFabric *f, uint8_t row, uint32_t tile_addr,
                                         const uint32_t *data, uint32_t nwords, int32_t bd_id, int32_t mm2s_ch,
                                         int log);
AieRC __Runtime_ctrl_row_whole_row_write(__Runtime_CtrlRowFabric *f, uint8_t row, uint32_t tile_addr,
                                         const uint32_t *data, uint32_t nwords, int32_t bd_id, int32_t mm2s_ch,
                                         int log);

// Row-multicast register READ (whole-row): read @nwords words at tile byte
// address @tile_addr from EVERY column of @row. Each column returns its own
// response packet (its stream header is kept); the packets merge west down the
// shared spine to the shim S2MM (one BD per column, drained on @f->resp_s2mm_ch).
// The per-column read values are placed into out_vals[(src_col-col_lo)*nwords+w]
// (out_vals must hold ncols*nwords words). @nwords must fit one control access
// (<=4 words, no 128-bit crossing) so each column emits exactly one packet.
// @bd_id/@mm2s_ch select the shim forward BD/channel; the return uses BDs
// bd_id+1..bd_id+ncols. Blocking. Requires @row configured by __Runtime_ctrl_plan_init.
AieRC __Runtime_ctrl_row_read(__Runtime_CtrlRowFabric *f, uint8_t row, uint32_t tile_addr, uint32_t nwords,
                              uint32_t *out_vals, int32_t bd_id, int32_t mm2s_ch);

// Row-multicast WRITE-with-ack (whole-row): write @nwords words to tile byte
// address @tile_addr on EVERY column of @row, with the last word re-emitted as a
// write-with-return so each column returns a header-only ack. All ncols acks
// draining the shim S2MM (@f->resp_s2mm_ch, BDs bd_id+1..bd_id+ncols) is the
// completion barrier. @nwords must fit one control access. Blocking. Returns
// XAIE_OK iff every ack drained. Requires @row configured by __Runtime_ctrl_plan_init.
AieRC __Runtime_ctrl_row_write_ack(__Runtime_CtrlRowFabric *f, uint8_t row, uint32_t tile_addr, const uint32_t *data,
                                   uint32_t nwords, int32_t bd_id, int32_t mm2s_ch);

/* ---- MemTile-resident tensors + per-tensor shim accounting (mtchain) ----
 * See aie_runtime.c ("MemTile-resident tensors"). __Runtime_AllocMemTile
 * returns a tagged, non-dereferenceable handle and allocates no DDR; the
 * compiler owns the MemTile placement, BDs and locks. */
typedef struct {
    unsigned launches, runs, hangs;
    unsigned long long shim_bytes_t8, shim_bytes_io;
    unsigned shim_sites_t8, shim_sites_io;
    unsigned mt_tensors, locks_checked, locks_bad;
} __Runtime_MtchainStats;
void *__Runtime_AllocMemTile(size_t bytes);
void __Runtime_FreeMemTile(void *handle);
int __Runtime_IsMemTileHandle(const void *p);
size_t __Runtime_MemTileHandleBytes(const void *p);
/* Banded resident tensor: band b (= handle + b*band_bytes). A handle-addressed MemTile
 * BD resolves to the b-th MemTile at @local_base (__Runtime_MemTileResolve); a launch
 * with a band argument moves its tile-local MemTile BDs to local_base + b*band_bytes and
 * its MemTile lock pair to 2b/2b+1 (aie_runtime.c rt_mt_band_adjust). 0 ok, -1 rejected. */
int __Runtime_MemTileSetBands(void *handle, uint32_t band_bytes, uint32_t local_base);
/* M1.3.2.1.2 generic MemTile view: an affine read of a resident tensor, ONE MemTile MM2S BD
 * (aiehlc emits it; src/llvm/convautotile/memtile_view.h). Units: elements of @elem_bytes.
 *   v = __Runtime_MemTileView(t8, elem_bytes, offset, iter_wrap, iter_step, ndims,
 *                             wrap0, step0, ..., wrap{ndims-1}, step{ndims-1});   // d0 innermost
 * ndims 1..4 (MemTile BD: d0..d2 wrap <= 1024, d3 step only) + iteration (iter_wrap 1..64);
 * offset / steps whole 32-bit words, steps <= 2^17 words; the footprint stays inside the
 * handle. Returns handle + offset bytes (a launch argument that reads the view's stream as
 * its whole port tensor), NULL if rejected. __Runtime_MemTileViewBytes = streamed bytes. */
void *__Runtime_MemTileView(void *handle, uint32_t elem_bytes, uint32_t offset, uint32_t iter_wrap,
                            uint32_t iter_step, uint32_t ndims, ...);
size_t __Runtime_MemTileViewBytes(const void *view);
/* megak M1.4.3.2.2.1 Pv: STAGED MemTile view (aiehlc places + lowers it, memtile_view.h View::nslices):
 *   v = __Runtime_MemTileStagedView(h, src, nslices, slot_bytes, shift_0, .., shift_{n-1},
 *                                   elem_bytes, offset, iter_wrap, iter_step, ndims, wrap0, step0, ...);
 * h = __Runtime_AllocMemTile(nslices * slot_bytes); src = a DDR buffer (__Runtime_Alloc) of nslices * slot_bytes the
 * host writes before each launch on v: slot g (bytes [g*slot, (g+1)*slot) of src) goes to MemTile g (the g-th core row
 * group's) at the MemTile-local base aiehlc chose. Returns h (the launch argument; its BDs carry MemTile-local offsets),
 * NULL if rejected. __Runtime_MemTileViewSrc(v) = src. */
void *__Runtime_MemTileStagedView(void *handle, void *src, uint32_t nslices, uint32_t slot_bytes, ...);
void *__Runtime_MemTileViewSrc(const void *view);
/* The staging hop of one MemTile (aiehlc emits it before the view's BD, DmaphopToRoutinghw routed it): shim (shim_col,0)
 * MM2S channel shim_ch, BD shim_bd: bytes of src(view) + src_off -> MemTile mt S2MM channel s2mm_ch, BD s2mm_bd at
 * MemTile-local dst; the S2MM BD acquires empty_lock -tokens and releases full_lock +tokens (locks set to 0 / tokens
 * first and expected back there at the end). port = the shim NORTH / MemTile SOUTH stream port (log only). 0 ok. */
int __Runtime_mt_stage(XAie_DevInst *dev, XAie_LocType mt, void *view, int32_t src_off, int32_t bytes, int32_t dst,
                       int32_t shim_col, int32_t shim_ch, int32_t shim_bd, int32_t s2mm_ch, int32_t s2mm_bd,
                       int32_t port, int32_t full_lock, int32_t empty_lock, int32_t tokens);
/* The view's MemTile MM2S BD (aiehlc emits it): __Runtime_dma_bd_config_multidim's arguments + the iteration
 * dim; <= 4 MemTile address dims (strides bytes, d3 step only). */
XAie_DmaDesc __Runtime_dma_bd_config_mtview(XAie_DevInst *dev, XAie_LocType tile, void *buffer, int32_t bd_id,
                                            int32_t len, int32_t next_bd, int32_t enable_packet, int32_t packet_id,
                                            int32_t acquire_lock_id, int32_t acquire_lock_val,
                                            int32_t release_lock_id, int32_t release_lock_val,
                                            int32_t out_of_order_bd_id, int32_t num_dims, int32_t s0, int32_t w0,
                                            int32_t s1, int32_t w1, int32_t s2, int32_t w2, int32_t s3, int32_t w3,
                                            int32_t iter_step_size, int32_t iter_wrap);
/* handle + offset -> band index and own-tile DMA address (0x80000 | local).
 * -1 if not a live handle or the offset is >= the handle's size. */
int __Runtime_MemTileResolve(const void *p, int *band, uint64_t *dma_addr);
/* aiehlc own-tile MemTile lock id -> own lock window (id < 64 -> id + 64). */
int __Runtime_MemTileOwnLockId(int lock_id);
void __Runtime_mtchain_reset(void);
/* A DDR buffer that carries the would-be-resident tensor (fallback / old path):
 * its shim traffic counts as t8 bytes. */
int __Runtime_mtchain_mark_t8(const void *buf, size_t bytes);
/* Called for every shim BD the runtime programs: @len bytes x @reps uses. */
void __Runtime_mtchain_note_shim_bd(const void *buf, int32_t len, uint32_t reps);
void __Runtime_mtchain_note_launch(void);
/* Per-kernel stream-switch setup (multi-kernel builds whose kernels route
 * differently, e.g. a MemTile-resident tensor): undo the active kernel's
 * routing (init_unroute for the one partition init applied) and apply @route,
 * unless @route is already active. */
void __Runtime_switch_routing(XAie_DevInst *dev, void (*route)(XAie_DevInst *), void (*unroute)(XAie_DevInst *),
                              void (*init_unroute)(XAie_DevInst *));
/* M1.4 Pr: as __Runtime_switch_routing, with compiler-generated route deltas (aiehlc reroute_<A>__<B>): when the
 * active routing is deltas[i].from, deltas[i].xfer(dev) takes the stream switches from that routing to @route
 * (only the registers whose value differs; same final state as unroute(A) + route(B)); otherwise the full
 * switch. */
typedef struct {
    void (*from)(XAie_DevInst *);
    void (*xfer)(XAie_DevInst *);
} rt_route_delta;
void __Runtime_switch_routing_delta(XAie_DevInst *dev, void (*route)(XAie_DevInst *),
                                    void (*unroute)(XAie_DevInst *), void (*init_unroute)(XAie_DevInst *),
                                    const rt_route_delta *deltas, int n);
/* Sticky routes (aiehlc AIEHLC_ROUTE_STICKY=1; default: the deltas above): as __Runtime_switch_routing_delta, but
 * a register the new member does not use keeps its value unless it would deliver that member's data somewhere
 * (the member's kill list), so the switches converge to the union of the members' routes and a switch writes
 * only what two members use differently. Tables generated per program (rt_sr_*): `on(dev, call)` issues enable
 * call `call`, `off(dev, reg)` puts register `reg` to 0 (returns 0 for a register that has no off form: the
 * shim mux); call_reg / call_val: the (at most two) registers a call writes and the value ids it leaves. */
typedef struct {
    void (*on)(XAie_DevInst *, int call);
    int (*off)(XAie_DevInst *, int reg);
    const uint16_t *call_reg; /* 2 per call (0xFFFF: none) */
    const uint8_t *call_val;  /* 2 per call, 1..255 */
    uint16_t nregs, ncalls;
} rt_route_sticky_prog;
typedef struct {
    const uint16_t *calls; /* the member's enable calls, in the order of its routing function */
    const uint32_t *kill;  /* reg << 8 | value id: an unused register that must not stay at that value */
    uint16_t ncalls, nkill;
} rt_route_sticky;
void __Runtime_switch_routing_sticky(XAie_DevInst *dev, void (*route)(XAie_DevInst *),
                                     void (*unroute)(XAie_DevInst *), void (*init_unroute)(XAie_DevInst *),
                                     const rt_route_sticky_prog *p, const rt_route_sticky *m);
/* sticky switches run, enable calls and register-off calls they issued */
void __Runtime_route_sticky_stats(unsigned *switches, unsigned *on, unsigned *off);
/* M1.4.1 Pcold: a delta runs only from a KNOWN switch state. Partition reset (init/teardown) forgets the device
 * (next switch = first launch: init_unroute + full route); an ELF-residency loss forgets the active route (next
 * switch = unroute(last) + full route). Stats: full route writes, deltas applied, forgets. */
void __Runtime_route_note_partition_reset(void);
void __Runtime_route_note_elf_miss(void);
void __Runtime_route_stats(unsigned *full, unsigned *delta, unsigned *forgets);

/* ---------------------------------------------------------------------------
 * RP1 route control packets (sprint megak-rp1-ctrlpkt-route). Default OFF.
 *
 * Lifecycle (caller = emitted launch / __Runtime_switch_routing_delta user):
 *   if (__Runtime_ctrl_route_begin(fab) == 0) {        // XAie txn capture, nothing hits HW
 *       reroute_A__B(dev);                              // stream-switch / packet-switch / shim-mux XAie ops
 *       if (__Runtime_ctrl_route_commit(fab, w, cap, &n) == 0) -> __Runtime_ctrl_batch_route(b, w, n)
 *       else reroute_A__B(dev);                         // rejected: the captured ops were NOT applied -> MMIO
 *   } else full MMIO route;
 *   __Runtime_ctrl_route_note_state(fp_B);              // route state now known = B
 * AOT: __Runtime_ctrl_route_replay(entry, b) pushes the recorded words into batch @b with no XAie_* call, only
 * when the route state is exactly entry->from (rule STATE); otherwise RT_ROUTE_FALLBACK -> full MMIO route.
 *
 * Packets: unicast per tile (sid from the unicast resolver); a configured fabric row gets ONE row-multicast
 * packet per write only when every tile of its chain (col_lo..col_hi) receives the identical ordered write
 * sequence. Broadcast is never used (it reaches core tiles only). The segment's last packet is the single
 * write-with-return ack.
 * Rules: STATE (above); SHIMCTRLPUSHLOSS (__Runtime_ctrl_batch_*: the route segment opens its batch and ends with
 * one write-with-return ack; task push/go words only after it; a route after a push/go in the same batch is
 * rejected); CTRLPLANE (a write to a protected ctrl-packet-path register is rejected); SHADOW (MaskWrite32 becomes
 * Write32 from the shadow image seeded at cold start -- a pre-pass in this layer; rt_ctrl_txn_translate still
 * rejects MaskWrite; an unknown shadow register -> reject, caller falls back to MMIO).
 * Return codes: 0 ok, RT_ROUTE_FALLBACK (do the full MMIO route), RT_ROUTE_E_* (< 0, rejected -> MMIO). */
#include "aie_ctrlpkt_aot.h"
#define RT_ROUTE_OK 0
#define RT_ROUTE_FALLBACK 1
#define RT_ROUTE_E_ARG (-1)
#define RT_ROUTE_E_MASKWRITE (-2) /* MaskWrite32 without a known shadow value (or shadow off) */
#define RT_ROUTE_E_CTRLPLANE (-3) /* write to a ctrl-packet-path register */
#define RT_ROUTE_E_OP (-4)        /* op other than Write32/BlockWrite32/MaskWrite32 */
#define RT_ROUTE_E_CAST (-5)      /* no unicast stream id for a tile */
#define RT_ROUTE_E_CAP (-6)       /* output capacity */
#define RT_ROUTE_E_ORDER (-7)     /* SHIMCTRLPUSHLOSS batch-order violation */
#define RT_ROUTE_E_ACK (-8)       /* route segment does not end with exactly one write-with-return ack */
#define RT_ROUTE_SHADOW_MAX 256U
#define RT_ROUTE_PROTECT_MAX 512U
typedef struct {
    /* unicast stream id of tile (col,row); 0 ok. NULL -> every unicast write is rejected (RT_ROUTE_E_CAST). */
    int (*unicast_sid)(void *ctx, uint8_t col, uint8_t row, uint8_t *sid);
    void *ctx;
    uint8_t nrows; /* row-multicast candidates */
    struct {
        uint8_t row, col_lo, col_hi, sid;
    } mrow[ACR_MAX_ROWS];
} __Runtime_CtrlRouteCast;
typedef struct {
    unsigned long long captures, commits_ok, rejects, mcast_pkts, ucast_pkts, mw_shadowed, replays, replay_fallbacks;
} __Runtime_CtrlRouteStats;
void __Runtime_ctrl_route_enable(int on);
int __Runtime_ctrl_route_begin(__Runtime_CtrlRowFabric *fab);
int __Runtime_ctrl_route_commit(__Runtime_CtrlRowFabric *fab, uint32_t *out, uint32_t out_cap, uint32_t *nwords_out);
int __Runtime_ctrl_route_replay(const rt_aot_route *entry, struct __Runtime_CtrlBatch_s *batch);
/* unicast resolver used by commit (until the board route table exists the default is NULL = unicast rejected) */
void __Runtime_ctrl_route_set_unicast(int (*fn)(void *, uint8_t, uint8_t, uint8_t *), void *ctx);
/* row-multicast candidates from @fab's configured rows (whole-row class sid, as rt_ctrl_txn_cast_sid) */
void __Runtime_ctrl_route_cast_from_fabric(const __Runtime_CtrlRowFabric *fab, __Runtime_CtrlRouteCast *cast);
/* pure translation core of commit (exposed for host tests): serialized txn @buf -> route segment */
int rt_ctrl_route_translate(XAie_DevInst *dev, const uint8_t *buf, const __Runtime_CtrlRouteCast *cast, uint32_t *out,
                            uint32_t out_cap, uint32_t *nwords_out, uint32_t ret_sid);
/* STATE: the route state is known only after note_state (full MMIO route or applied delta), in the same partition
 * generation; __Runtime_route_note_partition_reset / note_elf_miss forget it (partition reset also drops the
 * shadow image: cold start re-seeds it). */
void __Runtime_ctrl_route_note_state(uint32_t fp);
uint32_t __Runtime_ctrl_route_state(int *known);
uint32_t __Runtime_ctrl_route_fingerprint(const uint32_t *words, uint32_t nwords);
/* CTRLPLANE */
int __Runtime_ctrl_route_protect(uint8_t col, uint8_t row, uint32_t tile_addr);
int __Runtime_ctrl_route_protect_txn(XAie_DevInst *dev, const uint8_t *buf); /* every write reg of a captured txn */
void __Runtime_ctrl_route_protect_clear(void);
/* SHADOW (default off) */
void __Runtime_ctrl_route_shadow_enable(int on);
int __Runtime_ctrl_route_shadow_seed(uint8_t col, uint8_t row, uint32_t tile_addr, uint32_t val);
int __Runtime_ctrl_route_shadow_get(uint8_t col, uint8_t row, uint32_t tile_addr, uint32_t *val);
/* shadow registers written by the last successful commit (for the AOT recorder); returns the count */
uint32_t __Runtime_ctrl_route_last_shadow(uint32_t *keys, uint32_t *vals, uint32_t cap);
void __Runtime_ctrl_route_stats(__Runtime_CtrlRouteStats *out);
void __Runtime_ctrl_route_reset_all(void); /* host tests: drop state, shadow, protect list, stats; keep enables */
/* AOT lookup in the registered table (__Runtime_ctrl_aot_register) */
const rt_aot_route *__Runtime_ctrl_route_aot_find(uint32_t from, uint32_t to);
/* x86 recorder: write @n entries as a C header defining `static const rt_aot_route <sym>[]` + `<sym>_n` */
int __Runtime_ctrl_route_aot_write_header(const char *path, const char *sym, const rt_aot_route *e, uint32_t n);

/* SHIMCTRLPUSHLOSS batch: words pushed to the shim ctrl MM2S in one go. */
typedef struct __Runtime_CtrlBatch_s {
    uint32_t *buf;
    uint32_t cap, n;
    uint32_t route_end; /* word index after the route segment's ack (0: no route segment) */
    uint8_t phase;      /* 0 empty, 1 route acked, 2 task push/go seen */
} __Runtime_CtrlBatch;
void __Runtime_ctrl_batch_init(__Runtime_CtrlBatch *b, uint32_t *buf, uint32_t cap);
int __Runtime_ctrl_batch_route(__Runtime_CtrlBatch *b, const uint32_t *words, uint32_t nwords);
int __Runtime_ctrl_batch_task(__Runtime_CtrlBatch *b, const uint32_t *words, uint32_t nwords);
/* 0 iff @words is a well-formed write segment with exactly one write-with-return, as its last packet */
int __Runtime_ctrl_route_check_segment(const uint32_t *words, uint32_t nwords);
/* Called by the emitted __aie_launch for every DDR port before the launch:
 * a buffer an earlier launch wrote (is_input=0) that a later launch reads
 * (is_input=1) is a chain intermediate through DDR -> marked as t8. */
void __Runtime_mtchain_note_arg(const void *buf, size_t bytes, int is_input);
void __Runtime_mtchain_note_run(void);
/* Per-launch-arg / per-tensor shim accounting (M1.3.2.1.1 x_shim_bytes).
 * Before a launch programs its shim BDs, the caller names its DDR args:
 * arg i = [bufs[i], bufs[i] + bytes[i]) called names[i] (NULL -> "arg<i>"). Every
 * shim BD (__Runtime_mtchain_note_shim_bd) whose buffer falls in arg i's range is
 * charged to (i, names[i]); totals accumulate over launches/runs until
 * __Runtime_mtchain_reset. The table stays in force until the next set_args (the
 * emitted __aie_launch counts the launch after the host function). 0 ok, -1 rejected. */
#define RT_MTC_ARG_MAX 16
#define RT_MTC_ARG_NAME 32
int __Runtime_mtchain_set_args(int n, void *const *bufs, const size_t *bytes, const char *const *names);
/* Which tensor the report calls x (x_shim_bytes=): by name; NULL/"" -> default
 * "X", and if no arg is named "X", the a-port (arg 0). */
void __Runtime_mtchain_set_x_arg(const char *name);
/* Shim bytes charged to arg @idx (idx < 0: any index) with name @name (NULL: any name). */
unsigned long long __Runtime_mtchain_arg_bytes(int idx, const char *name);
/* Shim bytes charged to the x tensor (see set_x_arg). */
unsigned long long __Runtime_mtchain_x_shim_bytes(void);
/* Shim bytes no named launch arg covered (wrong/missing attribution shows up here). */
unsigned long long __Runtime_mtchain_unattributed_bytes(void);
void __Runtime_mtchain_note_hang(void);
/* Register a compiler-emitted MemTile lock and its initial value. */
int __Runtime_mtchain_expect_lock(XAie_LocType mt, uint8_t lock_id, int32_t init_val);
/* M1.3.1: MemTile lock init of a resident FULL/EMPTY pair, moved to the current launch's
 * t8 band pair (lock + 2 * band) when a banded handle is a launch argument. */
void __Runtime_mtchain_lock_init(XAie_DevInst *dev, XAie_LocType mt, int32_t lock_id, int32_t val);
/* Lock value of execution ((iv - lb) / step) * nb + j of a looped resident MemTile BD:
 * is_rel=0 -> -span iff e % per == 0 else 0; is_rel=1 -> span iff e % per == per - 1 else 0. */
int32_t __Runtime_mt_loop_lock(int32_t iv, int32_t lb, int32_t step, int32_t nb, int32_t j, int32_t per,
                               int32_t span, int32_t is_rel);
/* 1 = every registered lock reads its initial value, 0 = some differ / read
 * fails, -1 = nothing registered. */
int __Runtime_mtchain_check_locks(XAie_DevInst *dev);
void __Runtime_mtchain_get(__Runtime_MtchainStats *out);
/* Distinct MemTiles with registered resident-tensor locks (__Runtime_mtchain_expect_lock). */
unsigned __Runtime_mtchain_memtiles(void);
uint32_t __Runtime_crc32(const void *data, size_t bytes);
/* "[MTCHAIN] launches=.. runs=.. shim_bytes_t8=.. shim_bytes_io=.. lock_end=init|dirty|none
 * hangs=.. d_crc32=0x.. ..." into @buf / to stdout. Returns 0 iff lock_end=init,
 * shim_bytes_t8=0 and hangs=0. */
int __Runtime_mtchain_format(XAie_DevInst *dev, uint32_t d_crc32, char *buf, size_t cap);
int __Runtime_mtchain_report(XAie_DevInst *dev, uint32_t d_crc32);

#endif // AIE_RUNTIME_H
