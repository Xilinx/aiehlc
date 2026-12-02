/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* See nvme_map.h. The BSP's table walk starts at level 0 for every address size it is built for (T0SZ 16 .. 24,
 * 4 KB granule), so a wider regime only needs a longer level-0 table: its first entries are copied from the
 * BSP's, and each new 512 GB region gets one level-1 table of 1 GB blocks. The running code keeps its mapping, so
 * the switch is done with the MMU on. */
#include "nvme_map.h"

#include "xil_cache.h"

#define NV_REGIONS 4
static uint64_t nv_l0[512] __attribute__((aligned(4096)));
static uint64_t nv_l1[NV_REGIONS][512] __attribute__((aligned(4096)));
static int nv_used, nv_on;

int nv_pa_bits(void) {
    static const int bits[] = {32, 36, 40, 42, 44, 48, 52};
    uint64_t r;
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(r));
    return (r & 15) < 7 ? bits[r & 15] : 48;
}

int nv_map_region(uint64_t addr, int device) {
    const int pa = nv_pa_bits() > 48 ? 48 : nv_pa_bits();
    if (addr >> pa || nv_used >= NV_REGIONS)
        return -1;
    uint64_t tcr;
    __asm__ volatile("mrs %0, tcr_el3" : "=r"(tcr));
    if (!nv_on) { /* the BSP's level-0 entries: 2^(48 - T0SZ - 39 + 16) of them */
        uint64_t ttbr;
        __asm__ volatile("mrs %0, ttbr0_el3" : "=r"(ttbr));
        const uint64_t *old = (const uint64_t *)(uintptr_t)(ttbr & 0x0000FFFFFFFFF000ULL);
        const int t0sz = (int)(tcr & 63), n = t0sz >= 25 ? 1 : 1 << (25 - t0sz);
        for (int i = 0; i < n && i < 512; i++)
            nv_l0[i] = old[i];
    }
    /* normal memory: the BSP's write-back DDR block (0x605); device: MAIR index 2 (nGnRnE), never executable */
    const uint64_t attr = device ? (0x409ULL | 3ULL << 53) : 0x605ULL;
    const uint64_t base = addr & ~((1ULL << 39) - 1);
    uint64_t *l1 = nv_l1[nv_used++];
    for (uint64_t i = 0; i < 512; i++)
        l1[i] = (base + (i << 30)) | attr;
    nv_l0[addr >> 39] = (uint64_t)(uintptr_t)l1 | 3ULL;
    Xil_DCacheFlushRange((INTPTR)nv_l0, sizeof nv_l0);
    Xil_DCacheFlushRange((INTPTR)l1, 4096);
    const uint64_t ps = pa >= 48 ? 5 : pa >= 44 ? 4 : pa >= 42 ? 3 : 2;
    tcr = (tcr & ~63ULL & ~(7ULL << 16)) | 16ULL | ps << 16; /* T0SZ 16: 48-bit input addresses */
    __asm__ volatile("msr tcr_el3, %0\n msr ttbr0_el3, %1\n isb\n tlbi alle3\n dsb sy\n isb"
                     :
                     : "r"(tcr), "r"((uint64_t)(uintptr_t)nv_l0));
    nv_on = 1;
    return 0;
}
