/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * One instance of the AIEDNN template kernel conv1d_maxmin (src/aiednn/engine/conv1d_maxmin.cc), self-checking on
 * the board (palmyra / VEK385, control plane on the spine column 2, mesh columns 3 ..):
 *   conv1d_maxmin<C1T_MR, C1T_MC, C1T_SC, C1T_FR>   default <2, 4, 32, 2>: 4 items x 128 output channels per launch
 * Random int8 activations and weights; every int32 max / min of every item and channel against the A78 reference
 * (bit-exact). Then C1T_REPS timed launches: AIE cycles per item from the records' cycle stamps, and MAC per cycle
 * per core against the 512 int8 MAC / cycle of mmul<8,8,8>.
 * Other shapes: --define C1T_MR=.. --define C1T_MC=.. (MC >= 16: the per-column gather) --define C1T_SC=16|32
 * --define C1T_FR=..; past 9 mesh columns also AIEHLC_PALMYRA_COLS=36.
 *
 * Build and run (repository root):
 *   source script/aiehlc.sh --aie-version 5 --runtime-source-file $PWD/src/aiednn/engine/conv1d_maxmin_test.cc
 *   python3 script/test/apppaltest.py -board <board> -host <farm host> --netload ./aout/main.elf
 * Expect "C1M PASS".
 ******************************************************************************/
#pragma output_tile_major
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma KERNELCONFIGOFFLOAD
#pragma control_plan_op_control_packet
#pragma CONTROL_PLAN_GROUP_REG_WRITE
#pragma control_plan_dedicated_shim
#pragma control_plan_shim_bd_ctrl
#pragma control_packet_mode(aot)
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xil_cache.h"
#ifndef C1T_MR
#define C1T_MR 2
#endif
#ifndef C1T_MC
#define C1T_MC 4
#endif
#ifndef C1T_SC
#define C1T_SC 32
#endif
#ifndef C1T_FR
#define C1T_FR 2
#endif
#ifndef C1T_REPS
#define C1T_REPS 10
#endif
#include "conv1d_maxmin.cc"
void __Runtime_ctrl_high_throughput_enable(int on); // aie_runtime.c (the control-packet path)
void __Runtime_ctrl_pmap_enable(int on);

#define C1T_ITEMS (C1T_MR * C1T_FR)
#define C1T_POS 512             /* output positions per item */
#define C1T_XPOS (C1T_POS + 8)  /* input positions held per item (the last round reads 4 past 512) */
#define C1T_CIN 256
#define C1T_COUT (C1T_MC * C1T_SC)
#define C1T_OB (C1T_SC * 8 + 32)

static void c1t_launch(int8_t *X, int8_t *W, int8_t *Y) {
    __Runtime_ctrl_high_throughput_enable(1); // the control-packet path
    __Runtime_ctrl_pmap_enable(0);
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({2, 2 + C1T_MC, 0, 6}, C1T_MR, C1T_MC); // column 2: the control spine
    conv1d_maxmin<C1T_MR, C1T_MC, C1T_SC, C1T_FR><<<mesh>>>(X, W, Y);
}

static uint32_t c1t_rng = 12345;
static int8_t c1t_rand8(void) {
    c1t_rng = c1t_rng * 1103515245u + 12345u;
    return (int8_t)((int)((c1t_rng >> 16) % 255) - 127);
}

