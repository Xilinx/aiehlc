# T6. The conv on the AIE, scalar

[README](../README.md) | previous: [T5 C stages](../T5_c_stages/T5_c_stages.md) | next: [T7 vector kernel](../T7_vector_kernel/T7_vector_kernel.md)

## 1. Purpose

`mk_conv` on a 2x4 mesh of AIE cores, in plain C loops, bit-exact with the C of T5.

Scalar first, because the data movement is the part you cannot see and the part the compiler
derives for you. A kernel with ordinary loops lets you check it alone: when the results are
bit-exact, every byte reached the right core. Speed comes in T7 and T8 without touching the data
movement again.

How the work is split over the mesh:

```text
            column 0        column 1        column 2        column 3
           slab L*4+0      slab L*4+1      slab L*4+2      slab L*4+3     <- 32 output channels each
row 0      files 0..30     files 0..30     files 0..30     files 0..30
row 1      files 31..61    files 31..61    files 31..61    files 31..61
```

- A mesh **row** takes 31 files (`MK_FR`). All cores of a row need the same activations, so one
  stream feeds the whole row.
- A mesh **column** takes one **slab** of the weights: 32 of the 512 output channels. All cores
  of a column need the same slab, so one stream feeds the whole column. The slab is 40,960
  bytes and stays in the core for the whole launch (`.resident`).
- 512 output channels are 16 slabs, a 2x4 mesh has 4 columns: a **batch** of 62 files takes
  **4 launches**, each with the next 4 slabs.
- A file reaches a core as **32 rounds**. A round is 20 input positions, which give 16 output
  positions (the conv has 5 taps). A round is 6144 bytes, laid out as 32 blocks of 8 channels,
  each 24 rows by 8 channels (rows 20 to 23 are padding). That layout is for the vector kernel of
  T7; here the loops just index it.
- Per file a core keeps the max and the min of its 32 channels and writes one record of 288
  bytes: 32 max, 32 min, and its cycle counter at the start and at the end.

## 2. Steps

| File | New / changed | What |
|---|---|---|
| [`T6_conv_scalar.cc`](T6_conv_scalar.cc) | new | the sizes and the kernel `mk_conv_scalar` |
| [`T6_host.h`](T6_host.h) | new | the host side: pack the inputs, launch, collect the records into `mk_conv` |
| [`T6_main.cc`](T6_main.cc) | new | the board program: prefix (A78), conv (AIE), tail (A78), every file checked against the A78 conv of T5 |

Reading the kernel:

- `aie::load_buffer(wb, {pn, 0}, {1, MK_WS}, {.resident = true})`: row `pn` of the weight tensor,
  once. `load_buffer(xa, {(pm * MK_FR + f) * 32 + b, 0}, {1, MK_RB}, {.depth = 2})`: one round;
  `.depth = 2` lets the next round arrive while this one is used.
- The block under `#if defined(__chess__)` is what the core runs. The `#else` branch is what the
  compiler's kernel analysis runs on the PC: it only has to touch the same blocks.
- The sizes are `#define`s at the top of the kernel file, plain numbers and products, with no
  comment after the value. The kernel analysis reads them as text.

Three things have to be in the main file and not in a header: the `#pragma`s (T8), the
`#include` of the kernel file (a kernel is only seen in a `.cc` file), and the launch with
`device.partition(...)`, from which the compiler reads the mesh. That is why every later stage
that changes one of them has its own main file (`T6_7_main.cc`, `T6_8_main.cc`, ...).

First only the kernel analysis and the code generation, on the PC:

```bash
bash build.sh 6 --gen-only
```

Then the board:

```bash
bash build.sh 6
bash run.sh 6
```

## 3. Results

`--gen-only` (about 12 seconds):

