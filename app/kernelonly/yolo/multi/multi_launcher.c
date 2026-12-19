/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* Launcher of a multi-instance ELF: MI_N independent copies of one generated whole-network program, each on
 * its own partition of the AIE array (its own column range), its own DDR zone and its own A78 core.
 *
 * multi.sh links every instance relocatable (its host object, a private copy of the aiehlc runtime objects
 * and its kernels) and prefixes its symbols with i<k>_, so an instance owns all its runtime state. What an
 * instance leaves undefined (C library, BSP, aie-rt) stays shared; the calls that need care are redirected
 * to this file per instance: console output, exit(), the DMA poll and XAie_SetIOBackend.
 *
 * Build defines (multi.sh, from the application's multi.conf):
 *   MI_N            instances linked into the ELF (1 .. 7)
 *   MI_RUN          bit mask of the instances that run (default: all)
 *   MI_ALONE=1      every instance alone, one after the other on the application core (the baseline)
 *   MI_BATCH        images per pass of every instance
 *   MI_ZONE_BASE, MI_ZONE_SIZE   DDR zone of instance k = MI_ZONE_BASE + k * MI_ZONE_SIZE
 *   MI_ZONES        instead of MI_ZONE_BASE: the zone base of every instance ("0x800000000ULL,0x50000000000ULL"),
 *                   for a board whose DDR is several regions behind different memory controllers. A zone above
 *                   the BSP's 4 TB map is mapped here (hi_map), Normal Non-cacheable, for every core.
 *   MI_WZONES, MI_WZONE_SIZE   optional: a second zone per instance for its weight buffers (the members' uncached
 *                   allocations, mi_walloc). Without it they come from the heap: low DDR for every instance.
 *   MI_POLL_YIELD_US  optional: microseconds a polling instance holds back while another instance has the register
 *                   writes of a launch on their way (poll_yield); 0 or undefined: never
 *   MI_OFFSETS      start offsets in us, one per instance ("0,113000,..."): the check-free passes run
 *                   without a common start, instance k begins them that much after the others' first one
 *   MI_WATCHDOG_S   seconds without progress of a running instance before the run is aborted (default 60)
 *   MI_SERVE=1      the serving variant: after the passes 0-2 the instances run images a host puts into the
 *                   ELF's mailbox, until the host ends it (serve/multi_serve.h, with its own defines)
 *   MI_SHARED       bit mask: instance k's first column is the control column of instance k - 1 too (a pair
 *                   laid out mesh | control column | mesh, SPINE_EAST of multi.conf; default: none)
 *
 * Passes of an instance (multi_hooks.py): 0 warm-up, 1-2 checked (the instances start every member together:
 * lockstep), 3.. check-free (the instances start each pass together, or once with MI_OFFSETS).
 *
 * Partition initialisation is serialised, always: the instances come up one after the other, the NPI sequences
 * of the instances exclude each other, and an instance that has initialised its partition waits until every
 * running instance has. Initialising a partition while another one has a register access in flight freezes the
 * board (README.md). */
#include <malloc.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "smp_core.h"
#include "xaiengine.h"
#include "xaiengine/xaie_io.h"
#include "xil_cache.h"
#include "xil_exception.h"
#include "xil_mmu.h"
#include "xiltimer.h"

#ifndef MI_N
#error "MI_N: the number of instances linked into the ELF"
#endif
#if MI_N < 1 || MI_N > 7
#error "MI_N: 1 .. 7 (one A78 core per instance; the board has 7 besides the supervisor's)"
#endif
#ifndef MI_RUN
#define MI_RUN ((1 << MI_N) - 1)
#endif
#ifndef MI_ALONE
#define MI_ALONE 0
#endif
#ifndef MI_SHARED
#define MI_SHARED 0
#endif
#ifndef MI_WATCHDOG_S
#define MI_WATCHDOG_S 60
#endif
#if !defined(MI_BATCH) || !(defined(MI_ZONE_BASE) || defined(MI_ZONES)) || !defined(MI_ZONE_SIZE)
#error "MI_BATCH, MI_ZONE_BASE (or MI_ZONES), MI_ZONE_SIZE: the batch and the DDR zones of the instances (multi.conf)"
#endif
#ifndef MI_SERVE
#define MI_SERVE 0
#endif
#ifdef MI_ZONES
static const uint64_t g_zone[] = {MI_ZONES};
_Static_assert(sizeof g_zone / sizeof g_zone[0] == MI_N, "MI_ZONES: one zone base per instance");
#define MI_ZONE(k) g_zone[k]
#else
#define MI_ZONE(k) ((uint64_t)(MI_ZONE_BASE) + (uint64_t)(k) * (uint64_t)(MI_ZONE_SIZE))
#endif
#ifdef MI_WZONES
static const uint64_t g_wzone[] = {MI_WZONES};
_Static_assert(sizeof g_wzone / sizeof g_wzone[0] == MI_N, "MI_WZONES: one weight zone base per instance");
#define MI_NSPAN (2 * MI_N)
#define MI_SPAN_BASE(s) ((s) < MI_N ? MI_ZONE(s) : g_wzone[(s) - MI_N])
#define MI_SPAN_SIZE(s) ((s) < MI_N ? (uint64_t)(MI_ZONE_SIZE) : (uint64_t)(MI_WZONE_SIZE))
#else
#define MI_NSPAN MI_N
#define MI_SPAN_BASE(s) MI_ZONE(s)
#define MI_SPAN_SIZE(s) ((uint64_t)(MI_ZONE_SIZE))
#endif
#define MI_BSP_MAP_BITS 42 /* the BSP's translation table covers 4 TB */
#ifdef MI_OFFSETS
#define MI_HAS_OFFSETS 1
static const uint32_t g_offset_us[] = {MI_OFFSETS};
_Static_assert(sizeof g_offset_us / sizeof g_offset_us[0] == MI_N, "MI_OFFSETS: one value per instance");
#else
#define MI_HAS_OFFSETS 0
static const uint32_t g_offset_us[MI_N];
#endif
#define MI_CHECKED 3                        /* passes 0-2 of an instance are the program's own */
/* + 2 check-free passes, or 5 of them with start offsets; none when the instances serve after their own passes */
#define MI_NPASS (MI_SERVE ? MI_CHECKED : MI_HAS_OFFSETS ? 8 : 5)
#define MI_NRUN __builtin_popcount(MI_RUN)
#define MI_STACK (8u << 20)
#define MI_ALIGN __attribute__((aligned(256))) /* state one core writes at every poll: its own cache lines */

