/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * P2 host: load the conv-tile probe, print cycles per output byte for the
 * sequential and software-pipelined tile loop and the core's correctness counts.
 ******************************************************************************/
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include "p2_desc.h"
#include <stdio.h>

extern unsigned char _binary_kernel_p2_start[];

int main() {
    printf("=== P2: conv tile + epilogue, sequential vs software-pipelined ===\n");
    XAie_DevInst *dev = __Runtime_init_mesh_partition(0, EF_PART_START_COL, EF_PART_NUM_COLS);
    XAie_LocType tiles[16];
    for (int r = 0; r < EF_MESH_ROWS; r++)
        for (int c = 0; c < EF_MESH_COLS; c++)
            tiles[r * 4 + c] = XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), (uint8_t)(EF_FIRST_ROW + r));
    __Runtime_set_kernel_elf(_binary_kernel_p2_start);
    struct_kernel_group kg = __Runtime_load_kernel_group_nt(dev, tiles, 16);
    __Runtime_launch_kernel_group(dev, kg);
    const uint32_t base = P2_RES_ADDR - 0x70000u;
    u32 w = 0;
    for (long i = 0; i < 20000000L && w != P2_MAGIC; i++)
        XAie_DataMemRdWord(dev, tiles[0], base, &w);
    if (w != P2_MAGIC) {
        printf("P2 FAIL: no magic (0x%08x)\n", (unsigned)w);
        return 1;
    }
    int32_t res[128];
    for (int i = 0; i < 128; i++)
        XAie_DataMemRdWord(dev, tiles[0], base + 4 * i, (u32 *)&res[i]);
    const double outb = P2_NPAIR * 256.0, macs = P2_NPAIR * 256.0 * P2_CQ * 8;
    const char *const nm[8] = {"sequential (engine)", "software-pipelined", "MAC + requantize only", "LUT only",
                               "hand-interleaved",    "MACs only",          "requantize only",       "MAC j || requant j-1"};
    for (int v = 0; v < 4; v++)
        printf("P2 %-22s %7d cycles: %.3f cycles/output byte, MAC util %.1f%% of 512/cycle%s\n", nm[v], res[1 + v],
               res[1 + v] / outb, v == 3 || v == 6 ? 0.0 : 100.0 * macs / 512 / res[1 + v],
               v < 2 ? (res[9 + v] ? "  BAD" : "  exact") : v == 4 ? (res[11] ? "  BAD" : "  exact") : "");
    { // host reference of tile 0 (same formulas as the kernel's check)
        int8_t A[P2_CQ * 128], Bw[P2_CQ * 128];
        for (int i = 0; i < P2_CQ * 128; i++) {
            A[i] = (int8_t)((i * 37 + (i >> 7)) % 23 - 11);
            Bw[i] = (int8_t)((i * 53 + 5) % 19 - 9);
        }
        const int8_t *got = (const int8_t *)(res + 64);
        int shown = 0, nb = 0;
        for (int cb = 0; cb < 2; cb++)
            for (int px = 0; px < 16; px++)
                for (int c = 0; c < 8; c++) {
                    const int co = cb * 8 + c;
                    long long acc = 1000 * co - 5000;
                    for (int kc = 0; kc < P2_CQ; kc++)
                        for (int k = 0; k < 8; k++)
                            acc += (long long)A[kc * 128 + (px >> 3) * 64 + (px & 7) * 8 + k] * Bw[kc * 128 + cb * 64 + k * 8 + c];
                    long long p = (acc * (9000 + 611 * co) + (1LL << (P2_S - 1))) >> P2_S;
                    p = p < -128 ? -128 : p > 127 ? 127 : p;
                    const int8_t want = (int8_t)((p * 29 + 7) ^ (p >> 3));
                    const int i = cb * 128 + px * 8 + c;
                    if (got[i] != want) {
                        nb++;
                        if (shown++ < 6)
                            printf("  tile0 cb %d px %d co %d: got %d want %d (p %lld, acc %lld)\n", cb, px, c, got[i], want,
                                   p, acc);
                    }
                }
        printf("P2 tile 0 vs host reference: %d of 256 differ\n", nb);
    }
    printf("P2 %-22s %7d cycles: %.3f cycles/output byte (MACs || then requantize+LUT fused), %s\n",
           "loop fission", res[32], res[32] / outb, res[33] ? "BAD" : "exact");
    printf("P2 bad: sequential %d, pipelined %d, hand-interleaved %d\n", res[9], res[10], res[11]);
    printf("P2 %s\n", res[9] || res[10] || res[11] || res[33] ? "FAIL" : "PASS");
    return res[9] || res[10] || res[11] || res[33];
}
