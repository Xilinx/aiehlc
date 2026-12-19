/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* Secondary-core entry at EL3, out of a PLM wake-up (MMU / caches off). The primary filled
 * smp_boot (and cleaned it to PoC): sp, ttbr0, mair, tcr, sctlr, vbar, fn, arg. Mirrors the BSP's
 * InitEL3 minus everything that would touch the running app's state (bss, stacks, RVBAR). */
    .section .text.smp_entry, "ax"
    .global smp_entry
    .balign 64
smp_entry:
    adrp    x9, smp_boot
    add     x9, x9, :lo12:smp_boot
    ldr     x0, [x9, #0]          /* sp */
    mov     sp, x0
    msr     CPTR_EL3, xzr         /* no FP / SIMD trap: the jobs use NEON */
    isb
    mov     w1, #0
    orr     w1, w1, #(1 << 11)
    orr     w1, w1, #(1 << 10)
    orr     w1, w1, #(1 << 3)
    orr     w1, w1, #(1 << 2)
    orr     w1, w1, #(1 << 1)
    msr     SCR_EL3, x1
    ldr     x0, [x9, #64]         /* counter frequency */
    msr     CNTFRQ_EL0, x0
    tlbi    alle3
    ic      iallu
    dsb     sy
    isb
    ldr     x0, [x9, #8]
    msr     TTBR0_EL3, x0
    ldr     x0, [x9, #16]
    msr     MAIR_EL3, x0
    ldr     x0, [x9, #24]
    msr     TCR_EL3, x0
    ldr     x0, [x9, #40]
    msr     VBAR_EL3, x0
    isb
    ldr     x0, [x9, #32]
    msr     SCTLR_EL3, x0         /* MMU + caches on: coherent with the primary from here */
    dsb     sy
    isb
    adrp    x9, smp_boot          /* re-read through the cache (same line, now coherent) */
    add     x9, x9, :lo12:smp_boot
    ldr     x1, [x9, #48]         /* fn */
    ldr     x0, [x9, #56]         /* arg */
    ldr     w19, [x9, #76]        /* our slot (callee-saved across fn) */
    mov     w2, #1
    str     w2, [x9, #72]         /* started */
    dsb     sy
    blr     x1
    /* fn returned: hand the core back to the netboot supervisor (park_aux.S) -- nobody can stop it
     * on this PDI, and it must not keep running inside this image once the next ELF is loaded.
     * First our dirty lines go to memory. */
    mrs     x4, sctlr_el3         /* D-cache off (MMU stays on), then empty this core's PRIVATE */
    bic     x4, x4, #(1 << 2)     /* caches: L1 and L2 by set/way. Never the shared L3 -- it holds */
    msr     sctlr_el3, x4         /* the other cores' data. A line left behind would come back    */
    isb                           /* stale when the next smp_start turns the cache on again.      */
    mov     x10, #0               /* level << 1 */
2:  msr     csselr_el1, x10
    isb
    mrs     x11, ccsidr_el1
    and     x12, x11, #7
    add     x12, x12, #4          /* log2(line bytes) */
    ubfx    x13, x11, #3, #10     /* ways - 1 */
    ubfx    x14, x11, #13, #15    /* sets - 1 */
    clz     w15, w13              /* way shift */
3:  mov     x17, x14
4:  lsl     x7, x13, x15
    orr     x7, x7, x10
    lsl     x6, x17, x12
    orr     x7, x7, x6
    dc      cisw, x7
    subs    x17, x17, #1
    b.ge    4b
    subs    x13, x13, #1
    b.ge    3b
    add     x10, x10, #2
    cmp     x10, #4
    b.ne    2b
    dsb     sy
    isb
    adrp    x9, nb_aux_info
    add     x9, x9, :lo12:nb_aux_info
    ldr     w1, [x9, #0]
    movz    w2, #0x424E
    movk    w2, #0x5841, lsl #16  /* "NBAX" */
    cmp     w1, w2
    b.ne    1f
    ldr     x2, [x9, #8]          /* park_aux */
    mov     w0, w19
    br      x2
1:  wfe                           /* (smp_start refuses to wake a core without a park address) */
    b       1b
