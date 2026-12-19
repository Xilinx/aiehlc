# T9. Prefix and tail on the worker cores

[README](../README.md) | previous: [T8 cheap launch](../T8_cheap_launch/T8_cheap_launch.md) | next: [T10 mesh 4x4](../T10_mesh_4x4/T10_mesh_4x4.md)

## 1. Purpose

The whole pipeline timed end to end: files in, labels out, with the ARM work spread over the A78
cores and overlapped with the AIE launches.

After T8 the conv of a file takes 0.1 ms and the prefix of T5 takes 0.33 ms on one ARM core. The
chip has 8 A78 cores; a bare-metal program uses one unless it starts the others.

## 2. Steps

| File | New / changed | What |
|---|---|---|
| [`T9_worker_cores.h`](T9_worker_cores.h) | new | starts up to 6 more A78 cores and gives them a function to run; you do not need to read it |
| [`T9_smp.h`](T9_smp.h) | new | the work of a batch as items the cores take; the end-to-end run |
| [`T6_9_main.cc`](T6_9_main.cc) | `T6_8_main.cc` changed | after the check of T6: the cost of each ARM stage on one core, then the end-to-end run with one core and with all |

How it works:

- `T9_worker_cores.h` wakes the other cores through the platform firmware and gives each a
  mailbox: `qw_smp_init(n)` starts them and returns how many answered, `mk_smp_start(fn, ctx)`
  makes each worker `w` call `fn(ctx, w + 1, workers + 1)`, `mk_smp_wait()` waits until all have
  returned.
- The work of a batch is two lists of items. A **pack item** is the prefix of one file of the
  *next* batch, packed straight into that batch's launch buffer. A **tail item** is the tail of
  one file of the *previous* batch. Every worker takes the next item until none is left.
- So three batches are in flight: batch `k` on the AIE, batch `k + 1` in the prefix, batch
  `k - 1` in the tail. There are two sets of launch buffers, used in turn.
- The launching core only launches. It was measured both ways on the 4x4 mesh: when it also took
  items while waiting, a launch took 1.75 ms instead of 1.64 ms, and the launches are what
  limits the rate.

Each worker needs its own work arrays for the prefix (0.5 MB), which is why T5's prefix has the
`mk_prefix_sc` form with a `struct mk_scratch`.

What changes in the main file:

