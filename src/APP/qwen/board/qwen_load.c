/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* Weight loader (baremetal A78, run through netboot): its ELF carries one chunk of the qwen weight blob as a
 * loadable segment in DDR_LOW0 (netboot places segments there only); main copies it to its home in DDR_LOW1,
 * flushes the data cache and prints a checksum the host compares (qwen_board.py).
 * QW_DST: the chunk's destination, QW_BYTES: its size (both from the build). */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "xil_cache.h"

extern const uint8_t _binary_payload_bin_start[], _binary_payload_bin_end[];

/* position-dependent 64-bit sum: sum over words w[i] ^ i (mod 2^64); qwen_board.py computes the same */
static uint64_t qw_sum(const uint64_t *w, uint64_t n) {
    uint64_t s = 0;
    for (uint64_t i = 0; i < n; i++)
        s += w[i] ^ i;
    return s;
}

/* A destination above the BSP's 4 TB (42-bit) address space -- VEK385's second group of memory controllers sits
 * at 0x500_0000_0000 -- needs a wider translation regime: a 16-entry level-0 table (44 bits) holding the BSP's
 * eight entries plus one level-1 table of 1 GB blocks for the 512 GB around the destination. Both regimes start
 * the walk at level 0 and the running code keeps its mapping, so the switch is done with the MMU on. */
#define QW_BSP_BITS 42
static uint64_t qw_l0[16] __attribute__((aligned(4096)));
static uint64_t qw_l1[512] __attribute__((aligned(4096)));
static void map_high(uint64_t dst) {
    uint64_t ttbr, tcr;
    __asm__ volatile("mrs %0, ttbr0_el3" : "=r"(ttbr));
    __asm__ volatile("mrs %0, tcr_el3" : "=r"(tcr));
    const uint64_t *old = (const uint64_t *)(uintptr_t)(ttbr & 0x0000FFFFFFFFF000ULL);
    for (int i = 0; i < 8; i++)
        qw_l0[i] = old[i];
    const uint64_t base = dst & ~((1ULL << 39) - 1);
    for (uint64_t i = 0; i < 512; i++)
        qw_l1[i] = (base + (i << 30)) | 0x605ULL; /* 1 GB block: the BSP's normal write-back DDR attributes */
    qw_l0[dst >> 39] = (uint64_t)(uintptr_t)qw_l1 | 3ULL;
    Xil_DCacheFlushRange((INTPTR)qw_l0, sizeof qw_l0);
    Xil_DCacheFlushRange((INTPTR)qw_l1, sizeof qw_l1);
    tcr = (tcr & ~0x3FULL & ~(7ULL << 16)) | 20ULL | (4ULL << 16); /* T0SZ 20 (44-bit VA), PS 44 bits */
    __asm__ volatile("msr tcr_el3, %0\n msr ttbr0_el3, %1\n isb\n tlbi alle3\n dsb sy\n isb"
                     :
                     : "r"(tcr), "r"((uint64_t)(uintptr_t)qw_l0));
}

int main(void) {
    if ((uint64_t)QW_DST >> QW_BSP_BITS)
        map_high((uint64_t)QW_DST);
    const uint8_t *src = _binary_payload_bin_start;
    const uint64_t n = (uint64_t)(_binary_payload_bin_end - _binary_payload_bin_start);
    uint8_t *dst = (uint8_t *)(uintptr_t)QW_DST;
    if (n != (uint64_t)QW_BYTES) {
        printf("QWLOAD ERROR payload %llu B, expected %llu\r\n", (unsigned long long)n, (unsigned long long)QW_BYTES);
        return 1;
    }
    memcpy(dst, src, n);
    Xil_DCacheFlushRange((INTPTR)dst, (INTPTR)n);
    printf("QWLOAD dst=0x%llx bytes=%llu sum=0x%016llx\r\n", (unsigned long long)QW_DST, (unsigned long long)n,
           (unsigned long long)qw_sum((const uint64_t *)dst, n / 8));
    return 0;
}
