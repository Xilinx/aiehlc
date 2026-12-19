<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# gemm_engine at 4096 x 4096 x 4096

**Mesh:** 4 x 4 (16 cores), 8 launches of the 4096 x 512 x 4096 instance. **Instance:** `gemm_engine<4096, 512, 4096, 4, 8, 0, 2>` x 8 launches (one 512-row slice of B and of C each), int8 `C = A . B^T`, int32 accumulate, low byte out.

`gemm_4096.cc` only sets the shape (`GP_M / GP_N / GP_K`), the mesh width (`GP_HW_COLS`) and A's ring (`GT_RING`) and
includes the program `../gemm_template.cc` (pragmas, the template, the launch, the host driver).

## Performance

| run | steady per GEMM (8 launches) | % of the 16-core int8 peak |
|---|---|---|
| 1 | 9.052 ms | 74.1 % |
| 2 | 9.056 ms | 74.1 % |

The same instance with B kept and launched on one B (4096 x 512 x 4096, `--define GP_M=4096 --define GP_K=4096
--define GT_RING=8` of the default program): 0.969 ms, 86.6 %; with B not kept: 1.030 ms, 81.5 %.

The ideal is 6.71 ms (68.7 G MAC). One instance has N = 2 x 4 x 64 = 512, so the GEMM runs as 8 launches with
A laid out once and B / C stepping by a 512-row slice (`../../common/gemm_nslice_host.h`, `GT_NSLICES 8`). B changes every
launch, so it is not kept in the MemTiles (`GT_KEEP 0`, 86.6 -> 81.5 % per launch), and each launch runs on its
own (`__Runtime_plan_ahead(1)`): with the runtime's default look-ahead (the next launches' channel starts queued
while one runs) a launch read part of the previous launch's B slice -- 8 % of C wrong. That costs another ~4 %
(with look-ahead: 8.63 ms, 77.8 %, wrong). A runtime image group (one host call for the 8 launches, the shim BDs
stepping by one slice) took 7.92 ms (84.4 %) but stepped only C, not B -- also wrong, not used. A single 4 x 32 launch (N 4096) is not an
option: aiehlc does not build that mesh, and every column would read all of A (~600 GB/s at the peak).

Measured on vek385-3 (rev A, AIE array 1250 MHz measured in the run), 2026-12-09, 8 timed runs per build, steady =
median of runs 2..8 (run 1 also loads the kernel), every run GOLDEN PASS (a sample of C bit-exact against the CPU).
Raw logs: `/tmp/gemm_plan_$USER/<name>.board.log` of `run.sh`.

```bash
bash app/kernelonly/gemm_plan/template/gemm_4096/run.sh                                  # compile only
bash app/kernelonly/gemm_plan/template/gemm_4096/run.sh -board vek385-3 -host gomphus3   # + run on a board, GOLDEN check
```
