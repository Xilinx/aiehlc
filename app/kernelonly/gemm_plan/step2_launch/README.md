<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# Step 2: launch -- the generic path

The launch is the bottleneck, so take it off the host's MMIO path: no partition teardown between launches, the kernel ELF and the core start over the control-packet plane (a warm reload resends only reset + data), the cores program their own DMA (KERNELCONFIGOFFLOAD), the output as whole tiles (one shim BD walks every round), and uncached operand buffers.

**Problem:** C[7680 x 256] = A[7680 x 2560] . B[256 x 2560]^T, int8 in, int32 accumulate, low byte out (5.03 G MAC), 4 x 4 mesh of a VEK385 (1.25 GHz array, peak 16 x 512 MAC / cycle = 10.24 TMAC/s).

**What it uses:**

- `#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)`
- `#pragma control_plan_op_control_packet`, `#pragma control_packet_mode(aot)`
- `#pragma KERNELCONFIGOFFLOAD`, `#pragma output_tile_major`
- the step 1 kernel unchanged (`GEN_LAUNCH 1`)

**Expected (VEK385, steady per launch):** 2.042 ms, **24.1 %** of the int8 peak, GOLDEN PASS. The kernel is unchanged; only the launch path is. Now each core waits on its own two input streams: the operands, not the launch, limit the time.

**Measured 2026-12-09** (vek385-6, 1.25 GHz, this layout): 2.030-2.035 ms, 24.2 %, GOLDEN PASS -- the same as this step built from the previous layout, run alternately in the same session.

| file | what |
|---|---|
| `step2_launch.cc` | the entry: pragmas and knobs, then `#include "../common/gemm_generic_body.cc"` |
| `run.sh` | compile, and with `-board` run and check this step |

Shared code: `../common/gemm_generic_body.cc` (kernel and launch), `../common/gemm_generic_host.h` (host driver).

## Compile and test

```bash
# from the repository root, after `source <Vitis>/settings64.sh`
bash app/kernelonly/gemm_plan/step2_launch/run.sh                                  # compile only
bash app/kernelonly/gemm_plan/step2_launch/run.sh -board vek385-6 -host gomphus6   # + run, check GOLDEN and >= 0.95 x 24.1 %
```

The run prints `PERF SUMMARY ... steady <ms> ... (<pct> % of peak ...)` and `GOLDEN PASS`; `run.sh` ends with a `RESULT` line. Chapter: [tutorial/perfoptmize](../../../../tutorial/perfoptmize/README.md).
