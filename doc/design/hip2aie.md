# hip2aie: HIP and CPU GEMMs to aiehlc kernel-only programs

`src/frontend/hip2aie/` translates a GEMM written in ROCm HIP (any of the optimization levels of
`example/hip2aie/hip/gemm_hip.cpp`, up to MFMA kernels; the floating point kernels of
`example/hip2aie/hip/gemm_hip_fp.cpp`) or in plain scalar C (`example/hip2aie/cpu/gemm_cpu.c`,
`gemm_cpu_fp.c`) -- int8, bf16, fp16, bf32 (bf16 in / fp32 out) or fp32, on any mesh the AIE2PS array
holds -- into an aiehlc **kernel-only** program: `aie::port` tensors,
`aie::program_id`, and `aie::load_buffer` / `store_buffer` / `release` / `commit` blocks, from which aiehlc
derives the DMA, the routes and, at the plan level, the explicit dataflow plan. Tutorial:
[tutorial/hip2aie/](../../tutorial/hip2aie/README.md).

```
python -m frontend.hip2aie translate SRC (--kernel 'gemm_mf<64, 128, 64, 1>' | --function gemm_cpu) \
    --dim M=7680 --dim N=512 --dim K=2560 --level scalar|vector|plan -o OUT [--features ...] \
    [--mesh RxC] [--build] [--run -board palmyra-14 -host gomphus12]
```

## Pipeline

