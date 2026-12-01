---
name: widemeshgather
description: A mesh wider than 4 columns (2 x 8, 1 x 8 kernel-only kernel with a gathered output) builds with `flowcheck: OK` but hangs on the board -- `wait_io TIMEOUT` on a few input shims (`ch=1 dir=1`) and one output shim (`dir=0`), only some columns; `[OOO ShimBD] tile 7 bd_id=16`; routing.cc packet ids of a mesh row skip 16 (12 13 14 15 17 ...) while `[KernelConfigOffload] plan ... pktId=` counts 12..19; a one-row mesh whose output is wrong everywhere; "does a wider mesh make the launch faster".
---
<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# Gathered outputs on a mesh wider than 4 columns

Found bringing the Qwen GEMV (`src/APP/qwen/aie/`, `-DQG_MR=2 -DQG_MC=8`) to 2 x 8. Three separate causes, all
silent before (the build passed, flowcheck passed, the board hung or computed garbage):

| symptom | cause | fix (in the tree) |
|---|---|---|
| hang; `[OOO ShimBD] ... bd_id=16` | every mesh row's gather ended on the LAST column's shim; an out-of-order gather takes one shim BD per core, so two 8-core gathers want 16 + the plan's own BDs of a 16-BD shim; the fallback id aliased another BD | `dmaptodmaphop.cpp`: a gather of more than 4 cores goes to a column of its own cores that holds no gather yet; `passdmaphoptoroutinghw.cpp` allocates next to that column so routing ends where dmaphop said; `flowtransfer_host.cpp` now stops with `[OOO ShimBD] ERROR ... no free BD` instead of guessing an id |
| hang on some columns of ONE mesh row; routing ids skip 16 | `allocatePktId` handed out ids one by one and stepped over the control plane's reserved id 16, but the host BDs and the kernel address a gather's cores as `basePacketId + index` -- the later cores' packets matched no switch slot | `ResourceMgr::allocatePktIdRun(n)`: a gather takes a run of consecutive ids. Check: `grep -o 'DMA, 0, 0, XAie_PacketInit([0-9]*' routing.cc` per row must be consecutive and equal the `[KernelConfigOffload] plan ... pktId=` values |
| one-row mesh (1 x 8): output wrong everywhere, no hang | dim 0 split by `p1` with the core's loop on the same dim took the GEMM flat-tile path, whose gather order is not the kernel's | `viewLinearSplit` also takes one mesh row (`c = p1`): routed as `(1, C s rowElems)` like the multi-row case |

Also: a block that is the same for every core (`.share = broadcast`, offsets independent of both program ids) is
streamed per mesh column when the mesh is wider than tall (`kernel_trace.cpp checkBlockOpts`), per row otherwise --
a row stream on 2 x 8 would be one multicast across all 8 columns.

## A wider mesh did not make the Qwen launch faster (measured, palmyra-14, 2026-11-27)

| mesh | launch | without compute (`-DQG_NOCOMPUTE=1`) |
|---|---|---|
| 4 x 4 (16 cores, 4 columns) | 0.352 ms | 0.342 ms |
| 2 x 8 (16 cores, 8 columns) | 0.368 ms | 0.363 ms |
| 1 x 8 (8 cores) | 0.681 ms | 0.356 ms |
| 2 x 4 (8 cores) | 0.678 ms | -- |

`--profiling`: 97 % of a steady launch is `wait_io`. The floor (~0.34 ms for 8.9 MB = 26 GB/s) moves with neither
the column count nor the per-core rate: it is the board's total DDR read rate for contiguous per-column reads on the
default PDI, not a shim, stream or core limit. More columns only help together with per-column DRAM-channel
placement (the PDI team's zone plans), or with fewer bytes per launch.
