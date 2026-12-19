<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# gemm_engine at 1024 x 1024 x 1024

**Mesh:** 4 x 8 (32 cores; N = 2 x 8 x 64). **Instance:** `gemm_engine<1024, 1024, 1024, 8, 8, 1, 2>`, int8 `C = A . B^T`, int32 accumulate, low byte out.

`gemm_1024.cc` only sets the shape (`GP_M / GP_N / GP_K`), the mesh width (`GP_HW_COLS`) and A's ring (`GT_RING`) and
includes the program `../gemm_template.cc` (pragmas, the template, the launch, the host driver).

## Performance

| run | steady per GEMM | % of the 32-core int8 peak | device time (wait_io) | host launch |
|---|---|---|---|---|
| 1 | 0.106 ms | 49.3 % | -- | -- |
| 2 | 0.107 ms | 49.2 % | 0.093 ms (56.4 %) | 0.012 ms |

The ideal on 32 cores is 52.4 us (1.07 G MAC). Each core computes 8 tiles over 8 K chunks; as for 512 the launch's
fixed part (stream fill / drain, 12 us of host) is a large share. On 16 cores the same GEMM needs N = 512 per launch
(two launches).

Measured on vek385-3 (rev A, AIE array 1250 MHz measured in the run), 2026-12-09, 8 timed runs per build, steady =
median of runs 2..8 (run 1 also loads the kernel), every run GOLDEN PASS (a sample of C bit-exact against the CPU).
Raw logs: `/tmp/gemm_plan_$USER/<name>.board.log` of `run.sh`.

```bash
bash app/kernelonly/gemm_plan/template/gemm_1024/run.sh                                  # compile only
bash app/kernelonly/gemm_plan/template/gemm_1024/run.sh -board vek385-3 -host gomphus3   # + run on a board, GOLDEN check
```
