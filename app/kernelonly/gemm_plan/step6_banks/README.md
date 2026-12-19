<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# Step 6: banks -- the dataflow plan

Step 5, plus `{.parts = 2}`: each chunk's two row halves are placed in different core memory banks, and the two readers of a chunk walk them in opposite order, so they rarely hit the same bank in the same cycle.

**Problem:** C[7680 x 512] = A[7680 x 2560] . B[512 x 2560]^T, int8 in, int32 accumulate, low byte out (10.07 G MAC), 4 x 4 mesh of a VEK385 (1.25 GHz array, peak 16 x 512 MAC / cycle = 10.24 TMAC/s).

**What it uses:**

- `{.parts = 2}` on A and B (`x.part(i)` in the kernel)
- everything else as step 5

**Expected (VEK385, steady per launch):** 1.148 ms, **85.6 %** of the int8 peak, GOLDEN PASS. The big step: bank conflicts were the largest remaining loss. This is ~85 % of the peak.

**Measured 2026-12-09** (vek385-6, 1.25 GHz, this layout): 1.135-1.136 ms, 86.6 %, GOLDEN PASS -- the same as this step built from the previous layout, run alternately in the same session.

| file | what |
|---|---|
| `step6_banks.cc` | the entry: pragmas and knobs, then `#include "../common/gemm_plan_body.cc"` |
| `run.sh` | compile, and with `-board` run and check this step |

Shared code: `../common/gemm_plan_body.cc` (kernel and launch), `../common/gemm_plan_host.h` (host driver), `../common/gemm_plan_config.cc` (knobs, derived sizes).

## Compile and test

```bash
# from the repository root, after `source <Vitis>/settings64.sh`
bash app/kernelonly/gemm_plan/step6_banks/run.sh                                  # compile only
bash app/kernelonly/gemm_plan/step6_banks/run.sh -board vek385-6 -host gomphus6   # + run, check GOLDEN and >= 0.95 x 85.6 %
```

The run prints `PERF SUMMARY ... steady <ms> ... (<pct> % of peak ...)` and `GOLDEN PASS`; `run.sh` ends with a `RESULT` line. Chapter: [tutorial/perfoptmize](../../../../tutorial/perfoptmize/README.md).
