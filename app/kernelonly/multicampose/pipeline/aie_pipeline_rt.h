/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* aie_pipeline_rt.h -- the hand-written run-time part of a program pipeline (bare metal, A78 at EL3): what the
 * host generated from `routing.program_pipeline` calls and does not contain itself. It knows nothing of the
 * application: no network, no op, no buffer of the pipeline is named here.
 *
 *   places      aie_prt_mem(g, base)             a DDR group (resource kind "ddr"); g = 1, 2, ..
 *               aie_prt_begin(tasks, drivers)    task tables, the 44-bit map of the DDR groups
 *               aie_prt_engine(task, e, init, load, act, wts)   set up one engine instance: its buffers from the
 *                                                DDR groups `act` / `wts` (0 = the heap), its own shim-BD state
 *               aie_prt_buf_alloc / aie_prt_blob_alloc   the allocation hooks an engine's init calls
 *   stages      aie_prt_task(id, fn, driver)     a stage that drives a partition: a cooperative task in the ring
 *                                                of driver core `driver` (0 = the boot core)
 *               aie_prt_driver_core(driver, cpu) the A78 core of a ring (cpu 0 = the boot core, k = helper k)
 *               aie_prt_worker_core(cpu, fn)     a core that runs APU stages only: fn(0) on helper `cpu`
 *               aie_prt_run()                    start the cores, run ring 0 here, join; 0 = every core ran
 *   in a stage  aie_prt_wait(&counter, x)        until counter >= x: a task yields to its ring, a worker spins
 *               aie_prt_publish(&counter, x)     counter = x, visible to the other cores
 *               aie_prt_yield()                  what an engine's wait loops call while its array works
 *               aie_prt_now / aie_prt_ms / aie_prt_ms_since_start   time stamps
 *   source      aie_pipeline_print(fn), aie_pipeline_done_ms(fn), aie_pipeline_period(fn)   the names the
 *               pipeline source uses for the generated functions of pipeline `fn`
 *
 * Cores: `cpu` k > 0 is smp_core slot k - 1 (board/smpcore). Driver core d binds the runtime's per-core state d
 * (__Runtime_core_bind; d = 0 must be the boot core), worker core w binds drivers + w. A task switch saves and
 * loads the runtime's shim-BD batch state, so every partition keeps its own open batch.
 * Moved here from pipeline/pipe_multi.cc (cooperative tasks, pipe_yield, switch_to, group_worker, wait_until,
 * pipe_hi_map, pipe_buf_alloc, pipe_blob_alloc, init_engine). */
#pragma once
#ifdef AIE_PRT_KERNEL_HOST
/* Included by the test source of a kernel-only build (the host of kernel-launch programs, programpipelinestream.cpp):
 * the kernel front end declares XAie_DevInst itself, so aie_runtime.h (which includes the xaiengine headers) cannot
 * be included there; these are the run-time functions this header calls (declared as the generated host declares
 * the run time: the linkage is the one the host compile gives aie_runtime.h). */
#include <stddef.h>
void *__Runtime_Alloc(size_t bytes);
size_t __Runtime_ctrl_shim_bd_state_bytes(void);
void __Runtime_ctrl_shim_bd_state_save(void *dst);
void __Runtime_ctrl_shim_bd_state_load(const void *src);
void __Runtime_core_bind(int slot);
int __Runtime_core_slot(void);
#else
#include "aie_runtime.h"
#endif
#include "aie_timer.h"
#include "smp_core.h"
#include "xil_cache.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int8_t **aieImages; /* a port of an engine op: the per-image buffers of one tensor (source type `aieImages`) */

#ifndef AIE_PRT_MAX_TASKS
#define AIE_PRT_MAX_TASKS 16
#endif
#define AIE_PRT_MAX_DRIVERS 8 /* the runtime's per-core states (RT_NCORE) */
#define AIE_PRT_MAX_WORKERS 8
#define AIE_PRT_MAX_MEM 4
#define AIE_PRT_TASK_STACK (1 << 20)
#ifndef AIE_PRT_WEIGHTS_RESERVE /* a weight blob takes this much of its DDR group; the instance's buffers follow */
#define AIE_PRT_WEIGHTS_RESERVE 0x2000000
#endif

