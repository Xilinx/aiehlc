<!--
Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
SPDX-License-Identifier: Apache-2.0
-->
# aiednn micro-kernel library

Shared, always-inline compute pieces of the generated YOLO kernels, moved out of
the per-layer kernel files. A micro-kernel works on blocks already in core memory:
no `load_buffer`, no DMA, no layer macro; its sizes and shifts are arguments.

Step 1 of T8 (`doc/plan/yolo_generated_engine_next.md`, section T8) delivers the
exact requantize only. The other micro-kernels of the T8 table (int8 MAC tile,
depthwise window, 3x3 gather, LUT epilogue, max-pool, upsample, residual add,
attention dot) are not in this directory yet.

## requant.h

Exact requantize epilogue, as used by the generated kernels:

    int32 accumulator --(>> S1, round, saturate int16)--> t1
    t1 * mv             (per-lane int16 multiplier)
    product --(>> (S - S1), round, saturate int8)--> int8

Functions (namespace `aiednn::micro`, all `always_inline`):

| Function | Lanes | Used by |
|---|---|---|
| `requant_s8_64<S, S1>(acc, mv)` | 64 | cv, w, wa, wp, s2q (s2g, s2v: not yet) |
| `requant_s8_32<S, S1>(acc, mv)` | 32 | c3, c3q (one 32-byte half of a 64-lane tile) |
| `requant_s8<N, S, S1>(acc, mv)` | N | the generic form of both |

Arguments: `acc` is `aie::accum<acc32, N>`, `mv` is `aie::vector<int16_t, N>`.
The caller sets `aie::set_rounding(aie::rounding_mode::positive_inf)` and
`aie::set_saturation(aie::saturation_mode::saturate)` (every family does this in
its prologue). The function does not set the modes and does not load or store.

Valid ranges:

- accumulator: any int32; multiplier: any int16.
- `S1` in 1..31 and `S - S1` in 1..31 (static_assert). Shifts are template
  parameters, because every generator site takes them from a layer constant that
  is a plain integer (`INST_S`, `INSTW_S`, `S2Q_S`, ... from the `*_params.h`).
  No site uses a run-time shift; a run-time overload is not needed in step 1.
- Generator values (the only ones tested): S1 in 5..10, S - S1 in 12..17; 14
  (S, S1) pairs, listed in the test and in the NOTES.

Includes: the header uses `aie::` and `acc32` and expects the AIE API to be
visible (chess) or `src/mlir/runtime/aie_api_x86emu.h` (x86) to be included first.

## Test

`test/test_requant.sh` builds `test/test_requant.cc` with `g++ -std=c++20` against
`src/mlir/runtime` and runs it. The test compares every lane of the 64- and 32-lane
entries with a scalar reference (int64, explicit floor division, round half toward
+inf, then saturate) over: random accumulators of mixed magnitude and the full int32
range, the int32 extremes and the int16 / int8 saturation edges, exact S1-stage
ties, exact product-stage ties, values near the int8 thresholds, and all 14 pairs.
It prints counts and PASS / FAIL and exits nonzero on any mismatch. Output: see
the NOTES.

## Table (per micro-kernel)

| Micro-kernel | Cycles per call | Program memory | Valid ranges | Status |
|---|---|---|---|---|
| requant_s8_64 | not measured yet | not measured yet | see above | x86 bit-exact (test); board GOLDEN PASS in 5 families (table below) |
| requant_s8_32 | not measured yet | not measured yet | see above | x86 bit-exact (test); board GOLDEN PASS in 2 families (table below) |

"Used by" (proof per family: the kernel.lst of the changed build vs a control build of the unchanged
kernel with the same compiler (`script/perf/macloop.py` plus a normalised instruction diff: 0 changed
lines in every family), then two board runs of the changed build, N = 20 unless noted):

