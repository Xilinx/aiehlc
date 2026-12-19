<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# Step 1: vector -- the generic path

The same GEMM with a vector kernel: `aie::mmul<8, 8, 8>` (one 512-MAC instruction per cycle) in a 2 x 2 register block. The host packs A and B into mmul operand order, so every operand is one aligned 64-byte load. The int32 accumulators are reloaded from / stored to core memory once per K chunk.

**Problem:** C[7680 x 256] = A[7680 x 2560] . B[256 x 2560]^T, int8 in, int32 accumulate, low byte out (5.03 G MAC), 4 x 4 mesh of a VEK385 (1.25 GHz array, peak 16 x 512 MAC / cycle = 10.24 TMAC/s).

**What it uses:**

- `aie::mmul<8, 8, 8, int8_t, int8_t>` 2 x 2 register block (`mul` / `mac`), `aie::load_v<64>` / `store_v`
- accumulators in core memory between K chunks, `to_vector<int8_t>(0)` for the output
- `{.depth = 2, .align = 64}` loads

**Expected (VEK385, steady per launch):** 99.25 ms, **0.5 %** of the int8 peak, GOLDEN PASS. ~33 x faster than step 0, but still 0.5 %: the launch (kernel load + BD setup over MMIO, partition teardown) now dominates.

**Measured 2026-12-09** (vek385-6, 1.25 GHz, this layout): 98.3-98.5 ms, 0.50 %, GOLDEN PASS -- the same as this step built from the previous layout, run alternately in the same session.

| file | what |
|---|---|
| `step1_vector.cc` | the entry: pragmas and knobs, then `#include "../common/gemm_generic_body.cc"` |
| `run.sh` | compile, and with `-board` run and check this step |

Shared code: `../common/gemm_generic_body.cc` (kernel and launch), `../common/gemm_generic_host.h` (host driver).

## Compile and test

```bash
# from the repository root, after `source <Vitis>/settings64.sh`
bash app/kernelonly/gemm_plan/step1_vector/run.sh                                  # compile only
bash app/kernelonly/gemm_plan/step1_vector/run.sh -board vek385-6 -host gomphus6   # + run, check GOLDEN and >= 0.95 x 0.5 %
```

The run prints `PERF SUMMARY ... steady <ms> ... (<pct> % of peak ...)` and `GOLDEN PASS`; `run.sh` ends with a `RESULT` line. Chapter: [tutorial/perfoptmize](../../../../tutorial/perfoptmize/README.md).
