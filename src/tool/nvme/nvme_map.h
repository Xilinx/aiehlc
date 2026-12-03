/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* Address space for the baremetal A78 beyond what the standalone BSP's translation table covers (4 TB): the
 * PCIe ECAM and the 64-bit BAR window of Versal Gen 2 sit above 16 TB. */
#ifndef NVME_MAP_H
#define NVME_MAP_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Map the 512 GB region holding addr with 1 GB blocks, as device (1) or normal cacheable memory (0). The first
 * call switches the core (EL3) to a 48-bit regime whose level-0 table keeps the BSP's entries. Returns 0, or
 * -1 when the core's physical address range does not reach addr or the pool of tables is used up. */
int nv_map_region(uint64_t addr, int device);
/* the core's physical address bits (ID_AA64MMFR0_EL1.PARange) */
int nv_pa_bits(void);

#ifdef __cplusplus
}
#endif
#endif