/* ---- DDR groups: an engine's buffers outside the heap ----------------------------------------- */
static uint64_t aie_prt_mem_base[AIE_PRT_MAX_MEM + 1]; /* [g], g = 1 ..; 0 = not declared */
static uintptr_t aie_prt_mem_next[AIE_PRT_MAX_MEM + 1];
static uintptr_t aie_prt_act_cur, aie_prt_wts_cur; /* cursors of the instance being set up (0: the heap) */
static void aie_prt_mem(int g, uint64_t base) {
    aie_prt_mem_base[g] = base;
    aie_prt_mem_next[g] = (uintptr_t)base;
}
static void *aie_prt_blob_alloc(size_t n) {
    if (!aie_prt_wts_cur)
        return __Runtime_Alloc(n);
    void *p = (void *)aie_prt_wts_cur;
    aie_prt_wts_cur += (n + 0xFFF) & ~(size_t)0xFFF;
    return p;
}
static void *aie_prt_buf_alloc(size_t n) {
    if (!aie_prt_act_cur)
        return __Runtime_Alloc(n);
    void *p = (void *)aie_prt_act_cur;
    aie_prt_act_cur += (n + 63) & ~(size_t)63;
    return p;
}
/* The BSP's address space ends at 4 TB. A group above it needs a 44-bit regime whose level-0 table adds a
 * one-to-one 512 GB block of the group; every core that runs pipeline code switches to it (build = 0). */
static uint64_t aie_prt_l0[512] __attribute__((aligned(4096)));
static uint64_t aie_prt_l1[AIE_PRT_MAX_MEM][512] __attribute__((aligned(4096)));
static void aie_prt_map(int build) {
    int any = 0;
    for (int g = 1; g <= AIE_PRT_MAX_MEM; g++)
        any |= (aie_prt_mem_base[g] >> 42) != 0;
    if (!any) // nothing, or everything inside the BSP's own 4 TB map
        return;
#if defined(__aarch64__)
    uint64_t ttbr, tcr;
    __asm__ volatile("mrs %0, ttbr0_el3" : "=r"(ttbr));
    __asm__ volatile("mrs %0, tcr_el3" : "=r"(tcr));
    if (build) {
        const uint64_t *old = (const uint64_t *)(uintptr_t)(ttbr & 0x0000FFFFFFFFF000ULL);
        for (int i = 0; i < 8; i++)
            aie_prt_l0[i] = old[i];
        for (int g = 1; g <= AIE_PRT_MAX_MEM; g++) {
            if ((aie_prt_mem_base[g] >> 42) == 0)
                continue;
            const uint64_t base = aie_prt_mem_base[g] & ~((1ULL << 39) - 1);
            for (uint64_t i = 0; i < 512; i++)
                aie_prt_l1[g - 1][i] =
                    (base + (i << 30)) | 0x605ULL; /* 1 GB block, the BSP's write-back DDR attributes */
            aie_prt_l0[aie_prt_mem_base[g] >> 39] = (uint64_t)(uintptr_t)aie_prt_l1[g - 1] | 3ULL;
        }
        Xil_DCacheFlushRange((INTPTR)aie_prt_l0, sizeof aie_prt_l0);
        Xil_DCacheFlushRange((INTPTR)aie_prt_l1, sizeof aie_prt_l1);
    }
    tcr = (tcr & ~0x3FULL & ~(7ULL << 16)) | 20ULL | (4ULL << 16); /* T0SZ 20 (44-bit VA), PS 44 bits */
    __asm__ volatile("msr tcr_el3, %0\n msr ttbr0_el3, %1\n isb\n tlbi alle3\n dsb sy\n isb"
                     :
                     : "r"(tcr), "r"((uint64_t)(uintptr_t)aie_prt_l0));
#else
    (void)build; /* (a host build of the launch path -- the build-time tape -- maps nothing) */
#endif
}

