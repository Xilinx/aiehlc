<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# Step 7: ring -- the dataflow plan

Step 6, plus `{.ring = 10}`: a deeper A FIFO ring in the MemTile (10 buffers of 2 chunks), more room against DDR jitter. This is the final build; `gemm_plan.cc` is the same program with every knob at its default (the deepest ring <= 10 that divides the stream, B kept when it fits, parts 2) and takes `--define GP_M / GP_N / GP_K / GP_DTYPE / GP_HW_COLS` for other shapes, data types and meshes. `gen_plan.py` writes the same plan by hand as dmaphop ops (the dmaphop-level way in).

**Problem:** C[7680 x 512] = A[7680 x 2560] . B[512 x 2560]^T, int8 in, int32 accumulate, low byte out (10.07 G MAC), 4 x 4 mesh of a VEK385 (1.25 GHz array, peak 16 x 512 MAC / cycle = 10.24 TMAC/s).

**What it uses:**

- A: `{.ring = 10}`
- everything else as step 6

**Expected (VEK385, steady per launch):** 1.147 ms, **85.7 %** of the int8 peak, GOLDEN PASS. 85.5-85.7 % of the VEK385 int8 peak, GOLDEN PASS, from the C source alone.

**Measured 2026-12-09** (vek385-6, 1.25 GHz, this layout): 1.133 ms, 86.8 %, GOLDEN PASS -- the same as this step built from the previous layout, run alternately in the same session.

| file | what |
|---|---|
| `step7_ring.cc` | the entry: pragmas and knobs, then `#include "../common/gemm_plan_body.cc"` |
| `gemm_plan.cc` | the general form of this step: every knob from `--define` or its default |
| `gen_plan.py` | the same dataflow written as dmaphop plan ops (build with `AIEHLC_DMAPHOP_IR_IN`) |
| `run.sh` | compile, and with `-board` run and check this step |
| `gemm_plan_*.cc`, `run_variant.sh` | the variants of `gemm_plan.cc` (section Variants below) |

Shared code: `../common/gemm_plan_body.cc` (kernel and launch), `../common/gemm_plan_host.h` (host driver), `../common/gemm_plan_config.cc` (knobs, derived sizes).

## Compile and test

```bash
# from the repository root, after `source <Vitis>/settings64.sh`
bash app/kernelonly/gemm_plan/step7_ring/run.sh                                  # compile only
bash app/kernelonly/gemm_plan/step7_ring/run.sh -board vek385-6 -host gomphus6   # + run, check GOLDEN and >= 0.95 x 85.7 %
```

The run prints `PERF SUMMARY ... steady <ms> ... (<pct> % of peak ...)` and `GOLDEN PASS`; `run.sh` ends with a `RESULT` line. Chapter: [tutorial/perfoptmize](../../../../tutorial/perfoptmize/README.md).

## Variants: `gemm_plan.cc` with other shapes, data types and meshes

The same kernel and dataflow with other knobs. Each `gemm_plan_*.cc` here sets the knobs and includes `gemm_plan.cc`
(or, for AIE-ML, the body with its own pragmas). The same builds work from `gemm_plan.cc` with `--define`.

| file | what | measured 2026-12-09, vek385-6 (1.25 GHz), GOLDEN PASS, equal to the previous layout |
|---|---|---|
| `gemm_plan_4x2.cc` | 4 x 2 mesh (logical 2 x 4 grid), N 256: each A strip's MemTile ring serves both chunk parities | 1.125-1.126 ms, 87.3 % |
| `gemm_plan_aie2.cc` | the 4 x 2 build for an AIE-ML device (`--aie-version 2`): mesh on NoC columns 2 / 3, no control-packet plane | does not build on main either: kernel data does not fit the core data memory |
| `gemm_plan_auto.cc` | `#pragma gemm_autotile`: the compiler picks mesh and A's ring from `--define GP_M / GP_N / GP_K / GP_DTYPE` | 1.133 ms, 86.7 % |
| `gemm_plan_bring.cc` | test entry: B forced through a MemTile FIFO ring (re-read per output tile) | 3.657 ms, 26.9 % |
| `gemm_plan_4096x512x2048_int8.cc` | int8 4096 x 512 x 2048, B held in the MemTiles | 0.497 ms, 84.4 % |
| `gemm_plan_4096x512x4096_int8.cc` | int8 4096 x 512 x 4096, 101 launches | 0.968 ms, 86.7 % |
| `gemm_plan_4096x512x4096_bf16.cc` | bf16 4096 x 512 x 4096, 101 launches | 6.253 ms, 26.8 % (bf16 peak) |

Data types and meshes (`GP_DTYPE` 1..5, `GP_HW_ROWS` x `GP_HW_COLS`): see the table in
the "Data types and meshes" table below.

```bash
bash app/kernelonly/gemm_plan/step7_ring/run_variant.sh gemm_plan_4x2.cc -board vek385-6 -host gomphus6
bash app/kernelonly/gemm_plan/step7_ring/run_variant.sh gemm_plan_aie2.cc --aie-version 2      # compile only (AIE-ML)
```

## Details: `gemm_plan.cc` (the history of this build, the lower ways in, data types and meshes)

The 84.5 % GEMM of `example/tileprogram/ccode/gemm_memtile/share2x8.py` was reached by rewriting the generated `host.cc`, `kernel.cc` and `routing.cc` after every build. Here the dataflow is stated in the kernel source and the compiler generates all three files (design: `doc/design/dmaphop_dataflow_plan.md`).

