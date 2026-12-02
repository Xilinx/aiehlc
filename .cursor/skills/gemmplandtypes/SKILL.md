---
name: gemmplandtypes
description: The dataflow-plan GEMM in a floating point type (gemm_plan `GP_DTYPE` 2 bf16, 3 fp16, 4 bf32 = bf16 in / fp32 out, 5 fp32), or any kernel-only kernel with float16 / float ports. Use for `[KernelAnalysis] ... block dim 1 covers [2560, 2688) outside the tensor extent 2560` after making a port shape depend on a dtype (`#if` chains in shape macros), `A and B blocks must have the same row count (one chunk size)`, `the port buffers take 65536 B of core memory (... c 2 x 16384)`, `core memory: the K accumulator (16384 B) does not fit`, a float16 window moved as 4-byte elements, an fp32 GEMM that is correct but runs at ~0.3 %, or how to compare float results (gplan_ref.h rules).
---
<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# Floating point GEMMs through the dataflow plan

`example/tileprogram/ccode/gemm_plan/gemm_plan_body.cc`, `--define GP_DTYPE=N` (1 int8, 2 bf16, 3 fp16,
4 bf32, 5 fp32); the float microkernel is `gemm_plan_fp.h` (`gp_fp_chunk`, one K chunk of a tile), the int8
one `gemm_plan_tile.h`. The ports stay **byte** windows (`input_window_int8`, shapes in bytes): only the microkernel
and the host see element types, so the plan moves the same blocks for every dtype.

## Traps, each one hit while adding the dtypes (2026-11-28)

| symptom | cause | fix |
|---|---|---|
| `block dim 1 covers [2560, 2688) outside the tensor extent 2560` for bf16 | aiehlc reads port shapes from the **source text** and does not evaluate `#if` chains: with `#if GP_DTYPE == 1 #define GP_ES 1 #elif ...` it took the first `GP_ES` | define shape macros as plain arithmetic: `GP_ES (1 + (GP_DTYPE + 3) / 5 + 2 * (GP_DTYPE / 5))` |
| `A and B blocks must have the same row count (one chunk size)` | the shared 2 x 8 plan needs A's and B's chunks to have the same rows; a 32-row A tile (to shrink a fp32 C tile) breaks it | keep 64-row tiles for every dtype |
| `the port buffers take 65536 B ... c 2 x 16384` | a 64 x 64 fp32 C tile is 16 KB, ping-pong 32 KB | 4-byte C halves the K chunk: `KA_KC (128 - 64 * ((GP_DTYPE + 1) / 5))` (A / B 2 x 4 KB) |
| `core memory: the K accumulator (16384 B) does not fit` | `planCoreMemory` reserved a 64 x 64 x 4 B accumulator for every GEMM | an fp32 C tile *is* the accumulator: when an output buffer (`buf_out*`) is >= the accumulator, the plan reserves none (`planresource.cpp`, log `the K accumulator ... is the output block`). int8 / 16-bit outputs are smaller: byte-identical |
| `gemm_plan_fp.h: unknown type name 'bfloat16'` / `no template named 'mmul' in namespace 'aie'` | a header in the `AIEHLC_KERNEL_PROLOGUE` with file-scope types / functions is also seen by the host and front-end parses (no AIE API there); `gemm_plan_tile.h` is macros only and never hit it | guard it `#if defined(__chess__) \|\| defined(AIE_API_X86EMU_H)` (core compile + x86 trace) |
| float16 port moved as 4-byte elements | `elemBytesOf` matched "float" before "float16" | `kernel_trace.cpp` checks `float16` first; `aiehlc.cc` gives float16 windows 16 bits; `aie_block_io.h` / the front-end stubs typedef `input_window_float16` as a 16-bit window; `input_window_float` (fp32) is ADF's |

## Results (palmyra-14, 4 x 4, GOLDEN PASS each)

| dtype | shape | steady | % of the dtype's peak |
|---|---|---|---|
| int8 | 7680 x 512 x 2560 | 1.435 ms | 85.6 % (512 MAC / cycle / core) |
| bf16 | 7680 x 512 x 2560 | 7.040 ms | 34.9 % (256) |
| fp16 | 7680 x 512 x 2560 | 6.926 ms | 35.5 % (256) |
| bf32 | 4096 x 512 x 2560 | 4.587 ms | 28.6 % (256); out_crc equal to the MI210's |
| fp32 | 4096 x 512 x 2560 | 977.8 ms | 0.27 % (128 nominal) -- correct, max error 0.4 % of the tolerance |

A 2 x 4 blocking written as an array of mmul accumulators (`FpMM cc[2][4]` indexed in loops) measured 8x
SLOWER (bf16 58 ms vs 7 ms): chess does not keep indexed mmul objects in registers -- write accumulators as
named variables. The broadcast layout (small meshes) halves the K chunk for every float dtype: its three
ping-pong windows plus the kernel's 16 KB fp32 accumulator must fit one core (no `AIEHLC_PLAN_ACC` there).

The float microkernel is the "correctness first" one (2 x 2 `aie::mmul` blocks, fp32 partial sums stored
between K chunks); the int8 one overlaps the stores with 8 interleaved accumulators. fp32 uses
`mmul<4, 8, 4, float, float>` = `mac_4x8_8x4_fp32`, which AIE2PS **emulates** through bf16 passes
(`VCONV.bf16.fp32` + `VMUL.f`, `__AIE_API_FP32_EMULATION__`): the hot loop spills to the stack and one
128-MAC mmul costs ~370 cycles; 1 x 1 blocking did not change it (977.0 ms). Use bf16 / bf32 for speed.

## Comparing floats (`gplan_ref.h`)

bf16 / fp16 data are v / 8 (v in -8 .. 8, exact in both), so fp32 sums are exact in any order: `bf16cmp`
(|d| <= |ref| / 256 + 1e-3), `fp16cmp` (one fp16 ulp), `bf32cmp` (equal). fp32 data have 12 significant
bits (v / 1024) so a bf16-precision kernel FAILS `fp32cmp` (|d| <= 2^-14 sum |a b| + 1e-6); the GOLDEN line
prints `GPLAN err_ratio`. int8 / bf16 crcs are unchanged from before the dtypes were added.