typedef struct {
    uint64_t r[22]; /* x19..x30, sp, d8..d15 */
} task_ctx;
void mi_ctx_switch(task_ctx *from, task_ctx *to);
__asm__(".text\n.balign 16\n.global mi_ctx_switch\nmi_ctx_switch:\n"
        "stp x19, x20, [x0, #0]\nstp x21, x22, [x0, #16]\nstp x23, x24, [x0, #32]\nstp x25, x26, [x0, #48]\n"
        "stp x27, x28, [x0, #64]\nstp x29, x30, [x0, #80]\nmov x9, sp\nstr x9, [x0, #96]\n"
        "stp d8, d9, [x0, #104]\nstp d10, d11, [x0, #120]\nstp d12, d13, [x0, #136]\nstp d14, d15, [x0, #152]\n"
        "ldp x19, x20, [x1, #0]\nldp x21, x22, [x1, #16]\nldp x23, x24, [x1, #32]\nldp x25, x26, [x1, #48]\n"
        "ldp x27, x28, [x1, #64]\nldp x29, x30, [x1, #80]\nldr x9, [x1, #96]\nmov sp, x9\n"
        "ldp d8, d9, [x1, #104]\nldp d10, d11, [x1, #120]\nldp d12, d13, [x1, #136]\nldp d14, d15, [x1, #152]\n"
        "ret\n");

typedef struct {
    volatile uint64_t progress; /* counter value at the last sign of life (a sync point, a console line) */
    unsigned long polls;
} MI_ALIGN inst_hot;
typedef struct {
    volatile uint32_t writing; /* the instance has register writes on their way to the array (the others look at it) */
} MI_ALIGN inst_prep;
#ifndef MI_POLL_YIELD_US
#define MI_POLL_YIELD_US 0
#endif
typedef struct {
    task_ctx ctx, home;         /* home: the context that started the instance (it returns there at its end) */
    volatile int alive, core_done;
    int rc, core_id, smp_rc;
    XTime t0, t1;
    XAie_DevInst *volatile dev; /* the instance's aie-rt device, known from its XAie_SetIOBackend */
    const XAie_Backend *be_real;
    XAie_Backend be;
    volatile uint8_t npi_unlocked, npi_window;
    unsigned long npi_writes, npi_conflicts;
    volatile XTime init_t;      /* end of the partition initialisation (0: not yet) */
    int npass0;                 /* passes started */
    XTime pass_t[MI_NPASS][2];  /* timed window of each pass: start, end */
    uint64_t exc[3];            /* esr, elr, far of an exception taken on the instance's stack */
    int len, olen;
    char line[1024];
} inst_t;
static inst_t g_i[MI_N];
static inst_hot g_hot[MI_N];
static inst_prep g_prep[MI_N];
static uint8_t g_stack[MI_N][MI_STACK] __attribute__((aligned(64)));
static char g_obuf[MI_N][1 << 20]; /* an instance's console lines, printed after the run (the UART is slow) */
static volatile int g_abort, g_fired = -1;
static volatile uint32_t g_npi_lk;
static volatile int g_npi_owner = -1;
static XTime g_start;
extern void outbyte(char c);
extern void _exit(int rc) __attribute__((noreturn));

static inline XTime now(void) {
    uint64_t v;
    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(v));
    return (XTime)v;
}
static inline void publish(void) { __asm__ volatile("dmb ish" ::: "memory"); }
static double us_since(XTime t, XTime t0) { return 1e6 * (double)(int64_t)(t - t0) / COUNTS_PER_SECOND; }