/* ---- cooperative tasks: one ring per driver core ----------------------------------------------- */
typedef struct {
    uint64_t r[22]; /* x19..x30, sp, d8..d15 */
} aie_prt_ctx;
extern "C" void aie_prt_ctx_switch(aie_prt_ctx *from, aie_prt_ctx *to);
#if defined(__aarch64__) /* (a host build -- the build-time tape -- brings its own; no task runs there) */
__asm__(".text\n.balign 16\n.global aie_prt_ctx_switch\naie_prt_ctx_switch:\n"
        "stp x19, x20, [x0, #0]\nstp x21, x22, [x0, #16]\nstp x23, x24, [x0, #32]\nstp x25, x26, [x0, #48]\n"
        "stp x27, x28, [x0, #64]\nstp x29, x30, [x0, #80]\nmov x9, sp\nstr x9, [x0, #96]\n"
        "stp d8, d9, [x0, #104]\nstp d10, d11, [x0, #120]\nstp d12, d13, [x0, #136]\nstp d14, d15, [x0, #152]\n"
        "ldp x19, x20, [x1, #0]\nldp x21, x22, [x1, #16]\nldp x23, x24, [x1, #32]\nldp x25, x26, [x1, #48]\n"
        "ldp x27, x28, [x1, #64]\nldp x29, x30, [x1, #80]\nldr x9, [x1, #96]\nmov sp, x9\n"
        "ldp d8, d9, [x1, #104]\nldp d10, d11, [x1, #120]\nldp d12, d13, [x1, #136]\nldp d14, d15, [x1, #152]\n"
        "ret\n");
#endif

static int aie_prt_ntask, aie_prt_ndrv, aie_prt_nwork;
static aie_prt_ctx aie_prt_main_ctx[AIE_PRT_MAX_DRIVERS], aie_prt_task_ctx[AIE_PRT_MAX_TASKS];
static void (*aie_prt_fn[AIE_PRT_MAX_TASKS])(void);
static int aie_prt_drv_of[AIE_PRT_MAX_TASKS], aie_prt_alive[AIE_PRT_MAX_TASKS];
static int aie_prt_cur[AIE_PRT_MAX_DRIVERS];   /* the task a driver core runs, -1: none (set-up, done) */
static int aie_prt_first[AIE_PRT_MAX_DRIVERS]; /* a ring's first task */
static int aie_prt_drv_cpu[AIE_PRT_MAX_DRIVERS];
static int aie_prt_work_cpu[AIE_PRT_MAX_WORKERS];
static void (*aie_prt_work_fn[AIE_PRT_MAX_WORKERS])(void *);
static uint8_t *aie_prt_sb[AIE_PRT_MAX_TASKS]; /* per task: the runtime's shim-BD batch state */
static uint8_t aie_prt_stack[AIE_PRT_MAX_TASKS][AIE_PRT_TASK_STACK] __attribute__((aligned(64)));
static unsigned long aie_prt_yields[AIE_PRT_MAX_DRIVERS];
static XTime aie_prt_t0;

static inline XTime aie_prt_now(void) {
    XTime t;
    XTime_GetTime(&t);
    return t;
}
/* (signed: two reads of the counter a few ns apart were seen out of order on this board) */
static inline double aie_prt_ms(XTime t0) { return 1e3 * (double)(int64_t)(aie_prt_now() - t0) / COUNTS_PER_SECOND; }
static inline double aie_prt_ms_since_start(void) { return aie_prt_ms(aie_prt_t0); }

