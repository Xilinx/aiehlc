# T4. TVM: every layer in C, on one ARM core

[README](../README.md) | previous: [T3 first ELF](../T3_first_elf/T3_first_elf.md) | next: [T5 C stages](../T5_c_stages/T5_c_stages.md)

## 1. Purpose

The whole model as C code that TVM generates from `model.onnx`, run on the PC and on one A78 core
of the board. This is the baseline everything later is measured against.

TVM gets from an ONNX file to correct C in seconds, for every operator, with no hand-written
layer. That answers two questions at once: is the model right on the target CPU, and how slow is
it there. TVM only generates the C; the int8 quantization stays the one of T2 and comes back in T5.

## 2. Steps

| File | New / changed | What |
|---|---|---|
| [`T4_setup_tvm.sh`](T4_setup_tvm.sh) | new | finds a Python with TVM 0.16, or builds one into `./tvmenv` |
| [`T4_export.py`](T4_export.py) | new | writes `work/mk_data.h`: everything the C programs need |
| [`T4_tvm.py`](T4_tvm.py) | new | TVM: `model.onnx` -> C in `work/tvm/` |
| [`T4_x86.c`](T4_x86.c) | new | PC program: TVM's C on every test file |
| [`T4_tvm_main.cc`](T4_tvm_main.cc) | new | board program: TVM's C on one A78 core |

**Find or build TVM.** TVM 0.16 has no wheel, so the first step makes sure there is one. The script
tries `$MK_TVM_PYTHON` (if you set it) and `./tvmenv/bin/python`; the one that imports TVM 0.16 with
the LLVM backend is written to `work/tvm_python`. When neither works it builds TVM 0.16 into
`./tvmenv` (README, "TVM"): once, 8 minutes on a 32-core machine.

```bash
bash T4_tvm_c/T4_setup_tvm.sh
```

**The data header.** The C programs cannot read `work/*.npy`. `T4_export.py` writes one header with
the tokens of the test files, the int8 weights and scales of T2, the tables of the other layers,
and the reference results of T1 and T2 to compare with.

```bash
pyenv/bin/python -I T4_tvm_c/T4_export.py
```

**Generate the C.** Three things in `T4_tvm.py` are not in a TVM tutorial:

- TVM 0.16's C backend has no rule for `sqrt`, `tanh` and `exp`; the script maps them to
  `sqrtf`, `tanhf`, `expf`. (It also prints infinity as `inff`; `build.sh` defines that name.)
- `Executor("aot", ...)` with the C interface gives one entry point, `tvmgen_magika_run`, and
  static buffers. The C does not call a TVM runtime, so it links into a bare-metal ELF.
- `import frontend.tvmrelay` (from the aiehlc checkout) restores `onnx.mapping`, which TVM 0.16
  imports and current onnx no longer has. `AIEHLC_TVM_AUTO_INSTALL=0` keeps that import from
  starting a TVM build of its own when it finds no TVM.

```bash
$(cat work/tvm_python) -I T4_tvm_c/T4_tvm.py
```

**Run it on the PC and on the board.** aiehlc compiles a source that holds a kernel, so
`T4_tvm_main.cc` includes the hello kernel of T3 (`#include "../T3_first_elf/T3_hello.cc"`) and
runs it first as a self-test. The board runs the first 16 test files: one file takes a third of a
second on an A78 core. `build.sh 4` builds both programs: `work/t4_x86` for the PC and `work/t4.elf`
for the board.

```bash
bash build.sh 4
./work/t4_x86 | tee work/run_t4_x86.log
bash run.sh 4
```

## 3. Results

`T4_setup_tvm.sh`, when a TVM is already there (the path is the one of the machine the page was
written on; with `MK_TVM_PYTHON` set it is that Python, which can be outside the tutorial directory):

```text
found: <tutorial dir>/tvmenv/bin/python (TVM 0.16.0 with LLVM) -> work/tvm_python
```

When it has to build, it prints the LLVM it uses, `building TVM 0.16 into ./tvmenv ...`, and at
the end `built: <tutorial dir>/tvmenv/bin/python (TVM 0.16.0 with LLVM) -> work/tvm_python`.

`T4_export.py`:

```text
work/mk_data.h: 8.1 MB, 144 files, sx = 0.2676757
int8 labels vs fp32: 144/144
```

`T4_tvm.py` (about 10 seconds):

