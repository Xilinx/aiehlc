# CUDA GEMMs for cuda2aie

The CUDA sources `src/frontend/cuda2aie` translates to the AIE (tutorial: `tutorial/cuda2aie/`). All of them
compute `C[M x N] = A[M x K] . B[N x K]^T` with the data, check and crc32 of
`example/tileprogram/ccode/gemm_plan/gplan_ref.h`, so a `GOLDEN` line on the GPU, on the MI210 and on the AIE
board describe the same numbers.

| file | kernels | launch (`--kernel`) |
|---|---|---|
| `cuda/gemm_cuda.cu` | int8 ladder: v0 naive, v1 shared tiling, v2 4 x 4 + `__dp4a`, v3..v5 `gemm_dp<BM, STAGES>` (8 x 8 per thread, k4-major shared rows, double buffering) | `gemm_v0`, `gemm_v1`, `gemm_v2`, `'gemm_dp<128, 1>'`, `'gemm_dp<128, 2>'`, `'gemm_dp<64, 2>'` |
| `cuda/gemm_cuda_fp.cu` | bf16 / fp16 / bf32 / fp32: v0 per dtype, `gemm_sg<T, TO>` (fp32 FMA SGEMM, 128 x 128, double-buffered), `gemm_wm<T, TO>` (wmma, sm_70+ / sm_80+) | `gemm_v0_bf16`, `'gemm_sg<__nv_bfloat16, float>'`, `'gemm_wm<__half, __half>'`, ... |

Build and run on an NVIDIA GPU (measured on a Quadro P2000, sm_61):

```bash
nvcc -O3 -arch=sm_61 gemm_cuda.cu -o gemm_cuda && ./gemm_cuda all 7680 512 2560
nvcc -O3 -arch=sm_61 gemm_cuda_fp.cu -o gemm_cuda_fp && ./gemm_cuda_fp 4096 512 2560
```

Translate one launch to the AIE (from `src/`):

```bash
python3 -m frontend.cuda2aie translate ../example/cuda2aie/cuda/gemm_cuda.cu --kernel 'gemm_dp<128, 2>' \
    --dim M=7680 --dim N=512 --dim K=2560 --level plan -o /tmp/c2a --build
```

Launch arguments must be plain variables (the trace binds them by name); `launch()` in each file holds one
plain launch statement per kernel for that reason.
