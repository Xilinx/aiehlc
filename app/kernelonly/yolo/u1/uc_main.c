/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* U1 (H1 gate): how fast can the shim uC write array registers? Mailbox in the
 * uC module's shared data memory (uC 0x20000 = host 0xD0000):
 *   [0] magic  [2] target address (uC view)  [3] count  [4] go seq  [5] done seq
 * Per go: count stores of 0, 1, .. to the target, then done = go. */
#define SH ((volatile unsigned *)0x20000)

void uc_main(void) {
    SH[0] = 0xC0FFEE02u;
    for (;;) {
        unsigned go;
        while ((go = SH[4]) == SH[5]) {
        }
        volatile unsigned *t = (volatile unsigned *)SH[2];
        const unsigned n = SH[3];
        for (unsigned i = 0; i < n; i++)
            *t = i;
        SH[5] = go;
    }
}
