<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# gemm_engine at 512 x 512 x 512

**Mesh:** 4 x 4 (16 cores). **Instance:** `gemm_engine<512, 512, 512, 4, 8, 1, 2>`, int8 `C = A . B^T`, int32 accumulate, low byte out.

`gemm_512.cc` only sets the shape (`GP_M / GP_N / GP_K`), the mesh width (`GP_HW_COLS`) and A's ring (`GT_RING`) and
includes the program `../gemm_template.cc` (pragmas, the template, the launch, the host driver).

## Performance

| run | steady per GEMM | % of the 16-core int8 peak | device time (wait_io) | host launch |
|---|---|---|---|---|
| 1 | 0.032 ms | 41.1 % | -- | -- |
| 2 | 0.031 ms | 42.5 % | 0.024 ms (55.7 %) | 0.007 ms |

The ideal is 13.1 us (134 M MAC). Each core computes 4 output tiles over 4 K chunks -- too little work to hide the
fixed cost of a launch: the device side takes 24 us (filling and draining the MemTile streams and the 2 x 8 sharing
for a few chunks) and the host 7 us (go locks, BD re-arm, completion poll). At this size the cost is the launch, not
the MACs; more work per launch (a batch of GEMMs per host call, or a larger K) is what raises the %.

Measured on vek385-3 (rev A, AIE array 1250 MHz measured in the run), 2026-12-09, 8 timed runs per build, steady =
median of runs 2..8 (run 1 also loads the kernel), every run GOLDEN PASS (a sample of C bit-exact against the CPU).
Raw logs: `/tmp/gemm_plan_$USER/<name>.board.log` of `run.sh`.

```bash
bash app/kernelonly/gemm_plan/template/gemm_512/run.sh                                  # compile only
bash app/kernelonly/gemm_plan/template/gemm_512/run.sh -board vek385-3 -host gomphus3   # + run on a board, GOLDEN check
```
