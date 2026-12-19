/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
#include "smp_core.h"

#include <stdio.h>
#include <string.h>

#include "pm_api_sys.h"
#include "xil_cache.h"
#include "xipipsu.h"
#include "xparameters.h"
#include "xpm_defs.h"
#include "xpm_nodeid.h"

#define SMP_STACK (256u << 10)
#ifdef SMP_TRACE
#define TR(...) printf(__VA_ARGS__)
#else
#define TR(...) ((void)0)
#endif

/* offsets are hard-coded in smp_entry.S */
struct smp_boot_t {
    uint64_t sp, ttbr0, mair, tcr, sctlr, vbar, fn, arg, cntfrq;
    volatile uint32_t started, slot;
} __attribute__((aligned(64)));
/* Filled by the netboot supervisor at load time (park_aux.S / aux.c): where a finished aux core
 * parks and the per-slot mailboxes. In .data, not .bss: the BSP startup zeroes .bss after the load. */
struct nb_aux_info_t {
    uint32_t magic, nslots;
    uint64_t park, slots;
};
struct nb_aux_info_t nb_aux_info __attribute__((section(".data"), aligned(8))) = {0xFFFFFFFFu, 0, 0, 0};
#define NB_AUX_MAGIC 0x5841424EU
struct nb_aux_slot_t { /* aux.c */
    volatile uint32_t state, pad0;
    volatile uint32_t seq, pad1;
    volatile uint64_t entry;
    uint64_t pad[5];
};
struct smp_boot_t smp_boot;
extern void smp_entry(void);

#define SMP_NSLOT 8
static uint8_t s_stack[SMP_NSLOT][SMP_STACK] __attribute__((aligned(64)));
static XIpiPsu s_ipi;
static int s_pm;

/* the cores an app on cluster 0 core 1 may try (cluster 0 cores 2 / 3 are not PM nodes on VEK385_2) */
static const uint32_t k_dev[SMP_NSLOT] = {PM_DEV_ACPU_1_0, PM_DEV_ACPU_1_1, PM_DEV_ACPU_2_0, PM_DEV_ACPU_2_1,
                                          PM_DEV_ACPU_3_0, PM_DEV_ACPU_3_1, PM_DEV_ACPU_0_2, PM_DEV_ACPU_0_3};
static const uint32_t k_rst[SMP_NSLOT] = {PM_RST_APU1_CORE0_WARM, PM_RST_APU1_CORE1_WARM, PM_RST_APU2_CORE0_WARM,
                                          PM_RST_APU2_CORE1_WARM, PM_RST_APU3_CORE0_WARM, PM_RST_APU3_CORE1_WARM,
                                          PM_RST_APU0_CORE2_WARM, PM_RST_APU0_CORE3_WARM};

int smp_core_id(void) {
    uint64_t m;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(m));
    return (int)(((m >> 16) & 0xFF) * 16 + ((m >> 8) & 0xFF)); /* Aff2 (cluster) * 16 + Aff1 (core) */
}

static int pm_init(void) {
    if (s_pm)
        return 0;
    XIpiPsu_Config *cfg = XIpiPsu_LookupConfig(XPAR_XIPIPSU_0_BASEADDR);
    if (!cfg || XIpiPsu_CfgInitialize(&s_ipi, cfg, cfg->BaseAddress) != XST_SUCCESS)
        return -1;
    if (XPm_InitXilpm(&s_ipi) != XST_SUCCESS)
        return -2;
    s_pm = 1;
    return 0;
}

int smp_start(int core, void (*fn)(void *), void *arg) {
    if (core < 0 || core >= SMP_NSLOT)
        return -10;
    TR("smp: pm_init ...\n");
    int rc = pm_init();
    TR("smp: pm_init rc %d\n", rc);
    if (rc)
        return rc;
    uint64_t v;
    memset(&smp_boot, 0, sizeof smp_boot);
    smp_boot.sp = (uint64_t)(uintptr_t)(s_stack[core] + SMP_STACK);
    __asm__ volatile("mrs %0, ttbr0_el3" : "=r"(v));
    smp_boot.ttbr0 = v;
    __asm__ volatile("mrs %0, mair_el3" : "=r"(v));
    smp_boot.mair = v;
    __asm__ volatile("mrs %0, tcr_el3" : "=r"(v));
    smp_boot.tcr = v;
    __asm__ volatile("mrs %0, sctlr_el3" : "=r"(v));
    smp_boot.sctlr = v;
    __asm__ volatile("mrs %0, vbar_el3" : "=r"(v));
    smp_boot.vbar = v;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    smp_boot.cntfrq = v;
    smp_boot.fn = (uint64_t)(uintptr_t)fn;
    smp_boot.arg = (uint64_t)(uintptr_t)arg;
    smp_boot.slot = (uint32_t)core;
    Xil_DCacheFlushRange((INTPTR)&smp_boot, sizeof smp_boot); /* the core reads it with caches off */
    if (nb_aux_info.magic != NB_AUX_MAGIC || (int)nb_aux_info.nslots <= core)
        return -30; /* this supervisor cannot take the core back: never wake one */
    struct nb_aux_slot_t *sl = (struct nb_aux_slot_t *)(uintptr_t)nb_aux_info.slots + core;
    Xil_DCacheInvalidateRange((INTPTR)sl, 64);
    TR("smp: slot %d state %u\n", core, (unsigned)sl->state);
    if (sl->state == 1) { /* parked by an earlier app: hand it our entry, no PLM */
        sl->entry = (uint64_t)(uintptr_t)smp_entry;
        __asm__ volatile("dmb ish" ::: "memory");
        sl->seq = sl->seq + 1;
        Xil_DCacheFlushRange((INTPTR)sl, 64); /* the parked core reads it uncached */
        __asm__ volatile("dsb sy\n\tsev" ::: "memory");
        goto wait;
    }
    if (sl->state == 2)
        return -31; /* released to an app that never parked it again: it may still be running */
    XStatus rn = XPm_RequestNode(k_dev[core], PM_CAP_ACCESS, XPM_DEF_QOS, REQUEST_ACK_BLOCKING);
    TR("smp: RequestNode(core %d) rc %d; waking at %p\n", core, (int)rn, (void *)smp_entry);
    (void)rn;
    XStatus st = XPm_RequestWakeUp(k_dev[core], 1, (uint64_t)(uintptr_t)smp_entry, REQUEST_ACK_BLOCKING);
    TR("smp: RequestWakeUp rc %d\n", (int)st);
    if (st != XST_SUCCESS)
        return (int)st;
wait:
    for (long i = 0; i < 200000000L; i++) {
        Xil_DCacheInvalidateRange((INTPTR)&smp_boot, sizeof smp_boot);
        if (smp_boot.started)
            return 0;
    }
    return -20; /* woken, never reached its C code */
}

int smp_join(int core) { /* fn has returned (the app told it to): wait until the core is parked */
    if (core < 0 || core >= SMP_NSLOT || nb_aux_info.magic != NB_AUX_MAGIC)
        return -10;
    struct nb_aux_slot_t *sl = (struct nb_aux_slot_t *)(uintptr_t)nb_aux_info.slots + core;
    for (long i = 0; i < 100000000L; i++) {
        Xil_DCacheInvalidateRange((INTPTR)sl, 64);
        if (sl->state == 1)
            return 0;
    }
    return -20;
}
