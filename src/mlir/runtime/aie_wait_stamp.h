/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* aie_wait_stamp.h -- wait-idle hook stepping + per-wait AIE-done stamp (megak m15ovl Pr).
 *
 * Included by aie_runtime.c (one TU) and by src/aiegraph/test/test_wait_stamps.py's x86 driver, so the
 * x86 test runs the code the runtime runs, not a copy (aie_runtime.c itself needs the board BSP).
 *
 *  - rt_wait_hook_step(): one fn(arg) call of the caller's independent host work (GHL,
 *    __Runtime_set_wait_hook) per device poll; the slot clears itself when fn returns nonzero.
 *  - rt_ws_begin() at the start of every __Runtime_wait_io / __Runtime_wait_event resets the stamp;
 *    rt_ws_mark_done() is called by the first poll that saw the launch complete and stores the tick of
 *    that poll. __Runtime_wait_done_tick() returns it (0 = no poll observed completion in the last wait).
 *    Resolution = one hook step: the poll runs between two hook steps.
 *  - rt_wait_poll(): the wait_io poll loop (step, read, done?, iteration bound).
 *  - rt_wait_event_hook_loop(): the board __Runtime_wait_event. With no hook set it returns at once
 *    without a single device read (completion stays gated on wait_io's output-DMA drain, as before);
 *    with a hook it polls Core_Done and steps the hook in between, until the cores are done, the hook
 *    ran out of work, or max_iters.
 *  - io-only scope (__Runtime_set_wait_hook_io_only(1)): the hook is stepped in the wait_io polls only;
 *    wait_event does not poll (as with no hook) and the control-path waits (ctrl MM2S) do not step it.
 *    For persistent kernels, whose cores never set Core_Done: there the wait_event loop ran the hook
 *    until it had no work left, on the critical path (ResNet-18 kit phase, 2026-12-12).
 *
 * Tick: the XTime counter on the board (cntpct_el0 bare metal, cntvct_el0 under Linux, as ahs_now);
 * CLOCK_MONOTONIC ns on any other host (x86 test, simulator).
 */
#ifndef AIE_WAIT_STAMP_H
#define AIE_WAIT_STAMP_H
#include <stdint.h>
#if !(defined(__aarch64__) && !defined(__AIESIM__) && !defined(__chess__))
#include <time.h>
#endif

#ifndef AIE_RUNTIME_WAIT_HOOK_FN_DEFINED
#define AIE_RUNTIME_WAIT_HOOK_FN_DEFINED
typedef int (*Runtime_wait_hook_fn)(void *arg);
#endif

static inline unsigned long long rt_ws_now(void) {
#if defined(__aarch64__) && !defined(__AIESIM__) && !defined(__chess__)
    unsigned long long v;
#if defined(__linux__)
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
#else
    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(v));
#endif
    return v;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000000ULL + (unsigned long long)ts.tv_nsec;
#endif
}

static Runtime_wait_hook_fn g_wait_hook = 0;
static void *g_wait_hook_arg = 0;
static int g_wait_hook_io_only = 0;
static unsigned long long g_ws_done_tick = 0ULL; /* tick of the first poll that saw completion; 0 = none */

static inline void rt_wait_hook_set(Runtime_wait_hook_fn fn, void *arg) {
    g_wait_hook_arg = arg;
    g_wait_hook = fn;
}
static inline int rt_wait_hook_active(void) { return g_wait_hook != 0; }
static inline void rt_wait_hook_set_io_only(int on) { g_wait_hook_io_only = on != 0; }
/* a control-path wait (not wait_io): steps the hook unless the scope is io-only */
static inline void rt_wait_hook_step_ctl(void);
/* GHL: one chunk of the caller's independent host work per device-poll iteration */
static inline void rt_wait_hook_step(void) {
    if (g_wait_hook && g_wait_hook(g_wait_hook_arg))
        g_wait_hook = 0;
}
static inline void rt_wait_hook_step_ctl(void) {
    if (!g_wait_hook_io_only)
        rt_wait_hook_step();
}

static inline void rt_ws_begin(void) { g_ws_done_tick = 0ULL; }
static inline void rt_ws_mark_done(void) {
    if (g_ws_done_tick == 0ULL) {
        unsigned long long t = rt_ws_now();
        g_ws_done_tick = t ? t : 1ULL;
    }
}
static inline unsigned long long rt_ws_done_tick(void) { return g_ws_done_tick; }

/* poll(ctx, &done) reads the device once: 0 = read ok (done set), nonzero = read failed.
 * Returns 0 completed, -1 read error, 1 max_iters polls without completion (max_iters 0 = unbounded). */
static inline int rt_wait_poll(int (*poll)(void *ctx, int *done), void *ctx, void (*step)(void), uint32_t max_iters) {
    uint32_t iter = 0U;
    for (;;) {
        if (step)
            step();
        int done = 0;
        if (poll(ctx, &done) != 0)
            return -1;
        if (done) {
            rt_ws_mark_done();
            return 0;
        }
        if (max_iters && ++iter >= max_iters)
            return 1;
    }
}

/* Board __Runtime_wait_event body. Returns the number of device polls made (0 when no hook is set). */
static inline uint32_t rt_wait_event_hook_loop(int (*poll)(void *ctx, int *done), void *ctx, uint32_t max_iters) {
    uint32_t polls = 0U;
    while (rt_wait_hook_active() && polls < max_iters) {
        if (g_wait_hook_io_only)
            break;
        int done = 0;
        polls++;
        if (poll(ctx, &done) != 0)
            break;
        if (done) {
            rt_ws_mark_done();
            break;
        }
        rt_wait_hook_step();
    }
    return polls;
}
#endif /* AIE_WAIT_STAMP_H */
