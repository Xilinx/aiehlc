---
name: h2aprovenance
description: hip2aie / cuda2aie source-line provenance -- the `<- gemm_hip.cpp 197 A loads` comments in generated code, the report's "Source lines by role" table, the tutorial listings (`tutorial/hip2aie/make_listings.py`); every line reads 0 / no `<-` comments at all, a line points into a header instead of the user's file, a vector load reported with the wrong width, an epilogue's shared-memory tile reported as staging, a comment landing mid-statement, `make_listings.py --check` failing.
---
<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# Source-line provenance in hip2aie / cuda2aie

Why it exists: the user asked (2026-12-01) that the hip2aie / cuda2aie tutorials show the GPU source and the
AIE code after conversion **side by side**, with comments in the target code naming the source it came from,
and a per-primitive mapping tutorial. Result: `tutorial/hip2aie/04_source_to_target.md`, `05_primitives.md`,
`tutorial/cuda2aie/03_source_to_target.md`, `04_primitives.md`, listings in `tutorial/<tool>/listings/`.

## How the lines are obtained (do not replace with a text search)

1. `emu/hipemu_rt.cpp` notes a call site per event kind: the return address of each `__tsan_readN/writeN`
   hook (`RA` macro), of `hipemu_syncthreads`, of every MFMA / sdot4 / dp4a / wmma / warp-exchange entry,
   with count, access width and first / last barrier phase -> `{"ev":"site","pc":..,"base":..,...}`.
2. `provenance.symbolize`: `llvm-symbolizer --inlining` on the harness, keeps user-file frames innermost
   first (`Site.line`, `Site.chain`). `SourceMap` groups them into roles; `TOPIC_ROLES` maps decisions to
   roles; `emit_aie._from` / `annotate_body` write the comments.
3. `make_listings.py` runs the real translator for every job and syncs the chapter blocks between
   `<!-- listing: path from=".." to="}" numbered -->` and `<!-- /listing -->`.

## Traps (each one was hit)

| symptom | cause | fix |
|---|---|---|
| every `Site.line` is 0 | the harness links **non-PIE**: subtracting the `dladdr` base gives a meaningless offset | the runtime prints absolute `pc` and `base`; `symbolize` subtracts the base only when the ELF's `e_type` is `ET_DYN` (byte 16 == 3) |
| a CUDA primitive's line is in `cuda_runtime.h` / `mma.h` | the wrapper was not inlined, so the return address is the header's | `CUDAEMU_INL` (`always_inline`) on `__dp4a`, shuffles, votes, `__syncwarp`, `__ldg`, `atomicAdd`; `always_inline` on the wmma functions |
| CUDA `int4` loads reported as 4-byte | the x86 compiler splits the struct copy when `.x .y .z .w` are read separately | the width is *reported* (`... in the x86 trace`), never used as a fact; code comments omit it |
| wmma `store_matrix_sync(Cs, ..)` listed as staging, `Cs` reads as operand reads | shared memory used after the K loop is the epilogue | sites whose first phase is the last phase -> role `lds_epilogue` |
| `__syncwarp` labelled "shuffle" | one role for all warp collectives | role title "warp collectives" |
| a `<-` comment between `x =` and its right-hand side | the anchor line continues a statement | `annotate_body` moves the comment above a line ending in `=`, `(` or `,` |
| a knob value read wrong by aiehlc | aiehlc reads macro values from the text | comments go on the line ABOVE a `#define` / `#pragma`, never after it |
| `make_listings.py --check` fails | a listing or the translator changed | run `python3 tutorial/hip2aie/make_listings.py` (translates every job, ~1 min), commit listings + chapters |
| `line_of` in a test finds the wrong line | the same text exists in an earlier version (v2's `__dp4a`, STAGES = 1's `sstore(0)`) | search after the kernel's signature / an anchor line |

## Checks

- `ProvenanceTests` in both test files: exact role lines (looked up by text), annotation adds comment lines
  only (code lines equal to an emission without `smap`), listings in sync.
- Board (palmyra-14, 2026-12-01): the annotated programs build and pass -- HIP v4 `plan` 87.03 %, `vector`
  24.6 %, CUDA v4 `plan` 87.14 %, all `out_crc fac2dd74`.
