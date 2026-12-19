# T8. The cheap launch

[README](../README.md) | previous: [T7 vector kernel](../T7_vector_kernel/T7_vector_kernel.md) | next: [T9 worker cores](../T9_worker_cores/T9_worker_cores.md)

## 1. Purpose

The same kernel, the same bits, with a launch cut from 93 ms to under 2 ms.

In T7 the ARM core programs the array through the configuration bus at every launch: it loads
the kernel on each core, writes the buffer descriptors of every DMA channel (each core reads 992
rounds per launch), and feeds them while the cores run. The cores wait for it. Eight `#pragma`s
at the top of the main file move that work off the bus (the table has six rows: its second row
holds three pragmas):

| Pragma | What changes |
|---|---|
| `KERNELCONFIGOFFLOAD` | each core programs its own DMA descriptors and locks; the ARM core no longer writes them |
| `control_plan_op_control_packet`, `CONTROL_PLAN_GROUP_REG_WRITE`, `control_plan_shim_bd_ctrl` | the kernel load, the core enable, the lock set-up and the shim descriptors travel as control packets on a stream |
| `control_packet_mode(aot)` | the packets are built at compile time |
| `control_plan_dedicated_shim` | that stream gets its own array column (the "spine"); the build fails instead of falling back to the bus |
| `aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)` | the partition stays up between launches |
| `output_tile_major` | each core's records are written back to back in the output buffer |

## 2. Steps

| File | New / changed | What |
|---|---|---|
| [`T8_launch.h`](T8_launch.h) | new | the host side of the cheap launch: uncached launch buffers, where a record is in the output buffer |
| [`T6_8_main.cc`](T6_8_main.cc) | `T6_7_main.cc` changed | the eight pragmas, `T8_launch.h`, the partition with the spine column, two runtime calls before the launch |

The pragmas need three small changes on the host side:

- the partition gets one more column on the left for the spine: columns 2 to 6 instead of 3 to 6;
- the launch buffers are allocated outside the ARM caches, so no launch has to flush them (the
  `__Runtime_*` functions are those of the aiehlc runtime, which every ELF of `build.sh` links);
- `output_tile_major` changes where a record is in the output buffer (`MK_YOFF`).

`T8_launch.h` defines `MK_ALLOC` and `MK_YOFF`; `T6_host.h` of T6 uses its own definitions only
when nobody defined them before, so it is included unchanged, after `T8_launch.h`.

What changes in the main file:

```diff
--- T7_vector_kernel/T6_7_main.cc
+++ T8_cheap_launch/T6_8_main.cc
@@ -1,8 +1,20 @@
 // Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 // SPDX-License-Identifier: Apache-2.0
-// T6_7_main.cc: the board program of stage T7. Prefix on the A78, conv on the AIE, tail on the A78, checked
-// file by file. It is T6_main.cc with the vector kernel of T7;
-// `diff ../T6_scalar_kernel/T6_main.cc T6_7_main.cc` shows every changed line.
+// T6_8_main.cc: the board program of stage T8. Prefix on the A78, conv on the AIE, tail on the A78, checked
+// file by file. It is T6_main.cc with the launch through control packets of T8 (and the changes of the stages between);
+// `diff ../T6_scalar_kernel/T6_main.cc T6_8_main.cc` shows every changed line.
+#pragma output_tile_major
+// do not tear the partition down after a launch: the next launch reuses it
+#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
+// the cores program their own DMA descriptors and locks; the host no longer writes them over the configuration bus
+#pragma KERNELCONFIGOFFLOAD
+// the kernel load, the core enable, the lock set-up and the shim descriptors travel as control packets, through one
+// spare array column (the "spine"), built at compile time (aot); dedicated_shim: fail the build rather than fall back
+#pragma control_plan_op_control_packet
+#pragma CONTROL_PLAN_GROUP_REG_WRITE
+#pragma control_plan_dedicated_shim
+#pragma control_plan_shim_bd_ctrl
+#pragma control_packet_mode(aot)
 #include "unistd.h"
 #include "xil_cache.h"
 #include "xiltimer.h"
@@ -10,20 +22,24 @@
 #include <stdio.h>
 #include <stdlib.h>
 #include <string.h>
-#define MK_STAGE 7
+#define MK_STAGE 8
 // how many test files to run
 #ifndef MK_FILES
 #define MK_FILES MKD_NFILES
 #endif
 #define MK_CONV_REF // the conv of T5_stages.h stays, as mk_conv_ref: the A78 reference the AIE result is compared with
 #include "../T5_c_stages/T5_stages.h"
-#include "T7_conv_vec.cc"
+#include "T8_launch.h"
+#include "../T7_vector_kernel/T7_conv_vec.cc"
 // One launch: the kernel on an MK_MR x MK_MC mesh of cores (array columns 3 .., rows 0..6). This call has to be
 // in this file: the compiler reads the mesh from it when it analyses the kernel.
 static void mk_launch(int8_t *X, int8_t *W, int8_t *Y) {
+    __Runtime_ctrl_high_throughput_enable(1); // required for the control-packet path
+    __Runtime_ctrl_pmap_enable(0);
     aieSetDevice(0);
     aieArray device;
-    aieMesh mesh = device.partition({3, 3 + MK_MC - 1, 0, 6}, MK_MR, MK_MC);
+    // one more column on the left: column 2 is the control spine, columns 3 .. are the mesh
+    aieMesh mesh = device.partition({2, 2 + MK_MC, 0, 6}, MK_MR, MK_MC);
     mk_conv_vec<<<mesh>>>(X, W, Y);
 }
 #include "../T6_scalar_kernel/T6_host.h"
```

```bash
bash build.sh 8
bash run.sh 8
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
built work/t8.elf from ./T8_cheap_launch/T6_8_main.cc (mesh 2x4; log work/build_t8.log)
[mk] stage 8: 144 files, mesh 2x4, 62 files per batch, 4 launches per batch
[mk] RESULT stage 8 mesh 2x4: bit-exact files 144/144 vs the A78 int8 reference (0 values differ); 0 values differ from Python
[mk] RESULT stage 8 mesh 2x4: top-1 vs fp32 144/144, vs Python int8 144/144
[mk] PERF stage 8 mesh 2x4: 12 launches, AIE core 0.0997 ms/file, launch wall 0.1073 ms/file = 9317.7 files/s (conv only)
[mk] END stage 8
```

- The counts must be complete and `0 values differ` twice.
- `AIE core` is now within 10 % of `launch wall`: a launch is the cores computing, and little else.
- `AIE core` fell from 1.03 ms to 0.10 ms per file with the same kernel. The figure is the time from
  a core's start to its last result. In T7 that time included the core's waits for the ARM core
  (see 1. Purpose); now the cores no longer wait for it.
- The rate printed here is the conv alone. The prefix and the tail still run on one ARM core,
  outside the timed part.
- In `work/`: `t8.elf`, `build_t8.log`, `run_t8.log`.

## 4. Verification

```bash
pyenv/bin/python -I check.py 8
```

It prints `PASS stage 8` under the same conditions as T6: bit-exact with the A78 conv and with
Python on every test file, every label equal to fp32.

| What you see | Cause and fix |
|---|---|
| the build stops with a message about the dedicated shim | The partition has no spare column: it must be `{2, 2 + MK_MC, 0, 6}`. |
| values differ only for some cores | `MK_YOFF` of `T8_launch.h` is not the one in use: `T8_launch.h` must be included before `T6_host.h`. |