static int aie_prt_next_alive(int from) { // the next live task of this task's ring
    for (int i = 1; i <= aie_prt_ntask; i++) {
        const int c = (from + i) % aie_prt_ntask;
        if (aie_prt_drv_of[c] == aie_prt_drv_of[from] && aie_prt_alive[c])
            return c;
    }
    return -1;
}
static void aie_prt_switch_to(int d, int from, int to) {
    __Runtime_ctrl_shim_bd_state_save(aie_prt_sb[from]);
    __Runtime_ctrl_shim_bd_state_load(aie_prt_sb[to]);
    aie_prt_cur[d] = to;
    aie_prt_ctx_switch(&aie_prt_task_ctx[from], &aie_prt_task_ctx[to]);
}
static void aie_prt_yield(void) {
    const int d = __Runtime_core_slot();
    if (d >= aie_prt_ndrv) // a worker core never switches tasks: it spins in its wait
        return;
    const int cur = aie_prt_cur[d];
    if (cur < 0)
        return;
    const int nx = aie_prt_next_alive(cur);
    if (nx < 0 || nx == cur)
        return;
    aie_prt_yields[d]++;
    aie_prt_switch_to(d, cur, nx);
}
static void aie_prt_task_entry(void) {
    const int d = __Runtime_core_slot(), me = aie_prt_cur[d];
    aie_prt_fn[me]();
    aie_prt_alive[me] = 0;
    const int nx = aie_prt_next_alive(me);
    if (nx >= 0)
        aie_prt_switch_to(d, me, nx);
    __Runtime_ctrl_shim_bd_state_save(aie_prt_sb[me]);
    aie_prt_cur[d] = -1;
    aie_prt_ctx_switch(&aie_prt_task_ctx[me], &aie_prt_main_ctx[d]);
}
static void aie_prt_ring(int d) { // run driver core d's ring on the calling core until its tasks are done
    const int first = aie_prt_first[d];
    if (first < 0)
        return;
    __Runtime_ctrl_shim_bd_state_load(aie_prt_sb[first]);
    aie_prt_cur[d] = first;
    aie_prt_ctx_switch(&aie_prt_main_ctx[d], &aie_prt_task_ctx[first]);
}
static void aie_prt_driver_entry(void *arg) { // a helper core that drives partitions
    const int d = (int)(intptr_t)arg;
    aie_prt_map(0);
    __Runtime_core_bind(d);
    aie_prt_ring(d);
}
static void aie_prt_worker_entry(void *arg) { // a helper core that runs APU stages only
    const int w = (int)(intptr_t)arg;
    aie_prt_map(0);
    __Runtime_core_bind(aie_prt_ndrv + w);
    aie_prt_work_fn[w](0);
}