/* the instance the caller runs in: by its stack (-1: the launcher's own stack) */
static inline int me_inst(void) {
    const uintptr_t sp = (uintptr_t)__builtin_frame_address(0);
    if (sp < (uintptr_t)g_stack[0] || sp >= (uintptr_t)g_stack[0] + sizeof g_stack)
        return -1;
    return (int)((sp - (uintptr_t)g_stack[0]) / MI_STACK);
}

/* one recursive lock for the shared C library state (heap, console): the instances run on several cores */
static volatile uint32_t g_lk, g_lk_owner, g_lk_depth; /* owner: instance + 2 */
static void lk(void) {
    const uint32_t me = (uint32_t)(me_inst() + 2);
    if (g_lk_owner == me) {
        g_lk_depth++;
        return;
    }
    while (__atomic_exchange_n(&g_lk, 1U, __ATOMIC_ACQUIRE))
        while (g_lk)
            ;
    g_lk_owner = me, g_lk_depth = 1;
}
static void unlk(void) {
    if (--g_lk_depth == 0) {
        g_lk_owner = 0;
        __atomic_store_n(&g_lk, 0U, __ATOMIC_RELEASE);
    }
}
struct _reent;
void __malloc_lock(struct _reent *r) { (void)r, lk(); }
void __malloc_unlock(struct _reent *r) { (void)r, unlk(); }

static void raw_puts(const char *s) { /* straight to the UART: for a run that may not reach its end */
    for (; *s; s++) {
        if (*s == '\n')
            outbyte('\r');
        outbyte(*s);
    }
}

#if MI_SERVE
static void sv_inst_end(int k);
#endif
/* the end of an instance: back to the context that started it */
static void inst_done(int k, int rc) {
#if MI_SERVE
    sv_inst_end(k);
#endif
    g_i[k].rc = rc;
    XTime_GetTime(&g_i[k].t1);
    g_i[k].alive = 0;
    publish();
    mi_ctx_switch(&g_i[k].ctx, &g_i[k].home);
    for (;;)
        ;
}

/* Watchdog without a core of its own: every running instance looks at all of them from its DMA polls and its
 * waits. An instance with no sign of life for MI_WATCHDOG_S seconds ends the run: the state of every instance
 * goes to the UART and each one leaves at its next poll or wait, so the ELF returns to the supervisor. */
static void watchdog(int me) {
    if (g_abort)
        inst_done(me, -4000);
    const XTime t = now(), lim = (XTime)MI_WATCHDOG_S * COUNTS_PER_SECOND;
    int stuck = -1;
    for (int k = 0; k < MI_N; k++)
        if (g_i[k].alive && (int64_t)(t - g_hot[k].progress) > (int64_t)lim)
            stuck = k;
    if (stuck < 0)
        return;
    if (__atomic_exchange_n((int *)&g_fired, stuck, __ATOMIC_ACQ_REL) < 0) {
        char b[320];
        for (int k = 0; k < MI_N; k++) {
            snprintf(b, sizeof b,
                     "\nMULTI WATCHDOG inst %d: alive %d, %d passes started, %lu polls, partition %s, "
                     "last sign of life %.1f s ago, console: %.*s\n",
                     k, g_i[k].alive, g_i[k].npass0, g_hot[k].polls, g_i[k].init_t ? "initialised" : "not initialised",
                     us_since(t, g_hot[k].progress) / 1e6, g_i[k].len < 80 ? g_i[k].len : 80, g_i[k].line);
            raw_puts(b);
        }
    }
    g_abort = 1;
    publish();
    inst_done(me, -4000);
}

/* an instance that waits for the others is alive: it keeps its own sign of life fresh and watches the others */
static void waiting(int me) {
    g_hot[me].progress = now();
    watchdog(me);
}
/* every instance that still runs has initialised its partition */
static int all_initialised(void) {
    for (int k = 0; k < MI_N; k++)
        if (g_i[k].alive && !g_i[k].init_t)
            return 0;
    return 1;
}

#if MI_SERVE
#include "serve/multi_serve.h"
#endif

/* console output of instance k: whole lines, kept in memory until the end of the run */
static void emit(int k, const char *s, int n) {
    inst_t *in = &g_i[k];
    for (int i = 0; i < n; i++) {
        const char c = s[i];
        if (c == '\n' || in->len == (int)sizeof in->line - 1) {
            in->line[in->len] = 0;
            if (in->olen + in->len + 2 < (int)sizeof g_obuf[k]) {
                memcpy(g_obuf[k] + in->olen, in->line, (size_t)in->len + 1);
                in->olen += in->len + 1;
            } else { /* buffer full: print at once */
                lk();
                printf("[i%d] %s\n", k, in->line);
                unlk();
            }
            in->len = 0;
            g_hot[k].progress = now();
            if (c == '\n')
                continue;
        }
        in->line[in->len++] = c;
    }
}
static int vprint_k(int k, const char *fmt, va_list ap) {
    static char buf[MI_N][4096];
    lk(); /* vsnprintf may allocate */
    int n = vsnprintf(buf[k], sizeof buf[k], fmt, ap);
    unlk();
    if (n > (int)sizeof buf[k] - 1)
        n = (int)sizeof buf[k] - 1;
    if (n > 0)
        emit(k, buf[k], n);
    return n;
}

