/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* U3: register access cost from the shim uC, timed by the shim tile's own Timer_Low
 * (0x340F8, AIE clock) read through the uC's array window (aie-rt uc_driver/xaie_utils.h:
 * uC address 0x80000000 + (absolute col << 25) + (row << 20) + register offset).
 * Mailbox in the uC module's shared data memory (uC 0x20000 = host 0xD0000):
 *   [0] magic  [1] go seq (host)  [2] done seq
 *   [3] target address (uC view)  [4] count  [5] op: 0 store, 1 load, 2 store + read back
 *       each, 3 store burst then one read back (completion)
 *   [6] Timer_Low address (uC view)
 *   [8] timer at start  [9] timer at end  [10] load sink  [11] Timer_Low read-read delta */
#define SH ((volatile unsigned *)0x20000)

void uc_main(void) {
    SH[0] = 0xC0FFEE03u;
    for (;;) {
        unsigned go;
        while ((go = SH[1]) == SH[2]) {
        }
        volatile unsigned *t = (volatile unsigned *)SH[3];
        volatile unsigned *tm = (volatile unsigned *)SH[6];
        const unsigned n = SH[4], op = SH[5];
        unsigned sink = 0;
        const unsigned a0 = *tm, a1 = *tm; /* cost of one timer read */
        SH[11] = a1 - a0;
        const unsigned t0 = *tm;
        if (op == 0) {
            for (unsigned i = 0; i < n; i++)
                *t = i;
        } else if (op == 1) {
            for (unsigned i = 0; i < n; i++)
                sink += *t;
        } else if (op == 2) {
            for (unsigned i = 0; i < n; i++) {
                *t = i;
                sink += *t;
            }
        } else {
            for (unsigned i = 0; i < n; i++)
                *t = i;
            sink += *t; /* the last store has landed */
        }
        const unsigned t1 = *tm;
        SH[8] = t0;
        SH[9] = t1;
        SH[10] = sink;
        SH[2] = go;
    }
}
