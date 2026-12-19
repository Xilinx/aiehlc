/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* U0 (host-free loop, milestone H0): the first program on the AIE2PS shim
 * microcontroller. Writes a magic word into the uC module's shared data memory
 * (uC address 0x20000 = host 0xD0000 of the shim tile), then counts forever at
 * 0x20004 -- the host reads both back over MMIO. */
#define SHARED ((volatile unsigned *)0x20000)

void uc_main(void) {
    SHARED[0] = 0xC0FFEE01u;
    unsigned n = 0;
    for (;;)
        SHARED[1] = ++n;
}
