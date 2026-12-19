# T11. Scan your own files

[README](../README.md) | previous: [T10 mesh 4x4](../T10_mesh_4x4/T10_mesh_4x4.md) | next: [T12 deploy and network](../T12_deploy_network/T12_deploy_network.md)

## 1. Purpose

Files of your choice in, one label per file out of the board, compared with what the magika
package says.

Until now the board classified the test set it was built with. A scan is the same pipeline with
other tokens: the model, the weights and the kernel stay as they are.

## 2. Steps

| File | New / changed | What |
|---|---|---|
| [`T11_scan.py`](T11_scan.py) | new | `pick`: the tokens of your files -> `work/mk_scan.h`; `report`: the board's labels next to the magika package's |
| [`T6_11_main.cc`](T6_11_main.cc) | `T6_10_main.cc` changed | includes `work/mk_scan.h` and, after the runs of T10, puts those files through the fast prefix, `mk_conv` and the tail |

`T11_scan.py pick` reads the files and extracts their tokens with the same `features` as T1. It
skips files under 64 bytes and takes at most 124 files (one batch of the 4x4 mesh). The board
prints one `[mk] SCAN` line per file. `run.sh` does not show those lines; they are in
`work/run_t11.log`, where `T11_scan.py report` reads them and asks the magika package about the
same files.

What changes in the main file:

```diff
--- T10_mesh_4x4/T6_10_main.cc
+++ T11_scan/T6_11_main.cc
@@ -1,8 +1,8 @@
 // Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 // SPDX-License-Identifier: Apache-2.0
-// T6_10_main.cc: the board program of stage T10. Prefix on the A78, conv on the AIE, tail on the A78, checked
-// file by file. It is T6_main.cc with the faster prefix and pack of T10 (and the changes of the stages between);
-// `diff ../T6_scalar_kernel/T6_main.cc T6_10_main.cc` shows every changed line.
+// T6_11_main.cc: the board program of stage T11. Prefix on the A78, conv on the AIE, tail on the A78, checked
+// file by file. It is T6_main.cc with the scan of the files of work/mk_scan.h (T11) (and the changes of the stages between);
+// `diff ../T6_scalar_kernel/T6_main.cc T6_11_main.cc` shows every changed line.
 #pragma output_tile_major
 // do not tear the partition down after a launch: the next launch reuses it
 #pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
@@ -22,7 +22,7 @@
 #include <stdio.h>
 #include <stdlib.h>
 #include <string.h>
-#define MK_STAGE 10
+#define MK_STAGE 11
 // how many test files to run
 #ifndef MK_FILES
 #define MK_FILES MKD_NFILES
@@ -43,12 +43,15 @@
     mk_conv_vec<<<mesh>>>(X, W, Y);
 }
 #include "../T6_scalar_kernel/T6_host.h"
-#include "T10_fast.h"
+#include "../T10_mesh_4x4/T10_fast.h"
 #include "../T9_worker_cores/T9_smp.h"
 #ifndef MK_E2E_BATCHES
 #define MK_E2E_BATCHES 40
 #endif
 
+#include "../work/mk_scan.h"
+static int8_t g_sxq[(size_t)MKS_NFILES * MK_XQ];
+static int32_t g_smm[(size_t)MKS_NFILES * MK_MM];
 static int8_t g_xq[(size_t)MK_FILES * MK_XQ];
 static int32_t g_mm[(size_t)MK_FILES * MK_MM], g_ref[MK_MM];
 
@@ -122,6 +125,21 @@
                    MK_STAGE, MK_MR, MK_MC, nc, MK_E2E_BATCHES, MK_NB, fps, aie, launch, ok, n);
         }
     }
+    {
+        XTime a, b;
+        XTime_GetTime(&a);
+        for (int f = 0; f < MKS_NFILES; f++)
+            MK_PREFIX_MT(mks_feat + f * 2048, g_sxq + (size_t)f * MK_XQ, 0);
+        mk_conv(g_sxq, MKS_NFILES, g_smm);
+        XTime_GetTime(&b);
+        for (int f = 0; f < MKS_NFILES; f++) {
+            float score;
+            const int lab = mk_tail(g_smm + (size_t)f * MK_MM, &score);
+            printf("[mk] SCAN %d %s %.3f\n", f, mkd_labels[lab], score);
+        }
+        printf("[mk] SCAN_RATE %d files in %.2f ms (one host core): %.0f files/s\n", MKS_NFILES, mk_ms(a, b),
+               1000.0 * MKS_NFILES / mk_ms(a, b));
+    }
     printf("[mk] END stage %d\n\n\n", MK_STAGE); // the lines above are complete once this one is out
     return exact == MK_FILES && lab_ref == MK_FILES ? 0 : 1;
 }
```

Scan 20 files of these tutorials (7 Python sources, 10 C sources, and the three tools):