```text
[KernelAnalysis] mk_conv_scalar: traced on the 2x4 mesh
  xa (IFM, tensor (1984,6144)): block (1,6144), core offset (992,0)*p0 + (0,0)*p1, rounds 1x992 steps (0,0) / (1,0), options {.depth = 2}
  wb (WEIGHTS, tensor (4,40960)): block (1,40960), core offset (0,0)*p0 + (1,0)*p1, rounds 1x1 steps (0,0) / (0,0), options {.resident = true}
  yc (OFM, tensor (62,1152)): block (1,288), core offset (31,0)*p0 + (0,288)*p1, rounds 1x31 steps (0,0) / (1,0)
  routing plan on the 2x4 mesh:
    xa (IFM, row broadcast, 1x992 blocks/core): d1[1984]=rows/2@992+j992x1@1 d2[6144]=whole
    wb (WEIGHTS, col broadcast, 1x1 blocks/core): d1[4]=cols/4@1 d2[40960]=whole
    yc (OFM, gather, 1x31 blocks/core): d1[62]=rows/2@31+j31x1@1 d2[1152]=cols/4@288
  => routed: 3 ports on the 2x4 mesh, DMA carriers taken from the traced blocks
no ELF (--gen-only); log work/build_t6.log
```

This is the data movement the compiler derived from the three `load_buffer` / `store_buffer`
calls: the activations broadcast along each mesh row, the weights broadcast along each mesh
column, the records gathered. These lines must match.

Build and run (build 2 minutes the first time, run 35 seconds):

```text
[KernelAnalysis] mk_conv_scalar: traced on the 2x4 mesh
  xa (IFM, tensor (1984,6144)): block (1,6144), core offset (992,0)*p0 + (0,0)*p1, rounds 1x992 steps (0,0) / (1,0), options {.depth = 2}
  wb (WEIGHTS, tensor (4,40960)): block (1,40960), core offset (0,0)*p0 + (1,0)*p1, rounds 1x1 steps (0,0) / (0,0), options {.resident = true}
  yc (OFM, tensor (62,1152)): block (1,288), core offset (31,0)*p0 + (0,288)*p1, rounds 1x31 steps (0,0) / (1,0)
  routing plan on the 2x4 mesh:
    xa (IFM, row broadcast, 1x992 blocks/core): d1[1984]=rows/2@992+j992x1@1 d2[6144]=whole
    wb (WEIGHTS, col broadcast, 1x1 blocks/core): d1[4]=cols/4@1 d2[40960]=whole
    yc (OFM, gather, 1x31 blocks/core): d1[62]=rows/2@31+j31x1@1 d2[1152]=cols/4@288
  => routed: 3 ports on the 2x4 mesh, DMA carriers taken from the traced blocks
built work/t6.elf from ./T6_scalar_kernel/T6_main.cc (mesh 2x4; log work/build_t6.log)
[mk] stage 6: 144 files, mesh 2x4, 62 files per batch, 4 launches per batch
[mk] RESULT stage 6 mesh 2x4: bit-exact files 144/144 vs the A78 int8 reference (0 values differ); 0 values differ from Python
[mk] RESULT stage 6 mesh 2x4: top-1 vs fp32 144/144, vs Python int8 144/144
[mk] PERF stage 6 mesh 2x4: 12 launches, AIE core 132.3901 ms/file, launch wall 137.3065 ms/file = 7.3 files/s (conv only)
[mk] END stage 6
```

- `144/144`, `0 values differ` (both) and the two top-1 counts are what matters: with your test
  set the counts are your number of files.
- The times vary by about 1 %.
- In `work/`: `t6.elf`, `build_t6.log`, `run_t6.log`.

## 4. Verification

```bash
pyenv/bin/python -I check.py 6
```

It prints `PASS stage 6` when the AIE result of every test file is bit-exact with the A78 int8
conv of T5 and with Python, and every label equals the fp32 label.

| What you see | Cause and fix |
|---|---|
| `unknown type name '__global__'` | The kernel is in a file that is not named `.cc`. |
| `kernel analysis needs the launch mesh` | `device.partition(...)` is not in the main file itself. |
| `not evaluable ... which the analysis does not parse` and then an error | A `#define` of a size has a comment after its value, or uses a name from another file. |
| values differ from the A78 | The pack functions of `T6_host.h` and the index arithmetic of the kernel disagree on the layout. |