/* An instance's NPI writes and its partition initialisation (the RunOp of its aie-rt backend).
 * NPI: one PCSR lock and one protected-register window (enable + column range) serve the whole array, so the
 * unlock .. lock / window-open .. window-close sequences of the instances must not interleave.
 * Partition initialisation pulses the array-wide shim reset: no other instance may have DMA traffic or a
 * configuration write in flight, so an initialised instance waits here until all running instances are. */
/* A control column shared by two instances: both partitions contain it, and each instance's control plane has its
 * own shim channel pair, vertical stream ports and arbiters there (aie_runtime_resource.h, RT_RES_LANE_*). Two
 * registers of its shim serve both: the DMA-to-stream mux and the stream-to-DMA demux, which each runtime
 * updates with a read-modify-write for its own channel. The instance that initialises the column last (the one
 * with the MI_SHARED bit: the other one waits in its partition initialisation) selects the DMA for the control
 * channels of both here. From then on every such update of either instance writes the value the register has. */
static AieRC shared_column_shim(XAie_DevInst *dev) {
    const XAie_LocType shim = XAie_TileLoc(0, 0);                      /* the instance's first column */
    static const uint8_t mm2s_port[2] = {3, 7}, s2mm_port[2] = {1, 3}; /* stream ports of DMA channels 0, 1 */
    AieRC rc = XAIE_OK;
    for (int ch = 0; ch < 2 && rc == XAIE_OK; ch++) {
        rc = XAie_EnableShimDmaToAieStrmPort(dev, shim, mm2s_port[ch]);
        if (rc == XAIE_OK)
            rc = XAie_EnableAieToShimDmaStrmPort(dev, shim, s2mm_port[ch]);
    }
    return rc;
}

static AieRC be_run(void *io, XAie_DevInst *dev, XAie_BackendOpCode op, void *arg) {
    int k = me_inst(); /* an instance calls its backend on its own stack */
    for (int j = 0; k < 0 && j < MI_N; j++)
        if (g_i[j].dev == dev)
            k = j;
    if (k < 0)
        return XAIE_ERR;
    inst_t *in = &g_i[k];
    if (op == XAIE_BACKEND_OP_PARTITION_INITIALIZE) {
        AieRC rc = in->be_real->Ops.RunOp(io, dev, op, arg);
        if (rc == XAIE_OK && ((MI_SHARED >> k) & 1))
            rc = shared_column_shim(dev);
        in->init_t = now();
        publish();
        while (!MI_ALONE && !all_initialised())
            waiting(k);
        return rc;
    }
    if (op != XAIE_BACKEND_OP_NPIWR32)
        return in->be_real->Ops.RunOp(io, dev, op, arg);
    const XAie_BackendNpiWrReq *r = (const XAie_BackendNpiWrReq *)arg;
    const int is_lock = r->NpiRegOff == 0xCU, is_window = r->NpiRegOff == 0x200U;
    if (((is_lock && r->Val) || (is_window && (r->Val & 1U))) && g_npi_owner != k) {
        while (__atomic_exchange_n(&g_npi_lk, 1U, __ATOMIC_ACQUIRE))
            while (g_npi_lk)
                waiting(k);
        g_npi_owner = k;
    }
    for (int j = 0; j < MI_N; j++) /* must stay 0: an NPI write while another instance is inside a sequence */
        in->npi_conflicts += j != k && (g_i[j].npi_unlocked || g_i[j].npi_window);
    in->npi_writes++;
    const AieRC rc = in->be_real->Ops.RunOp(io, dev, op, arg);
    if (is_lock)
        in->npi_unlocked = r->Val != 0;
    if (is_window)
        in->npi_window = (uint8_t)(r->Val & 1U);
    publish();
    if (g_npi_owner == k && !in->npi_unlocked && !in->npi_window) {
        g_npi_owner = -1;
        __atomic_store_n(&g_npi_lk, 0U, __ATOMIC_RELEASE);
    }
    return rc;
}
/* The register writes of an instance. A write returns at once and reaches the array later: after the writes of a
 * launch the next read waits until they have arrived (tens of microseconds). The array has one register
 * interface, so the reads of another core in that time (an instance polls a DMA channel for most of its run)
 * make the writes arrive later: that is time of the launch. An instance therefore says when it has writes on
 * their way (until its next read has returned), and a polling instance holds back while another one does (poll_k). */
#define MI_IO_OP(name, params, args)                                                                                   \
    static AieRC be_##name params {                                                                                    \
        const int k = me_inst();                                                                                       \
        if (k >= 0 && !g_prep[k].writing)                                                                              \
            g_prep[k].writing = 1;                                                                                     \
        return g_i[k < 0 ? 0 : k].be_real->Ops.name args;                                                              \
    }
