<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# gemm_plan -- int8 GEMM from 0.015 % to 85 % of the VEK385 peak, from the C source alone

A kernel-only int8 GEMM, `C = A . B^T` on the 4 x 4 mesh of a VEK385, taken step by step from a scalar kernel
to ~85 % of the array's int8 peak. Every step changes only the C source (a load / store option, a pragma, the
kernel's arithmetic); the compiler derives the DMA, the routes, the MemTile program, the locks and the launch.
The walkthrough with the reasoning behind every step is [tutorial/perfoptmize](../../../tutorial/perfoptmize/README.md).
The final kernel is also an aiednn template: [`src/aiednn/engine/gemm/gemm_engine.cc`](../../../src/aiednn/engine/gemm/gemm_engine.cc),
used by [`template/`](template/README.md).

## Steps (VEK385, 1.25 GHz array, peak 16 x 512 MAC / cycle = 10.24 TMAC/s; steady time per launch)

| step | folder | what changes | expected | % of peak | measured 2026-12-09 (vek385-6) |
|---|---|---|---|---|---|
| 0 | [`step0_baseline/`](step0_baseline/README.md) | scalar MACs, no options (generic path) | 3194.4 ms | 0.015 % | 3193.7 ms, 0.015 % |
| 1 | [`step1_vector/`](step1_vector/README.md) | `aie::mmul<8,8,8>` 2 x 2 register block | 99.25 ms | 0.50 % | 98.3-98.5 ms, 0.50 % |
| 2 | [`step2_launch/`](step2_launch/README.md) | launch off the MMIO path: control-packet ELF, KCO, tile-major output, no teardown, uncached buffers | 2.042 ms | 24.1 % | 2.030-2.035 ms, 24.2 % |
| 3 | [`step3_memtile/`](step3_memtile/README.md) | dataflow plan: 2 x 8 shared operands, MemTile staging (A ring 2, B per launch) | 1.497 ms | 65.7 % | 1.502-1.503 ms, 65.4 % |
| 4 | [`step4_keep/`](step4_keep/README.md) | + `.keep`: B resident across launches | 1.314 ms | 74.8 % | 1.320 ms, 74.5 % |
| 5 | [`step5_persistent/`](step5_persistent/README.md) | + `#pragma persistent_kernel` | 1.287 ms | 76.4 % | 1.274 ms, 77.2 % |
| 6 | [`step6_banks/`](step6_banks/README.md) | + `.parts = 2`: chunk halves in different memory banks | 1.148 ms | 85.6 % | 1.135-1.136 ms, 86.6 % |
| 7 | [`step7_ring/`](step7_ring/README.md) | + `.ring = 10` (= `gemm_plan.cc`) | 1.147 ms | 85.7 % | 1.133 ms, 86.8 % |

Steps 0-2 compute C[7680 x 256] (K 2560, 5.03 G MAC: the generic path walks one 64-wide n tile per core), steps
3-7 C[7680 x 512] (10.07 G MAC). Every run checks a sample of C bit-exact against the CPU (GOLDEN PASS). The
expected figures are the tutorial's (2026-11-25); the last column is this layout, every step GOLDEN PASS and within
noise of the same step built from the previous layout (A/B, same board and session). Each step's README says what it
uses and why it is faster.

## Layout

| folder | what |
|---|---|
| `stepN_*/` | one entry file per step (its pragmas and knobs, then the shared body), its README and `run.sh`; `step7_ring/` also holds `gemm_plan.cc` (step 7 with every knob from `--define`) and its variants `gemm_plan_*.cc` (other shapes, data types and meshes, the compiler-chosen tiling, AIE-ML; `run_variant.sh`) |
| `common/` | the shared code: `gemm_generic_body.cc` (kernel + launch of steps 0-2), `gemm_plan_body.cc` (kernel + launch of steps 3-7), `gemm_plan_config.cc` (knobs, derived sizes, limits), `gemm_generic_host.h` / `gemm_plan_host.h` (host drivers: data, packing, DDR layout, timed launches, golden check), `gemm_nslice_host.h` (a GEMM wider than one template instance as N-slice launches), `gplan_ref.h` (test data, references and check per dtype), `simplegemm_peak.h` (timer, packing helpers) |
| `src/aiednn/engine/micro/` | the compute macros the kernels share with the template: `gemm_plan_tile.h` (int8 chunk pipeline), `gemm_plan_fp.h` (floating-point chunk) |
| [`template/`](template/README.md) | how to use the aiednn GEMM template (`gemm_template.cc`), with `gemm_512/`, `gemm_1024/`, `gemm_4096/` and their measured figures |
| `build_test.sh` | compile one entry; with `-board` run it and check GOLDEN and the expected % |

Kernel and host are kept apart: the entry and body files hold only what runs on the AIE (the kernel, its
`load_buffer` / `store_buffer` options) and the launch; the host side is in the `*_host.h` headers.

## Compile and test

```bash
source <Vitis>/settings64.sh                                    # and a built aiehlc (doc/setup.md)
bash app/kernelonly/gemm_plan/step3_memtile/run.sh              # compile only
bash app/kernelonly/gemm_plan/step7_ring/run.sh -board vek385-6 -host gomphus6   # compile, run, check
for s in app/kernelonly/gemm_plan/step*/run.sh; do bash $s -board vek385-6 -host gomphus6; done   # all steps
```

Each run ends with `RESULT <step> compile=ok board=... steady_ms=... pct=... golden=PASS check=PASS`; the check
fails when GOLDEN fails or the steady figure is below 0.95 x the expected % (the logs are in `/tmp/gemm_plan_$USER`, or `GEMM_PLAN_LOG_DIR`).
Hold a farm board first (`python3 script/test/hws.py --board <farm host> --type vek385 up`).