```text
TVM 0.16.0: 20 operators in work/tvm/magika_ops.c, 12.6 MB of weights in work/tvm/magika_params.c
  layout_transform_strided_slice_squeeze_add_multiply_multiply_multiply_add__64a382c9fd5b5575_
  max
  maximum_reshape_broadcast_to_subtract_exp
  multiply
  multiply_layout_transform
  multiply_multiply_subtract_maximum_reshape_broadcast_to_add_rsqrt_multiply_9da57a1300c82adc_
  multiply_reshape_broadcast_to_subtract_multiply_multiply_subtract_maximum__bb2a780ba7586fe0_
  multiply_sum
  multiply_sum_1
  nn_adaptive_max_pool1d
  nn_contrib_conv2d_NCHWc
  nn_contrib_dense_pack
  nn_contrib_dense_pack_add
  reshape_add_multiply_multiply_multiply_add_multiply_tanh_multiply_add_mult_79ac312afa5c9486_
  reshape_broadcast_to_divide
  reshape_broadcast_to_equal_cast_reshape
  reshape_broadcast_to_subtract_divide_add
  sum
  sum_1
  sum_2
```

TVM may print `One or more operators have not been tuned` first; that is about speed, not about
the result. The 20 operators are the layers of the model after TVM fused them:
`nn_contrib_conv2d_NCHWc` is the conv, the two `nn_contrib_dense_pack` are the embedding and the
last layer, the `sum` / `rsqrt` / `divide` ones are the two LayerNorms, the ones with `tanh` are
the two GELUs.

Build and runs (build 2 minutes the first time, PC run 1 to 2 minutes, board run 10 seconds):

```text
built work/t4_x86
[KernelAnalysis] hello_gemm: traced on the 4x4 mesh
  a (IFM, tensor (64,256)): block (16,64), core offset (16,0)*p0 + (0,0)*p1, rounds 1x4 steps (0,0) / (0,64), options {}
  b (WEIGHTS, tensor (64,256)): block (16,64), core offset (0,0)*p0 + (16,0)*p1, rounds 1x4 steps (0,0) / (0,64), options {}
  c (OFM, tensor (64,64)): block (16,16), core offset (16,0)*p0 + (0,16)*p1, rounds 1x1 steps (0,0) / (0,0)
  routing plan on the 4x4 mesh:
    a (IFM, row broadcast, 1x4 blocks/core): d1[64]=rows/4@16 d2[256]=j4x64@64
    b (WEIGHTS, col broadcast, 1x4 blocks/core): d1[64]=cols/4@16 d2[256]=j4x64@64
    c (OFM, gather, 1x1 blocks/core): d1[64]=rows/4@16 d2[64]=cols/4@16
  => routed: 3 ports on the 4x4 mesh, DMA carriers taken from the traced blocks
built work/t4.elf from ./T4_tvm_c/T4_tvm_main.cc (log work/build_t4.log)
[mk] RESULT stage 4 x86: TVM C: top-1 vs fp32 144/144, 398.3 ms/file
[mk] RESULT stage 3: hello kernel on the 4x4 mesh: 4096/4096 values match the A78, launch 20.1 ms
[mk] RESULT stage 4: TVM C on one A78 core: top-1 vs fp32 16/16, 364.4 ms/file = 2.74 files/s
[mk] END stage 4
```

- The size of the header and the file counts depend on your test set; `int8 labels vs fp32` must
  count every file.
- Both `top-1` counts must be complete. The milliseconds depend on your PC; on the board they vary
  by about 1 %.
- The baseline is **under 3 files per second** on one A78 core. The target is 18,000.
- In `work/`: `mk_data.h`, `tvm/` (TVM's C), `t4_x86`, `t4.elf`, `run_t4_x86.log`, `run_t4.log`.

## 4. Verification

```bash
pyenv/bin/python -I check.py 4
```

It prints `PASS stage 4` when TVM's C gives the fp32 label on every test file on the PC and on
every file the board ran.

| What you see | Cause and fix |
|---|---|
| `KeyError: 'AIEHLC_DIR'` | README: `export AIEHLC_DIR=...`. |
| `cat: work/tvm_python: No such file or directory` or `No module named 'tvm'` | `bash T4_tvm_c/T4_setup_tvm.sh` did not run, or did not finish. |
| `T4_setup_tvm.sh`: `the TVM build failed: see work/tvm_build.log` | The log's last lines say what is missing (a tool, or network access for the LLVM and TVM downloads). |
| `not usable: ... (built without LLVM)` | That TVM was built without LLVM, which TVM needs to fold the constants of the graph. Unset `MK_TVM_PYTHON` and let the script build one. |
| `'inff' undeclared` | You compiled the C by hand. Add `-Dinff=__builtin_inff()`. |
