---
name: hip2aie
description: Translate a HIP (ROCm) or plain C GEMM into an aiehlc kernel-only program (`python -m frontend.hip2aie translate ... --level scalar|vector|plan`); `not a GEMM: ...`, `no launch of ... (launches: ...)`, `launch argument ... must be a plain variable`, `--level scalar needs a per-output scalar body`, `the plan's shared-operand layout covers N = 512`, `blockIdx.x has one block at the trace shape`, `hipemu: deadlock`, a harness compile error from the x86 HIP emulation, or a trace that shows no accesses at all.
---
<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# hip2aie: HIP / C GEMM -> aiehlc kernel-only

Design `doc/design/hip2aie.md`; tutorial `tutorial/hip2aie/`. Pipeline: trace (run the launch on x86) ->
recognize (prove the contraction, read the tiling) -> map (decision table) -> emit (+ report).
Every generated construct cites the source lines it stands for (`// ... <- gemm_hip.cpp 197 A loads`), measured
from the trace's call sites; the tutorial shows source and target side by side (hip2aie chapters 4-5, cuda2aie
3-4; listings by `tutorial/hip2aie/make_listings.py`). Traps and how it works: skill **h2aprovenance**.


```bash
cd src
python3 -m frontend.hip2aie translate ../example/hip2aie/hip/gemm_hip.cpp --kernel 'gemm_mf<64, 128, 64, 1>' \
    --dim M=7680 --dim N=512 --dim K=2560 --level plan -o /tmp/out --run -board palmyra-14 -host gomphus12
python3 -m pytest -q frontend/hip2aie/test/test_hip2aie.py     # 18 tests, no GPU / board
```

| symptom | cause / fix |
|---|---|
| `no launch of X (launches: ...)` | `--kernel` must match the callee as launched, template args included (whitespace ignored) |
| `launch argument ... must be a plain variable` | the harness binds launch args by name: pass `A`, not `A + off` |
| `not a GEMM: expected 2 read-only buffers and 1 written` | the trace saw another access pattern (in-place, extra workspace); only C = A.B^T-family GEMMs map |
| `not a GEMM: no contraction ... reproduces the output` | the kernel's result differs from every (size role x layout x epilogue) candidate -- often a kernel bug, check it on the GPU first |
| `--level scalar needs a per-output scalar body` | MFMA / LDS kernels have no `acc += A[..] * B[..]` statement to keep; use `vector` or `plan` |
| `blockIdx.x has one block at the trace shape` (report note) | the trace shape has one block in that grid dim, so its tile step is unknown; pick sizes giving >= 2 blocks |
| `hipemu: deadlock` | a `__syncthreads` or MFMA not reached by every thread of the block / lanes of the wave (divergent barrier) |
| trace with no accesses | the TU was not compiled with `-fsanitize=thread` (only the harness TU and, for CPU, the user TU are instrumented) or the buffers were touched outside the launch (recording is on only during it) |
| board PERF far below the report's level | a plan feature off (`--features`), or a stale `build/aiehlc` (skill stalepragmabinary) |

Traps behind the design:

- **Run, do not parse, the kernel.** MFMA lane layouts and LDS addressing cannot be read reliably from text;
  the output proves semantics, the access trace gives the organization.
- **TSan hooks are the recorder**: compile the user TU with `-fsanitize=thread`, link WITHOUT the TSan runtime,
  implement `__tsan_readN/writeN` (+ `__tsan_memcpy/memset`, `__tsan_func_entry/exit`, `__tsan_init`).
  The runtime TU itself must not be instrumented.
- **Generated text must not contain the kernel qualifier in a comment** (aiehlc's source rewrite takes it for
  a kernel -- skill aiesourcetextrewrite); `emit()` asserts it.
- `aiehlc.sh` writes `aout/` under the cwd: `--build` runs it from the repo root and requires the ELF to be
  newer than the run; never run two builds at once.
- GPU optimizations transfer by intent (double buffer -> `.depth = 2`, LDS padding -> `.parts = 2`, L2 reuse ->
  `.share` + MemTile, cheap launch -> `persistent_kernel`), never by form.
- **`// source line N` comments one line too early on the accumulator declaration** (`int acc = 0; // source
  line 22` while the C file has it on 23): a statement regex anchored after the previous `;` / `{` starts on
  the newline before the statement. Take the line of the match's first non-blank character (`decl_pos` in
  `scalarbody.extract`); `test_gemm_cpu` / `test_hip_v0_body` compare `b.lines` with the file.
- **Floating point sources (rom-nxn)**: `no scalar reduction loop `acc += ... Abf[..] ... Bbf[..]`` for a HIP
  kernel launched with differently named variables (`gemm_v0_bf32(Abf, Bbf, Cf, ...)`): the trace names
  buffers and sizes by the LAUNCH arguments, the body uses the parameter names -- `__main__.in_param_names`
  renames them positionally before `scalarbody.extract` (int8 v0 hid it: `A, B, C` both ways).
- Float buffers in the trace harness hold gplan_ref values (`_mix_fill(..., dtype)`), not random bits (NaN /
  inf would make the float proof fail). A templated kernel's `const T *` parameters get the launch's template
  arguments (`trace._bind_template`), else the harness declares buffers of type `T`.
- `--level vector` is int8 only (refused for floats); `--mesh 1x1` is refused at every level (one core: the
  kernel analysis fits no mesh axis, so no GEMM tiling / output gather is derived; see skill gemmplanmesh).
- The runtime, trace, recognizer, mapping and emitter are shared with **cuda2aie** (`kind` "cuda", skill
  cuda2aie): a change here must keep both test suites green (`frontend/hip2aie/test`, `frontend/cuda2aie/test`).
  The wave width is `g_warp` in `hipemu_rt.cpp` (64; CUDA's headers set 32); MFMA rendezvous stay 64-lane.
