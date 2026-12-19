/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* reset entry at uC address 0: stack at the top of private data memory (0x8000..0xBFFF) */
    .section .text.start, "ax"
    .globl _start
_start:
    addik r1, r0, 0xBFF0
    brlid r15, uc_main
    nop
1:  bri 1b
