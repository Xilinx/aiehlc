---
name: cuda2aie
description: Translate a CUDA GEMM kernel (or C loops) to an aiehlc kernel-only program with `python3 -m frontend.cuda2aie translate` (scalar / vector / plan, any mesh, int8 / bf16 / fp16 / bf32 / fp32); run CUDA on the NVIDIA test GPU (XSJSSWSIP50, Quadro P2000, no system CUDA); errors `expected member name or ';'` at `warpSize`, `harness compile failed` on `<<<`, `no launch of ... (launches: ...)`, a warp shuffle that deadlocks or reads a stale lane, `_Float16 is not supported on this target`, the wmma / dp4a / shuffle support list.
---
<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# cuda2aie (src/frontend/cuda2aie)

hip2aie with a CUDA device model: `cuda2aie/__main__.py` calls `hip2aie.__main__.main(lang="cuda",
tool="cuda2aie")`; the trace, recognition, mapping and emitter are hip2aie's (`kind` "cuda"). Design
`doc/design/cuda2aie.md`, tutorial `tutorial/cuda2aie/` (op support list `op_support.md`), examples
`example/cuda2aie/cuda/gemm_cuda.cu` (int8 ladder v0..v5) and `gemm_cuda_fp.cu` (v0 / sg / wm per dtype).

```bash
cd src
python3 -m frontend.cuda2aie translate ../example/cuda2aie/cuda/gemm_cuda.cu --kernel 'gemm_dp<128, 2>' \
    --dim M=7680 --dim N=512 --dim K=2560 --level plan --mesh 4x4 -o /tmp/c2a --run -board palmyra-14 -host gomphus12
python3 -m pytest -q frontend/cuda2aie/test/test_cuda2aie.py        # 15 tests, no GPU / board
```

The trace compiler must support `_Float16` (`/opt/rocm/llvm/bin/clang++`, or `HIP2AIE_CXX`); the system
clang 14 fails with `_Float16 is not supported on this target`.

Every generated construct cites the source lines it stands for (`// ... <- gemm_hip.cpp 197 A loads`), measured
from the trace's call sites; the tutorial shows source and target side by side (hip2aie chapters 4-5, cuda2aie
3-4; listings by `tutorial/hip2aie/make_listings.py`). Traps and how it works: skill **h2aprovenance**.

## The NVIDIA test GPU (XSJSSWSIP50)

- Quadro P2000: Pascal sm_61, 8 SMs, 1480 MHz reported, 1721 MHz max, power-capped to ~1468 MHz under load
  (`clocks_throttle_reasons` 0x4). **No tensor cores, fp16 at 1/64**: the fast paths are int8 `__dp4a`
  (12.13 TOPS at 1480) and fp32 FMA (3.03 TFLOPS). wmma kernels need sm_70 / sm_80 -- run them in the emulation.
- `/usr/local/cuda` points at an EMPTY `/scratch/opt/cuda-12.8`. A private toolkit (NVIDIA's redistributable
  archives `cuda_nvcc`, `cuda_cudart`, `cuda_cccl` 12.8 from developer.download.nvidia.com/compute/cuda/redist)
  is unpacked into a directory of your own on that host (`$CUDATK` below); it needs a `lib64 -> lib` link (nvcc looks
  in lib64: `cannot find -lcudadevrt`). The pip `nvidia-cuda-nvcc-cu12` wheel has only ptxas -- not usable.
- Login shell is tcsh (`Ambiguous output redirect`): `ssh XSJSSWSIP50 bash -s <<'EOF' ... EOF`. Its /scratch
  is local (not the dev box's): scp the sources and `gplan_ref.h` keeping the relative path.

```bash
export PATH=$CUDATK/bin:$PATH
nvcc -O3 -arch=sm_61 -Wno-deprecated-gpu-targets gemm_cuda.cu -o gemm_cuda && ./gemm_cuda all 4096 4096 4096
```

## Traps fixed while building it (2026-11-30)

| symptom | cause | fix |
|---|---|---|
| `expected member name or ';' after declaration specifiers` at `int warpSize;` | `#define warpSize 32` hits `cudaDeviceProp::warpSize` | `static constexpr int warpSize = 32;` (CUDA's is a variable too) |
| harness compile errors at `<<<` | the trace compiles the user's file as host C++ | `source.rewrite_chevrons`: launches become `hipemu_launch(k, grid, block, args)`, same line count (the args may already contain newlines: pad only the difference); the copy gets `#line 1 "<orig>"` and the original dir on `-I` for its relative includes |
| warp stays 64 although `cuda_runtime.h` set 32 | a static initializer in the harness TU ran before the runtime's dynamic initialization of `rt` (a struct with vectors), which reset it | the warp width is a separate constant-initialized `int g_warp` |
| a shuffle returns its own value for some lanes | the release loop marked lanes READY while later lanes still checked "is my source lane participating" | compute every result first, then wake the lanes |
| `rt.warps` became `g_warps` | a blind `rt.warp` -> `g_warp` replace also hit `rt.warps` | replace with word boundaries |

## Measured

CUDA v4 `gemm_dp<128, 2>` 84.5 % of the P2000's dp4a peak (72.6 % at the 1721 MHz max clock) -> plan 4 x 4
on palmyra-14 **87.06 %**, GOLDEN PASS, out_crc `fac2dd74` = the GPU's. Full tables:
`tutorial/cuda2aie/02_milestones.md`.
