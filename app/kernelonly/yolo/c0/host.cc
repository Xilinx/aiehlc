/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * C0 host: cascade west -> east along mesh row 0 (cores rel cols 1..4, row 3),
 * check core 3's sum of the four cores' mmul results, report cycles per tile.
 ******************************************************************************/
#include "aie_runtime.h"
#include "engine_fabric.h"
#include <stdio.h>

extern unsigned char _binary_kernel_c0_start[];

int main() {
    printf("=== C0: cascade probe ===\n");
    XAie_DevInst *dev = __Runtime_init_mesh_partition(0, EF_PART_START_COL, EF_PART_NUM_COLS);
    XAie_LocType t[4];
    for (int c = 0; c < 4; c++) {
        t[c] = XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), EF_FIRST_ROW);
        XAie_CoreConfigAccumulatorControl(dev, t[c], WEST, EAST);
    }
    __Runtime_set_kernel_elf(_binary_kernel_c0_start);
    struct_kernel_group kg = __Runtime_load_kernel_group_nt(dev, t, 4);
    __Runtime_launch_kernel_group(dev, kg);
    const uint32_t base = 0x7C000u - 0x70000u;
    u32 w = 0;
    for (long i = 0; i < 20000000L && w != 0x43304F4B; i++)
        XAie_DataMemRdWord(dev, t[3], base, &w);
    if (w != 0x43304F4B) {
        printf("C0 FAIL: no magic\n");
        return 1;
    }
    int bad = 0;
    for (int m = 0; m < 8; m++)
        for (int n = 0; n < 8; n++) {
            long long want = 0;
            for (int c = 0; c < 4; c++)
                for (int k = 0; k < 8; k++)
                    want += (long long)(int8_t)((m * 8 + k) * 3 + c) * (int8_t)((k * 8 + n) * 5 - c);
            u32 got;
            XAie_DataMemRdWord(dev, t[3], base + 4u * (64 + m * 8 + n), &got);
            if ((int32_t)got != want && bad++ < 4)
                printf("  C[%d][%d]: got %d want %lld\n", m, n, (int32_t)got, want);
        }
    u32 cyc;
    XAie_DataMemRdWord(dev, t[3], base + 4, &cyc);
    printf("C0 cascade sum: %s, %.1f cycles per 8x8 int32 tile through 4 cores\n", bad ? "FAIL" : "PASS", cyc / 256.0);
    return bad ? 1 : 0;
}
