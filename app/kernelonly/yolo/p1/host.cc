/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * P1 host: load the LUT probe, wait for its magic, print cycles/byte and the
 * core's own correctness count per variant.
 ******************************************************************************/
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include "p1_desc.h"
#include <stdio.h>

extern unsigned char _binary_kernel_p1_start[];

int main() {
    printf("=== P1: SiLU LUT throughput probe ===\n");
    XAie_DevInst *dev = __Runtime_init_mesh_partition(0, EF_PART_START_COL, EF_PART_NUM_COLS);
    XAie_LocType tiles[16];
    for (int r = 0; r < EF_MESH_ROWS; r++)
        for (int c = 0; c < EF_MESH_COLS; c++)
            tiles[r * 4 + c] = XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), (uint8_t)(EF_FIRST_ROW + r));
    __Runtime_set_kernel_elf(_binary_kernel_p1_start);
    struct_kernel_group kg = __Runtime_load_kernel_group_nt(dev, tiles, 16);
    __Runtime_launch_kernel_group(dev, kg);
    const uint32_t base = P1_RES_ADDR - 0x70000u;
    u32 w = 0;
    for (long i = 0; i < 20000000L && w != P1_MAGIC; i++)
        XAie_DataMemRdWord(dev, tiles[0], base, &w);
    if (w != P1_MAGIC) {
        printf("P1 FAIL: no magic (0x%08x)\n", (unsigned)w);
        return 1;
    }
    int32_t res[64];
    for (int i = 0; i < 64; i++)
        XAie_DataMemRdWord(dev, tiles[0], base + 4 * i, (u32 *)&res[i]);
    const int us[P1_NV] = {1, 2, 4, 8, 4, 2, 2};
    const char *const nm[P1_NV] = {"LUT  ", "LUT  ", "LUT  ", "LUT  ", "QSILU", "REQ  ", "REQ+Q"};
    int bad = 0;
    for (int v = 0; v < P1_NV; v++) {
        printf("P1 %s %d per trip: %.3f cycles/byte (%d cycles for %d B), %d bad\n", nm[v], us[v],
               (double)res[P1_R_CYC + v] / P1_BYTES, res[P1_R_CYC + v], P1_BYTES, res[P1_R_BAD + v]);
        bad += res[P1_R_BAD + v];
    }
    printf("P1 CO-ISSUE %d steps: MACs only %d cycles, LUT only %d cycles, both in one loop %d cycles "
           "(sum %d, max %d)\n", 256, res[40], res[41], res[42], res[40] + res[41],
           res[40] > res[41] ? res[40] : res[41]);
    printf("P1 %s\n", bad ? "FAIL" : "PASS");
    return bad ? 1 : 0;
}
