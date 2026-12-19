/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* Host-free per-image handshake (H1) on the AIE2PS shim microcontroller.
 * The host starts image 0 of a layer as usual and kicks this loop once; for each
 * of the layer's n re-arms (images 1 .. B-1) the uC waits until the previous
 * image's four output shim channels have drained, pulls the re-arm's recorded
 * register writes from DDR with its own DMA, replays them through the array
 * window (0x80000000 + absolute tile address), reads the last one back (so every
 * write has landed), and releases the cores' GO lock -- without the A78.
 * Mailbox (shared data memory, uC 0x20000 = host 0xD0000 of the shim tile):
 *   [0] magic   [1] go seq (host)   [2] done seq   [3]/[4] table DDR address lo / hi
 *   [5] re-arms n   [6] error   [7] re-arms done   [8..11] output channel status registers
 *   [12..27] the 16 cores' GO lock value registers   [28] busy mask
 *   [48]/[49] (mode bit 2): the shim start-queue register + value that re-queues the cached GO packet
 *   [31] debug: delay loops between the replay and the go (141 M loops / s)
 *   [32..47] debug: each GO lock value read back right after the uC wrote it
 * DDR table: word j of [0 .. 63] = register writes of re-arm j; re-arm j's pairs
 * (window address, value) at byte 256 + j * 8192. */
#define SH ((volatile unsigned *)0x20000)
#define HDR ((volatile unsigned *)0x20800) /* the table's 64-word header */
#define PAIRS ((volatile unsigned *)0x21000)
#define BD ((volatile unsigned *)0x20040)
#define DMA_MM2DM_TASK_QUEUE_PUSH ((volatile unsigned *)0x3C130)
#define DMA_MM2DM_RESPONSE_QUEUE_POP ((volatile unsigned *)0x3C134)
#define SLOT 8192u

static void fetch(unsigned dm_off, unsigned lo, unsigned hi, unsigned bytes) {
    BD[3] = hi & 0x1FFFFFFu;
    BD[2] = lo;
    BD[1] = dm_off;
    BD[0] = ((bytes >> 2) & 0x7FFFu) | (1u << 17);
    __asm__ volatile("mbar 1" ::: "memory");
    *DMA_MM2DM_TASK_QUEUE_PUSH = 0x40;
    while (!(*DMA_MM2DM_RESPONSE_QUEUE_POP & 0x80000000u)) {
    }
}

void uc_main(void) {
    SH[0] = 0xC0FFEE10u;
    for (;;) {
        unsigned go;
        while ((go = SH[1]) == SH[2]) {
        }
        const unsigned lo = SH[3], hi = SH[4], n = SH[5], busy = SH[28];
        /* bit 0 the uC replays; bit 1 the uC writes the cores' GO locks (MMIO); bit 2 the uC
         * re-queues the host's cached GO control packet (one start-queue write, SH[48] / [49]) */
        const unsigned mode = SH[29] ? SH[29] : 3;
        const int host_half = !((mode & 1) && (mode & 6)) || (mode & 8); /* bit 3: handshake anyway */
        fetch(0x800, lo, hi, 256);
        for (unsigned j = 0; j < n; j++) {
            for (int r = 0; r < 4; r++) /* image j's outputs drained */
                while (*(volatile unsigned *)SH[8 + r] & busy) {
                }
            const unsigned np = (mode & 1) ? HDR[j] : 0;
            const unsigned off = 256u + j * SLOT, plo = lo + off;
            if (np) /* a 0-byte MM2DM task never completes */
                fetch(0x1000, plo, hi + (plo < lo), np * 8u);
            /* the last register written in each tile: read back after a barrier, so every
             * tile's writes (not only the last tile's) have landed before the cores go */
            unsigned tile[8], last[8], nt = 0;
            for (unsigned k = 0; k < np; k++) {
                const unsigned a = PAIRS[2 * k];
                *(volatile unsigned *)a = PAIRS[2 * k + 1];
                unsigned t = 0;
                while (t < nt && tile[t] != (a & 0xFFF00000u))
                    t++;
                if (t == nt && nt < 8)
                    tile[nt++] = a & 0xFFF00000u;
                if (t < nt)
                    last[t] = a;
            }
            __asm__ volatile("mbar 1" ::: "memory");
            for (unsigned t = 0; t < nt; t++)
                (void)*(volatile unsigned *)last[t];
            if (host_half) { /* the host does the other half: hand over, wait for it */
                SH[7] = j + 1;
                while (SH[30] != j + 1) {
                }
            }
            if (mode & 2) {
                for (volatile unsigned d = (mode & 16) ? 0 : SH[31]; d; d--) /* bisect: settle before the go */
                    ;
                for (int t = 0; t < 16; t++)
                    *(volatile unsigned *)SH[12 + t] = 1u;
                __asm__ volatile("mbar 1" ::: "memory");
                for (int t = 0; t < 16; t++) /* debug: GO as read back right after the write */
                    SH[32 + t] = *(volatile unsigned *)SH[12 + t];
            }
            if (mode & 4)
                *(volatile unsigned *)SH[48] = SH[49];
            if (mode & 16) /* bisect: settle after the go, before polling the next image's drain */
                for (volatile unsigned d = SH[31]; d; d--)
                    ;
            __asm__ volatile("mbar 1" ::: "memory");
            SH[7] = j + 1;
        }
        SH[2] = go;
    }
}
