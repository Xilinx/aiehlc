// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
// T5 on the PC: run the three C stages on every test file and compare with the Python references.
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "T5_stages.h"

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec * 1e-6;
}
int main(void) {
    static int8_t xq[MK_XQ];
    static int32_t mm[MK_MM];
    long xq_bad = 0, mm_bad = 0;
    int lab_q = 0, lab_ref = 0;
    double t_prefix = 0, t_conv = 0, t_tail = 0;
    for (int f = 0; f < MKD_NFILES; f++) {
        float score;
        double t0 = now_ms();
        mk_prefix(mkd_feat + f * 2048, xq);
        double t1 = now_ms();
        mk_conv(xq, 1, mm);
        double t2 = now_ms();
        const int lab = mk_tail(mm, &score);
        double t3 = now_ms();
        t_prefix += t1 - t0, t_conv += t2 - t1, t_tail += t3 - t2;
        if (f < MKD_NXQ)
            for (int i = 0; i < MK_XQ; i++)
                xq_bad += xq[i] != mkd_q_xq[f * MK_XQ + i];
        for (int i = 0; i < MK_MM; i++)
            mm_bad += mm[i] != mkd_q_maxmin[f * MK_MM + i];
        lab_q += lab == mkd_q_label[f];
        lab_ref += lab == mkd_ref_label[f];
    }
    printf("[mk] prefix: %ld of %d int8 activations differ from Python (%d files)\n", xq_bad, MKD_NXQ * MK_XQ, MKD_NXQ);
    printf("[mk] conv: %ld of %d max/min values differ from Python (%d files)\n", mm_bad, MKD_NFILES * MK_MM, MKD_NFILES);
    printf("[mk] labels: %d/%d as Python int8, %d/%d as fp32\n", lab_q, MKD_NFILES, lab_ref, MKD_NFILES);
    printf("[mk] ms per file on this PC: prefix %.3f, conv %.1f, tail %.3f\n", t_prefix / MKD_NFILES,
           t_conv / MKD_NFILES, t_tail / MKD_NFILES);
    const int ok = xq_bad == 0 && mm_bad == 0 && lab_q == MKD_NFILES && lab_ref == MKD_NFILES;
    printf("[mk] RESULT stage 5 x86: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
