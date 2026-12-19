/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* uC memory map (aie-rt Aie2PSUcMod): program memory 32 KB at 0x0, private data memory 16 KB at 0x8000, shared
 * data memory 32 KB at 0x20000 (the host's view: shim tile + 0xD0000). The player's mailbox and its two block
 * buffers live at fixed shared addresses (uc_tape.c); aie-rt's DMA work buffer (.shareddm) goes at the top. */
MEMORY {
    PM (rx)  : ORIGIN = 0x0000, LENGTH = 32K
    DM (rw)  : ORIGIN = 0x8000, LENGTH = 16K
    SDM (rw) : ORIGIN = 0x27F00, LENGTH = 256
}
ENTRY(_start)
SECTIONS {
    .text : { KEEP(*(.text.start)) *(.text*) *(.rodata*) } > PM
    .data : { *(.data*) *(.sdata*) } > DM
    .bss  : { *(.bss*) *(.sbss*) *(COMMON) *(.noinit*) } > DM
    .shareddm (NOLOAD) : { *(.shareddm*) } > SDM
}