MI_IO_OP(Write32, (void *io, u64 reg, u32 v), (io, reg, v))
MI_IO_OP(MaskWrite32, (void *io, u64 reg, u32 m, u32 v), (io, reg, m, v))
MI_IO_OP(BlockWrite32, (void *io, u64 reg, const u32 *d, u32 n), (io, reg, d, n))
MI_IO_OP(BlockSet32, (void *io, u64 reg, u32 d, u32 n), (io, reg, d, n))
/* instance k only waits (it polls): hold back while another instance has the writes of a launch on their way */
static inline void poll_yield(int k) {
    int busy = 0;
    if (!MI_POLL_YIELD_US || MI_ALONE)
        return;
    for (int j = 0; j < MI_N; j++)
        busy |= j != k && g_prep[j].writing;
    if (!busy)
        return;
    for (const XTime t0 = now(), gap = (XTime)(MI_POLL_YIELD_US) * (COUNTS_PER_SECOND / 1000000); now() - t0 < gap;)
        ;
}

/* a register read of an instance: when it returns, the instance's earlier writes have arrived */
static AieRC be_read32(void *io, u64 reg, u32 *data) {
    const int k = me_inst();
    const AieRC rc = g_i[k < 0 ? 0 : k].be_real->Ops.Read32(io, reg, data);
    if (k >= 0 && g_prep[k].writing)
        g_prep[k].writing = 0;
    return rc;
}
static AieRC setio_k(int k, XAie_DevInst *dev, XAie_BackendType t) {
    const AieRC rc = XAie_SetIOBackend(dev, t);
    g_i[k].be_real = dev->Backend;
    g_i[k].be = *dev->Backend;
    g_i[k].be.Ops.RunOp = be_run;
    g_i[k].be.Ops.Read32 = be_read32;
    g_i[k].be.Ops.Write32 = be_Write32, g_i[k].be.Ops.MaskWrite32 = be_MaskWrite32;
    g_i[k].be.Ops.BlockWrite32 = be_BlockWrite32, g_i[k].be.Ops.BlockSet32 = be_BlockSet32;
    g_i[k].dev = dev;
    publish();
    dev->Backend = &g_i[k].be;
    return rc;
}
static AieRC poll_k(int k, XAie_DevInst *dev, XAie_LocType loc, u8 ch, XAie_DmaDirection dir, u8 *pending) {
    const AieRC rc = XAie_DmaGetPendingBdCount(dev, loc, ch, dir, pending);
    if (rc == XAIE_OK && *pending) /* a busy channel: the instance only waits */
        poll_yield(k);
    if ((++g_hot[k].polls & 0xFFU) == 0 || g_abort)
        watchdog(k);
#if MI_SERVE
    sv_slice(k);
#endif
    return rc;
}

/* what instance K's object calls instead of printf, puts, putchar, exit, XAie_DmaGetPendingBdCount and
 * XAie_SetIOBackend (multi.sh redefines the symbols), and where its program's weight buffers come from: the
 * instance's own runtime allocator, from the heap or from the instance's weight zone */
