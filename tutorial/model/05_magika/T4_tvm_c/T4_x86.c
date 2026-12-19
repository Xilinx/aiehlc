// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
// T4 on the PC: TVM's C on every test file, labels against the fp32 reference of T1.
#include <stdio.h>
#include <time.h>
#include "../work/mk_data.h"
#include "tvmgen_magika.h"

int main(void) {
    static int32_t in[2048];
    static float out[214];
    int ok = 0;
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int f = 0; f < MKD_NFILES; f++) {
        for (int i = 0; i < 2048; i++)
            in[i] = mkd_feat[f * 2048 + i];
        struct tvmgen_magika_inputs I = {in};
        struct tvmgen_magika_outputs O = {out};
        if (tvmgen_magika_run(&I, &O)) {
            printf("[mk] tvmgen_magika_run failed on file %d\n", f);
            return 1;
        }
        int best = 0;
        for (int j = 1; j < 214; j++)
            best = out[j] > out[best] ? j : best;
        ok += best == mkd_ref_label[f];
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    printf("[mk] RESULT stage 4 x86: TVM C: top-1 vs fp32 %d/%d, %.1f ms/file\n", ok, MKD_NFILES,
           ((b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) * 1e-6) / MKD_NFILES);
    return ok == MKD_NFILES ? 0 : 1;
}