static inline void aie_prt_wait(volatile int *v, int at_least) {
    while (*v < at_least)
        aie_prt_yield();
}
static inline void aie_prt_publish(volatile int *v, int x) {
#if defined(__aarch64__)
    __asm__ volatile("dmb ish" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    *v = x;
}

/* ---- set-up ------------------------------------------------------------------------------------ */
static void aie_prt_begin(int ntasks, int ndrivers) {
    aie_prt_ntask = ntasks;
    aie_prt_ndrv = ndrivers;
    aie_prt_nwork = 0;
    for (int d = 0; d < AIE_PRT_MAX_DRIVERS; d++)
        aie_prt_cur[d] = -1, aie_prt_first[d] = -1; // no task runs yet: yields during the set-up return
    aie_prt_map(1);
    const size_t nsb = __Runtime_ctrl_shim_bd_state_bytes();
    for (int i = 0; i < ntasks; i++) {
        aie_prt_sb[i] = (uint8_t *)calloc(1, nsb);
        aie_prt_drv_of[i] = -1;
    }
}
/* One engine instance, on the boot core, one after the other (all partitions are up before the first stage
 * starts). `init` allocates through aie_prt_blob_alloc / aie_prt_buf_alloc; `load(e, 0)` fills the buffers. */
template <typename E>
static void aie_prt_engine(int task, E *e, void (*init)(E *), void (*load)(E *, int), int act, int wts) {
    __Runtime_ctrl_shim_bd_state_load(aie_prt_sb[task]); // a fresh fabric: its own batch buffers and route
    if (wts > 0) { // (the blob is allocated first: it takes the group's next block, the buffers follow)
        aie_prt_wts_cur = aie_prt_mem_next[wts];
        aie_prt_mem_next[wts] += AIE_PRT_WEIGHTS_RESERVE;
    }
    if (act > 0)
        aie_prt_act_cur = aie_prt_mem_next[act];
    init(e);
    load(e, 0);
    if (act > 0) {
        printf("aie_prt: task %d: activation buffers at 0x%llx, %.1f MB\n", task,
               (unsigned long long)aie_prt_mem_next[act], (double)(aie_prt_act_cur - aie_prt_mem_next[act]) / 1e6);
        aie_prt_mem_next[act] = (aie_prt_act_cur + 0x1FFFFF) & ~(uintptr_t)0x1FFFFF;
        aie_prt_act_cur = 0;
    }
    aie_prt_wts_cur = 0;
    __Runtime_ctrl_shim_bd_state_save(aie_prt_sb[task]);
}
static void aie_prt_task(int id, void (*fn)(void), int driver) {
    aie_prt_fn[id] = fn;
    aie_prt_drv_of[id] = driver;
    aie_prt_alive[id] = 1;
    if (aie_prt_first[driver] < 0 || id < aie_prt_first[driver])
        aie_prt_first[driver] = id;
    memset(&aie_prt_task_ctx[id], 0, sizeof aie_prt_task_ctx[id]);
    aie_prt_task_ctx[id].r[11] = (uint64_t)(uintptr_t)aie_prt_task_entry;
    aie_prt_task_ctx[id].r[12] = (uint64_t)(uintptr_t)(aie_prt_stack[id] + AIE_PRT_TASK_STACK) & ~15ull;
}
static void aie_prt_driver_core(int driver, int cpu) { aie_prt_drv_cpu[driver] = cpu; }
static void aie_prt_worker_core(int cpu, void (*fn)(void *)) {
    aie_prt_work_cpu[aie_prt_nwork] = cpu;
    aie_prt_work_fn[aie_prt_nwork++] = fn;
}
/* Start the worker cores, then the driver cores; run ring 0 on this (the boot) core; join. Returns 0 when
 * every core started and parked again. */
static int aie_prt_run(void) {
    if (aie_prt_drv_cpu[0] != 0) {
        printf("aie_prt: driver core 0 must be the boot core\n");
        return 1;
    }
    for (int w = 0; w < aie_prt_nwork; w++) {
        const int rc = smp_start(aie_prt_work_cpu[w] - 1, aie_prt_worker_entry, (void *)(intptr_t)w);
        printf("aie_prt: worker core, cpu %d, start rc %d\n", aie_prt_work_cpu[w], rc);
        if (rc)
            return 1;
    }
    XTime_GetTime(&aie_prt_t0);
    __Runtime_core_bind(0);
    for (int d = 1; d < aie_prt_ndrv; d++) {
        const int rc = smp_start(aie_prt_drv_cpu[d] - 1, aie_prt_driver_entry, (void *)(intptr_t)d);
        printf("aie_prt: driver core %d, cpu %d, start rc %d\n", d, aie_prt_drv_cpu[d], rc);
        if (rc)
            return 1;
    }
    aie_prt_ring(0);
    int bad = 0;
    for (int d = 1; d < aie_prt_ndrv; d++) { // (helper cores must not outlive this image)
        const int rc = smp_join(aie_prt_drv_cpu[d] - 1);
        printf("aie_prt: driver core %d parked rc %d\n", d, rc);
        bad += rc != 0;
    }
    for (int w = 0; w < aie_prt_nwork; w++) {
        const int rc = smp_join(aie_prt_work_cpu[w] - 1);
        printf("aie_prt: worker core, cpu %d, parked rc %d\n", aie_prt_work_cpu[w], rc);
        bad += rc != 0;
    }
    printf("aie_prt: %lu task switches on the boot core\n", aie_prt_yields[0]);
    return bad;
}

/* ---- the names a pipeline source uses for the generated functions of pipeline `fn` -------------- */
#define aie_pipeline_print(fn) __aie_pipeline_print_##fn()
#define aie_pipeline_done_ms(fn) __aie_pipeline_done_ms_##fn()
#define aie_pipeline_period(fn) __aie_pipeline_period_##fn()