#ifdef MI_WZONES
#define MI_WALLOC(K, bytes) i##K##_alloc_zone(g_wzone[K], (uint64_t)(MI_WZONE_SIZE), bytes)
#else
#define MI_WALLOC(K, bytes) i##K##_alloc_uncached(bytes)
#endif
#define MI_INSTANCE(K)                                                                                                 \
    int i##K##_main(void);                                                                                             \
    int mi_printf_##K(const char *fmt, ...) {                                                                          \
        va_list ap;                                                                                                    \
        va_start(ap, fmt);                                                                                             \
        const int n = vprint_k(K, fmt, ap);                                                                            \
        va_end(ap);                                                                                                    \
        return n;                                                                                                      \
    }                                                                                                                  \
    int mi_puts_##K(const char *s) {                                                                                   \
        emit(K, s, (int)strlen(s));                                                                                    \
        emit(K, "\n", 1);                                                                                              \
        return 0;                                                                                                      \
    }                                                                                                                  \
    int mi_putchar_##K(int c) {                                                                                        \
        const char ch = (char)c;                                                                                       \
        emit(K, &ch, 1);                                                                                               \
        return c;                                                                                                      \
    }                                                                                                                  \
    void mi_exit_##K(int rc) { inst_done(K, rc ? rc : -1000); }                                                        \
    AieRC mi_poll_##K(XAie_DevInst *dev, XAie_LocType loc, u8 ch, XAie_DmaDirection dir, u8 *pending) {                \
        return poll_k(K, dev, loc, ch, dir, pending);                                                                  \
    }                                                                                                                  \
    AieRC mi_setio_##K(XAie_DevInst *dev, XAie_BackendType t) { return setio_k(K, dev, t); }                           \
    void *i##K##_alloc_uncached(size_t bytes) __asm__("i" #K "__Z24__Runtime_alloc_uncachedm");                        \
    void *i##K##_alloc_zone(uint64_t base, uint64_t size,                                                              \
                            size_t bytes) __asm__("i" #K "__Z20__Runtime_alloc_zonemmm");                              \
    void *mi_walloc_##K(size_t bytes) { return MI_WALLOC(K, bytes); }
MI_INSTANCE(0)
#if MI_N > 1
MI_INSTANCE(1)
#endif
#if MI_N > 2
MI_INSTANCE(2)
#endif
#if MI_N > 3
MI_INSTANCE(3)
#endif
#if MI_N > 4
MI_INSTANCE(4)
#endif
#if MI_N > 5
MI_INSTANCE(5)
#endif
#if MI_N > 6
MI_INSTANCE(6)
#endif
static int (*const g_main[])(void) = {i0_main,
#if MI_N > 1
                                      i1_main,
#endif
#if MI_N > 2
                                      i2_main,
#endif
#if MI_N > 3
                                      i3_main,
#endif
#if MI_N > 4
                                      i4_main,
#endif
#if MI_N > 5
                                      i5_main,
#endif
#if MI_N > 6
                                      i6_main,
#endif
};

/* hook of the instances' program (multi_hooks.py): batch, DDR zone and passes of the calling instance */
void multi_instance(int *batch, unsigned long long *zone_base, unsigned long long *zone_size, int *passes) {
    const int k = me_inst();
    if (k < 0)
        return;
    *batch = MI_BATCH;
    *zone_base = (unsigned long long)MI_ZONE(k);
    *zone_size = (unsigned long long)MI_ZONE_SIZE;
    *passes = MI_NPASS;
}

/* Zones above the BSP's map (a DDR region of another memory controller pair, e.g. at 0x500_0000_0000): the
 * launcher switches the application core to a 44-bit regime whose level-0 table is the BSP's plus one level-1
 * table per 512 GB slot that holds a zone. Only the 1 GB blocks of the zones are mapped (Normal Non-cacheable,
 * what the runtime asks for its DDR zones): Normal memory must not be mapped where no memory is, the core may
 * read there speculatively and the interconnect reports the access as an error. The helper cores take the
 * regime over when they start (smp_start copies TTBR0 and TCR of the calling core). Every core goes back to
 * the BSP's regime before it leaves the ELF (hi_unmap): the tables are in this ELF's memory, and a core parked
 * in the supervisor must not keep walking them while the next ELF is loaded over them. */
static uint64_t g_hi_l0[512] __attribute__((aligned(4096))), g_hi_l1[MI_NSPAN][512] __attribute__((aligned(4096)));
static uint64_t g_bsp_ttbr, g_bsp_tcr;

static int hi_map(void) {
    uint64_t ttbr, tcr, slot[MI_NSPAN];
    int n = 0;
    for (int k = 0; k < MI_NSPAN; k++) { /* the zones and the weight zones */
        const uint64_t s = MI_SPAN_BASE(k) >> 39;
        int j = 0;
        if ((MI_SPAN_BASE(k) >> MI_BSP_MAP_BITS) == 0)
            continue;
        while (j < n && slot[j] != s)
            j++;
        if (j == n)
            slot[n++] = s;
    }
    if (!n)
        return 0;
    __asm__ volatile("mrs %0, ttbr0_el3" : "=r"(ttbr));
    __asm__ volatile("mrs %0, tcr_el3" : "=r"(tcr));
    g_bsp_ttbr = ttbr, g_bsp_tcr = tcr;
    publish();
    const uint64_t *old = (const uint64_t *)(uintptr_t)(ttbr & 0x0000FFFFFFFFF000ULL);
    for (int i = 0; i < (1 << (MI_BSP_MAP_BITS - 39)); i++)
        g_hi_l0[i] = old[i];
    for (int j = 0; j < n; j++)
        for (int k = 0; k < MI_NSPAN; k++) {
            const uint64_t last = (MI_SPAN_BASE(k) + MI_SPAN_SIZE(k) - 1) >> 30;
            for (uint64_t a = MI_SPAN_BASE(k) >> 30; (a >> 9) == slot[j] && a <= last; a++)
                g_hi_l1[j][a & 511] = (a << 30) | NORM_NONCACHE;
        }
    for (int j = 0; j < n; j++)
        g_hi_l0[slot[j]] = (uint64_t)(uintptr_t)g_hi_l1[j] | 3ULL;
    Xil_DCacheFlushRange((INTPTR)g_hi_l0, sizeof g_hi_l0);
    Xil_DCacheFlushRange((INTPTR)g_hi_l1, sizeof g_hi_l1);
    tcr = (tcr & ~0x3FULL & ~(7ULL << 16)) | 20ULL | (4ULL << 16); /* T0SZ 20 (44-bit VA), PS 44 bits */
    __asm__ volatile("msr tcr_el3, %0\n msr ttbr0_el3, %1\n isb\n tlbi alle3\n dsb sy\n isb"
                     :
                     : "r"(tcr), "r"((uint64_t)(uintptr_t)g_hi_l0));
    return n;
}

static void hi_unmap(void) { /* the calling core: back to the BSP's translation regime */
    if (!g_bsp_ttbr)
        return;
    __asm__ volatile("msr tcr_el3, %0\n msr ttbr0_el3, %1\n isb\n tlbi alle3\n dsb sy\n isb"
                     :
                     : "r"(g_bsp_tcr), "r"(g_bsp_ttbr));
}

/* Xil_SetTlbAttributes of the instances (multi.sh redirects it): the BSP function only knows its own table;
 * a block above it is already mapped as the runtime wants its DDR zones (hi_map). */
void mi_settlb(UINTPTR addr, u64 attrib) {
    if (((uint64_t)addr >> MI_BSP_MAP_BITS) == 0)
        Xil_SetTlbAttributes(addr, attrib);
}

/* all running instances continue together from here */
static volatile int g_waiting[MI_N];
static volatile unsigned g_gen, g_gen_lk;
static void barrier(int me) {
    const unsigned gen = g_gen;
    g_waiting[me] = 1;
    publish();
    while (g_gen == gen) {
        while (__atomic_exchange_n(&g_gen_lk, 1U, __ATOMIC_ACQUIRE))
            ;
        int all = g_gen == gen;
        for (int k = 0; k < MI_N && all; k++)
            if (g_i[k].alive && !g_waiting[k])
                all = 0;
        if (all) {
            for (int k = 0; k < MI_N; k++)
                g_waiting[k] = 0;
            g_gen = gen + 1;
        }
        __atomic_store_n(&g_gen_lk, 0U, __ATOMIC_RELEASE);
        if (!all)
            waiting(me);
    }
}
/* hook of the instances' program: site 0 a pass starts, 1 a checked member is done, 2 the timed window of a
 * pass is over. All of them are outside the program's timed windows. */
void multi_sync(int site) {
    const int me = me_inst();
    if (me < 0)
        return;
    inst_t *in = &g_i[me];
    g_hot[me].progress = now();
    g_prep[me].writing = 0; /* host work follows */
    if (site == 2) {
        if (in->npass0 >= 1 && in->npass0 <= MI_NPASS)
            in->pass_t[in->npass0 - 1][1] = now();
#if MI_SERVE
        sv_pass_end(me);
#endif
        return;
    }
    const int pass = site == 0 ? in->npass0++ : in->npass0 - 1;
    if (!MI_ALONE && !(MI_HAS_OFFSETS && site == 0 && pass > MI_CHECKED) && !(MI_SERVE && pass >= MI_CHECKED))
        barrier(me);
    if (!MI_ALONE && MI_HAS_OFFSETS && site == 0 && pass == MI_CHECKED) { /* the offset, from the common start */
        const XTime t0 = now(), gap = (XTime)((double)g_offset_us[me] * 1e-6 * COUNTS_PER_SECOND);
        while (now() - t0 < gap)
            ;
    }
    g_hot[me].progress = now();
    if (site == 0 && pass < MI_NPASS)
        in->pass_t[pass][0] = now();
}

static void exception_handler(void *data) {
    const int me = me_inst();
    uint64_t esr, elr, far;
    __asm__ volatile("mrs %0, esr_el3" : "=r"(esr));
    __asm__ volatile("mrs %0, elr_el3" : "=r"(elr));
    __asm__ volatile("mrs %0, far_el3" : "=r"(far));
    (void)data;
    if (me >= 0) {
        g_i[me].exc[0] = esr, g_i[me].exc[1] = elr, g_i[me].exc[2] = far;
        inst_done(me, -3000);
    }
    char b[160];
    snprintf(b, sizeof b, "\nMULTI FAIL: exception in the launcher (instance %d, esr 0x%llx elr 0x%llx far 0x%llx)\n",
             me, (unsigned long long)esr, (unsigned long long)elr, (unsigned long long)far);
    raw_puts(b);
    hi_unmap();
    _exit(1); /* back to the supervisor: a core that spins here stays busy until the board is re-booted */
}

static void inst_entry(void) {
    const int me = me_inst();
    /* The instances come up one after the other: an instance starts when the ones before it have initialised
     * their partitions. Only one instance at a time is in its start-up (host-side scratch memory, see README.md),
     * and nobody but the initialising instance touches the array until all partitions are initialised. */
    for (int k = 0; MI_N > 1 && !MI_ALONE && k < me; k++)
        while (g_i[k].alive && !g_i[k].init_t)
            waiting(me);
    XTime_GetTime(&g_i[me].t0);
    g_hot[me].progress = now();
    inst_done(me, g_main[me]());
}
static void inst_make(int k) {
    memset(&g_i[k].ctx, 0, sizeof g_i[k].ctx);
    g_i[k].ctx.r[11] = (uint64_t)(uintptr_t)inst_entry;                            /* x30 */
    g_i[k].ctx.r[12] = (uint64_t)(uintptr_t)(g_stack[k] + MI_STACK - 64) & ~15ULL; /* sp */
    g_hot[k].progress = now();
    g_i[k].alive = 1;
}
static void core_fn(void *arg) { /* a helper core: instance k on its own stack */
    const int k = (int)(intptr_t)arg;
    g_i[k].core_id = smp_core_id();
    mi_ctx_switch(&g_i[k].home, &g_i[k].ctx);
    g_i[k].core_done = 1;
    publish();
    hi_unmap();
}

/* every running instance at once: the first one on the application core, instance k on helper core slot k - 1 */
static void run_concurrent(void) {
    int first = -1;
    for (int k = MI_N - 1; k >= 0; k--)
        if ((MI_RUN >> k) & 1) {
            inst_make(k);
            first = k;
        }
    publish();
    for (int k = MI_N - 1; k > first; k--)
        if ((MI_RUN >> k) & 1) {
            g_i[k].smp_rc = smp_start(k - 1, core_fn, (void *)(intptr_t)k);
            if (g_i[k].smp_rc) { /* no core: the others must not wait for this instance */
                g_i[k].alive = 0, g_i[k].rc = -2000;
                g_abort = 1;
            }
        }
    g_i[first].core_id = smp_core_id();
    mi_ctx_switch(&g_i[first].home, &g_i[first].ctx);
    for (int k = first + 1; k < MI_N; k++)
        if (((MI_RUN >> k) & 1) && !g_i[k].smp_rc) {
            while (!g_i[k].core_done)
                ;
            g_i[k].smp_rc = 100 * smp_join(k - 1);
        }
}

static int report(XTime t_end) {
    int bad = 0;
    for (int k = 0; k < MI_N; k++) {
        inst_t *in = &g_i[k];
        if (!((MI_RUN >> k) & 1))
            continue;
        if (in->len)
            emit(k, "\n", 1);
        for (int o = 0; o < in->olen; o += (int)strlen(g_obuf[k] + o) + 1)
            printf("[i%d] %s\n", k, g_obuf[k] + o);
        printf("MULTI INST %d: rc %d, ran %.1f .. %.1f ms, core id %d (start rc %d), %lu DMA polls, "
               "partition initialised at %.1f ms, %lu NPI writes, %lu NPI conflicts\n",
               k, in->rc, us_since(in->t0, g_start) / 1e3, us_since(in->t1, g_start) / 1e3, in->core_id, in->smp_rc,
               g_hot[k].polls, us_since(in->init_t, g_start) / 1e3, in->npi_writes, in->npi_conflicts);
        for (int p = 0; p < in->npass0 && p < MI_NPASS; p++)
            printf("MULTI PASS inst %d pass %d: %.0f .. %.0f us\n", k, p, us_since(in->pass_t[p][0], g_start),
                   us_since(in->pass_t[p][1], g_start));
        if (in->exc[1])
            printf("MULTI EXCEPTION inst %d: esr 0x%lx elr 0x%lx far 0x%lx\n", k, (unsigned long)in->exc[0],
                   (unsigned long)in->exc[1], (unsigned long)in->exc[2]);
        bad += in->rc != 0 || in->npi_conflicts != 0;
    }
    const struct mallinfo mi = mallinfo();
    printf("MULTI HEAP: %.1f MB taken from the system (high-water mark of all instances)\n",
           (double)(unsigned)mi.arena / 1048576.0);
#if MI_SERVE
    sv_report();
#endif
    if (g_fired >= 0)
        printf("MULTI WATCHDOG fired: instance %d made no progress for %d s\n", g_fired, MI_WATCHDOG_S);
    printf("MULTI %s: %d instance(s), wall %.1f ms\n", bad ? "FAIL" : "DONE", MI_NRUN, us_since(t_end, g_start) / 1e3);
    return bad;
}

int main(void) {
    printf("MULTI CFG instances %d of %d, run mask 0x%x, mode %s, batch %d, passes %d, zone 0x%llx + k * 0x%llx, "
           "watchdog %d s\n",
           MI_NRUN, MI_N, (unsigned)MI_RUN,
           MI_ALONE         ? "alone"
           : MI_SERVE       ? "serve"
           : MI_HAS_OFFSETS ? "offset"
                            : "together",
           MI_BATCH, MI_NPASS, (unsigned long long)MI_ZONE(0), (unsigned long long)MI_ZONE_SIZE, MI_WATCHDOG_S);
#if defined(MI_ZONES) || defined(MI_WZONES)
    printf("MULTI ZONES:");
    for (int k = 0; k < MI_NSPAN; k++)
        printf("%s 0x%llx", k == MI_N ? ", weights" : "", (unsigned long long)MI_SPAN_BASE(k));
    printf(" (%d region(s) above the BSP map, mapped here)\n", hi_map());
#endif
    printf("MULTI OFFSETS us:");
    for (int k = 0; k < MI_N; k++)
        printf(" %u", (unsigned)g_offset_us[k]);
    printf("\n");
    Xil_ExceptionRegisterHandler(XIL_EXCEPTION_ID_SYNC_INT, exception_handler, (void *)0);
    Xil_ExceptionRegisterHandler(XIL_EXCEPTION_ID_SERROR_ABORT_INT, exception_handler, (void *)1);
    g_start = now();
    if (MI_ALONE) {
        for (int k = 0; k < MI_N; k++)
            if ((MI_RUN >> k) & 1) {
                inst_make(k);
                g_i[k].core_id = smp_core_id();
                mi_ctx_switch(&g_i[k].home, &g_i[k].ctx);
            }
    } else {
        run_concurrent();
    }
    const int bad = report(now());
    hi_unmap();
    return bad;
}
