/* uC memory map (aie-rt Aie2PSUcMod): program memory 32 KB at 0x0, private data memory 16 KB at 0x8000 */
MEMORY {
    PM (rx)  : ORIGIN = 0x0000, LENGTH = 32K
    DM (rw)  : ORIGIN = 0x8000, LENGTH = 16K
}
ENTRY(_start)
SECTIONS {
    .text : { KEEP(*(.text.start)) *(.text*) *(.rodata*) } > PM
    .data : { *(.data*) *(.sdata*) } > DM
    .bss  : { *(.bss*) *(.sbss*) *(COMMON) } > DM
}
