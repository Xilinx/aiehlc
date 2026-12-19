# T3. The first ELF on the board

[README](../README.md) | previous: [T2 int8](../T2_int8/T2_int8.md) | next: [T4 TVM C](../T4_tvm_c/T4_tvm_c.md)

## 1. Purpose

One small kernel compiled by aiehlc, loaded on a 4x4 mesh of AIE cores, and checked against the
same sum on the ARM core. Nothing of magika yet.

It proves the compiler, the BSP, the board and the loader before the model is involved. If T6
fails later, you know it is not the toolchain. It is also the whole programming model in 60 lines:

- a kernel is a C++ function marked `__global__`. **Every core of the mesh runs the same
  function.** `aie::program_id(0)` and `(1)` are the core's row and column in the mesh, and the
  kernel uses them to pick its part of the data;
- the arguments are **ports**: whole tensors in DDR, with a shape;
- `aie::load_buffer(port, {origin}, {size})` asks for a block of an input tensor,
  `aie::store_buffer` gives the place of a block of the output, `aie::release` / `aie::commit`
  hand them back;
- there is no DMA, routing or buffer code. The compiler runs the kernel once per core on the PC,
  records which blocks each core asks for, and derives the data movement from that;
- `kernel<<<mesh>>>(A, B, C)` in `main()` launches it: load the kernel on the cores, feed the
  inputs, wait for the outputs.

## 2. Steps

| File | New / changed | What |
|---|---|---|
| [`T3_hello.cc`](T3_hello.cc) | new | `C[64][64] = A[64][256] x B[64][256]^T` on a 4x4 mesh: the kernel, the launch, the comparison with the A78 |

This is the first stage that uses `build.sh` and `run.sh` of the tutorial directory (README).

```bash
bash build.sh 3
bash run.sh 3
```

## 3. Results

The build takes about 2 minutes the first time, the run a few seconds:

```text
[KernelAnalysis] hello_gemm: traced on the 4x4 mesh
  a (IFM, tensor (64,256)): block (16,64), core offset (16,0)*p0 + (0,0)*p1, rounds 1x4 steps (0,0) / (0,64), options {}
  b (WEIGHTS, tensor (64,256)): block (16,64), core offset (0,0)*p0 + (16,0)*p1, rounds 1x4 steps (0,0) / (0,64), options {}
  c (OFM, tensor (64,64)): block (16,16), core offset (16,0)*p0 + (0,16)*p1, rounds 1x1 steps (0,0) / (0,0)
  routing plan on the 4x4 mesh:
    a (IFM, row broadcast, 1x4 blocks/core): d1[64]=rows/4@16 d2[256]=j4x64@64
    b (WEIGHTS, col broadcast, 1x4 blocks/core): d1[64]=cols/4@16 d2[256]=j4x64@64
    c (OFM, gather, 1x1 blocks/core): d1[64]=rows/4@16 d2[64]=cols/4@16
  => routed: 3 ports on the 4x4 mesh, DMA carriers taken from the traced blocks
built work/t3.elf from ./T3_first_elf/T3_hello.cc (log work/build_t3.log)
[mk] RESULT stage 3: hello kernel on the 4x4 mesh: 4096/4096 values match the A78, launch 20.2 ms
[mk] END stage 3
```

- The first lines are the compiler's kernel analysis: the blocks each core loads and stores, and
  how they are routed (`a` broadcast along each mesh row, `b` along each mesh column, `c` gathered).
- `4096/4096` must match. The launch time varies by a few tenths of a millisecond.
- In `work/`: `t3.elf`, `build_t3.log`, `run_t3.log` (the whole board console).

## 4. Verification

```bash
pyenv/bin/python -I check.py 3
```

It prints `PASS stage 3` when every value of the kernel equals the A78's.

| What you see | Cause and fix |
|---|---|
| `set AIEHLC_DIR to the aiehlc checkout` | README, "Before you start": `export AIEHLC_DIR=...`. |
| `build failed: see work/build_t3.log`, the log says `no Vitis environment` | `source $AIEHLC_DIR/script/setup.sh` once (doc/setup.md of the repository). |
| `run.sh`: `set AIE2PS_LOCAL_TEST_BOX_IP ...` | README: the address of your board's host. |
| the run waits a long time | Someone else holds the board. The loader waits up to 30 minutes for the lock. |