### Build and run (C level)

```bash
source script/aiehlc.sh --aie-version 5 --runtime-source-file $PWD/app/kernelonly/gemm_plan/step7_ring/gemm_plan.cc
python3 script/test/apppaltest.py -board vek385-6 -host gomphus6 -y --netload aout/worklocal/build/host
```

The log shows each level: `tensor_0 dataflow={ring = 10 : i64, share = "neighbor", ...}`,
`[DataflowPlan] synthesized from the routing IR: A strips 2 x B strips 8, 60 tiles / core, ...`,
`plan: 28 routes, 2 streams -> DMA program 29 BDs, 14 locks, 9 channels, 8 shim BDs`, `host dfschedule:
MemTile + shim DMA program after the kernel launch`, `kernel dfschedule: cores' DMA program on
declaretile.self`, `routed 28 plan net(s): 138 switch connections`,
`flowcheck: OK -- 32 flows, 8 replaced by the dataflow plan, 0 error(s)`.

### The two lower ways in

* **Routing IR**: drop the options, dump `ir/dfschedule/0_initial.mlir`, add
  `dataflow = {share = "neighbor", stage = "memtile_ring", ring = 10 : i64}` (A),
  `dataflow = {share = "neighbor", stage = "memtile", resident = "launches"}` (B) and the module switch
  `routing.persistent_kernel = 1 : i64`, rebuild with `AIEHLC_ROUTING_IR_IN=<file>`.
* **dmaphop IR**: `python3 gen_plan.py ir/dfschedule/3_DmapToDmaphopPass.mlir /tmp/plan.mlir`, rebuild
  with `AIEHLC_DMAPHOP_IR_IN=/tmp/plan.mlir`. Explicit plan ops win over the routing-level
  attributes. The synthesized plan (`ir/dfschedule/4_DataflowPlan.mlir`) equals `gen_plan.py`'s
  31 ops, and the two builds generate byte-identical host.cc / kernel.cc / routing.cc. The DMA program
  is derived from the streams as dfschedule ops (`ir/dfschedule/NN_DataflowPlanToDfschedule.mlir`).

### Results (vek385-6, 1.25 GHz array, 2026-11-23; GOLDEN PASS 187,758 / 187,758 every row)

| build | steady per launch (10.07 G MAC) | % of peak |
|---|---|---|
| hand edits (`share2x8.py ... --r2 60 --bres --single --persist --tile --afine`) | 1.155-1.189 ms | 82.7-85.1 % |
| dmaphop plan (`gen_plan.py`) | 1.160 ms mean, 1.154 best | 84.8 % / 85.2 % |
| routing IR attributes | 1.160 ms mean, 1.154 best | 84.7 % / 85.2 % |
| C source, `#if __chess__` kernel (commit 3ca2c9c4) | 1.158 ms mean, 1.154 best | 84.9 % / 85.2 % |
| C source, one `load_buffer` body (bbff26c5) | 1.160-1.168 ms typical, 1.159 best | 84.4-84.7 % / 84.8 % |
| C source, one body, DMA program as dfschedule ops (303d9459) | 1.156-1.162 ms typical, 1.156 best | 84.6-85.0 % / 85.0 % |
| **+ allocated resources, device table, inlined plan runtime with tile sync (as committed)** | **1.147-1.153 ms every launch, 1.150 mean** | **85.3-85.7 % / 85.5 % mean** |

The first launch (2.18 ms) also loads the kernel and B; it is excluded from the steady mean.

### Data types and meshes (`GP_DTYPE`, `GP_HW_ROWS` x `GP_HW_COLS`; palmyra-14, 1000 MHz, 2026-11-28)

`--define GP_DTYPE=1..5`: int8, bf16, fp16, bf32 (bf16 in / fp32 out), fp32. The ports stay byte windows; the
microkernel (`mmul<8,8,8,T,T,accfloat>`, fp32 `mmul<4,8,4,float,float>`) and the host (`gplan_ref.h`: data,
rule and crc of each dtype) are the only dtype-aware parts. `--define GP_HW_ROWS=R --define GP_HW_COLS=C`:
layout 1 (this file's shared 2 x 8) for 4 x C, layout 2 (row / column `.share = broadcast`) for any other
R <= C; 1 x 1 is refused. Every row GOLDEN PASS:

| build | steady | % of peak |
|---|---|---|
| int8 4 x 4 (default) | 1.435 ms | 85.65 % |
| int8 4 x 2 / 4 x 6 (N 256 / 768) | 1.417 / 1.446 ms | 86.74 / 84.98 % |
| int8 3 x 3 / 2 x 2 / 2 x 4 / 1 x 2 (layout 2) | 0.922 / 1.363 / 1.369 / 1.449 ms | 88.81 / 90.13 / 89.75 / 90.46 % |
| bf16 / fp16 4 x 4 | 6.926 ms | 35.5 % |
| bf32 4 x 4 (M 4096) | 4.587 ms | 28.6 % |
| fp32 4 x 4 (M 4096) | 977.8 ms | 0.27 % (emulated fp32 mmul) |

Skills `gemmplandtypes`, `gemmplanmesh`; tutorial `tutorial/hip2aie/03_dtypes_and_meshes.md`.
