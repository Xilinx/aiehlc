/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* U2 (host-free loop): the shim uC's own DMA, DDR -> shared data memory, as
 * aie-rt's uc_driver copy_mm2dm does it. Mailbox (shared DM, uC 0x20000):
 *   [0] magic [2] DDR addr low [3] DDR addr high [4] bytes [5] go seq [6] done seq
 *   [7] response word; data lands at shared DM offset 0x1000 (BD at offset 0x40). */
#define SH ((volatile unsigned *)0x20000)
#define BD ((volatile unsigned *)0x20040)
#define DMA_MM2DM_TASK_QUEUE_PUSH ((volatile unsigned *)0x3C130)
#define DMA_MM2DM_RESPONSE_QUEUE_POP ((volatile unsigned *)0x3C134)
#define DATA_OFF 0x1000u

void uc_main(void) {
    SH[0] = 0xC0FFEE03u;
    for (;;) {
        unsigned go;
        while ((go = SH[5]) == SH[6]) {
        }
        const unsigned words = SH[4] >> 2;
        BD[3] = SH[3] & 0x1FFFFFFu;
        BD[2] = SH[2];
        BD[1] = DATA_OFF;
        BD[0] = (words & 0x7FFFu) | (1u << 17); // external AXI-MM source, no next BD
        __asm__ volatile("mbar 1" ::: "memory");
        *DMA_MM2DM_TASK_QUEUE_PUSH = 0x40; // BD offset in shared DM
        unsigned r;
        while (!((r = *DMA_MM2DM_RESPONSE_QUEUE_POP) & 0x80000000u)) {
        }
        SH[7] = r;
        SH[6] = go;
    }
}
