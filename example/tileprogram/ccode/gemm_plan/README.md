# 2 x 8 shared-operand int8 GEMM, 85.5 % of the VEK385 peak, from the C source alone

The 84.5 % GEMM of `../gemm_memtile/share2x8.py` was reached by rewriting the generated
`host.cc`, `kernel.cc` and `routing.cc` after every build. Here the dataflow is stated in the
kernel source and the compiler generates all three files (design:
`doc/design/dmaphop_dataflow_plan.md`).

| file | what |
|---|---|
| `gemm_plan.cc` | kernel + host app. ONE kernel body (no `#if defined(__chess__)`): `aie::load_buffer` / `release` / `store_buffer` / `commit` with the true 2 x 8 offsets and `{.share / .stage / .ring / .keep / .parts / .align}`; `#pragma persistent_kernel` |
| `gemm_plan_tile.h` | compute macros of the tile (mmul<8,8,8>, chunk pipeline); no locks, addresses or layout |
| `gen_plan.py` | the same dataflow written by hand as dmaphop ops (`plan` / `plan_route` / `plan_stream`; the dmaphop-level way in) |

## Build and run (C level)

```bash
source script/aiehlc.sh --aie-version 5 --runtime-source-file $PWD/example/tileprogram/ccode/gemm_plan/gemm_plan.cc
python3 script/test/apppaltest.py -board vek385-6 -host gomphus6 -y --netload aout/worklocal/build/host
```

The log shows each level: `tensor_0 dataflow={ring = 10 : i64, share = "neighbor", ...}`,
`[DataflowPlan] synthesized from the routing IR: A strips 2 x B strips 8, 60 tiles / core, ...`,
`plan: 28 routes, 2 streams -> DMA program 29 BDs, 14 locks, 9 channels, 8 shim BDs`, `host dfschedule:
MemTile + shim DMA program after the kernel launch`, `kernel dfschedule: cores' DMA program on
declaretile.self`, `routed 28 plan net(s): 138 switch connections`,
`flowcheck: OK -- 32 flows, 8 replaced by the dataflow plan, 0 error(s)`.

## The two lower ways in

* **Routing IR**: drop the options, dump `ir/dfschedule/0_initial.mlir`, add
  `dataflow = {share = "neighbor", stage = "memtile_ring", ring = 10 : i64}` (A),
  `dataflow = {share = "neighbor", stage = "memtile", resident = "launches"}` (B) and the module switch
  `routing.persistent_kernel = 1 : i64`, rebuild with `AIEHLC_ROUTING_IR_IN=<file>`.
* **dmaphop IR**: `python3 gen_plan.py ir/dfschedule/3_DmapToDmaphopPass.mlir /tmp/plan.mlir`, rebuild
  with `AIEHLC_DMAPHOP_IR_IN=/tmp/plan.mlir`. Explicit plan ops win over the routing-level
  attributes. The synthesized plan (`ir/dfschedule/4_DataflowPlan.mlir`) equals `gen_plan.py`'s
  31 ops, and the two builds generate byte-identical host.cc / kernel.cc / routing.cc. The DMA program
  is derived from the streams as dfschedule ops (`ir/dfschedule/NN_DataflowPlanToDfschedule.mlir`).

## Results (vek385-6, 1.25 GHz array, 2026-11-23; GOLDEN PASS 187,758 / 187,758 every row)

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

## Data types and meshes (`GP_DTYPE`, `GP_HW_ROWS` x `GP_HW_COLS`; palmyra-14, 1000 MHz, 2026-11-28)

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