```bash
pyenv/bin/python -I T11_scan/T11_scan.py pick T0_budget/T0_budget.py T1_fp32_reference/T1_model.py T1_fp32_reference/T1_fp32.py T2_int8/T2_quant.py T4_tvm_c/T4_export.py T4_tvm_c/T4_tvm.py T11_scan/T11_scan.py T3_first_elf/T3_hello.cc T5_c_stages/T5_api.h T5_c_stages/T5_stages.h T6_scalar_kernel/T6_conv_scalar.cc T6_scalar_kernel/T6_host.h T6_scalar_kernel/T6_main.cc T7_vector_kernel/T7_conv_vec.cc T8_cheap_launch/T8_launch.h T9_worker_cores/T9_smp.h T10_mesh_4x4/T10_fast.h build.sh run.sh check.py
bash build.sh 11 4 4
bash run.sh 11
pyenv/bin/python -I T11_scan/T11_scan.py report work/run_t11.log
```

## 3. Results

Build 2 minutes the first time, run 10 seconds:

```text
work/mk_scan.h: 20 files
[KernelAnalysis] mk_conv_vec: traced on the 4x4 mesh
  xa (IFM, tensor (3968,6144)): block (1,6144), core offset (992,0)*p0 + (0,0)*p1, rounds 1x992 steps (0,0) / (1,0), options {.depth = 2}
  wb (WEIGHTS, tensor (4,40960)): block (1,40960), core offset (0,0)*p0 + (1,0)*p1, rounds 1x1 steps (0,0) / (0,0), options {.resident = true}
  yc (OFM, tensor (124,1152)): block (1,288), core offset (31,0)*p0 + (0,288)*p1, rounds 1x31 steps (0,0) / (1,0)
  routing plan on the 4x4 mesh:
    xa (IFM, row broadcast, 1x992 blocks/core): d1[3968]=rows/4@992+j992x1@1 d2[6144]=whole
    wb (WEIGHTS, col broadcast, 1x1 blocks/core): d1[4]=cols/4@1 d2[40960]=whole
    yc (OFM, gather, 1x31 blocks/core): d1[124]=rows/4@31+j31x1@1 d2[1152]=cols/4@288
  => routed: 3 ports on the 4x4 mesh, DMA carriers taken from the traced blocks
built work/t11.elf from ./T11_scan/T6_11_main.cc (mesh 4x4; log work/build_t11.log)
[mk] stage 11: 144 files, mesh 4x4, 124 files per batch, 4 launches per batch
[mk] RESULT stage 11 mesh 4x4: bit-exact files 144/144 vs the A78 int8 reference (0 values differ); 0 values differ from Python
[mk] RESULT stage 11 mesh 4x4: top-1 vs fp32 144/144, vs Python int8 144/144
[mk] PERF stage 11 mesh 4x4: 8 launches, AIE core 0.0498 ms/file, launch wall 0.0552 ms/file = 18113.2 files/s (conv only)
[mk] HOST stage 11: one A78 core, per file: prefix 0.1718 ms, pack 0.0230 ms, tail 0.0466 ms (32 files, 32 labels as fp32)
[mk] HOST stage 11: prefix of the cores vs the reference prefix: 0 of 18874368 int8 values differ
[mk] stage 11: launching core + 6 worker A78 cores
[mk] E2E stage 11 mesh 4x4: 1 host core(s), 40 batches x 124 files: 3286 files/s; per file: AIE core 0.0498 ms, launch wall 0.0528 ms; labels vs fp32 4960/4960
[mk] E2E stage 11 mesh 4x4: 7 host core(s), 40 batches x 124 files: 18611 files/s; per file: AIE core 0.0498 ms, launch wall 0.0528 ms; labels vs fp32 4960/4960
[mk] SCAN_RATE 20 files in 24.81 ms (one host core): 806 files/s
[mk] END stage 11
board          score  magika          file
python          0.81  python          T0_budget/T0_budget.py
python          1.00  python          T1_fp32_reference/T1_model.py
python          1.00  python          T1_fp32_reference/T1_fp32.py
python          1.00  python          T2_int8/T2_quant.py
python          1.00  python          T4_tvm_c/T4_export.py
python          0.99  python          T4_tvm_c/T4_tvm.py
python          1.00  python          T11_scan/T11_scan.py
cpp             0.59  cpp             T3_first_elf/T3_hello.cc
c               0.98  c               T5_c_stages/T5_api.h
c               0.96  c               T5_c_stages/T5_stages.h
cpp             0.58  cpp             T6_scalar_kernel/T6_conv_scalar.cc
c               0.97  c               T6_scalar_kernel/T6_host.h
c               0.93  c               T6_scalar_kernel/T6_main.cc
c               0.76  c               T7_vector_kernel/T7_conv_vec.cc
c               0.99  c               T8_cheap_launch/T8_launch.h
c               0.97  c               T9_worker_cores/T9_smp.h
c               1.00  c               T10_mesh_4x4/T10_fast.h
shell           1.00  shell           build.sh
shell           1.00  shell           run.sh
python          1.00  python          check.py
board vs magika package: 20/20 labels equal; 806 files/s on the board
```

- Every label must equal the one of the magika package. The scores vary in the last digit with
  your files.
- The scan of 20 files shows a low rate: it is one batch sized for 124 files, with the prefix on
  one core. The rate of the pipeline is the `E2E` line of T10.
- In `work/`: `mk_scan.h`, `scan_list.txt`, `t11.elf`, `run_t11.log`, `t11.json`.

## 4. Verification

```bash
pyenv/bin/python -I check.py 11
```

It prints `PASS stage 11` when the test-set results and the end-to-end run are as in T10, the board log
has a label for every picked file, and at least 90 % of the labels equal the magika package's.
