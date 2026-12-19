<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# Step 3: memtile -- the dataflow plan

The dataflow plan: the 2 x 8 shared-operand layout. A is split in 2 strips (mesh row pairs) and B in 8 strips; core (pm, pn) computes A strip pm >> 1 x B strip pn + 4 (pm & 1), 60 tiles of 64 x 64 x 2560. Every A / B chunk stream is hosted in one core and read by its neighbour too, so each stream feeds two cores. The streams are staged through the MemTiles: A through a FIFO ring of 2 buffers, B loaded every launch. The kernel is the chunk pipeline of `gemm_plan_tile.h`.

**Problem:** C[7680 x 512] = A[7680 x 2560] . B[512 x 2560]^T, int8 in, int32 accumulate, low byte out (10.07 G MAC), 4 x 4 mesh of a VEK385 (1.25 GHz array, peak 16 x 512 MAC / cycle = 10.24 TMAC/s).

**What it uses:**

- `aie::load_buffer(..., {.share = aie::share::neighbor, .stage = aie::stage::memtile_ring, .ring = 2})` (A)
- `{.share = neighbor, .stage = aie::stage::memtile, .keep = false}` (B)
- `aie::mmul<8, 8, 8>` chunk pipeline (`src/aiednn/engine/micro/gemm_plan_tile.h`): 8 accumulators, ping-pong operand registers, chunk boundaries overlapped with the next chunk's loads
- the step 2 pragmas; the kernel reloaded every launch

**Expected (VEK385, steady per launch):** 1.497 ms, **65.7 %** of the int8 peak, GOLDEN PASS. Each stream now feeds two cores and the MemTiles absorb DDR jitter. Left: B is re-read from DDR every launch, and the kernel is reloaded every launch.

**Measured 2026-12-09** (vek385-6, 1.25 GHz, this layout): 1.502-1.503 ms, 65.4 %, GOLDEN PASS -- the same as this step built from the previous layout, run alternately in the same session.

| file | what |
|---|---|
| `step3_memtile.cc` | the entry: pragmas and knobs, then `#include "../common/gemm_plan_body.cc"` |
| `run.sh` | compile, and with `-board` run and check this step |

Shared code: `../common/gemm_plan_body.cc` (kernel and launch), `../common/gemm_plan_host.h` (host driver), `../common/gemm_plan_config.cc` (knobs, derived sizes).

## Compile and test

```bash
# from the repository root, after `source <Vitis>/settings64.sh`
bash app/kernelonly/gemm_plan/step3_memtile/run.sh                                  # compile only
bash app/kernelonly/gemm_plan/step3_memtile/run.sh -board vek385-6 -host gomphus6   # + run, check GOLDEN and >= 0.95 x 65.7 %
```

The run prints `PERF SUMMARY ... steady <ms> ... (<pct> % of peak ...)` and `GOLDEN PASS`; `run.sh` ends with a `RESULT` line. Chapter: [tutorial/perfoptmize](../../../../tutorial/perfoptmize/README.md).