| Family (representative layer) | Entry | Sites replaced | Listing | GOLDEN | us per image (run a / run b) | Reference us |
|---|---|---|---|---|---|---|
| inst_s2q (layers 11, 21) | requant_s8_64 | 1 (3 statements) | SAME | PASS x2 | 1173.1 / 1173.0 (L11); 669.0 / 668.9 (L21) | 1173.1; 669.0 |
| inst_cv (layer 59) | requant_s8_64 | 1 (INST_FIN) | SAME | PASS x4 | 28.8 / 28.3, then 27.8 / 28.0 (2 extra runs) | 28.0 (control build, same compiler: 28.2 / 27.9) |
| inst_w (layer 43) | requant_s8_64 | 6 | SAME | PASS x2 | 22.1 / 22.0 | 22.1 |
| inst_wa (layer 55) | requant_s8_64 | 6 | SAME | PASS x2 | 29.8 / 29.7 | 29.8 |
| inst_wp (layer 76) | requant_s8_64 | 6 | SAME | PASS x2 | 721.2 / 721.4 (sum of passes, 4 passes) | 721.6 |
| inst_c3 (layer 15, N = 16) | requant_s8_32 | 1 (INST3_REQ) | SAME | PASS x2 | 143.8 / 143.6 | 144.0 / 143.8 |
| inst_c3q (layer 117, pass form) | requant_s8_32 | 2 (INST3_REQP, INST3_REQ) | SAME | PASS x2 | 10.8 / 10.8 | 10.8 |

The "Reference us" column is the RESULTS line with the same define set (sweepA / sweepB / c3best) except
for the cv row, where the same-compiler control build was run on the board twice (28.2 / 27.9).
The inst_c3 representative is layer 15: the current generator maps layer 117 to inst_c3q.

## requant_rt.h

The same epilogue with the two shifts as run-time arguments, and `struct aiednn_inst_par`, the object a kernel in
the SHAPE-DATA form reads its layer's values from (`p` the parameter table, `s`, `s1` the shifts, `add_*` the
constants of a fused add):

| Function | Lanes |
|---|---|
| `requant_s8_64_rt(s1, s2, acc, mv)` | 64 |
| `requant_s8_32_rt(s1, s2, acc, mv)` | 32 |
| `requant_s8_rt<N>(s1, s2, acc, mv)` | N |

`s2 = S - S1`. The arithmetic and its order are `requant.h`'s. Why it exists: two members of one shape differ
only in these values; with them as data the members are one program text, and a core program of several members
(`aiehlc --single-elf`, "instance data") holds the text once, so a switch between them loads no core program
(`src/mlir/runtime/uc/README.md`, "One core program per resident segment"). The form is written by
`src/aiednn/engine/gen/net_member.py` with `AIEDNN_SHAPE_DATA=1` (rules: `src/aiednn/engine/family/shape_data.py`;
off by default, the default form is byte-identical); the kernel reads the object once into locals in front of
its loops. Measured on HRNet 72..79 (VEK385, boards `y1_q0` / `y1_q1` / `y1_q2`, all bit-exact): with the whole
table a member alone in its program compiles to the SAME program as the default form (the compiler folds the
`static const` object: the kernel-load blobs were byte-identical); in a shared body the 4 images of a launch group
take 19.0 against 19.1 us (3x3) and 25.8 against 25.8 us (3x3 + addend). The shifts' domain (1 <= s1 <= 31,
1 <= s2 <= 31) is checked by the generator, not by a static assert.

A member WITHOUT an activation table (`INST3_ACT 0`: every 3x3 member of HRNet) gets a compact table in this
form: `<prefix>inst_pc[MESH][CPSZ]`, the bias and multiplier part of every column (appended to the member's
`inst_params.h` copy), named by the object instead of `inst_p`; the kernel neither strides over nor sets up the
256 table bytes (`aiehlc_lut8_set` is not in its text). The table goes into the cores with every load of the
member's program: 256 B instead of 1280 B (a program of 7 members: 30.9 KB -> 20.1 KB on the control spine, board
`y1_s4`, bit-exact).

Include path: `requant.h` is found by the kernel compiles through `-I src/aiednn/micro` in
`script/aiehlc.sh` (front end, `--extra-arg`), `script/kc.sh` (chess kernel compile) and the
`hostcompile.sh` KOBJ dependency listing; the kernel trace harness (`src/llvm/convautotile/kernel_trace.cpp`,
g++ with only the source dir and the runtime dir) gets it from `CPLUS_INCLUDE_PATH` set on the aiehlc
process in `aiehlc.sh`. A relative `#include "../../../aiednn/micro/requant.h"` does not work:
the kernel is copied to `aout/worklocal/` and the trace harness is compiled from /tmp.
The include sits inside the `#if defined(__chess__) || defined(AIE_API_X86EMU_H)` guard of the kernel, because the
front end has no `aie::` API (it fails on `aie::vector` at file scope otherwise).

Cycles come from klog `CYC` on the board; program memory from the kernel listing
(`macloop.py` / `kernel.lst`) of a kernel that calls the function. Neither is
measured for this step: no AIE build or board run was made for T8 step 1.
