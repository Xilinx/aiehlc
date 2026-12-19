/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* Can the app wake A78 core 2, run C + NEON there coherently with core 1, and stop it again? */
#include <stdio.h>
#include <string.h>

#include "smp_core.h"
#include "xiltimer.h"

static volatile long g_count;
static volatile int g_go, g_quit, g_core;
static float g_in[4096], g_out[4096];

static void worker(void *arg) {
    (void)arg;
    g_core = smp_core_id();
    while (!g_quit) {
        if (g_go) {
            for (int i = 0; i < 4096; i++) // vectorizes: FP/SIMD must be untrapped
                g_out[i] = g_in[i] * 2.0f + 1.0f;
            __asm__ volatile("dmb ish" ::: "memory");
            g_go = 0;
        }
        g_count = g_count + 1;
    }
}

static char g_res[8][160]; // printed at the end: the PLM's console lines interleave with ours
int main() {
    printf("=== smptest: app on core %d ===\n", smp_core_id());
    for (int i = 0; i < 4096; i++)
        g_in[i] = (float)i;
#ifndef SMP_NCORE
#define SMP_NCORE 2
#endif
    for (int core = 0; core < SMP_NCORE; core++) {
        g_count = 0, g_quit = 0, g_core = -1;
        const int rc = smp_start(core, worker, 0);
        snprintf(g_res[core], sizeof g_res[core], "SMP core %d start rc %d", core, rc);
        if (rc)
            continue;
        long c0 = g_count;
        XTime t0, t1;
        XTime_GetTime(&t0);
        do
            XTime_GetTime(&t1);
        while (t1 - t0 < COUNTS_PER_SECOND / 100);
        long c1 = g_count;
        memset(g_out, 0, sizeof g_out);
        __asm__ volatile("dmb ish" ::: "memory"); // the zeros before the go
        g_go = 1;
        while (g_go)
            ;
        __asm__ volatile("dmb ish" ::: "memory");
        int ok = 1;
        for (int i = 0; i < 4096; i++)
            ok &= g_out[i] == (float)i * 2.0f + 1.0f;
        g_quit = 1;
        const int jr = smp_join(core);
        // and again within this app: released from the park, no PLM
        g_quit = 0, g_core = -1;
        const int rc2 = smp_start(core, worker, 0);
        const long c2 = g_count;
        XTime_GetTime(&t0);
        do
            XTime_GetTime(&t1);
        while (t1 - t0 < COUNTS_PER_SECOND / 100);
        const long moved2 = g_count - c2;
        g_quit = 1;
        const int jr2 = smp_join(core);
        snprintf(g_res[core], sizeof g_res[core],
                 "SMP core %d: id %d, %ld iterations / 10 ms, NEON job %s, parked rc %d | restart rc %d, %ld "
                 "iterations, parked again rc %d",
                 core, g_core, c1 - c0, ok ? "OK" : "WRONG", jr, rc2, moved2, jr2);
    }
    for (int core = 0; core < 8; core++)
        printf("%s\n", g_res[core]);
    printf("SMP TEST DONE\n");
    return 0;
}
