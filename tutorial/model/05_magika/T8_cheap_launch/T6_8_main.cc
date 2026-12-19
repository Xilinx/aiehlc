// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
// T6_8_main.cc: the board program of stage T8. Prefix on the A78, conv on the AIE, tail on the A78, checked
// file by file. It is T6_main.cc with the launch through control packets of T8 (and the changes of the stages between);
// `diff ../T6_scalar_kernel/T6_main.cc T6_8_main.cc` shows every changed line.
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
#define MK_STAGE 8
// how many test files to run
#ifndef MK_FILES
#define MK_FILES MKD_NFILES
#endif
#define MK_CONV_REF // the conv of T5_stages.h stays, as mk_conv_ref: the A78 reference the AIE result is compared with
#include "../T5_c_stages/T5_stages.h"
#include "T8_launch.h"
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

static int8_t g_xq[(size_t)MK_FILES * MK_XQ];
static int32_t g_mm[(size_t)MK_FILES * MK_MM], g_ref[MK_MM];

int main() {
    printf("[mk] stage %d: %d files, mesh %dx%d, %d files per batch, %d launches per batch\n", MK_STAGE, MK_FILES, MK_MR,
           MK_MC, MK_NB, MK_NL);
    for (int f = 0; f < MK_FILES; f++)
        mk_prefix(mkd_feat + f * 2048, g_xq + (size_t)f * MK_XQ);
    mk_conv(g_xq, MK_FILES, g_mm);
    long exact = 0, bad = 0, py_bad = 0;
    int lab_ref = 0, lab_q = 0;
    for (int f = 0; f < MK_FILES; f++) {
        const int32_t *mm = g_mm + (size_t)f * MK_MM;
        mk_conv_ref(g_xq + (size_t)f * MK_XQ, 1, g_ref);
        int b = 0;
        for (int i = 0; i < MK_MM; i++) {
            b += mm[i] != g_ref[i];
            py_bad += mm[i] != mkd_q_maxmin[f * MK_MM + i];
        }
        float score;
        const int lab = mk_tail(mm, &score);
        exact += b == 0, bad += b;
        lab_ref += lab == mkd_ref_label[f], lab_q += lab == mkd_q_label[f];
        printf("[mk] file %d: %s (fp32: %s), %d values differ from the A78 [%s]\n", f, mkd_labels[lab],
               mkd_labels[mkd_ref_label[f]], b, mkd_group[f]);
    }
    printf("[mk] RESULT stage %d mesh %dx%d: bit-exact files %ld/%d vs the A78 int8 reference (%ld values differ); %ld "
           "values differ from Python\n",
           MK_STAGE, MK_MR, MK_MC, exact, MK_FILES, bad, py_bad);
    printf("[mk] RESULT stage %d mesh %dx%d: top-1 vs fp32 %d/%d, vs Python int8 %d/%d\n", MK_STAGE, MK_MR, MK_MC, lab_ref,
           MK_FILES, lab_q, MK_FILES);
    const double files = (double)mk_launches / MK_NL * MK_NB; // file slots the launches processed
    printf("[mk] PERF stage %d mesh %dx%d: %d launches, AIE core %.4f ms/file, launch wall %.4f ms/file = %.1f files/s "
           "(conv only)\n",
           MK_STAGE, MK_MR, MK_MC, mk_launches, mk_aie_ms / files, mk_launch_ms / files, 1000.0 * files / mk_launch_ms);
    printf("[mk] END stage %d\n\n\n", MK_STAGE); // the lines above are complete once this one is out
    return exact == MK_FILES && lab_ref == MK_FILES ? 0 : 1;
}
