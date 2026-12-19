# T7. The conv on the matrix unit

[README](../README.md) | previous: [T6 scalar kernel](../T6_scalar_kernel/T6_scalar_kernel.md) | next: [T8 cheap launch](../T8_cheap_launch/T8_cheap_launch.md)

## 1. Purpose

The same kernel with its inner loops on the vector unit of the core. Same ports, same blocks,
same bits.

An AIE2PS core multiplies an 8x8 int8 matrix by an 8x8 int8 matrix in one instruction and
accumulates 64 int32 sums: 512 multiply-accumulates per cycle. `aie::mmul<8, 8, 8>` is that
instruction. The scalar kernel of T6 does about one multiply-accumulate every three cycles.

## 2. Steps

| File | New / changed | What |
|---|---|---|
| [`T7_conv_vec.cc`](T7_conv_vec.cc) | new | the same sizes, the kernel `mk_conv_vec` |
| [`T6_7_main.cc`](T6_7_main.cc) | `T6_main.cc` changed | includes `T7_conv_vec.cc` and launches `mk_conv_vec` |

How the loops map onto the matrix unit:

- the 8 rows of the left matrix are 8 **output positions**, its 8 columns are 8 **input
  channels** of one channel block; the right matrix is those 8 input channels by 8 **output
  channels** (one 8x8 tile of the slab). That is why a round is laid out in blocks of 8 channels
  and the slab in 8x8 tiles;
- a round has 16 output positions and the kernel takes 16 output channels at a time: four
  accumulators (`c00`, `c01`, `c10`, `c11`);
- tap `t` of the conv uses input rows `t .. t + 7`: the three vectors `r0`, `r1`, `r2` hold the
  24 rows of a channel block, and `aie::shuffle_down_fill(r0, r1, 8 * t)` slides a window of 8
  rows over them, in registers, without another load;
- the running max and min are 64-lane vectors; at the end of a file they are folded over the 8
  positions;
- `chess_prepare_for_pipelining`, `chess_loop_range` and `chess_unroll_loop` are hints to the AIE
  compiler: pipeline this loop, its trip count, unroll that one.

What changes in the main file: the stage number, the kernel it includes, the kernel it launches.
The host side (`T6_host.h`) is used unchanged; only the path of its `#include` differs, because the
main file is now in another directory:

```diff
--- T6_scalar_kernel/T6_main.cc
+++ T7_vector_kernel/T6_7_main.cc
@@ -1,7 +1,8 @@
 // Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 // SPDX-License-Identifier: Apache-2.0
-// T6_main.cc: the board program of stage T6. Prefix on the A78, conv on the AIE, tail on the A78, checked
-// file by file.
+// T6_7_main.cc: the board program of stage T7. Prefix on the A78, conv on the AIE, tail on the A78, checked
+// file by file. It is T6_main.cc with the vector kernel of T7;
+// `diff ../T6_scalar_kernel/T6_main.cc T6_7_main.cc` shows every changed line.
 #include "unistd.h"
 #include "xil_cache.h"
 #include "xiltimer.h"
@@ -9,23 +10,23 @@
 #include <stdio.h>
 #include <stdlib.h>
 #include <string.h>
-#define MK_STAGE 6
+#define MK_STAGE 7
 // how many test files to run
 #ifndef MK_FILES
 #define MK_FILES MKD_NFILES
 #endif
 #define MK_CONV_REF // the conv of T5_stages.h stays, as mk_conv_ref: the A78 reference the AIE result is compared with
 #include "../T5_c_stages/T5_stages.h"
-#include "T6_conv_scalar.cc"
+#include "T7_conv_vec.cc"
 // One launch: the kernel on an MK_MR x MK_MC mesh of cores (array columns 3 .., rows 0..6). This call has to be
 // in this file: the compiler reads the mesh from it when it analyses the kernel.
 static void mk_launch(int8_t *X, int8_t *W, int8_t *Y) {
     aieSetDevice(0);
     aieArray device;
     aieMesh mesh = device.partition({3, 3 + MK_MC - 1, 0, 6}, MK_MR, MK_MC);
-    mk_conv_scalar<<<mesh>>>(X, W, Y);
+    mk_conv_vec<<<mesh>>>(X, W, Y);
 }
-#include "T6_host.h"
+#include "../T6_scalar_kernel/T6_host.h"
 
 static int8_t g_xq[(size_t)MK_FILES * MK_XQ];
 static int32_t g_mm[(size_t)MK_FILES * MK_MM], g_ref[MK_MM];
```

```bash
bash build.sh 7
bash run.sh 7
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
built work/t7.elf from ./T7_vector_kernel/T6_7_main.cc (mesh 2x4; log work/build_t7.log)
[mk] stage 7: 144 files, mesh 2x4, 62 files per batch, 4 launches per batch
[mk] RESULT stage 7 mesh 2x4: bit-exact files 144/144 vs the A78 int8 reference (0 values differ); 0 values differ from Python
[mk] RESULT stage 7 mesh 2x4: top-1 vs fp32 144/144, vs Python int8 144/144
[mk] PERF stage 7 mesh 2x4: 12 launches, AIE core 1.0319 ms/file, launch wall 5.9866 ms/file = 167.0 files/s (conv only)
[mk] END stage 7
```

- The counts must be complete and `0 values differ` twice, as in T6.
- The cores now need 1.03 ms per file instead of 132 ms, about 130 times less, and a launch still
  takes 93 ms (5.98 ms of launch wall per file x 62 files / 4 launches per batch). The time is no
  longer in the arithmetic.
- In `work/`: `t7.elf`, `build_t7.log`, `run_t7.log`.

## 4. Verification

```bash
pyenv/bin/python -I check.py 7
```

It prints `PASS stage 7` under the same conditions as T6: bit-exact with the A78 conv and with
Python on every test file, every label equal to fp32.
