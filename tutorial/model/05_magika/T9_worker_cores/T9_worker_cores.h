/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Worker A78 cores for the host side of the magika tutorial: the same stub, mailbox and magic as the worker cores
 * of the repository's qwen and magika applications (app/kernelonly), so a stub one of them left resident on the
 * board is reused as it is; plus an asynchronous start / wait, so the workers run while the launching core drives
 * the AIE launches. Header-only: the main file of the stage is the one translation unit. A PC build sees no workers.
 ******************************************************************************/
#ifndef MAGIKA_SMP_H
#define MAGIKA_SMP_H
#define QW_SMP_MAX 6 /* worker cores: A78 #1.0 .. #3.1 */
typedef void (*qw_part_fn)(void *ctx, int part, int nparts);
#if defined(__aarch64__)
#ifndef SDT
#define SDT
#endif
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "pm_api_sys.h"
#include "xil_cache.h"
#include "xil_printf.h"
#include "xiltimer.h"
#include "xipipsu.h"
#include "xparameters.h"
#include "xpm_defs.h"
#include "xpm_nodeid.h"

/* In DDR_LOW1 behind the weight blob: no ELF load reaches it (netboot places segments in DDR_LOW0, and streams a
 * large ELF through its whole staging area -- a stub at the staging tail was overwritten by the weight loaders) */
#define QS_STUB 0x97FF00000ULL /* the stub's code */
#define QS_REGS 0x97FF00700ULL /* ttbr0, tcr, mair, sctlr, vbar of the app core */
#define QS_MBOX 0x97FF00800ULL /* + worker x 0x100 */
/* worker w's stack: the 64 KB below 0x97FE80000 + w x 0x10000 (set in the stub) */
#define QS_MAGIC 0x3530504D53575151ULL /* "QQWSMP05" */

struct qs_mbox {
    volatile uint64_t magic, seq, done, fn, ctx, part, nparts;
};
#define MBOX(w) ((struct qs_mbox *)(uintptr_t)(QS_MBOX + (uint64_t)(w) * 0x100))

/* The stub (position independent; constants built with movz / movk). Entry qw_stub_cold0 / 1: a core out of reset. */
__asm__(".pushsection .text.qw_stub, \"ax\"\n"
        ".balign 16\n"
        ".global qw_stub_begin\n.global qw_stub_end\n"
        "qw_stub_begin:\n" /* worker w enters at qw_stub_begin + 8 w */
        "    mov x20, #0\n    b 1f\n"
        "    mov x20, #1\n    b 1f\n"
        "    mov x20, #2\n    b 1f\n"
        "    mov x20, #3\n    b 1f\n"
        "    mov x20, #4\n    b 1f\n"
        "    mov x20, #5\n    b 1f\n"
        "1:  msr daifset, #0xf\n"
        "    msr cptr_el3, xzr\n" /* no FP / NEON trap */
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
        "    ldr x21, [x19, #8]\n"  /* the seq at wake */
        "    str x21, [x19, #16]\n" /* done = seq: alive */
        "2:  ldr x2, [x19, #8]\n"
        "    cmp x2, x21\n"
        "    b.ne 3f\n"
        "    yield\n"
        "    b 2b\n"
        "3:  mov x21, x2\n"
        "    ldr x3, [x19, #24]\n"
        "    cbnz x3, 4f\n"      /* fn == 0: a new app image is in memory -- take its translation tables (they sit at */
        "    movz x2, #0x0700\n" /* another address in every image), drop this core's stale code and TLB */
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
        "qw_stub_end:\n"
        ".popsection\n");
extern "C" const char qw_stub_begin[], qw_stub_end[];

static int s_workers;
static XIpiPsu s_ipi;

static double now_s(void) {
    XTime t;
    XTime_GetTime(&t);
    return (double)t / (double)COUNTS_PER_SECOND;
}

static void post(int w, qw_part_fn fn, void *ctx, int part, int nparts) {
    struct qs_mbox *m = MBOX(w);
    m->fn = (uint64_t)(uintptr_t)fn, m->ctx = (uint64_t)(uintptr_t)ctx, m->part = (uint64_t)part;
    m->nparts = (uint64_t)nparts;
    __asm__ volatile("dmb ish");
    m->seq = m->seq + 1;
}

static int wait_done(int w, double timeout_s) {
    const struct qs_mbox *m = MBOX(w);
    const double t0 = now_s();
    while (m->done != m->seq) {
        if (timeout_s > 0 && now_s() - t0 > timeout_s)
            return -1;
        __asm__ volatile("yield");
    }
    return 0;
}

static void ping(void *ctx, int part, int nparts) { (void)ctx, (void)part, (void)nparts; }

