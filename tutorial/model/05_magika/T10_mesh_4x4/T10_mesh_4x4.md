# T10. The 4x4 mesh and a faster prefix: 18,000 files per second

[README](../README.md) | previous: [T9 worker cores](../T9_worker_cores/T9_worker_cores.md) | next: [T11 scan](../T11_scan/T11_scan.md)

## 1. Purpose

The target: at least 18,000 files per second end to end, on a 4x4 mesh.

It takes two changes. Twice the cores halve the AIE time per file, to 0.05 ms. The ARM side of
T9 costs 0.44 ms per file on one core (its `HOST` line: 0.33 + 0.07 + 0.05), so 6 workers deliver
a file every 0.074 ms: the ARM side would now set the rate. The prefix is three quarters of that.

## 2. Steps

| File | New / changed | What |
|---|---|---|
| [`T10_fast.h`](T10_fast.h) | new | a faster prefix and pack for the A78 cores, the same int8 values |
| [`T6_10_main.cc`](T6_10_main.cc) | `T6_9_main.cc` changed | includes `T10_fast.h` before `T9_smp.h` |

**The mesh.** Nothing in the kernel changes. `build.sh 10 4 4` sets `MK_MR=4 MK_MC=4`: 4 rows
of 31 files are a batch of 124, and 4 columns still take 4 launches for the 16 slabs.

**The prefix.** Same int8 values, less work:

- T5 fills a 512 x 256 float array and passes over it twice. Here the statistics are summed
  straight from the table rows, in the same order, so the sums are the same floats;
- `(x - mean) * rstd` depends on the token and the channel, not on the position. It is computed
  once per token value that occurs (the test files have 70 distinct values per place on
  average, between 17 and 225, out of 257) and looked up for the 512 positions;
- the last step (times gamma, plus beta, times `1 / sx`, round, clamp, to int8) is 131,072
  values per file. It is written with NEON intrinsics, 16 values per step: one instruction rounds
  half to even and converts, and the narrowing saturates. This is where the "multiply by
  `1 / sx`" of T2 pays: with a division in this loop the prefix took 0.04 ms longer;
- the pack copies 8 bytes at a time.

`T10_fast.h` replaces the prefix and the pack the workers run by defining two macros that
`T9_smp.h` uses (`MK_PREFIX_MT`, `MK_PACK`), so the main file includes it before `T9_smp.h`.

What changes in the main file:

```diff
--- T9_worker_cores/T6_9_main.cc
+++ T10_mesh_4x4/T6_10_main.cc
@@ -1,8 +1,8 @@
 // Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 // SPDX-License-Identifier: Apache-2.0
-// T6_9_main.cc: the board program of stage T9. Prefix on the A78, conv on the AIE, tail on the A78, checked
-// file by file. It is T6_main.cc with the worker cores of T9 and the end-to-end run (and the changes of the stages between);
-// `diff ../T6_scalar_kernel/T6_main.cc T6_9_main.cc` shows every changed line.
+// T6_10_main.cc: the board program of stage T10. Prefix on the A78, conv on the AIE, tail on the A78, checked
+// file by file. It is T6_main.cc with the faster prefix and pack of T10 (and the changes of the stages between);
+// `diff ../T6_scalar_kernel/T6_main.cc T6_10_main.cc` shows every changed line.
 #pragma output_tile_major
 // do not tear the partition down after a launch: the next launch reuses it
 #pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
@@ -22,7 +22,7 @@
 #include <stdio.h>
 #include <stdlib.h>
 #include <string.h>
-#define MK_STAGE 9
+#define MK_STAGE 10
 // how many test files to run
 #ifndef MK_FILES
 #define MK_FILES MKD_NFILES
@@ -43,7 +43,8 @@
     mk_conv_vec<<<mesh>>>(X, W, Y);
 }
 #include "../T6_scalar_kernel/T6_host.h"
-#include "T9_smp.h"
+#include "T10_fast.h"
+#include "../T9_worker_cores/T9_smp.h"
 #ifndef MK_E2E_BATCHES
 #define MK_E2E_BATCHES 40
 #endif
```

```bash
bash build.sh 10 4 4
bash run.sh 10
```

## 3. Results

