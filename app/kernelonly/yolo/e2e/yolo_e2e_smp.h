/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Worker A78 cores for the host side of the end-to-end path (baremetal under netboot): the launching core hands a
 * job to up to six other cores and goes on (the array runs meanwhile), then joins.
 *   e2e_smp_init(want)        workers that answer (0 on x86 / without E2E_BOARD)
 *   e2e_smp_start(fn, ctx, n) fn(ctx, core) on the first n workers, core = 1 .. n; returns at once
 *   e2e_smp_join()            waits for the workers of the last start
 *   e2e_smp_ticks()           the system counter (a worker's time stamp); e2e_smp_tick_s the seconds per tick
 * The cores, their stub and the mailbox are those of app/kernelonly/qwen/a78/qwen_smp.c (skill a78workercores): the
 * stub below is that file's stub, byte for byte, at the same address with the same magic, so workers left by either
 * program are taken over warm (a running core cannot be woken again; a different stub would need a board
 * re-bootstrap). Only the host side differs: a start that does not wait.
 * Rules a job has to keep: no state of the launching core's caches (a worker reads and writes the uncached DDR
 * buffers, or its own arrays); the completion is signalled after a dsb (the caller must see the job's last stores).
 ******************************************************************************/
#ifndef YOLO_E2E_SMP_H
#define YOLO_E2E_SMP_H
#include <stdint.h>

typedef void (*e2e_job_fn)(void *ctx, int core);
#define E2E_SMP_MAX 6

#if defined(E2E_BOARD) && defined(__aarch64__) && !defined(E2E_NO_SMP)
#ifndef SDT
#define SDT /* the BSP's IPI / xilpm headers take their configuration from the system device tree flow */
#endif
#include <stdio.h>
#include <string.h>

#include "pm_api_sys.h"
#include "xil_cache.h"
#include "xil_mmu.h"
#include "xipipsu.h"
#include "xparameters.h"
#include "xpm_defs.h"
#include "xpm_nodeid.h"

#define E2E_QS_STUB 0x97FF00000ULL /* the stub's code (free DDR_LOW1; no ELF load reaches it) */
#define E2E_QS_REGS 0x97FF00700ULL /* ttbr0, tcr, mair, sctlr, vbar of the app core */
#define E2E_QS_MBOX 0x97FF00800ULL /* + worker x 0x100 */
#define E2E_QS_MAGIC 0x3530504D53575151ULL /* "QQWSMP05" */

struct e2e_mbox {
    volatile uint64_t magic, seq, done, fn, ctx, part, nparts;
};
#define E2E_MBOX(w) ((struct e2e_mbox *)(uintptr_t)(E2E_QS_MBOX + (uint64_t)(w) * 0x100))

/* The stub of qwen_smp.c (position independent). Worker w enters at e2e_stub_begin + 8 w. */
__asm__(".pushsection .text.e2e_stub, \"ax\"\n"
        ".balign 16\n"
        ".global e2e_stub_begin\n.global e2e_stub_end\n"
        "e2e_stub_begin:\n"
        "    mov x20, #0\n    b 1f\n"
        "    mov x20, #1\n    b 1f\n"
        "    mov x20, #2\n    b 1f\n"
        "    mov x20, #3\n    b 1f\n"
        "    mov x20, #4\n    b 1f\n"
        "    mov x20, #5\n    b 1f\n"
        "1:  msr daifset, #0xf\n"
        "    msr cptr_el3, xzr\n"
        "    movz x2, #0x0700\n"
        "    movk x2, #0x7FF0, lsl #16\n"
        "    movk x2, #0x9, lsl #32\n"
        "    ldr x3, [x2, #0]\n    msr ttbr0_el3, x3\n"
        "    ldr x3, [x2, #8]\n    msr tcr_el3, x3\n"
        "    ldr x3, [x2, #16]\n    msr mair_el3, x3\n"
        "    ldr x3, [x2, #32]\n    msr vbar_el3, x3\n"
        "    isb\n"
        "    tlbi alle3\n    dsb sy\n    ic iallu\n    dsb sy\n    isb\n"
        "    ldr x3, [x2, #24]\n    msr sctlr_el3, x3\n    isb\n"
        "    movz x4, #0x7FE8, lsl #16\n"
        "    movk x4, #0x9, lsl #32\n"
        "    add x4, x4, x20, lsl #16\n"
        "    mov sp, x4\n"
        "    movz x19, #0x0800\n"
        "    movk x19, #0x7FF0, lsl #16\n"
        "    movk x19, #0x9, lsl #32\n"
        "    add x19, x19, x20, lsl #8\n"
        "    ldr x21, [x19, #8]\n"
        "    str x21, [x19, #16]\n"
        "2:  ldr x2, [x19, #8]\n"
        "    cmp x2, x21\n"
        "    b.ne 3f\n"
        "    yield\n"
        "    b 2b\n"
        "3:  mov x21, x2\n"
        "    ldr x3, [x19, #24]\n"
        "    cbnz x3, 4f\n"
        "    movz x2, #0x0700\n"
        "    movk x2, #0x7FF0, lsl #16\n"
        "    movk x2, #0x9, lsl #32\n"
        "    ldr x3, [x2, #0]\n    msr ttbr0_el3, x3\n"
        "    ldr x3, [x2, #8]\n    msr tcr_el3, x3\n"
        "    ldr x3, [x2, #16]\n    msr mair_el3, x3\n"
        "    ldr x3, [x2, #32]\n    msr vbar_el3, x3\n"
        "    isb\n"
        "    ic iallu\n    tlbi alle3\n    dsb sy\n    isb\n"
        "    b 5f\n"
        "4:\n"
        "    ldr x0, [x19, #32]\n"
        "    ldr x1, [x19, #40]\n"
        "    ldr x2, [x19, #48]\n"
        "    blr x3\n"
        "5:  str x21, [x19, #16]\n"
        "    b 2b\n"
        "e2e_stub_end:\n"
        ".popsection\n");
#ifdef __cplusplus
extern "C" const char e2e_stub_begin[], e2e_stub_end[];
extern "C" INTPTR MMUTableL1;
#else
extern const char e2e_stub_begin[], e2e_stub_end[];
extern INTPTR MMUTableL1;
#endif

static int e2e_smp_n, e2e_smp_used, e2e_smp_lost; /* workers alive; of the last start; that never came back */
static int e2e_smp_id[E2E_SMP_MAX];               /* the mailbox (core) of the k-th live worker: one that does not
                                                   * answer is left out, the others are still used */
static XIpiPsu e2e_smp_ipi;
static double e2e_smp_tick_s; /* seconds per system-counter tick */
static struct {
    e2e_job_fn fn;
    void *ctx;
    uint64_t fpcr;
} e2e_smp_job;

static inline uint64_t e2e_smp_ticks(void) {
    uint64_t v;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(v));
    return v;
}

