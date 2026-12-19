/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
#ifndef AIE_RUNTIME_DEVICE_H
#define AIE_RUNTIME_DEVICE_H

/* Small device facts the run time programs and the compiler checks, in ONE place (plan H15). Pure C, no XAie
 * dependency, like aie_runtime_resource.h. Consumers: aie_runtime.c / aie_runtime_xaie_seq.{c,h} (the values they
 * program), the compiler's PlanTarget (dataflowplan/plantarget.h: the limits an IR fact is checked against) and
 * DfscheduleToApi (the module fact `dfschedule.device`, tutorial/understandcompiler/irreentry.md section 4).
 *
 * Settable per partition at run time (rt_seq_shim_axi_override; IR: dfschedule.device {shim_axi_burst,
 * shim_axi_qos}): the AXI burst and AxQOS of the shim BDs built from host BD records. Fixed by the run time build
 * (named here so every user reads the same value; an IR edit of them is refused): the rest. */

/* Shim BD AXI attributes (XAie_DmaSetAxi(desc, smid, burst, qos, cache, secure)). The burst length a shim BD
 * accepts: 4, 8, 16 beats; AIE2PS also 32 (aie-rt _XAie_AxiBurstLenCheck / _XAie2PS_AxiBurstLenCheck). AxQOS and
 * AxCACHE are 4-bit fields. */
#define RT_DEV_SHIM_AXI_SMID 0U
#define RT_DEV_SHIM_AXI_BURST 16U
#define RT_DEV_SHIM_AXI_BURST_MAX_GEN2 16U
#define RT_DEV_SHIM_AXI_BURST_MAX_GEN5 32U
#define RT_DEV_SHIM_AXI_QOS 0U
#define RT_DEV_SHIM_AXI_CACHE 0U
#define RT_DEV_SHIM_AXI_SECURE 0U
#define RT_DEV_SHIM_AXI_QOS_MAX 15U
/* the five XAie_DmaSetAxi arguments after the descriptor, as the run time's own shim BDs take them */
#define RT_DEV_SHIM_AXI_ARGS                                                                                           \
    RT_DEV_SHIM_AXI_SMID, RT_DEV_SHIM_AXI_BURST, RT_DEV_SHIM_AXI_QOS, RT_DEV_SHIM_AXI_CACHE, RT_DEV_SHIM_AXI_SECURE

/* NPI base address of the AIE array's NPI registers on a bare-metal board (XAie_UpdateNpiAddr). */
#define RT_DEV_NPI_BASE_GEN2 0xF6D10000U
#define RT_DEV_NPI_BASE_GEN5 0xF6D50000U

/* Fixed by the run time build: finish-on-TLAST of the shim S2MM channels the host programs (DMA_FoT_NO_COUNTS in
 * the plan / gather paths, DMA_FoT_DISABLED for the debug capture), the core processor-bus enable at partition set
 * up (XAie_CoreProcessorBusEnable, gen 2 / 5 bare metal), posted MMIO writes (-DAIEHLC_AIE_MMIO_POSTED, default
 * off). Names for the IR facts the compiler refuses to change: */
#define RT_DEV_FIXED_FACTS "s2mm_fot, core_proc_bus, npi_base, mmio_posted, shim_axi_cache, shim_axi_smid"

#endif /* AIE_RUNTIME_DEVICE_H */
