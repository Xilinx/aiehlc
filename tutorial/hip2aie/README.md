# From ROCm HIP (and plain C) to aiehlc kernel-only programs

One int8 GEMM, `C[M x N] = (int8)(A[M x K] . B[N x K]^T)`, written for the AMD Instinct MI210 in HIP, then
carried to the Versal AI Engine by **hip2aie** (`src/frontend/hip2aie`) -- without writing a single
`load_buffer`, `store_buffer` or `commit` by hand.

| chapter | what |
|---|---|
| [1. How the language is transferred](01_language_transfer.md) | the two execution models; hip2aie's pipeline (run the kernel on x86, prove what it computes, read how it is organized, map, emit); every HIP / C construct and every HIP optimization and what it becomes on the AIE -- and why some do not transfer |
| [2. Milestones](02_milestones.md) | each measured step: the HIP ladder on the MI210 (0.35 % -> 69.9 %) and the AIE ladder from the same source (0.052 % -> 85.3 %), with what each step changes and why it helps |
| [3. Data types and meshes](03_dtypes_and_meshes.md) | bf16 / fp16 / bf32 / fp32 and any mesh (2 x 2 .. 4 x 6): the compiler changes, gemm_plan's two layouts, hip2aie's float path; int8 85.7 % on 4 x 4, 88.8-90.5 % on smaller meshes, the floats' numbers and limits |
| [4. One kernel, source and target](04_source_to_target.md) | the HIP kernel with every optimization (`gemm_mf<128, 128, 64, 2>`: `__shared__` + padding, 16-byte loads, double buffer + prefetch, `__syncthreads`, MFMA + register blocking) in full, next to the full AIE code hip2aie writes at the `vector` and `plan` levels (24.6 % / 87.0 % on palmyra-14) and the naive kernel at `scalar`; every generated construct cites the HIP lines it stands for |
| [5. Primitive by primitive](05_primitives.md) | each HIP primitive -- launch, `blockIdx` / `threadIdx`, global loads, `__shared__`, `__syncthreads`, double buffering, LDS padding, fragment reads, MFMA, register blocking, epilogue, L2 reuse, `__launch_bounds__` -- its source form, what the trace records, the rule, and the AIE code |

## Results (2026-11-28, every run `GOLDEN PASS` with the same `out_crc`)

| | best | at 7680 x 512 x 2560 |
|---|---|---|
| HIP on the MI210 (`example/hip2aie/hip/gemm_hip.cpp`) | **69.9 %** of 181 TOPS at 8192³ (v3) | **59.7 %** (v7) |
| HIP v6 -> hip2aie `plan` -> AIE (palmyra-14) | | **85.3 %** of 8.19 TMAC/s |
| C loops -> hip2aie `scalar` -> AIE | | 0.052 % (the C statements on the cores, unchanged) |
| C loops -> hip2aie `plan` -> AIE | | **85.7 %** |

## Try it

```bash
# 1. HIP on the MI210
cd example/hip2aie/hip && hipcc -O3 --offload-arch=gfx90a gemm_hip.cpp -o gemm_hip && ./gemm_hip all 7680 512 2560

# 2. HIP -> AIE: trace, recognize, map, emit, build with aiehlc, run on a board (from src/)
cd src
python3 -m frontend.hip2aie translate ../example/hip2aie/hip/gemm_hip.cpp --kernel 'gemm_mf<64, 128, 64, 1>' \
    --dim M=7680 --dim N=512 --dim K=2560 --level plan -o /tmp/h2a_plan --run -board palmyra-14 -host gomphus12
cat /tmp/h2a_plan/hip2aie_report.md      # what was recognized, every decision and why

# 3. C -> AIE, keeping the C statements
python3 -m frontend.hip2aie translate ../example/hip2aie/cpu/gemm_cpu.c --function gemm_cpu \
    --dim M=7680 --dim N=512 --dim K=2560 --level scalar -o /tmp/h2a_cpu --build

# tests (no GPU or board needed)
python3 -m pytest -q frontend/hip2aie/test/test_hip2aie.py

# regenerate the listings of chapters 4 / 5 (and cuda2aie's 3 / 4) from the translator
python3 ../tutorial/hip2aie/make_listings.py
```

`--level` picks how far the translation goes: `scalar` (the source's statements), `vector` (`aie::mmul`),
`plan` (explicit dataflow plan; `--features ring,keep,persistent,parts` turns its parts on one at a time);
`--mesh RxC` picks the mesh (chapter 3).
Design and limits: [doc/design/hip2aie.md](../../doc/design/hip2aie.md). The same translator for CUDA:
[tutorial/cuda2aie](../cuda2aie/README.md).