static void e2e_smp_post(int w, void (*fn)(void *, int, int), void *ctx, int part, int nparts) {
    struct e2e_mbox *m = E2E_MBOX(w);
    m->fn = (uint64_t)(uintptr_t)fn;
    m->ctx = (uint64_t)(uintptr_t)ctx;
    m->part = (uint64_t)part;
    m->nparts = (uint64_t)nparts;
    __asm__ volatile("dmb ish");
    m->seq = m->seq + 1;
}

/* waits until worker w is done; timeout in ticks (0: none). 0 when done. */
static int e2e_smp_wait(int w, uint64_t timeout) {
    const struct e2e_mbox *m = E2E_MBOX(w);
    const uint64_t t0 = e2e_smp_ticks();
    while (m->done != m->seq) {
        if (timeout && e2e_smp_ticks() - t0 > timeout)
            return -1;
        __asm__ volatile("yield");
    }
    return 0;
}

static void e2e_smp_ping(void *ctx, int part, int nparts) { (void)ctx, (void)part, (void)nparts; }

/* The take-over of a worker that still runs another image: until it has this image's tables, nothing says its view
 * of the mailbox page agrees with this core's cache (palmyra-14, 2026-12-09: idle workers of an earlier program
 * answered only after this core's lines were written through to DDR). So the request is flushed to DDR and the
 * answer is read after dropping this core's copy of the line. 0 when the worker answered. */
static int e2e_smp_wait_takeover(int w, uint64_t timeout) {
    const struct e2e_mbox *m = E2E_MBOX(w);
    const uint64_t t0 = e2e_smp_ticks();
    Xil_DCacheFlushRange((INTPTR)E2E_QS_STUB, 0x1000); /* the registers and the mailbox: clean and out of this cache */
    for (;;) {
        for (int k = 0; k < 2000; k++) {
            if (m->done == m->seq)
                return 0;
            __asm__ volatile("yield");
        }
        if (e2e_smp_ticks() - t0 > timeout)
            return -1;
        Xil_DCacheInvalidateRange((INTPTR)m, 64); /* (clean since the flush: this core does not write it meanwhile) */
    }
}

/* a job on a worker: this image's translations may have changed since the worker last looked (uncached buffers
 * are remapped after the start), so its TLB is dropped first; the caller's FPCR; a barrier before `done` */