```diff
--- T8_cheap_launch/T6_8_main.cc
+++ T9_worker_cores/T6_9_main.cc
@@ -1,8 +1,8 @@
 // Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 // SPDX-License-Identifier: Apache-2.0
-// T6_8_main.cc: the board program of stage T8. Prefix on the A78, conv on the AIE, tail on the A78, checked
-// file by file. It is T6_main.cc with the launch through control packets of T8 (and the changes of the stages between);
-// `diff ../T6_scalar_kernel/T6_main.cc T6_8_main.cc` shows every changed line.
+// T6_9_main.cc: the board program of stage T9. Prefix on the A78, conv on the AIE, tail on the A78, checked
+// file by file. It is T6_main.cc with the worker cores of T9 and the end-to-end run (and the changes of the stages between);
+// `diff ../T6_scalar_kernel/T6_main.cc T6_9_main.cc` shows every changed line.
 #pragma output_tile_major
 // do not tear the partition down after a launch: the next launch reuses it
 #pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
@@ -22,14 +22,14 @@
 #include <stdio.h>
 #include <stdlib.h>
 #include <string.h>
-#define MK_STAGE 8
+#define MK_STAGE 9
 // how many test files to run
 #ifndef MK_FILES
 #define MK_FILES MKD_NFILES
 #endif
 #define MK_CONV_REF // the conv of T5_stages.h stays, as mk_conv_ref: the A78 reference the AIE result is compared with
 #include "../T5_c_stages/T5_stages.h"
-#include "T8_launch.h"
+#include "../T8_cheap_launch/T8_launch.h"
 #include "../T7_vector_kernel/T7_conv_vec.cc"
 // One launch: the kernel on an MK_MR x MK_MC mesh of cores (array columns 3 .., rows 0..6). This call has to be
 // in this file: the compiler reads the mesh from it when it analyses the kernel.
@@ -43,6 +43,10 @@
     mk_conv_vec<<<mesh>>>(X, W, Y);
 }
 #include "../T6_scalar_kernel/T6_host.h"
+#include "T9_smp.h"
+#ifndef MK_E2E_BATCHES
+#define MK_E2E_BATCHES 40
+#endif
 
 static int8_t g_xq[(size_t)MK_FILES * MK_XQ];
 static int32_t g_mm[(size_t)MK_FILES * MK_MM], g_ref[MK_MM];
@@ -79,6 +83,44 @@
     printf("[mk] PERF stage %d mesh %dx%d: %d launches, AIE core %.4f ms/file, launch wall %.4f ms/file = %.1f files/s "
            "(conv only)\n",
            MK_STAGE, MK_MR, MK_MC, mk_launches, mk_aie_ms / files, mk_launch_ms / files, 1000.0 * files / mk_launch_ms);
+    {
+        // one core: what each host stage costs
+        static int8_t xq[MK_XQ], xr[32 * MK_RB];
+        XTime a, b, c, d;
+        float score;
+        int same = 0;
+        XTime_GetTime(&a);
+        for (int f = 0; f < 32; f++)
+            MK_PREFIX_MT(mkd_feat + f * 2048, xq, 0);
+        XTime_GetTime(&b);
+        for (int f = 0; f < 32; f++)
+            MK_PACK(xq, xr);
+        XTime_GetTime(&c);
+        for (int f = 0; f < 32; f++)
+            same += mk_tail(g_mm + (size_t)f * MK_MM, &score) == mkd_ref_label[f];
+        XTime_GetTime(&d);
+        printf("[mk] HOST stage %d: one A78 core, per file: prefix %.4f ms, pack %.4f ms, tail %.4f ms (32 files, %d "
+               "labels as fp32)\n",
+               MK_STAGE, mk_ms(a, b) / 32, mk_ms(b, c) / 32, mk_ms(c, d) / 32, same);
+        long differ = 0; // the prefix the cores run against the reference prefix, every test file
+        for (int f = 0; f < MK_FILES; f++) {
+            MK_PREFIX_MT(mkd_feat + f * 2048, xq, 0);
+            for (int i = 0; i < MK_XQ; i++)
+                differ += xq[i] != g_xq[(size_t)f * MK_XQ + i];
+        }
+        printf("[mk] HOST stage %d: prefix of the cores vs the reference prefix: %ld of %ld int8 values differ\n", MK_STAGE,
+               differ, (long)MK_FILES * MK_XQ);
+        const int workers = qw_smp_init(MK_HOST_CORES - 1);
+        printf("[mk] stage %d: launching core + %d worker A78 cores\n", MK_STAGE, workers);
+        long ok, n;
+        double aie, launch;
+        for (int nc = 1; nc <= workers + 1; nc += workers > 0 ? workers : 1) {
+            const double fps = mk_e2e(MK_E2E_BATCHES, nc, &ok, &n, &aie, &launch);
+            printf("[mk] E2E stage %d mesh %dx%d: %d host core(s), %d batches x %d files: %.0f files/s; per file: AIE core "
+                   "%.4f ms, launch wall %.4f ms; labels vs fp32 %ld/%ld\n",
+                   MK_STAGE, MK_MR, MK_MC, nc, MK_E2E_BATCHES, MK_NB, fps, aie, launch, ok, n);
+        }
+    }
     printf("[mk] END stage %d\n\n\n", MK_STAGE); // the lines above are complete once this one is out
     return exact == MK_FILES && lab_ref == MK_FILES ? 0 : 1;
 }
```

```bash
bash build.sh 9
bash run.sh 9
```

## 3. Results

Build 2 minutes the first time, run 10 seconds:

