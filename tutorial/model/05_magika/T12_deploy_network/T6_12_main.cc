// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
// T6_12_main.cc: the board program of stage T12: a server. It waits for files on a TCP port of the board's Ethernet
// interface, runs them through prefix (A78), conv (AIE) and tail (A78), and sends the labels back. The pragmas, the
// kernel and mk_launch are those of T6_10_main.cc; main() is new.
#pragma output_tile_major
// do not tear the partition down after a launch: the next launch reuses it
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
// the cores program their own DMA descriptors and locks; the host no longer writes them over the configuration bus
#pragma KERNELCONFIGOFFLOAD
// the kernel load, the core enable, the lock set-up and the shim descriptors travel as control packets, through one
// spare array column (the "spine"), built at compile time (aot); dedicated_shim: fail the build rather than fall back
#pragma control_plan_op_control_packet
#pragma CONTROL_PLAN_GROUP_REG_WRITE
#pragma control_plan_dedicated_shim
#pragma control_plan_shim_bd_ctrl
#pragma control_packet_mode(aot)
#include "unistd.h"
#include "xil_cache.h"
#include "xiltimer.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MK_STAGE 12
// how many test files to run
#ifndef MK_FILES
#define MK_FILES MKD_NFILES
#endif
#define MK_CONV_REF // the conv of T5_stages.h stays, as mk_conv_ref: the A78 reference the AIE result is compared with
#include "../T5_c_stages/T5_stages.h"
#include "../T8_cheap_launch/T8_launch.h"
#include "../T7_vector_kernel/T7_conv_vec.cc"
// One launch: the kernel on an MK_MR x MK_MC mesh of cores (array columns 3 .., rows 0..6). This call has to be
// in this file: the compiler reads the mesh from it when it analyses the kernel.
static void mk_launch(int8_t *X, int8_t *W, int8_t *Y) {
    __Runtime_ctrl_high_throughput_enable(1); // required for the control-packet path
    __Runtime_ctrl_pmap_enable(0);
    aieSetDevice(0);
    aieArray device;
    // one more column on the left: column 2 is the control spine, columns 3 .. are the mesh
    aieMesh mesh = device.partition({2, 2 + MK_MC, 0, 6}, MK_MR, MK_MC);
    mk_conv_vec<<<mesh>>>(X, W, Y);
}
#include "../T6_scalar_kernel/T6_host.h"
#include "../T10_mesh_4x4/T10_fast.h"
#include "T12_net.h"
// the largest request: two batches of the 4x4 mesh
#ifndef MK_NET_MAXFILES
#define MK_NET_MAXFILES 248
#endif

static int8_t g_xq[(size_t)MK_NET_MAXFILES * MK_XQ];
static int32_t g_mm[(size_t)MK_NET_MAXFILES * MK_MM];
static struct {
    uint32_t n;
    struct {
        int32_t label;
        float score;
    } file[MK_NET_MAXFILES];
} g_reply;
static double mk_ms(XTime a, XTime b) { return b > a ? 1000.0 * (b - a) / COUNTS_PER_SECOND : 0.0; }

int main() {
    printf("[mk] stage %d: server, mesh %dx%d, up to %d files per request\n", MK_STAGE, MK_MR, MK_MC, MK_NET_MAXFILES);
    // one file before the port opens: the first launch programs the array, a request should not pay for it
    MK_PREFIX_MT(mkd_feat, g_xq, 0);
    mk_conv(g_xq, 1, g_mm);
    float score;
    printf("[mk] stage %d: test file 0 is %s (fp32: %s)\n", MK_STAGE, mkd_labels[mk_tail(g_mm, &score)],
           mkd_labels[mkd_ref_label[0]]);
    if (mk_net_init(MK_NET_MAXFILES) != 0) {
        printf("[mk] stage %d: the network did not come up\n", MK_STAGE);
        return 1;
    }
    long requests = 0, files = 0;
    for (;;) {
        const uint16_t *tok;
        const int n = mk_net_poll(&tok); // lwIP runs in here; n >= 0 once a whole request is in
        if (n < 0)
            continue;
        g_reply.n = (uint32_t)n;
        if (n == 0) { // quit
            mk_net_reply(&g_reply, 4);
            break;
        }
        XTime a, b;
        XTime_GetTime(&a);
        for (int f = 0; f < n; f++) // prefix: tokens -> int8 activations
            MK_PREFIX_MT(tok + (size_t)f * 2048, g_xq + (size_t)f * MK_XQ, 0);
        mk_conv(g_xq, n, g_mm);     // conv on the AIE: max and min per output channel
        for (int f = 0; f < n; f++) // tail: label and score
            g_reply.file[f].label = mk_tail(g_mm + (size_t)f * MK_MM, &g_reply.file[f].score);
        XTime_GetTime(&b);
        const int sent = mk_net_reply(&g_reply, 4 + 8 * (uint32_t)n);
        requests++, files += n;
        printf("[mk] NET request %ld: %d files in %.2f ms (%d launches), reply %s\n", requests, n, mk_ms(a, b),
               mk_launches, sent == 0 ? "sent" : "NOT sent");
    }
    const uint16_t *tok;
    for (int i = 0; i < 200000; i++) // let the last reply and the close go out
        mk_net_poll(&tok);
    printf("[mk] RESULT stage %d mesh %dx%d: %ld requests, %ld files served over TCP\n", MK_STAGE, MK_MR, MK_MC, requests,
           files);
    printf("[mk] END stage %d\n", MK_STAGE);
    // the loader's JTAG mode keeps reading the console until it sees this line (the partition stays as it is:
    // see the aie_debug_level pragma at the top)
    printf("Not tearing down partition\n\n\n");
    return 0;
}
