<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# Using an aiednn kernel template: the int8 GEMM `gemm_engine`

[`src/aiednn/engine/gemm/gemm_engine.cc`](../../../../src/aiednn/engine/gemm/gemm_engine.cc) is the kernel of step 7
written once as a C++ template:

```cpp
template <int MDIM, int NDIM, int KDIM, int MCOLS, int RING, int KEEP, int PARTS>
__global__ void gemm_engine(aie::port<input_window_int8 *, aie::IFM, aie::shape<MDIM, KDIM>> a,
                            aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<NDIM, KDIM>> b,
                            aie::port<output_window_int8 *, aie::OFM, aie::shape<MDIM, NDIM>> c);
```

| parameter | meaning | limits |
|---|---|---|
| `MDIM x NDIM x KDIM` | `C[M x N] = A[M x K] . B[N x K]^T`, int8 in, int32 accumulate, low byte out | `MDIM % 128 == 0`, `NDIM == 2 x MCOLS x 64`, `KDIM % 128 == 0`, `KDIM >= 256` |
| `MCOLS` | mesh columns; the mesh is 4 x MCOLS | `>= 2` |
| `RING` | A's MemTile FIFO ring, buffers of 2 chunks | `2..10`, divides `(MDIM / 128) x (KDIM / 128) / 2` |
| `KEEP` | 1: B held in the MemTiles across launches (weights) | B's slice `NDIM / MCOLS x KDIM` <= 512 KB |
| `PARTS` | 2: chunk halves in different memory banks | 1 or 2 |

The limits are `static_assert`s in the template. Inside, the parameters pick the `aie::load_buffer` options
(`{.share = neighbor, .stage = memtile_ring, .ring = RING, .parts = PARTS}` on A, `{.stage = memtile, .keep}` on
B); the compiler builds the DMA, locks and routes of each instance from them.

## Folders

| folder | GEMM | mesh / launches | steady per GEMM | % of the int8 peak |
|---|---|---|---|---|
| [`gemm_512/`](gemm_512/README.md) | 512 x 512 x 512 | 4 x 4, 1 launch | 0.031-0.032 ms | 41.1-42.5 % |
| [`gemm_1024/`](gemm_1024/README.md) | 1024 x 1024 x 1024 | 4 x 8, 1 launch | 0.106-0.107 ms | 49.2-49.3 % (of 32 cores) |
| [`gemm_4096/`](gemm_4096/README.md) | 4096 x 4096 x 4096 | 4 x 4, 8 launches (N slices of 512) | 9.05 ms | 74.1 % |

vek385-3 (rev A, 1250 MHz), 2026-12-09, every run GOLDEN PASS; each folder's README has the runs and why the figure
is what it is. Small GEMMs are bound by the fixed cost of a launch (the stream fill / drain and the host's go /
poll), not by the MACs; the large one by B changing every launch (no weight-resident B). The template's own best
case, one launch with B kept, is above 85 % (measured on vek385-6 with the same program, `GP_*` / `GT_*` set as below):

| instance | steady per launch | % of the int8 peak |
|---|---|---|
| `gemm_engine<7680, 512, 2560, 4, 10, 1, 2>` | 1.133-1.135 ms | **86.6-86.8 %** |
| `gemm_engine<4096, 512, 4096, 4, 8, 1, 2>` | 0.969 ms | **86.6 %** |

The instance of 7680 x 512 x 2560 has the same dataflow plan as step 7 (`aiehlc_plan.h`, `routing.cc`
byte-identical) and the same kernel loop (768 VMAC), within 0.05 % of step 7 on the board.

## How a program uses it ([`gemm_template.cc`](gemm_template.cc))

A shape folder's entry sets the shape and includes `../gemm_template.cc`:

```cpp
#define GP_M 1024          // C[M x N] = A[M x K] . B[N x K]^T
#define GP_N 1024          // = 2 x GP_HW_COLS x 64
#define GP_K 1024
#define GP_HW_COLS 8       // the mesh: 4 x 8
#define GT_RING 8          // A's ring: divides (M / 128) x (K / 128) / 2
#include "../gemm_template.cc"
```

`gemm_template.cc` is the program:

1. **Pragmas** of the build -- step 7's: control-packet kernel load, KERNELCONFIGOFFLOAD, tile-major output,
   `#pragma persistent_kernel`.
2. **Include the template's .cc** (`#include "../../../../../src/aiednn/engine/gemm/gemm_engine.cc"`). aiehlc
   splices it into the source and instantiates `gemm_engine<...>` for each `<<<mesh>>>` launch, on the source
   text. Integer arguments and `#define`s both work, and `#if KEEP` / `#if PARTS == 2` inside the body are evaluated
   per instance. A `#define` argument is folded from the source text, not through `#if` chains: the knobs are plain
   defines (`GT_RING`, `GT_KEEP` default 1, `GT_PARTS` default 2).
3. **Launch** it on a `4 x GP_HW_COLS` mesh:
   `gemm_engine<GP_M, GP_N, GP_K, GP_HW_COLS, GT_RING, GT_KEEP, GT_PARTS><<<mesh>>>(A, B, C);`
4. **Host**: A and B packed in mmul operand order and laid out in DDR with the generated `aiehlc_plan_arrange`
   (the plan decides where each chunk is read from), C read back tile-major. The program reuses the gemm_plan host
   driver (`../../common/gemm_plan_host.h`); with `GT_NSLICES` it uses `../../common/gemm_nslice_host.h` instead: a GEMM wider
   than one instance as `GT_NSLICES` launches, one B / C slice each (`gemm_4096/`).

aiehlc resolves quoted includes from the entry's folder, so `gemm_template.cc` is written from a shape folder's
point of view and is not an entry itself. A new shape is a new folder with the five defines (and `run.sh`).

The file is `gemm_template.cc`, not `.c`: aiehlc compiles kernel sources as C++ (a template needs C++; a `.c`
entry is parsed as C and the build fails).

## Compile and test

```bash
bash app/kernelonly/gemm_plan/template/gemm_1024/run.sh                                   # compile only
bash app/kernelonly/gemm_plan/template/gemm_1024/run.sh -board vek385-3 -host gomphus3    # + run, GOLDEN check
```
