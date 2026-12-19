/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* Host unit test of the kept-operand bookkeeping of the launch path (aie_runtime.c, "kept operands across member
 * switches", compiler fact AIEHLC_PLAN_KEEP): which launch of a member after a member switch loads its weights
 * from DDR and which finds them in its MemTiles -- group-major launch order of a segment, a member outside the
 * kept positions, two partitions, the start of a tape pass, the run-time switch. No array access is made. */
#include <cstdio>

struct XAie_DevInst;
extern "C++" {
void __Runtime_plan_keep(XAie_DevInst *dev, int pos, int t0, int t1);
void __Runtime_plan_keep_enable(int on);
void __Runtime_plan_keep_stats(unsigned *hits, unsigned *loads);
int __Runtime_plan_keep_probe(int what);
}

static int g_fail, g_cases;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        g_cases++;                                                                                                     \
        if (!(c)) {                                                                                                    \
            g_fail++;                                                                                                  \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                                        \
        }                                                                                                              \
    } while (0)

/* one launch group of the member at `pos`: returns 1 when it loads its kept operands from DDR */
static int group(XAie_DevInst *dev, int pos, int t0, int t1) {
    __Runtime_plan_keep(dev, pos, t0, t1);
    const int hit = __Runtime_plan_keep_probe(0);
    if (!hit && t0 >= 0)
        (void)__Runtime_plan_keep_probe(1); /* the host function's __Runtime_startio_first */
    return !hit;
}

int main() {
    XAie_DevInst *a = (XAie_DevInst *)0x1000, *b = (XAie_DevInst *)0x2000;
    /* a segment of three members at positions 5..7, group-major, four groups: one load each */
    int loads = 0;
    for (int g = 0; g < 4; g++)
        for (int p = 5; p <= 7; p++)
            loads += group(a, p, 5, 7);
    CHECK(loads == 3);
    /* a member without a fact inside the positions leaves them in place; it is never a hit itself */
    CHECK(group(a, 6, -1, -1) == 1 && group(a, 5, 5, 7) == 0 && group(a, 7, 5, 7) == 0);
    /* a member outside the positions (the next segment, the next tick's first member): every entry loads again */
    CHECK(group(a, 8, 8, 9) == 1 && group(a, 5, 5, 7) == 1 && group(a, 6, 5, 7) == 1 && group(a, 7, 5, 7) == 1);
    CHECK(group(a, 8, 8, 9) == 1); /* ... and position 5..7 ran since position 8 loaded */
    /* the same member twice in a row: in place */
    CHECK(group(a, 8, 8, 9) == 0);
    /* another partition does not touch this one's MemTiles */
    CHECK(group(a, 5, 5, 7) == 1 && group(b, 40, 40, 41) == 1 && group(b, 2, -1, -1) == 1 && group(a, 5, 5, 7) == 0);
    CHECK(group(b, 40, 40, 41) == 1); /* (position 2 of its own partition is outside 40..41) */
    /* the start of a tape pass: everything loads once more, then is in place again */
    CHECK(group(a, 6, 5, 7) == 1 && group(a, 5, 5, 7) == 0);
    (void)__Runtime_plan_keep_probe(2);
    CHECK(group(a, 5, 5, 7) == 1 && group(a, 6, 5, 7) == 1 && group(a, 5, 5, 7) == 0 && group(a, 6, 5, 7) == 0);
    /* the run-time switch: off, every switch loads; on again, the entries are as the loads left them */
    __Runtime_plan_keep_enable(0);
    CHECK(group(a, 5, 5, 7) == 1 && group(a, 6, 5, 7) == 1);
    __Runtime_plan_keep_enable(1);
    CHECK(group(a, 5, 5, 7) == 0);
    /* a position the table does not hold: loads every time, no crash */
    CHECK(group(a, 5000, 5000, 5001) == 1 && group(a, 5000, 5000, 5001) == 1);
    unsigned hits = 0, ld = 0;
    __Runtime_plan_keep_stats(&hits, &ld);
    CHECK(hits > 0 && ld > 0);
    printf("PLAN_KEEP_TEST cases=%d failed=%d %s\n", g_cases, g_fail, g_fail ? "FAIL" : "ok");
    return g_fail ? 1 : 0;
}