static void e2e_smp_tramp(void *c, int part, int nparts) {
    (void)c, (void)nparts;
    __asm__ volatile("tlbi alle3\n\tdsb sy\n\tisb");
    __asm__ volatile("msr fpcr, %0" : : "r"(e2e_smp_job.fpcr));
    e2e_smp_job.fn(e2e_smp_job.ctx, part);
    __asm__ volatile("dsb ish");
}

static int e2e_smp_wake(int w) {
    static int ipi_ready;
    if (!ipi_ready) {
        XIpiPsu_Config *cfg = XIpiPsu_LookupConfig(XPAR_XIPIPSU_0_BASEADDR);
        if (!cfg)
            return -101;
        if (XIpiPsu_CfgInitialize(&e2e_smp_ipi, cfg, cfg->BaseAddress) != XST_SUCCESS)
            return -102;
        if (XPm_InitXilpm(&e2e_smp_ipi) != XST_SUCCESS)
            return -103;
        ipi_ready = 1;
    }
    /* the SoC's A78s are 4 clusters of 2; cluster 0 runs the supervisor and the app */
    static const uint32_t nodes[E2E_SMP_MAX] = {PM_DEV_ACPU_1_0, PM_DEV_ACPU_1_1, PM_DEV_ACPU_2_0,
                                                PM_DEV_ACPU_2_1, PM_DEV_ACPU_3_0, PM_DEV_ACPU_3_1};
    const uint64_t entry = E2E_QS_STUB + 8ULL * (uint64_t)w;
    XStatus st = XPm_RequestWakeUp(nodes[w], 1, entry, REQUEST_ACK_BLOCKING);
    if (st != XST_SUCCESS) {
        XPm_RequestNode(nodes[w], PM_CAP_ACCESS, XPM_DEF_QOS, REQUEST_ACK_BLOCKING);
        st = XPm_RequestWakeUp(nodes[w], 1, entry, REQUEST_ACK_BLOCKING);
    }
    return st == XST_SUCCESS ? 0 : (int)st;
}

/* this core's translation registers, where the stub reads them */
static void e2e_smp_save_regs(void) {
    uint64_t *r = (uint64_t *)(uintptr_t)E2E_QS_REGS, v;
    __asm__ volatile("mrs %0, ttbr0_el3" : "=r"(v));
    r[0] = v;
    __asm__ volatile("mrs %0, tcr_el3" : "=r"(v));
    r[1] = v;
    __asm__ volatile("mrs %0, mair_el3" : "=r"(v));
    r[2] = v;
    __asm__ volatile("mrs %0, sctlr_el3" : "=r"(v));
    r[3] = v;
    __asm__ volatile("mrs %0, vbar_el3" : "=r"(v));
    r[4] = v;
    __asm__ volatile("dmb ish");
}

