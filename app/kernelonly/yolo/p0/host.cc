/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * P0 host: load the probe kernel on the 16 cores, wait for its magic, read the
 * results of core (0,0) over MMIO and check them against C reference math.
 ******************************************************************************/
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include "p0_desc.h"
#include <stdio.h>
#include <string.h>

extern unsigned char _binary_kernel_p0_start[];

static inline int8_t lut_val(int k) { return (int8_t)((k * 29 + 7) ^ (k >> 3)); }
static inline int32_t x_val(int i) { return (int32_t)((uint32_t)i * 2654435761u) >> 6; }
static inline int16_t m_val(int i) { return (int16_t)((i * 977 + 13) & 0x7FFF); }
static int8_t sat8(long long v) { return (int8_t)(v < -128 ? -128 : v > 127 ? 127 : v); }
static long long rsr(long long t, int s) { return (t + (1LL << (s - 1))) >> s; }

int main() {
    printf("=== P0: YOLO engine on-core probe ===\n");
    XAie_DevInst *dev = __Runtime_init_mesh_partition(0, EF_PART_START_COL, EF_PART_NUM_COLS);
    XAie_LocType tiles[16];
    for (int r = 0; r < EF_MESH_ROWS; r++)
        for (int c = 0; c < EF_MESH_COLS; c++)
            tiles[r * 4 + c] = XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), (uint8_t)(EF_FIRST_ROW + r));
    __Runtime_set_kernel_elf(_binary_kernel_p0_start);
    struct_kernel_group kg = __Runtime_load_kernel_group_nt(dev, tiles, 16);
    __Runtime_launch_kernel_group(dev, kg);
    const uint32_t base = P0_RES_ADDR - 0x70000u;
    u32 w = 0;
    for (long i = 0; i < 20000000L && w != P0_MAGIC; i++)
        XAie_DataMemRdWord(dev, tiles[0], base, &w);
    if (w != P0_MAGIC) {
        printf("P0 FAIL: no magic (0x%08x)\n", (unsigned)w);
        return 1;
    }
    static int32_t res[P0_RES_WORDS];
    for (int i = 0; i < P0_RES_WORDS; i++)
        XAie_DataMemRdWord(dev, tiles[0], base + 4 * i, (u32 *)&res[i]);
    int bad = 0;
    const int8_t *lut = (const int8_t *)(res + P0_R_LUT);
    for (int k = 0; k < 256; k++)
        if (lut[k] != lut_val(k - 128) && bad++ < 6)
            printf("  LUT key %d: got %d want %d\n", k - 128, lut[k], lut_val(k - 128));
    printf("P0 LUTDUMP");
    for (int k = 0; k < 256; k++)
        printf(" %d", lut[k]);
    printf("\n");
    printf("P0 T1 LUT: %s, %.2f cycles per 32-lane lookup\n", bad ? "FAIL" : "PASS", res[P0_R_CYC_LUT] / 256.0);
    int bad2 = 0;
    const int shifts[P0_NSHIFT] = P0_SHIFTS;
    const int8_t *srs = (const int8_t *)(res + P0_R_SRS);
    for (int si = 0; si < P0_NSHIFT; si++)
        for (int i = 0; i < 64; i++) {
            const long long t = (long long)x_val(i + si * 64) * m_val(i + si * 64);
            const int8_t want = sat8(rsr(t, shifts[si]));
            const int8_t got = srs[si * 64 + i];
            if (got != want && bad2++ < 8)
                printf("  SRS shift %d lane %d: t=%lld got %d want %d (floor %lld)\n", shifts[si], i, t, got, want,
                       t >> shifts[si]);
        }
    printf("P0 T2 SRS positive_inf: %s\n", bad2 ? "FAIL" : "PASS");
    int bad3 = 0;
    const int8_t *add = (const int8_t *)(res + P0_R_ADD);
    for (int b = 0; b < 2; b++)
        for (int i = 0; i < 32; i++) {
            const long long v = (int8_t)(i * 37 + b * 11), a = (int8_t)(i * 53 - b * 7);
            const int8_t want = sat8(rsr(P0_ADD_C + v * P0_ADD_AV + a * P0_ADD_AA, P0_ADD_SH));
            if (add[b * 32 + i] != want && bad3++ < 4)
                printf("  ADD lane %d: got %d want %d\n", b * 32 + i, add[b * 32 + i], want);
        }
    printf("P0 T3 ADD epilogue: %s\n", bad3 ? "FAIL" : "PASS");
    int bad5 = 0;
    const int8_t *epi = (const int8_t *)(res + P0_R_EPI);
    for (int i = 0; i < 64; i++) {
        const long long x = x_val(i + 999) >> 8, t = x * m_val(777 + (i & 31));
        const int8_t want = sat8(rsr(t, 24));
        if (epi[i] != want && bad5++ < 6)
            printf("  EPI lane %d: x=%lld (core %d) got %d want %d\n", i, x, res[P0_R_EPIX + i], epi[i], want);
    }
    printf("P0 T5 runtime-shift epilogue: %s\n", bad5 ? "FAIL" : "PASS");
    bad += bad5;
    { // T6: mmul<8,8,8> C[m][n] = bias + sum_k A0[m][k] B0[k][n] + A1 B1
        int bad6 = 0;
        for (int m = 0; m < 8; m++)
            for (int n = 0; n < 8; n++) {
                long long want = (m * 8 + n) * 1000 - 7;
                for (int k = 0; k < 8; k++) {
                    want += (long long)(int8_t)((m * 8 + k) * 3 - 70) * (int8_t)((k * 8 + n) * 7 - 33);
                    want += (long long)(int8_t)((m * 8 + k) * 5 + 9) * (int8_t)(100 - (k * 8 + n) * 2);
                }
                if (res[P0_R_MM + m * 8 + n] != want && bad6++ < 6)
                    printf("  MM C[%d][%d]: got %d want %lld\n", m, n, res[P0_R_MM + m * 8 + n], want);
            }
        if (bad6) { // which lane holds what: print the got matrix
            printf("  MM got:");
            for (int i = 0; i < 64; i++)
                printf(" %d", res[P0_R_MM + i]);
            printf("\n");
        }
        printf("P0 T6 mmul<8,8,8> bias+mac layout: %s\n", bad6 ? "FAIL" : "PASS");
        bad += bad6;
    }
    const int kbs[P0_NKB] = P0_KBS;
    for (int i = 0; i < P0_NKB; i++) {
        const int kb = kbs[i];
        // MACs per rep: 1x1: 16 px x 16 co x kb*8; 3x3s1: 16 px x 16 co x 9 kb*8; 3x3s2: 8 px x 16 co x 9 kb*8
        const double m1 = 16.0 * 16 * kb * 8 * P0_REPS, m3 = 16.0 * 16 * 9 * kb * 8 * P0_REPS, m2 = m3 / 2;
        printf("P0 T4 kb %2d: 1x1 %.1f%%  3x3s1 %.1f%%  3x3s2 %.1f%% of 256 MAC/cycle (cycles %d %d %d)\n", kb,
               100 * m1 / 256 / res[P0_R_CYC + i * 3], 100 * m3 / 256 / res[P0_R_CYC + i * 3 + 1],
               100 * m2 / 256 / res[P0_R_CYC + i * 3 + 2], res[P0_R_CYC + i * 3], res[P0_R_CYC + i * 3 + 1],
               res[P0_R_CYC + i * 3 + 2]);
    }
    const int ok = !bad && !bad2 && !bad3;
    printf("P0 %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