```text
[KernelAnalysis] mk_conv_vec: traced on the 2x4 mesh
  xa (IFM, tensor (1984,6144)): block (1,6144), core offset (992,0)*p0 + (0,0)*p1, rounds 1x992 steps (0,0) / (1,0), options {.depth = 2}
  wb (WEIGHTS, tensor (4,40960)): block (1,40960), core offset (0,0)*p0 + (1,0)*p1, rounds 1x1 steps (0,0) / (0,0), options {.resident = true}
  yc (OFM, tensor (62,1152)): block (1,288), core offset (31,0)*p0 + (0,288)*p1, rounds 1x31 steps (0,0) / (1,0)
  routing plan on the 2x4 mesh:
    xa (IFM, row broadcast, 1x992 blocks/core): d1[1984]=rows/2@992+j992x1@1 d2[6144]=whole
    wb (WEIGHTS, col broadcast, 1x1 blocks/core): d1[4]=cols/4@1 d2[40960]=whole
    yc (OFM, gather, 1x31 blocks/core): d1[62]=rows/2@31+j31x1@1 d2[1152]=cols/4@288
  => routed: 3 ports on the 2x4 mesh, DMA carriers taken from the traced blocks
built work/t9.elf from ./T9_worker_cores/T6_9_main.cc (mesh 2x4; log work/build_t9.log)
[mk] stage 9: 144 files, mesh 2x4, 62 files per batch, 4 launches per batch
[mk] RESULT stage 9 mesh 2x4: bit-exact files 144/144 vs the A78 int8 reference (0 values differ); 0 values differ from Python
[mk] RESULT stage 9 mesh 2x4: top-1 vs fp32 144/144, vs Python int8 144/144
[mk] PERF stage 9 mesh 2x4: 12 launches, AIE core 0.0997 ms/file, launch wall 0.1074 ms/file = 9314.8 files/s (conv only)
[mk] HOST stage 9: one A78 core, per file: prefix 0.3278 ms, pack 0.0683 ms, tail 0.0464 ms (32 files, 32 labels as fp32)
[mk] HOST stage 9: prefix of the cores vs the reference prefix: 0 of 18874368 int8 values differ
[mk] stage 9: launching core + 6 worker A78 cores
[mk] E2E stage 9 mesh 2x4: 1 host core(s), 40 batches x 62 files: 1673 files/s; per file: AIE core 0.0997 ms, launch wall 0.1050 ms; labels vs fp32 2480/2480
[mk] E2E stage 9 mesh 2x4: 7 host core(s), 40 batches x 62 files: 9360 files/s; per file: AIE core 0.0997 ms, launch wall 0.1050 ms; labels vs fp32 2480/2480
[mk] END stage 9
```

- The check lines are as before.
- The `E2E` lines must show `labels vs fp32` complete. The rates vary by about 1 %.
- With one ARM core the pipeline runs at the speed of the prefix. With 7 the 2x4 mesh runs at its
  conv-only rate of T8: the ARM side keeps up. It will not on a mesh twice as large; that is T10.
- In `work/`: `t9.elf`, `build_t9.log`, `run_t9.log`.

## 4. Verification

```bash
pyenv/bin/python -I check.py 9
```

It prints `PASS stage 9` when the AIE result of every test file is bit-exact with the A78 int8
conv of T5 and with Python, every label equals the fp32 label (the conditions of T6), and every
label of the end-to-end runs equals the fp32 label.

| What you see | Cause and fix |
|---|---|
| `worker N did not start` and fewer worker cores | A worker core did not answer. The run is still correct with fewer workers, only slower; the `E2E` line says how many cores it used. A power cycle of the board gives the cores back: run any stage once with the loader's `--netload-bootstrap` option (`cd $AIEHLC_DIR && source script/test/envlocal.sh && <tutorial dir>/pyenv/bin/python script/test/apppaltest.py -y --netload --netload-bootstrap <tutorial dir>/work/t3.elf`). |
