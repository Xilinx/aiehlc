# magika on the AIE, step by step: 12 tutorials and one on deployment

Google's magika (`standard_v3_3`, 214 file types) tells the type of a file from its first and
last 1024 bytes. These twelve tutorials put it on an AMD Versal AI Engine array with the
**kernel-only** programming model of aiehlc. They start from the ONNX file and end at 18,000
files per second on a 4x4 mesh of AIE cores. Each takes about 10 minutes. A thirteenth, T12, explains
what is loaded on the board and gives the program a network port.

| Tutorial | Purpose | Runs on | Result |
|---|---|---|---|
| [T0 budget](T0_budget/T0_budget.md) | size the job | PC | 332.9 M multiply-accumulates per file; the target in % of the array |
| [T1 fp32 reference](T1_fp32_reference/T1_fp32_reference.md) | download the model, numpy reference | PC | fp32 labels equal to onnxruntime and to the magika package |
| [T2 int8](T2_int8/T2_int8.md) | quantize the conv to int8 | PC | the activation scale `sx`; int8 labels equal to fp32 |
| [T3 first ELF](T3_first_elf/T3_first_elf.md) | one kernel on a 4x4 mesh | board | the toolchain and the board work |
| [T4 TVM C](T4_tvm_c/T4_tvm_c.md) | TVM turns every layer into C | PC, board | the all-C baseline on one A78 core |
| [T5 C stages](T5_c_stages/T5_c_stages.md) | three stages in C, the contract of the rest | PC | C equal to Python, value by value |
| [T6 scalar kernel](T6_scalar_kernel/T6_scalar_kernel.md) | the conv on the AIE, scalar | board | bit-exact; slow |
| [T7 vector kernel](T7_vector_kernel/T7_vector_kernel.md) | the conv with the matrix unit (`aie::mmul`) | board | the same bits, much faster |
| [T8 cheap launch](T8_cheap_launch/T8_cheap_launch.md) | launch through control packets | board | the same bits, the launch no longer dominates |
| [T9 worker cores](T9_worker_cores/T9_worker_cores.md) | prefix and tail on the worker A78 cores | board | end-to-end files per second |
| [T10 mesh 4x4](T10_mesh_4x4/T10_mesh_4x4.md) | 4x4 mesh, a faster prefix | board | 18,000 files per second |
| [T11 scan](T11_scan/T11_scan.md) | scan your own files | board | labels equal to the magika package |
| [T12 deploy and network](T12_deploy_network/T12_deploy_network.md) | what is built and loaded (boot image + ELF); a TCP port in the ELF with lwIP | board, host | a host application sends files to the board's fixed address and gets the labels |

Every tutorial ends with a check against the one before it:

```text
magika package = onnxruntime = numpy fp32 (T1) -> int8 in Python (T2) -> TVM C (T4) -> hand-written C (T5)
   -> AIE scalar (T6) -> AIE vector (T7) -> cheap launch (T8) -> all A78 cores (T9) -> 4x4 (T10) -> your files (T11)
```

## How the tutorials are laid out

One directory per tutorial. It holds the tutorial text (`TN_<goal>.md`) and the code of that stage.
Every text has the same four parts: **1. Purpose**, **2. Steps**, **3. Results**, **4. Verification**.

The code grows stage by stage, and the file names say where a file comes from:

| Name | Meaning | Example |
|---|---|---|
| `TN_<name>` | a file that stage N adds | `T7_vector_kernel/T7_conv_vec.cc` |
| `TM_N_<name>` | the file `TM_<name>` of stage M as stage N changes it; it lives in stage N's directory | `T7_vector_kernel/T6_7_main.cc` is `T6_main.cc` with T7's changes: the kernel it includes and the kernel it launches |

A stage uses the files of the stages before it where they are (`#include "../T5_c_stages/T5_stages.h"`), so
nothing is copied forward unchanged. Each tutorial shows the `diff` of every file it changes. The `diff`
command in the header comment of a main file is meant to be run in that file's directory.

Three tools serve all stages and sit here, next to this README:

| Tool | Use |
|---|---|
| `build.sh <stage> [rows cols]` | builds the stage (from T3 on): `work/t<stage>.elf`, or a PC program for T4 and T5 |
| `run.sh <stage>` | loads `work/t<stage>.elf` on the board, keeps the console in `work/run_t<stage>.log`, shows the `[mk]` lines. The log holds the loader's own messages too, and some console lines twice; what `run.sh` prints is the program's output. The board is shared: a run waits when someone else is running (up to 30 minutes). A run that ends without its `[mk] END` line (`the run failed`, or `Max wait ... reached` in the log) was interrupted, for example by someone who restarted the board: run `run.sh <stage>` again |
| `check.py <stage>` | the verification of the stage: prints `PASS stage N`, or one `FAIL` line per thing that is wrong |

