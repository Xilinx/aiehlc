// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
// T4: every layer of magika as the C that TVM generated, on one A78 core.
// aiehlc compiles a file that holds a kernel, so the hello kernel of T3 stays in and runs first as a self-test.
#define MK_NO_MAIN
#include "../T3_first_elf/T3_hello.cc"
#include "../work/mk_data.h"
extern "C" {
#include "../work/tvm/tvmgen_magika.h"
}
#ifndef MK_TVM_FILES
#define MK_TVM_FILES 16
#endif
int main() {
    static int32_t in[2048];
    static float out[214];
    int ok = 0;
    if (hello_run())
        return 1;
    XTime t0, t1;
    XTime_GetTime(&t0);
    for (int f = 0; f < MK_TVM_FILES; f++) {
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
        printf("[mk] file %d: %s (fp32 reference: %s) [%s]\n", f, mkd_labels[best], mkd_labels[mkd_ref_label[f]], mkd_group[f]);
    }
    XTime_GetTime(&t1);
    const double ms = 1000.0 * (t1 - t0) / COUNTS_PER_SECOND / MK_TVM_FILES;
    printf("[mk] RESULT stage 4: TVM C on one A78 core: top-1 vs fp32 %d/%d, %.1f ms/file = %.2f files/s\n", ok,
           MK_TVM_FILES, ms, 1000.0 / ms);
    printf("[mk] END stage 4\n\n\n");
    return ok == MK_TVM_FILES ? 0 : 1;
}
