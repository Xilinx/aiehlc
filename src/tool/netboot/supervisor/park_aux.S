/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* Park routine for an app's AUXILIARY A78 cores (not core 1): an app may wake further cores
 * (xilpm RequestWakeUp works for clusters 1..3 on VEK385_2), but this PDI lets nobody stop
 * them again (ResetAssert -> XPM_PM_NO_ACCESS, ForcePowerDown deprecated), so a finished app
 * must not leave them running in its image: the next ELF would turn that into garbage execution.
 * Instead each aux core, after cleaning its own D-cache (Xil_DCacheFlush, still in the app),
 * branches here with x0 = its slot (0 .. NB_AUX_SLOTS-1). It turns MMU and caches off at once --
 * from then on it touches neither the old app's memory nor its translation tables -- and waits
 * in WFE until an app bumps the slot's `seq`, then jumps to `entry` (MMU / caches off, like a
 * reset). The supervisor never releases an aux core itself.
 *
 * struct nb_aux_slot (aux.c), 64 bytes per slot, accessed uncached here:
 *   +0 state : 1 = parked (written here), 2 = released (written here)
 *   +8 seq   : bumped by the app that wants the core (with the line cleaned to PoC)
 *   +16 entry: where to go */
    .section .text.nb_park_aux, "ax"
    .global nb_park_aux
    .balign 64
nb_park_aux:
    msr     daifset, #0xf
    adrp    x1, nb_aux_slot
    add     x1, x1, :lo12:nb_aux_slot
    and     x0, x0, #7
    add     x1, x1, x0, lsl #6
    mrs     x4, sctlr_el3                 /* caches / MMU off first (the D-cache was cleaned) */
    bic     x4, x4, #1
    bic     x4, x4, #(1 << 2)
    bic     x4, x4, #(1 << 12)
    msr     sctlr_el3, x4
    isb
    ic      iallu
    tlbi    alle3
    dsb     sy
    isb
    ldr     w5, [x1, #8]                  /* release when seq differs from this */
    mov     w2, #1
    str     w2, [x1, #0]                  /* state = parked */
    dsb     sy
    sev
1:  wfe
    ldr     w2, [x1, #8]
    cmp     w2, w5
    b.eq    1b
    ldr     x3, [x1, #16]
    mov     w2, #2
    str     w2, [x1, #0]                  /* state = released */
    dsb     sy
    br      x3
