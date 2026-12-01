---
name: gemmplanmesh
description: The dataflow-plan GEMM on a mesh other than 4 x 4 (gemm_plan `GP_HW_ROWS` / `GP_HW_COLS`, hip2aie `--mesh RxC`): 1 x 1, 2 x 2, 3 x 3, 2 x 4, 4 x 2, 4 x 6 ... Use for `share = "neighbor" needs an even number of mesh rows`, `A's strips have N readers, B's M`, `one stream per mesh row ... needs rows <= columns`, `its core buffers (16380 B from 0x78000) cannot hold its copy (2 slots of 8192 B)`, `[AIE ERROR] ... Invalid Repeat Count: 360` followed by `wait_io TIMEOUT` on the output shims, `could not find free space for SpaceSymbol ...facc in memory DMb` on a small mesh, or which layout / N a mesh allows.
---
<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# GEMM on any mesh (AIE2PS: 4 AIE rows x 36 columns)

`example/tileprogram/ccode/gemm_plan/gemm_plan_body.cc` picks one of two layouts (`GP_LAYOUT`, plain
arithmetic: `2 - (GP_HW_ROWS / 4) * (1 - 1 / GP_HW_COLS)`):

| layout | mesh | operands | N | notes |
|---|---|---|---|---|
| 1 shared 2 x 8 | exactly 4 rows, >= 2 columns | `.share = neighbor`: a hosted chunk is read by two cores from each other's memory | 2 x C x 64 | hosted-stream readers must agree: A = row pairs (2), B = row parities (R / 2) -> R = 4 only |
| 2 row / column broadcast | any R x C with R <= C (every N x N) | `.share = broadcast`: A one multicast stream per mesh row (MemTile ring, staged in column r), B one per mesh column (MemTile, `.keep`) | C x 64 | each core takes both operands on its own two S2MM channels |

M splits over the rows (layout 1: halves; layout 2: R strips) in 64-row tiles; at most 64 tiles per core
(see below for 64 itself). At most 27 output cores on aie2ps (packet ids).

## Measured (palmyra-14, int8, 7680 x N x 2560 unless noted, GOLDEN PASS)

| mesh | layout | N | steady | % of the mesh's peak |
|---|---|---|---|---|
| 4 x 4 | 1 | 512 | 1.435 ms | 85.65 % |
| 4 x 4 | 2 (forced) | 256 | 0.722 ms | 85.08 % |
| 4 x 2 | 1 | 256 | 1.417 ms | 86.74 % |
| 4 x 6 | 1 | 768 | 1.446 ms | 84.98 % |
| 3 x 3 | 2 | 192 | 0.922 ms | 88.81 % |
| 2 x 2 | 2 | 128 | 1.363 ms | 90.13 % |
| 2 x 4 | 2 | 256 | 1.369 ms | 89.75 % |
| 1 x 2 | 2 | 128 (M 4096) | 1.449 ms | 90.46 % |
| bf16 2 x 2 / fp16 3 x 3 | 2 | 128 / 192 | 9.72 / 6.50 ms | 25.3 / 25.2 % |

The broadcast layout was expected to be stream-bound near 50 % (16 B / cycle needed per core, two 4 B / cycle
channels); it measures ~90 %: do not predict it, measure it.

## Traps fixed on the way (2026-11-28)

- **3 x 3: `cannot hold its copy (2 slots of 8192 B)` from 16380 B.** A 3-way split gave the stand-in B windows
  2 x 8188 B. `flowtransfer_kernel.cpp` counted their capacity as `2 x round32(8188)` = 16384 and kept them;
  the real span is `round32(8188) + 8188` = 16380. Now `(buffers - 1) x round32(size) + size`.
- **4 x 6 at M = 7680: `Invalid Repeat Count: 360`, then `wait_io TIMEOUT`.** The gathered output puts 6 cores
  x 60 tiles on one shim S2MM channel, but a channel start repeats at most 256 times. `DfscheduleToApi` now
  splits such a start into n equal queued starts (n <= 4, the task queue; log `[DfscheduleToApi] start_io
  repeat 360 > 256: 2 queued starts of 180`), as `plandma.cpp` already did for the plan's own channels; an
  unsplittable count is a build error instead of a board hang.
- **Small mesh, float dtype: `could not find free space for SpaceSymbol ...facc`.** The broadcast plan has no
  `AIEHLC_PLAN_ACC` fallback, and its three ping-pong windows (24 KB each for bf16) plus the 16 KB fp32
  accumulator exceed a core: layout 2 floats take 64-byte K chunks (`GP_KC_HALF`).
- **1 x 1 hangs (`wait_io TIMEOUT`, input MM2S + output S2MM) at any M** -- not the tile count (2 x 2 with 64
  tiles / core passes, 90.2 %). With one core no `program_id` moves a block (`trace_routing.cpp` assigns a
  mesh axis only when rows / cols > 1), so no GEMM `#routing.tiling` is emitted (no `K-round`, no
  `OutputTileDescriptor` lines in the build log) and the output gather is left without its rounds. Refused:
  gemm_plan `static_assert(GP_HW_ROWS * GP_HW_COLS >= 2)`, hip2aie `--mesh 1x1` Unsupported. 1 x 2 works.
- Shape macros must be plain arithmetic (`GP_LAYOUT`, `GP_ES`, ...): aiehlc reads them from the source text and
  takes the first `#define` of an `#if` chain (skill gemmplandtypes).
