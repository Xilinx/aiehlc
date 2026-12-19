// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
// T6_11_main.cc: the board program of stage T11. Prefix on the A78, conv on the AIE, tail on the A78, checked
// file by file. It is T6_main.cc with the scan of the files of work/mk_scan.h (T11) (and the changes of the stages between);
// `diff ../T6_scalar_kernel/T6_main.cc T6_11_main.cc` shows every changed line.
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
#define MK_STAGE 11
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
#include "../T9_worker_cores/T9_smp.h"
#ifndef MK_E2E_BATCHES
#define MK_E2E_BATCHES 40
#endif

#include "../work/mk_scan.h"
static int8_t g_sxq[(size_t)MKS_NFILES * MK_XQ];
static int32_t g_smm[(size_t)MKS_NFILES * MK_MM];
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
    {
        // one core: what each host stage costs
        static int8_t xq[MK_XQ], xr[32 * MK_RB];
        XTime a, b, c, d;
        float score;
        int same = 0;
        XTime_GetTime(&a);
        for (int f = 0; f < 32; f++)
            MK_PREFIX_MT(mkd_feat + f * 2048, xq, 0);
        XTime_GetTime(&b);
        for (int f = 0; f < 32; f++)
            MK_PACK(xq, xr);
        XTime_GetTime(&c);
        for (int f = 0; f < 32; f++)
            same += mk_tail(g_mm + (size_t)f * MK_MM, &score) == mkd_ref_label[f];
        XTime_GetTime(&d);
        printf("[mk] HOST stage %d: one A78 core, per file: prefix %.4f ms, pack %.4f ms, tail %.4f ms (32 files, %d "
               "labels as fp32)\n",
               MK_STAGE, mk_ms(a, b) / 32, mk_ms(b, c) / 32, mk_ms(c, d) / 32, same);
        long differ = 0; // the prefix the cores run against the reference prefix, every test file
        for (int f = 0; f < MK_FILES; f++) {
            MK_PREFIX_MT(mkd_feat + f * 2048, xq, 0);
            for (int i = 0; i < MK_XQ; i++)
                differ += xq[i] != g_xq[(size_t)f * MK_XQ + i];
        }
        printf("[mk] HOST stage %d: prefix of the cores vs the reference prefix: %ld of %ld int8 values differ\n", MK_STAGE,
               differ, (long)MK_FILES * MK_XQ);
        const int workers = qw_smp_init(MK_HOST_CORES - 1);
        printf("[mk] stage %d: launching core + %d worker A78 cores\n", MK_STAGE, workers);
        long ok, n;
        double aie, launch;
        for (int nc = 1; nc <= workers + 1; nc += workers > 0 ? workers : 1) {
            const double fps = mk_e2e(MK_E2E_BATCHES, nc, &ok, &n, &aie, &launch);
            printf("[mk] E2E stage %d mesh %dx%d: %d host core(s), %d batches x %d files: %.0f files/s; per file: AIE core "
                   "%.4f ms, launch wall %.4f ms; labels vs fp32 %ld/%ld\n",
                   MK_STAGE, MK_MR, MK_MC, nc, MK_E2E_BATCHES, MK_NB, fps, aie, launch, ok, n);
        }
    }
    {
        XTime a, b;
        XTime_GetTime(&a);
        for (int f = 0; f < MKS_NFILES; f++)
            MK_PREFIX_MT(mks_feat + f * 2048, g_sxq + (size_t)f * MK_XQ, 0);
        mk_conv(g_sxq, MKS_NFILES, g_smm);
        XTime_GetTime(&b);
        for (int f = 0; f < MKS_NFILES; f++) {
            float score;
            const int lab = mk_tail(g_smm + (size_t)f * MK_MM, &score);
            printf("[mk] SCAN %d %s %.3f\n", f, mkd_labels[lab], score);
        }
        printf("[mk] SCAN_RATE %d files in %.2f ms (one host core): %.0f files/s\n", MKS_NFILES, mk_ms(a, b),
               1000.0 * MKS_NFILES / mk_ms(a, b));
    }
    printf("[mk] END stage %d\n\n\n", MK_STAGE); // the lines above are complete once this one is out
    return exact == MK_FILES && lab_ref == MK_FILES ? 0 : 1;
}