static int wake(int w) {
    static int ipi_ready;
    if (!ipi_ready) {
        XIpiPsu_Config *cfg = XIpiPsu_LookupConfig(XPAR_XIPIPSU_0_BASEADDR);
        if (!cfg)
            return -101;
        if (XIpiPsu_CfgInitialize(&s_ipi, cfg, cfg->BaseAddress) != XST_SUCCESS)
            return -102;
        if (XPm_InitXilpm(&s_ipi) != XST_SUCCESS)
            return -103;
        ipi_ready = 1;
    }
    /* the SoC's A78s are 4 clusters of 2 (JTAG "A78 #cluster.core"); cluster 0 runs the supervisor and the app */
    static const uint32_t nodes[QW_SMP_MAX] = {PM_DEV_ACPU_1_0, PM_DEV_ACPU_1_1, PM_DEV_ACPU_2_0,
                                               PM_DEV_ACPU_2_1, PM_DEV_ACPU_3_0, PM_DEV_ACPU_3_1};
    const uint32_t node = nodes[w];
    const uint64_t entry = QS_STUB + 8ULL * (uint64_t)w;
    XStatus st = XPm_RequestWakeUp(node, 1, entry, REQUEST_ACK_BLOCKING);
    if (st != XST_SUCCESS) {
        XPm_RequestNode(node, PM_CAP_ACCESS, XPM_DEF_QOS, REQUEST_ACK_BLOCKING);
        st = XPm_RequestWakeUp(node, 1, entry, REQUEST_ACK_BLOCKING);
    }
    return st == XST_SUCCESS ? 0 : (int)st;
}

/* this core's translation registers, where the stub reads them (at a cold start and at every fn = 0) */
static void save_regs(void) {
    uint64_t *r = (uint64_t *)(uintptr_t)QS_REGS, v;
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

static int qw_smp_init(int want) {
    if (want > QW_SMP_MAX)
        want = QW_SMP_MAX;
    s_workers = 0;
    for (int w = 0; w < want; w++) {
        struct qs_mbox *m = MBOX(w);
        if (m->magic == QS_MAGIC) { /* a stub from an earlier run: does it answer? */
            /* its translation tables, instruction cache and TLB still describe the previous app image (other
             * code at the same addresses, the tables elsewhere): fn = 0 makes the stub take this image's
             * registers and drop the rest -- before it may touch anything of this image */
            save_regs();
            post(w, (qw_part_fn)0, NULL, 0, 1);
            if (wait_done(w, 0.05) == 0) {
                post(w, ping, NULL, 0, 1);
                wait_done(w, 0.05);
                s_workers++;
                continue;
            }
        }
        if (w != s_workers) /* workers are used in order: stop at the first one that cannot start */
            break;
        /* install: the stub, this core's translation registers, a clean mailbox -- written through to DDR, since
         * the woken core reads them with its caches off */
        memcpy((void *)(uintptr_t)QS_STUB, qw_stub_begin, (size_t)(qw_stub_end - qw_stub_begin));
        save_regs();
        memset((void *)m, 0, sizeof *m);
        m->magic = QS_MAGIC, m->seq = 1, m->done = 0;
        Xil_DCacheFlushRange((INTPTR)QS_STUB, 0x1000);
        const int rc = wake(w);
        if (rc != 0 || wait_done(w, 0.5) != 0) {
            printf("[qw_smp] worker %d did not start (PLM rc %d, mailbox seq %lu done %lu)\n", w, rc,
                   (unsigned long)m->seq, (unsigned long)m->done);
            m->magic = 0;
            break;
        }
        s_workers++;
    }
    return s_workers;
}

static int qw_smp_workers(void) { return s_workers; }

/* a job runs under the caller's FPCR (rounding / flush modes), so a part computes the same bits on any core */
struct qs_job {
    qw_part_fn fn;
    void *ctx;
    uint64_t fpcr;
};
static void tramp(void *c, int part, int nparts) {
    const struct qs_job *j = (const struct qs_job *)c;
    __asm__ volatile("msr fpcr, %0" : : "r"(j->fpcr));
    j->fn(j->ctx, part, nparts);
    /* the stub stores `done` next: every store of the part must be visible to the caller before that one
     * (without the barrier the caller saw `done` and then read a part's last stores as they were before --
     * the last row block of every worker's part of a scatter, 2026-11-28) */
    __asm__ volatile("dsb ish");
}

static void qw_smp_run(qw_part_fn fn, void *ctx) {
    const int n = s_workers + 1;
    struct qs_job j = {fn, ctx, 0};
    __asm__ volatile("mrs %0, fpcr" : "=r"(j.fpcr));
    for (int w = 0; w < s_workers; w++) {
        post(w, tramp, &j, w + 1, n);
    }
    fn(ctx, 0, n);
    for (int w = 0; w < s_workers; w++)
        wait_done(w, 0);
}

/* asynchronous form: start fn(ctx, w + 1, workers + 1) on every worker and return; mk_smp_wait() waits for them */
static struct qs_job s_async_job;
static void mk_smp_start(qw_part_fn fn, void *ctx) {
    const int n = s_workers + 1;
    s_async_job.fn = fn, s_async_job.ctx = ctx;
    __asm__ volatile("mrs %0, fpcr" : "=r"(s_async_job.fpcr));
    __asm__ volatile("dmb ish");
    for (int w = 0; w < s_workers; w++)
        post(w, tramp, &s_async_job, w + 1, n);
}
static void mk_smp_wait(void) {
    for (int w = 0; w < s_workers; w++)
        wait_done(w, 0);
    __asm__ volatile("dmb ish");
}
#else
static int qw_smp_init(int want) {
    (void)want;
    return 0;
}
static int qw_smp_workers(void) { return 0; }
static void qw_smp_run(qw_part_fn fn, void *ctx) { fn(ctx, 0, 1); }
static void mk_smp_start(qw_part_fn fn, void *ctx) { (void)fn, (void)ctx; }
static void mk_smp_wait(void) {}
#endif
#endif // MAGIKA_SMP_H