| stage | file | what it produces |
|---|---|---|
| source | `source.py` | launch statements (`hipLaunchKernelGGL` / `<<<>>>`), kernel and function signatures, a C expression evaluator and affine reader |
| trace | `trace.py`, `emu/` | the launch run on x86 at a small shape: per block and barrier phase, the byte ranges of every buffer read / written, LDS accesses, instruction counts, final buffer contents |
| recognize | `recognize.py` | **semantics proven** (the contraction, size roles, layouts, epilogue reproduce the kernel's output element for element) and the **organization read** from the trace (block / wave tile, blockIdx -> tile map, K chunk, staging, double buffering, LDS row padding, compute instruction, register block) |
| scalar body | `scalarbody.py` | for loop-written GEMMs (CPU, naive HIP): the accumulator declaration, reduction and epilogue statements, subscripts checked against the layout and rewritten to block accesses |
| map | `mapping.py` | the AIE decisions -- (topic, source fact, AIE construct, reason) rows -- and the emitter parameters |
| emit | `emit_aie.py`, `aie/hip2aie_aie.h` | `<name>.cc` (kernel + launch + host driver with the shared GOLDEN / PERF lines) and the headers it includes |
| provenance | `provenance.py` | the **source line** of every traced event (see below) grouped by role, cited by each decision and by `<- file line role` comments in the generated code |
| report | `report.py` | `hip2aie_report.md` / `.json` (decisions with their source lines, and a table of every role's lines with their text) |

### Provenance: which source lines each AIE construct stands for

The generated code is meant to be read against the source, so every construct carries a comment
`// <what> <- gemm_hip.cpp 197 A loads; 209,214 LDS stores; 184,185 __shared__`. The line numbers are
**measured, not searched for**: the runtime (`emu/hipemu_rt.cpp`) notes, per kind of event, its call site --
the return address of the `__tsan_readN` / `__tsan_writeN` hook (the instrumented access), of
`hipemu_syncthreads`, of every MFMA / `sdot4` / `__dp4a` / wmma / warp-collective entry -- with a count, the
access width and the first and last barrier phase it ran in (`{"ev":"site",...}` lines). `provenance.py`
resolves the addresses with `llvm-symbolizer --inlining` (base subtracted only for a PIE; the harness links
non-PIE) and keeps the frames of the user's file, innermost first, so an access inside a helper or lambda
(`gload`, `fetch`) gives the helper's line *and* the line that called it -- two call sites of one load
helper (before the K loop and inside it) are how the prefetch shows. `SourceMap` groups the sites into roles
(`load_A`, `lds_store`, `barrier`, `matrix`, `load_call`, ...; shared memory touched only in the last phase
is the `lds_epilogue`, e.g. wmma's `store_matrix_sync` into a shared tile); declarations that execute nothing
(`__shared__`, `__launch_bounds__`, `blockIdx` arithmetic) are found in the kernel's text and marked so.
`provenance.TOPIC_ROLES` says which roles each decision cites; `emit_aie._from` writes the comments, and for
the plan level `annotate_body` writes an annotated copy of `gemm_plan_body.cc` (comments above anchors of the
active int8 / float branch, never inside a macro continuation, moved above a statement that spans lines). The
annotation adds comment lines only (tested: the code lines equal an emission without it); comments go on
the line above a `#define` / `#pragma`, because aiehlc reads macro values from the text. The CUDA device
primitives are `always_inline` so their sites are the user's lines. The access width is reported, not used:
the x86 compiler may split a GPU vector copy (CUDA's `int4` read field by field shows as 4-byte loads).

### Why run the kernel instead of parsing it

An MFMA kernel's meaning is spread over lane arithmetic (`lane % 32`, `lane / 32`), LDS addressing and the
instruction's register layout; its tiling over template parameters and launch geometry. Running it answers
both questions exactly: the output proves *what* it computes, the access trace shows *how* it is organized.
Text is read only for what text states plainly (launch statements, signatures, the scalar statements L0
keeps).

### The x86 HIP emulation (`emu/`)

- `emu/hip/hip_runtime.h` replaces `<hip/hip_runtime.h>`: `threadIdx` / `blockIdx` / `blockDim` /
  `gridDim`, `__shared__` (a `static` in section `hipemu_lds`), `__syncthreads`, the MFMA / dot4 builtins,
  `hipLaunchKernelGGL`, and host API stubs so the whole file compiles with clang++.
- `emu/hipemu_rt.cpp`: every HIP thread of a block is a `ucontext` fiber. `__syncthreads` is a block
  barrier (the *phase* counter), an MFMA a wave rendezvous: 64 lanes deposit operands, the last computes the
  wave's result by the instruction's documented lane layout. Both MFMA layouts used
  (`v_mfma_i32_32x32x8i8`, `v_mfma_i32_16x16x16i8`) were checked against an MI210 (0 wrong).
- **The access recorder is `-fsanitize=thread` without its runtime**: the user translation unit is compiled
  with TSan instrumentation, which calls `__tsan_readN` / `__tsan_writeN` before every load and store;
  `hipemu_rt.cpp` (not instrumented) implements those as the recorder, filtering by the watched buffers and
  the LDS section. No source rewriting, and vector loads (`__tsan_read16`) are seen as such.
- The harness `#include`s the user file with `main` renamed and runs the ONE launch statement copied from the
  source, so the template arguments, grid and block expressions are the user's own.

#### Floating point (branch rom-nxn)

- `emu/hip/hip_fp_types.h` (+ `hip_bf16.h`, `hip_fp16.h`): `__hip_bfloat16` (16 bits, round to nearest even
  from float), `__half` = clang's `_Float16`, HIP's conversion intrinsics.
- `hipemu_rt.cpp`: `v_mfma_f32_32x32x8bf16_1k`, `_32x32x8f16`, `_32x32x2f32` as wave rendezvous with fp32
  sums; their lane layouts (A lane l = A[l % 32][kpl (l / 32) + j], the i8 instruction's D layout) were
  checked on the MI210: 0 / 1024 wrong for each. Counted per kind (`mfma_32x32x8bf16` ...).
- The harness fills float buffers with gplan_ref values (bf16 / fp16 v / 8, fp32 v / 1024), not random bits
  (NaN / inf). A templated kernel's `const T *` parameters get the launch's template arguments substituted.
- `recognize_gemm` for floats: the same 2 x 2 x 2 x 2 x 6 candidates, compared within the output type's
  rounding (bf16 2^-7, fp16 2^-10 relative) plus 2^-14 of the sum of |products| (GPU and AIE sum in
  different orders); the epilogue is `round` (to bf16 / fp16) or `none` (fp32 C).

#### A second language: CUDA (cuda2aie, branch cuda2aie)

`src/frontend/cuda2aie` reuses everything here with `kind` = `"cuda"` ([cuda2aie.md](cuda2aie.md)). What it
added to the shared code: the runtime's lanes per wave / warp (`g_warp`, 64 by default, 32 for CUDA) and a
warp rendezvous (`hipemu_warp_exchange`) for shuffles / votes / `__syncwarp`; `__dp4a` and wmma counters;
`trace.gpu_target(path, kernel, lang)` (`hip_target` = `"hip"`); `source.rewrite_chevrons` (a HIP file using
`<<<>>>` now traces too); `recognize` reads the warp width and the `dp4a` / `wmma_*` compute kinds;
`mapping.GPU` holds each language's words; `emit` / `report` take the tool name. hip2aie's outputs are
unchanged (its 23 tests pass on the same runtime).

## Trace shape

`trace_dims`: per size, the largest power of two dividing it (capped at 256), scaled by 2 / 1 / 3, so the
kernel's own tiling still divides it and the three sizes differ (a square shape cannot tell layouts or size
roles apart). 7680 x 512 x 2560 traces at 512 x 256 x 768 (3-17 s). A grid dimension with one block leaves
its tile step unidentified; `organization()` says so instead of guessing.

## Data types and meshes

| source dtype (in -> out) | gemm_plan `GP_DTYPE` | AIE microkernel |
|---|---|---|
| int8 -> int8 | 1 | `mmul<8,8,8,int8,int8>` (512 MAC / cycle) |
| bf16 -> bf16 | 2 | `mmul<8,8,8,bfloat16,bfloat16,accfloat>` (256) |
| fp16 -> fp16 | 3 | `mmul<8,8,8,float16,float16,accfloat>` (256) |
| bf16 -> fp32 (bf32) | 4 | bf16 mmul, the fp32 C tile is the accumulator |
| fp32 -> fp32 | 5 | `mmul<4,8,4,float,float,accfloat>` (emulated on AIE2PS) |

`--mesh RxC` (default 4x4; AIE2PS has 4 AIE rows): `plan` uses gemm_plan's layout 1 (shared 2 x 8, exactly
4 rows, N = 2 x C x 64) when R = 4 and C >= 2, else layout 2 (row / column broadcast, any R <= C, N = C x 64);
`scalar` / `vector` split M over the rows and N in C x tile columns per launch. At most 27 output cores
(packet ids). The plan level emits gemm_plan's body with the recognized shape, dtype, mesh and features as
`#define`s (`GP_M .. GP_LAYOUT, GP_RING, GP_KEEP, GP_PARTS`, `GP_A_SRC_KM / GP_B_SRC_KN`), so a C loop and
an MFMA kernel with the same facts get the same program. `scalar` keeps float statements, spelling HIP / C
types for the core (`__hip_bfloat16` / `__bf16` -> `bfloat16`, `__half` / `_Float16` -> `float16`,
`__float2bfloat16(x)` -> `(bfloat16)(x)`, ...) and float tiles are 32 x 32 (fp32 windows fit core memory).
`vector` is int8 only; `scalar` runs int8, bf16 and fp16 in typed windows and refuses bf32 / fp32 (aiehlc wires
one window element type per kernel and carries 32-bit windows as int32; in byte windows the generic path
derived only the K rounds of those float tiles -- `core window x 6 rounds` vs the kernel's tiles x 6), which
the plan level runs. A 1 x 1 mesh is refused (one core: no mesh axis to fit, no GEMM tiling, the
output gather would hang).

## Levels and decisions

| level | kernel | dataflow | measured (palmyra-14, 7680 x 512 x 2560) |
|---|---|---|---|
| `scalar` (L0) | the source's statements, subscripts rewritten (`acc += A_BLK(i, k) * B_BLK(j, k);`) | generic path, `.depth = 2` blocks; N/256 launches | 0.052 % (CPU source) |
| `vector` (L1) | `aie::mmul<8,8,8>` 2 x 2 block, host-packed operands | generic path + control-packet launch knobs | 28.6 % (HIP v6) |
| `plan` (L2) | `gemm_plan_tile.h` microkernel (two interleaved 2 x 2 blocks) | `.share = neighbor`, A `memtile_ring`, B `memtile` + `.keep`, `.parts = 2`, `persistent_kernel` | **85.29 %** (HIP v6), 85.65 % (C), GOLDEN PASS |

The decision table (`mapping.py`) is the transfer logic; the tutorial walks it row by row. The rule that
matters most: a GPU optimization transfers by its **intent**, not by its form.

- Double-buffered LDS (intent: overlap load and compute) -> `.depth = 2`, always -- on the MI210 it lost to
  occupancy (v4 60 % vs v3 70 %), on the AIE nothing competes with it.
- LDS padding (intent: avoid bank conflicts) -> `.parts = 2`, two cores walking a shared block's parts in
  opposite order.
- L2-cache reuse across blocks (implicit on the GPU) -> `.share = neighbor` + MemTile staging + `.keep`: the
  AIE has no cache, so the reuse factor read from the trace becomes an explicit plan.
- MFMA + register blocking -> `aie::mmul<8,8,8>` with 2 x 2 accumulator blocks.
- Cheap GPU launches -> `#pragma persistent_kernel` (an AIE launch that reloads the kernel costs ms).
- Coalesced 16-byte global loads, wave scheduling, occupancy tuning: no counterpart; dropped.

## Limits

- GEMMs in int8 -> int8 (int32 accumulation), bf16 -> bf16, fp16 -> fp16, bf16 -> fp32, fp32 -> fp32 (fp32
  accumulation); `vector` / `plan` write the low byte for int8 (`wrap`), `scalar` keeps the source's
  epilogue; `vector` is int8 only. Other operators are recognized as "not a GEMM".
- `plan` covers the shared-operand layout of `gemm_plan` on a 4 x 4 mesh (N = 512, M % 256, K % 128);
  `scalar` / `vector` need M % 256, N % 256, K % 64 (the generic path holds one 64-column slice per core,
  so N > 256 becomes N / 256 launches).
- C stored N x M is refused; a K-major A or B is transposed by the host (an int8 transpose is not a DMA
  operation).
- Launch arguments must be plain variables (the harness binds them by name).

## Tests

`src/frontend/hip2aie/test/test_hip2aie.py` (26 tests, no GPU / board): launch and signature reading,
trace + recognition of v0, v1, v2, v3, v5, v6, the int8 and float CPU functions and the bf16 / fp16 / fp32
MFMA kernels, scalar-body extraction (source lines checked), mapping refusals, plan features, meshes,
float spelling, emitted programs (all levels, transposed B), provenance (v4's roles at their exact lines,
annotation adds comments only, the tutorial listings in sync -- `tutorial/hip2aie/make_listings.py --check`).

The tutorial's chapters 4 and 5 (`tutorial/hip2aie/04_source_to_target.md`, `05_primitives.md`, and
cuda2aie's 3 and 4) show the whole source next to the whole generated code; their code blocks are filled
from `tutorial/<tool>/listings/`, which `make_listings.py` writes by running the translator.