int main() {
    // logical tensors: xs[item][position][channel], ws[o][tap][channel]
    int8_t *xs = (int8_t *)malloc((size_t)C1T_ITEMS * C1T_XPOS * C1T_CIN);
    int8_t *ws = (int8_t *)malloc((size_t)C1T_COUT * 5 * C1T_CIN);
    for (size_t i = 0; i < (size_t)C1T_ITEMS * C1T_XPOS * C1T_CIN; i++)
        xs[i] = c1t_rand8();
    for (size_t i = 0; i < (size_t)C1T_COUT * 5 * C1T_CIN; i++)
        ws[i] = c1t_rand8();
    const size_t xbytes = (size_t)C1T_ITEMS * 32 * C1M_RB, wbytes = (size_t)C1T_MC * C1T_SC * 1280;
    const size_t ybytes = (size_t)C1T_ITEMS * C1T_MC * C1T_OB;
    int8_t *X = (int8_t *)__Runtime_Alloc(xbytes), *W = (int8_t *)__Runtime_Alloc(wbytes);
    int8_t *Y = (int8_t *)__Runtime_Alloc(ybytes);
    // x: item i, round b, channel block cb, row r (24) x 8 channels = position b * 16 + r
    for (int i = 0; i < C1T_ITEMS; i++)
        for (int b = 0; b < 32; b++)
            for (int cb = 0; cb < 32; cb++)
                for (int r = 0; r < 24; r++)
                    for (int k = 0; k < 8; k++) {
                        const int p = b * 16 + r;
                        X[(((size_t)i * 32 + b) * 32 + cb) * 192 + r * 8 + k] =
                            p < C1T_XPOS ? xs[((size_t)i * C1T_XPOS + p) * C1T_CIN + cb * 8 + k] : 0;
                    }
    // w: slab s = output channels s * SC ..; tile (nb, cb, t)[k][n] = W[o][t][cb * 8 + k], o = s * SC + nb * 8 + n
    for (int s = 0; s < C1T_MC; s++)
        for (int nb = 0; nb < C1T_SC / 8; nb++)
            for (int cb = 0; cb < 32; cb++)
                for (int t = 0; t < 5; t++)
                    for (int k = 0; k < 8; k++)
                        for (int n = 0; n < 8; n++) {
                            const int o = s * C1T_SC + nb * 8 + n;
                            W[(size_t)s * C1T_SC * 1280 + ((nb * 32 + cb) * 5 + t) * 64 + k * 8 + n] =
                                ws[((size_t)o * 5 + t) * C1T_CIN + cb * 8 + k];
                        }
    Xil_DCacheFlushRange((UINTPTR)X, xbytes);
    Xil_DCacheFlushRange((UINTPTR)W, wbytes);
    memset(Y, 0, ybytes);
    Xil_DCacheFlushRange((UINTPTR)Y, ybytes);
    printf("=== conv1d_maxmin<%d, %d, %d, %d>: %d items x %d output channels, %d positions, k 5, %d input channels ===\n",
           C1T_MR, C1T_MC, C1T_SC, C1T_FR, C1T_ITEMS, C1T_COUT, C1T_POS, C1T_CIN);
    c1t_launch(X, W, Y);
    Xil_DCacheInvalidateRange((UINTPTR)Y, ybytes);
    long bad = 0, checked = 0;
    for (int i = 0; i < C1T_ITEMS; i++) {
        const int pm = i / C1T_FR, f = i % C1T_FR;
        for (int o = 0; o < C1T_COUT; o++) {
            const int pn = o / C1T_SC, oc = o % C1T_SC;
            int32_t mx = INT32_MIN, mn = INT32_MAX;
            for (int p = 0; p < C1T_POS; p++) {
                int32_t acc = 0;
                for (int t = 0; t < 5; t++) {
                    const int8_t *xr = xs + ((size_t)i * C1T_XPOS + p + t) * C1T_CIN;
                    const int8_t *wr = ws + ((size_t)o * 5 + t) * C1T_CIN;
                    for (int c = 0; c < C1T_CIN; c++)
                        acc += xr[c] * wr[c];
                }
                mx = acc > mx ? acc : mx;
                mn = acc < mn ? acc : mn;
            }
            const int32_t *rec =
                (const int32_t *)(Y + conv1d_maxmin_yoff(C1T_MR, C1T_MC, C1T_SC, C1T_FR, pm, f, pn));
            if (rec[oc] != mx || rec[C1T_SC + oc] != mn) {
                if (bad < 5)
                    printf("MISMATCH item %d channel %d: max %ld / %ld, min %ld / %ld (board / reference)\n", i, o,
                           (long)rec[oc], (long)mx, (long)rec[C1T_SC + oc], (long)mn);
                bad++;
            }
            checked++;
        }
    }
    printf("C1M CHECK %s: %ld channel max / min pairs, %ld bad (bit-exact vs the A78 reference)\n",
           bad ? "FAIL" : "PASS", checked, bad);
    // timing: the AIE cycles of an item = the last item's stamp minus the launch start, over FR items (core 0, 0)
    unsigned long long cyc = 0;
    for (int r = 0; r < C1T_REPS; r++) {
        c1t_launch(X, W, Y);
        Xil_DCacheInvalidateRange((UINTPTR)Y, ybytes);
        const uint32_t *st = (const uint32_t *)(Y + conv1d_maxmin_yoff(C1T_MR, C1T_MC, C1T_SC, C1T_FR, 0, C1T_FR - 1, 0) +
                                                2 * C1T_SC * 4);
        cyc += (((unsigned long long)st[3] << 32) | st[2]) - (((unsigned long long)st[1] << 32) | st[0]);
    }
    const double per_item = (double)cyc / C1T_REPS / C1T_FR;
    const double mac = (double)C1T_POS * C1T_SC * 5 * C1T_CIN; // one core's MAC per item
    printf("C1M PERF %.0f AIE cycles per item and core (%d launches): %.1f MAC / cycle = %.2f %% of 512\n", per_item,
           C1T_REPS, mac / per_item, 100.0 * mac / per_item / 512);
    printf("C1M %s\n", bad ? "FAIL" : "PASS");
    free(xs);
    free(ws);
    return bad ? 1 : 0;
}