Everything a stage generates goes to `work/` (the model, the data header, logs, ELFs).

## Before you start (5 minutes)

All commands of all tutorials run **from this directory** (`tutorial/model/05_magika/` of the checkout, or a copy
of it).

**Python.** You need Python 3.10 or later. The tutorials use [uv](https://docs.astral.sh/uv/) to make a
private environment, so they do not change your system Python. `uv venv --python 3.12` uses a Python 3.12 it
finds on the machine and downloads one when there is none. If the shell answers `uv: command not found`,
install it (<https://docs.astral.sh/uv/getting-started/installation/>) or call it by its full path.

```bash
uv venv --python 3.12 pyenv
uv pip install --python pyenv/bin/python numpy==2.5.5 onnx==1.23.2 onnxruntime==1.32.0 magika==0.6.3 pexpect
pyenv/bin/python -I -c "import numpy, onnx, onnxruntime, magika, pexpect; print('python ok', magika.__version__)"
```

It prints `python ok 0.6.3`. Python is always called as `pyenv/bin/python -I`: `-I` keeps Python from
importing code out of the current directory, because `work/` will hold files downloaded from the internet.
`pexpect` is for the board loader (T3 and later).

**The compiler and the board (T3 and later).** Two settings; T0 to T2 need neither.

```bash
export AIEHLC_DIR=/path/to/aiehlc                  # the aiehlc checkout, with build/aiehlc built (README of the repository)
export AIE2PS_LOCAL_TEST_BOX_IP=<address>          # the host of your board, as script/test/envlocal.sh expects it
```

- `AIEHLC_DIR`: `build.sh` calls `$AIEHLC_DIR/script/aiehlc.sh`, which finds Vitis itself; the A78 cross
  compiler (`aarch64-none-elf-gcc`) that T4 uses comes with Vitis.
- The board: `run.sh` loads an ELF with `$AIEHLC_DIR/script/test/apppaltest.py --netload`. The board must
  have been programmed with its boot image (PDI); the loader does that itself when nothing answers.
  [T12](T12_deploy_network/T12_deploy_network.md), section 2.2, lists the boot image of each board and
  the steps to load the image and an ELF by hand.

**TVM (T4 only).** T4 needs a Python with TVM 0.16 built with LLVM. Its first command,
`bash T4_tvm_c/T4_setup_tvm.sh`, looks for one (`$MK_TVM_PYTHON` if you set it, then `./tvmenv`) and, when
there is none, builds TVM 0.16 into `./tvmenv`: once, 8 minutes on a 32-core machine (more on a smaller one), about 2 GB. TVM 0.16 has no wheel
and builds with LLVM 15 to 17; the script takes an LLVM of that range from the machine (`$LLVM_CONFIG`,
`llvm-config-15` .. `-17`) or downloads the prebuilt LLVM 15.0.6. The build needs `git`, `cmake`, `ninja` and
`g++`. To only ask whether a usable TVM is there: `bash T4_tvm_c/T4_setup_tvm.sh --check`.

## What the twelve stages measure

| Stage | What runs | Measured (144 test files) |
|---|---|---|
| T4 | every layer as TVM's C, one A78 core | 2.74 files/s (364.4 ms per file) |
| T6 | conv on a 2x4 mesh, scalar kernel | 7.3 files/s, conv only |
| T7 | conv with `aie::mmul` | 167.0 files/s, conv only |
| T8 | + control packets, uncached buffers | 9,318 files/s, conv only |
| T9 | + prefix and tail on 6 worker A78 cores | 9,360 files/s, end to end |
| T10 | 4x4 mesh, faster prefix | **18,618 files/s, end to end** |
From T6 on every stage is bit-exact with the A78 int8 reference and with Python on all 144 test
files, and every label equals the fp32 label of T1.

The outputs and numbers in the tutorials are those of one run of these files on a VEK3852 board,
2026-12-18. The production version of this design is `app/kernelonly/magika/` of the
repository: more meshes (up to 4x32), a scan service with a web page, and the same kernel as a template of
the aiednn library (`src/aiednn/engine/conv1d_maxmin.cc`).
