/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* Host unit test of the per-partition route state of the launch path (aie_runtime.c, rt_route_ctx): with launch
 * tapes on, the route a partition's switches hold is kept while the A78 drives another partition -- also when the
 * other partition's device is CREATED in between (__Runtime_route_note_partition_new: the set-up of a new partition
 * forgets the active state; before the fix the partition driven last lost its state and its next launch ran the
 * init's unroute over a member's route: a transit region's capture master stayed armed, board logs r1_a1base,
 * t1_a3g3s2). No array access is made: the route functions only count their calls. */
#include <cstdio>

struct XAie_DevInst;
extern "C++" {
void __Runtime_tape_enable(int on);
void __Runtime_switch_routing(XAie_DevInst *dev, void (*route)(XAie_DevInst *), void (*unroute)(XAie_DevInst *),
                              void (*init_unroute)(XAie_DevInst *));
void __Runtime_route_note_partition_new(void);
}

/* (aie_runtime_xaie_seq.c is not linked: the register shadow has nothing to forget here) */
extern "C" void rt_seq_shadow_forget(void) {}

static int g_fail, g_cases;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        g_cases++;                                                                                                     \
        if (!(c)) {                                                                                                    \
            g_fail++;                                                                                                  \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                                        \
        }                                                                                                              \
    } while (0)

static int n_init, n_r[4], n_u[4];
static void init_unroute(XAie_DevInst *) { n_init++; }
static void r0(XAie_DevInst *) { n_r[0]++; }
static void u0(XAie_DevInst *) { n_u[0]++; }
static void r1(XAie_DevInst *) { n_r[1]++; }
static void u1(XAie_DevInst *) { n_u[1]++; }
static void r2(XAie_DevInst *) { n_r[2]++; }
static void u2(XAie_DevInst *) { n_u[2]++; }
static void r3(XAie_DevInst *) { n_r[3]++; }
static void u3(XAie_DevInst *) { n_u[3]++; }

int main() {
    XAie_DevInst *a = (XAie_DevInst *)0x1000, *b = (XAie_DevInst *)0x2000;
    __Runtime_tape_enable(1);
    /* partition a: first launch (the init's unroute, then the member's route), a member switch */
    __Runtime_switch_routing(a, r0, u0, init_unroute);
    CHECK(n_init == 1 && n_r[0] == 1);
    __Runtime_switch_routing(a, r1, u1, init_unroute);
    CHECK(n_init == 1 && n_u[0] == 1 && n_r[1] == 1);
    /* the device of partition b is created now (its first launch is its warm launch): a keeps its state */
    __Runtime_route_note_partition_new();
    __Runtime_switch_routing(b, r2, u2, init_unroute);
    CHECK(n_init == 2 && n_r[2] == 1 && n_u[1] == 0); /* (b is new: the init's unroute; a's member is not unrouted) */
    /* back on a: the switch goes on from a's last member -- ITS unroute, not the init's */
    __Runtime_switch_routing(a, r0, u0, init_unroute);
    CHECK(n_init == 2 && n_u[1] == 1 && n_r[0] == 2);
    /* the same member again: nothing to do; b again: from its member */
    __Runtime_switch_routing(a, r0, u0, init_unroute);
    CHECK(n_r[0] == 2 && n_u[0] == 1);
    __Runtime_switch_routing(b, r3, u3, init_unroute);
    CHECK(n_init == 2 && n_u[2] == 1 && n_r[3] == 1);
    printf("ROUTE_CTX_TEST cases=%d failed=%d %s\n", g_cases, g_fail, g_fail ? "FAIL" : "ok");
    return g_fail != 0;
}
