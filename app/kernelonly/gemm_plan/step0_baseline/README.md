<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# Step 0: baseline -- the generic path

The baseline: a kernel-only GEMM with scalar MACs and no options at all. Every core (pm, pn) of the 4 x 4 mesh computes 30 output tiles of 64 x 64; K is accumulated in core memory over 40 chunks of 64. A and B arrive per chunk through the DMA the compiler derives from the `aie::load_buffer` / `store_buffer` calls (`{.depth = 2}`: double buffered). The kernel ELF is loaded over MMIO at every launch.

**Problem:** C[7680 x 256] = A[7680 x 2560] . B[256 x 2560]^T, int8 in, int32 accumulate, low byte out (5.03 G MAC), 4 x 4 mesh of a VEK385 (1.25 GHz array, peak 16 x 512 MAC / cycle = 10.24 TMAC/s).

**What it uses:**

- scalar int8 multiply-add loop (`GEN_VECTOR 0`), int32 accumulator in core memory
- `aie::load_buffer` / `aie::store_buffer` with `{.depth = 2, .align = 32}`, `aie::release` / `aie::commit`
- 2 timed launches (`GEN_ITERS 2`)

**Expected (VEK385, steady per launch):** 3194.4 ms, **0.015 %** of the int8 peak, GOLDEN PASS. Scalar MACs: one multiply-add per cycle per core instead of 512. This is the reference the other steps are measured against.

**Measured 2026-12-09** (vek385-6, 1.25 GHz, this layout): 3193.7 ms, 0.015 %, GOLDEN PASS -- the same as this step built from the previous layout, run alternately in the same session.

| file | what |
|---|---|
| `step0_baseline.cc` | the entry: pragmas and knobs, then `#include "../common/gemm_generic_body.cc"` |
| `run.sh` | compile, and with `-board` run and check this step |

Shared code: `../common/gemm_generic_body.cc` (kernel and launch), `../common/gemm_generic_host.h` (host driver).

## Compile and test

```bash
# from the repository root, after `source <Vitis>/settings64.sh`
bash app/kernelonly/gemm_plan/step0_baseline/run.sh                                  # compile only
bash app/kernelonly/gemm_plan/step0_baseline/run.sh -board vek385-6 -host gomphus6   # + run, check GOLDEN and >= 0.95 x 0.015 %
```

The run prints `PERF SUMMARY ... steady <ms> ... (<pct> % of peak ...)` and `GOLDEN PASS`; `run.sh` ends with a `RESULT` line. Chapter: [tutorial/perfoptmize](../../../../tutorial/perfoptmize/README.md).
