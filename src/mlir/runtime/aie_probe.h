/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Probes of a program's launches (dfschedule.probe, gap H9): the compiler prints a table of the probes the
// program's IR holds and one call per probe point in the launch entries (pass/program/programemit.cpp); this header
// keeps the counts and prints the report. Header-only: included by the generated host only when the program has a
// probe, so a program without one compiles exactly as before.
//
//   timer    aie_probe_begin / aie_probe_end around a launch step: passes, total / mean / min / max microseconds
//   counter  aie_probe_count before a launch step: passes
//   trace    aie_probe_trace before a launch step: one line per pass with its time stamp
//
// Report (fixed format, one line per probe), at exit or when the host calls __aie_probes_report():
//   [probe] @<op> at <step> timer: n=<passes> total_us=<t> mean_us=<t> min_us=<t> max_us=<t>
//   [probe] @<op> at <step> counter: n=<passes>
//   [probe] @<op> at <step> trace: n=<passes>
// Trace line: [probe] @<op> at <step> trace: pass=<i> t_us=<time stamp>
// Clock: CNTVCT_EL0 / CNTFRQ_EL0 on aarch64 (bare metal and Linux), CLOCK_MONOTONIC elsewhere.

#ifndef AIE_PROBE_H
#define AIE_PROBE_H

#include <stdint.h>
#include <stdio.h>
#if !defined(__aarch64__)
#include <time.h>
#endif

enum { AIE_PROBE_TIMER = 0, AIE_PROBE_COUNTER = 1, AIE_PROBE_TRACE = 2 };

typedef struct {
    const char *op, *at;
    int kind;
    uint64_t n, total_ns, min_ns, max_ns, t0_ns;
} aie_probe;

#define AIE_PROBE(op, at, kind) {op, at, kind, 0, 0, UINT64_MAX, 0, 0}

static inline uint64_t aie_probe_now_ns(void) {
#if defined(__aarch64__)
    uint64_t v, f;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    if (f == 0)
        f = 100000000ULL;
    return (uint64_t)(((unsigned __int128)v * 1000000000ULL) / f);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

static inline void aie_probe_begin(aie_probe *p) { p->t0_ns = aie_probe_now_ns(); }
static inline void aie_probe_end(aie_probe *p) {
    const uint64_t d = aie_probe_now_ns() - p->t0_ns;
    p->n++;
    p->total_ns += d;
    if (d < p->min_ns)
        p->min_ns = d;
    if (d > p->max_ns)
        p->max_ns = d;
}
static inline void aie_probe_count(aie_probe *p) { p->n++; }
static inline void aie_probe_trace(aie_probe *p) {
    printf("[probe] %s at %s trace: pass=%llu t_us=%.3f\n", p->op, p->at, (unsigned long long)p->n,
           (double)aie_probe_now_ns() / 1000.0);
    p->n++;
}

static inline void aie_probe_report(const aie_probe *tab, int count) {
    for (int i = 0; i < count; i++) {
        const aie_probe *p = &tab[i];
        if (p->kind == AIE_PROBE_TIMER)
            printf("[probe] %s at %s timer: n=%llu total_us=%.3f mean_us=%.3f min_us=%.3f max_us=%.3f\n", p->op, p->at,
                   (unsigned long long)p->n, p->total_ns / 1000.0, p->n ? p->total_ns / 1000.0 / p->n : 0.0,
                   p->n ? p->min_ns / 1000.0 : 0.0, p->max_ns / 1000.0);
        else
            printf("[probe] %s at %s %s: n=%llu\n", p->op, p->at, p->kind == AIE_PROBE_COUNTER ? "counter" : "trace",
                   (unsigned long long)p->n);
    }
    fflush(stdout);
}

#endif // AIE_PROBE_H