/* now_s: the program's clock in seconds (calibrates the system counter) */
static int e2e_smp_init(int want, double (*now_s)(void)) {
    uint64_t el;
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
    e2e_smp_n = 0;
    {
        const double t0 = now_s();
        const uint64_t c0 = e2e_smp_ticks();
        double t1 = t0;
        while (t1 - t0 < 2e-3)
            t1 = now_s();
        const uint64_t c1 = e2e_smp_ticks();
        e2e_smp_tick_s = c1 > c0 ? (t1 - t0) / (double)(c1 - c0) : 0.0;
    }
    if (((el >> 2) & 3) != 3 || e2e_smp_tick_s <= 0.0) {
        printf("[e2e] workers: not at EL3 or no system counter (EL%d): no worker cores\n", (int)((el >> 2) & 3));
        return 0;
    }
    /* The stub and the mailbox must be cacheable here as they are for an idle worker: a program whose DDR zone
     * (__Runtime_alloc_zone) reaches the stub's 1 GB block has remapped it uncached, and its mailbox stores would
     * go around the copy an idle worker polls in its cache. */
    if ((((const uint64_t *)&MMUTableL1)[E2E_QS_STUB >> 30] & 0xFFFULL) == NORM_NONCACHE) {
        printf("[e2e] workers: the 1 GB block of the worker stub (0x%llx) is mapped uncached by this program (a DDR "
               "zone reaches it): no worker cores\n", (unsigned long long)E2E_QS_STUB);
        return 0;
    }
    const uint64_t t50ms = (uint64_t)(0.05 / e2e_smp_tick_s), t500ms = 10 * t50ms;
    if (want > E2E_SMP_MAX)
        want = E2E_SMP_MAX;
    for (int w = 0; w < want; w++) {
        struct e2e_mbox *m = E2E_MBOX(w);
        if (m->magic == E2E_QS_MAGIC) { /* a stub from an earlier run: fn = 0 makes it take this image's tables */
            e2e_smp_save_regs();
            e2e_smp_post(w, (void (*)(void *, int, int))0, NULL, 0, 1);
            if (e2e_smp_wait_takeover(w, t50ms) == 0) {
                e2e_smp_post(w, e2e_smp_ping, NULL, 0, 1);
                if (e2e_smp_wait(w, t50ms) == 0) {
                    e2e_smp_id[e2e_smp_n++] = w;
                    continue;
                }
            }
        }
        memcpy((void *)(uintptr_t)E2E_QS_STUB, e2e_stub_begin, (size_t)(e2e_stub_end - e2e_stub_begin));
        e2e_smp_save_regs();
        const uint64_t seq0 = m->magic == E2E_QS_MAGIC ? m->seq : 0;
        memset((void *)m, 0, sizeof *m);
        m->magic = E2E_QS_MAGIC;
        m->seq = seq0 + 2; /* not the value a stub that still runs holds (seq0, or seq0 + 1 of the request above) */
        m->done = 0;
        Xil_DCacheFlushRange((INTPTR)E2E_QS_STUB, 0x1000); /* written through to DDR (the woken core's caches are off) */
        if (memcmp((const void *)(uintptr_t)E2E_QS_STUB, e2e_stub_begin, (size_t)(e2e_stub_end - e2e_stub_begin)) != 0 ||
            m->magic != E2E_QS_MAGIC) {
            printf("[e2e] workers: no memory behind the stub address 0x%llx on this board: no worker cores\n",
                   (unsigned long long)E2E_QS_STUB);
            break;
        }
        /* a refused wake-up (the core runs: the stub of an earlier program, the same bytes) is not the end: the
         * mailbox above is a take-over request (fn = 0) that a running stub answers */
        const int rc = e2e_smp_wake(w);
        if (e2e_smp_wait_takeover(w, t500ms) != 0) {
            printf("[e2e] worker %d did not start (PLM rc %d, mailbox seq %lu done %lu): left out\n", w, rc,
                   (unsigned long)m->seq, (unsigned long)m->done);
            m->magic = 0;
            continue;
        }
        if (rc != 0)
            printf("[e2e] worker %d: the wake-up was refused (PLM rc %d: the core runs) and its stub answered the "
                   "mailbox: taken over\n", w, rc);
        e2e_smp_post(w, e2e_smp_ping, NULL, 0, 1); /* now on this image's tables: the ordinary path must work */
        if (e2e_smp_wait(w, t50ms) != 0) {
            printf("[e2e] worker %d answers a request written through to DDR but not one in this core's cache (its "
                   "view of memory is not coherent with this core's): left out\n", w);
            m->magic = 0;
            continue;
        }
        e2e_smp_id[e2e_smp_n++] = w;
    }
    return e2e_smp_n;
}

static void e2e_smp_start(e2e_job_fn fn, void *ctx, int n) {
    e2e_smp_used = n < e2e_smp_n ? n : e2e_smp_n;
    e2e_smp_job.fn = fn, e2e_smp_job.ctx = ctx;
    __asm__ volatile("mrs %0, fpcr" : "=r"(e2e_smp_job.fpcr));
    __asm__ volatile("dsb ish"); /* the job's inputs written by this core are visible to the workers */
    for (int k = 0; k < e2e_smp_used; k++)
        e2e_smp_post(e2e_smp_id[k], e2e_smp_tramp, NULL, k + 1, e2e_smp_used + 1);
}

/* waits for the workers of the last start (at most 5 s each: a worker that does not come back is counted in
 * e2e_smp_lost and no worker is used again) */
static void e2e_smp_join(void) {
    for (int k = 0; k < e2e_smp_used; k++)
        if (e2e_smp_wait(e2e_smp_id[k], (uint64_t)(5.0 / e2e_smp_tick_s)) != 0) {
            printf("[e2e] worker %d did not finish its job\n", e2e_smp_id[k]);
            e2e_smp_lost++;
        }
    e2e_smp_used = 0;
    if (e2e_smp_lost)
        e2e_smp_n = 0;
}

#else /* no worker cores here */
static int e2e_smp_n, e2e_smp_lost;
static double e2e_smp_tick_s = 1e-9;
static inline uint64_t e2e_smp_ticks(void) { return 0; }
static inline int e2e_smp_init(int want, double (*now_s)(void)) {
    (void)want, (void)now_s;
    return 0;
}
static inline void e2e_smp_start(e2e_job_fn fn, void *ctx, int n) { (void)fn, (void)ctx, (void)n; }
static inline void e2e_smp_join(void) {}
#endif

#endif /* YOLO_E2E_SMP_H */