Build 3 minutes the first time, run 10 seconds:

```text
[KernelAnalysis] mk_conv_vec: traced on the 4x4 mesh
  xa (IFM, tensor (3968,6144)): block (1,6144), core offset (992,0)*p0 + (0,0)*p1, rounds 1x992 steps (0,0) / (1,0), options {.depth = 2}
  wb (WEIGHTS, tensor (4,40960)): block (1,40960), core offset (0,0)*p0 + (1,0)*p1, rounds 1x1 steps (0,0) / (0,0), options {.resident = true}
  yc (OFM, tensor (124,1152)): block (1,288), core offset (31,0)*p0 + (0,288)*p1, rounds 1x31 steps (0,0) / (1,0)
  routing plan on the 4x4 mesh:
    xa (IFM, row broadcast, 1x992 blocks/core): d1[3968]=rows/4@992+j992x1@1 d2[6144]=whole
    wb (WEIGHTS, col broadcast, 1x1 blocks/core): d1[4]=cols/4@1 d2[40960]=whole
    yc (OFM, gather, 1x31 blocks/core): d1[124]=rows/4@31+j31x1@1 d2[1152]=cols/4@288
  => routed: 3 ports on the 4x4 mesh, DMA carriers taken from the traced blocks
built work/t10.elf from ./T10_mesh_4x4/T6_10_main.cc (mesh 4x4; log work/build_t10.log)
[mk] stage 10: 144 files, mesh 4x4, 124 files per batch, 4 launches per batch
[mk] RESULT stage 10 mesh 4x4: bit-exact files 144/144 vs the A78 int8 reference (0 values differ); 0 values differ from Python
[mk] RESULT stage 10 mesh 4x4: top-1 vs fp32 144/144, vs Python int8 144/144
[mk] PERF stage 10 mesh 4x4: 8 launches, AIE core 0.0498 ms/file, launch wall 0.0552 ms/file = 18122.6 files/s (conv only)
[mk] HOST stage 10: one A78 core, per file: prefix 0.1725 ms, pack 0.0233 ms, tail 0.0464 ms (32 files, 32 labels as fp32)
[mk] HOST stage 10: prefix of the cores vs the reference prefix: 0 of 18874368 int8 values differ
[mk] stage 10: launching core + 6 worker A78 cores
[mk] E2E stage 10 mesh 4x4: 1 host core(s), 40 batches x 124 files: 3381 files/s; per file: AIE core 0.0498 ms, launch wall 0.0528 ms; labels vs fp32 4960/4960
[mk] E2E stage 10 mesh 4x4: 7 host core(s), 40 batches x 124 files: 18618 files/s; per file: AIE core 0.0498 ms, launch wall 0.0528 ms; labels vs fp32 4960/4960
[mk] END stage 10
```

- The check lines must be complete with `0 values differ`.
- `prefix of the cores vs the reference prefix: 0 of ...`: the fast prefix gives every int8 value
  of T5's.
- The `E2E` line with 7 host cores must be at 18,000 files/s or more, with `labels vs fp32`
  complete. The rates vary by about 1 %.
- The measured rate is 76 % of what 16 cores can do if they never wait (24,606 files/s, T0).
  The all-C baseline of T4 was 2.74 files per second on one ARM core.
  One ARM core now needs 0.24 ms per file (0.17 + 0.02 + 0.05), so the 6 workers deliver a file
  every 0.04 ms and the launches set the rate again.
- In `work/`: `t10.elf`, `build_t10.log`, `run_t10.log`.

## 4. Verification

```bash
pyenv/bin/python -I check.py 10
```

It prints `PASS stage 10` when the mesh is 4x4, the results are bit-exact and the labels equal
fp32 as in T6, the fast prefix
differs from the reference prefix in no value, every end-to-end label equals fp32, and the best
end-to-end rate is at least 18,000 files/s.

| What you see | Cause and fix |
|---|---|
| `mesh is 2x4, this stage needs 4x4` | `bash build.sh 10 4 4`. |
| under 18,000 files/s with fewer than 6 workers | See T9: the worker cores did not all start. |
| the prefix of the cores differs from the reference | The host build lost `-ffp-contract=off` (`build.sh` sets it). |
