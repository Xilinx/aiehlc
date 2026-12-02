# From CUDA to aiehlc kernel-only programs

One GEMM, `C[M x N] = A[M x K] . B[N x K]^T`, written in CUDA and optimized on an NVIDIA GPU, then carried to
the Versal AI Engine by **cuda2aie** (`src/frontend/cuda2aie`) -- without writing a single `load_buffer`,
`store_buffer` or `commit` by hand. cuda2aie is the CUDA front end of hip2aie ([tutorial/hip2aie](../hip2aie/README.md)):
it runs the CUDA launch on x86, proves what it computes, reads how it is organized, and maps every fact to
an AIE construct.

| chapter | what |
|---|---|
| [1. CUDA -> AIE, line by line](01_cuda_to_aie.md) | the two execution models; the pipeline (rewrite `<<<>>>`, run on x86 with 32-lane warps, prove, read, map, emit); the naive kernel against its generated AIE kernel line by line; the 84 %-of-peak `__dp4a` kernel part by part against the plan it becomes; floats and wmma |
| [2. Milestones](02_milestones.md) | every measured step: the CUDA ladder on a Quadro P2000 (0.40 % -> 88.5 %) and each version on the AIE (0.019 % scalar -> 87.06 % plan), floats on both |
| [3. One kernel, source and target](03_source_to_target.md) | the CUDA kernel with every optimization (`gemm_dp<128, 2>`: `__shared__` + padding, `int4` loads, double buffer + prefetch lambdas, `__syncthreads`, `__dp4a` + 8 x 8 register blocking) and the wmma kernel in full, next to the full AIE code cuda2aie writes (`vector`, `plan` -- 87.1 % on palmyra-14 --, `scalar`); every generated construct cites the CUDA lines it stands for |
| [4. Primitive by primitive](04_primitives.md) | each CUDA primitive -- `<<<>>>`, `blockIdx` / `threadIdx`, global loads and vector types, `__shared__`, `__syncthreads`, double buffering, padding, k4-major re-layout, `__dp4a`, register blocking, wmma, warp collectives, epilogue and conversions, L2 reuse, `__launch_bounds__`, atomics, host API -- its source form, what the trace records, the rule, and the AIE code |
| [Op / construct support list](op_support.md) | which operations, element types, CUDA constructs (warps, shuffles, `__dp4a`, wmma, vector types, host API) and CUDA optimizations are converted, emulated or refused |

## Results (2026-11-30, every run `GOLDEN PASS`; GPU and AIE `out_crc` equal)

| | 7680 x 512 x 2560, int8 |
|---|---|
| CUDA v4 `gemm_dp<128, 2>` on the P2000 | **88.5 %** of the `__dp4a` peak at 1480 MHz (76.1 % at the 1721 MHz max clock) |
| CUDA v4 -> cuda2aie `plan` 4 x 4 -> AIE (palmyra-14) | **87.06 %** of 8.19 TMAC/s |
| CUDA v5 -> cuda2aie `plan` 2 x 4 | 90.32 % (7680 x 256 x 2560) |
| CUDA v2 -> cuda2aie `vector` 4 x 4 | 22.6 % (4096 x 512 x 2560, generic dataflow) |
| CUDA v0 -> cuda2aie `scalar` 2 x 2 | 0.019 % (512 x 128 x 256: the CUDA statements, unchanged, on the cores) |
| floats -> `plan` (bf16 4 x 4 / wmma fp16 2 x 2 / bf32 4 x 4) | 35.6 / 25.3 / 28.7 % of the 16-bit peak, crc equal to the GPU's (the AIE float microkernel's level) |

## Try it

```bash
# 1. CUDA on the GPU (sm_61 here; any NVIDIA GPU)
cd example/cuda2aie/cuda && nvcc -O3 -arch=sm_61 gemm_cuda.cu -o gemm_cuda && ./gemm_cuda all 7680 512 2560

# 2. CUDA -> AIE: trace, recognize, map, emit, build with aiehlc, run on a board (from src/)
cd src
python3 -m frontend.cuda2aie translate ../example/cuda2aie/cuda/gemm_cuda.cu --kernel 'gemm_dp<128, 2>' \
    --dim M=7680 --dim N=512 --dim K=2560 --level plan -o /tmp/c2a_plan --run -board palmyra-14 -host gomphus12
cat /tmp/c2a_plan/cuda2aie_report.md      # what was recognized, every decision and why

# 3. a float (wmma) kernel, another mesh
python3 -m frontend.cuda2aie translate ../example/cuda2aie/cuda/gemm_cuda_fp.cu --kernel 'gemm_wm<__half, __half>' \
    --dim M=7680 --dim N=128 --dim K=2560 --level plan --mesh 2x2 -o /tmp/c2a_fp16 --build

# tests (no GPU or board needed)
python3 -m pytest -q frontend/cuda2aie/test/test_cuda2aie.py
```

`--level` picks how far the translation goes: `scalar` (the source's statements), `vector` (`aie::mmul`,
generic dataflow), `plan` (explicit dataflow plan; `--features ring,keep,persistent,parts` turns its parts on
one at a time); `--mesh RxC` picks the mesh (any R x C with R <= 4, R x C >= 2; see
[tutorial/hip2aie/03](../hip2aie/03_dtypes_and_meshes.md)). The trace needs a clang++ with `_Float16`
(`/opt/rocm/llvm/bin/clang++`, or set `HIP2AIE_CXX`). Design and limits:
[doc/design/cuda2aie.md](../../doc/design/cuda2aie.md).
