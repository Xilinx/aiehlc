# 3. Data types and meshes: bf16, fp16, bf32, fp32 on any N x N

Chapters 1 and 2 carried one int8 GEMM on one 4 x 4 mesh. This chapter (branch `rom-nxn`) opens both
dimensions: the same GEMM in **bf16, fp16, bf32 (bf16 in, fp32 out) and fp32**, on **any mesh the AIE2PS
array holds** (4 AIE rows x 36 columns: 2 x 2, 3 x 3, 4 x 4 and rectangles such as 1 x 2, 2 x 4, 4 x 6; not 1 x 1), from HIP or C, with the
int8 4 x 4 GEMM still at 85.6 %.

## 3.1 What the compiler needed

The dataflow plan moves **bytes**: gemm_plan's ports are int8 windows whose shapes are in bytes, so a bf16
chunk of 64 rows x 64 elements is the same 64 x 128-byte block as an int8 chunk of 64 x 128. Only the
microkernel and the host see element types. That made most of the dtype work local to
`example/tileprogram/ccode/gemm_plan/gemm_plan_body.cc` (`--define GP_DTYPE=1..5`); the compiler changes were
the places where an element type or a buffer size is *inferred*:

| change | file | why |
|---|---|---|
| `float16` windows are 16-bit (end to end: fp16 C -> scalar on 2 x 2 passes on the board); `float` windows parse and trace as 32-bit | `aiehlc.cc` (bit width, front-end stubs), `aie_block_io.h`, `kernel_trace.cpp` `elemBytesOf`, `kernel_static.cpp` | "float16" contains "float": a float16 port was moved as 4-byte elements |
| `float16` in the x86 AIE API emulation | `aie_api_x86emu.h` | IEEE half with round to nearest even (all 65,536 values round-trip), `mmul<.., float16, float16, accfloat>`; fp32 `mmul<4, 8, 4, float, float>` |
| a 4-byte output block is the K accumulator | `planresource.cpp` | the plan reserved 16 KB for partial sums the fp32 C tile already holds |
| plan-fed window capacity | `flowtransfer_kernel.cpp` | `buffers x round32(size)` over-counted by the last buffer's padding; a 3 x 3 mesh's 2 x 8188 B windows were taken for 16384 B |

and one rule for kernel authors (skill `gemmplandtypes`): **port shapes are read from the source text**,
so a shape macro must be plain arithmetic, not an `#if` chain -- `GP_ES (1 + (GP_DTYPE + 3) / 5 + 2 *
(GP_DTYPE / 5))` gives 1 2 2 2 4 bytes for the five dtypes.

### The float microkernels

| dtype | instruction | blocking | partial sums |
|---|---|---|---|
| bf16 / fp16 | `mmul<8,8,8,T,T,accfloat>` = two `mac_4x8_8x8` (256 MAC / cycle) | 2 x 2 | fp32 in core memory, rounded to T (nearest even) at the last K chunk |
| bf32 | as bf16 | 2 x 2 | in the fp32 C tile itself; K chunk halved (64 B) so the 16 KB C ping-pong fits |
| fp32 | `mmul<4,8,4,float,float,accfloat>` = `mac_4x8_8x4_fp32` | 1 x 1 | in the C tile |

An 8 x 8 bf16 operand is 128 bytes, twice an int8 one, and the fp32 partial sums are stored and reloaded at
every K chunk: that is where the 16-bit kernels lose against int8's 85 % (see 3.4).

## 3.2 Any mesh: two layouts

| layout | when | how A and B reach a core | N |
|---|---|---|---|
| 1, shared 2 x 8 | 4 rows, >= 2 columns | `.share = neighbor`: a pair of cores reads one hosted chunk from each other's memory; A through a MemTile ring, B held in a MemTile | 2 x C x 64 |
| 2, row / column broadcast | any R x C with R <= C (every N x N) | `.share = broadcast`: one multicast stream per mesh row (A) and per mesh column (B), each core on its own two S2MM channels | C x 64 |

Layout 1 needs exactly four rows because a hosted stream's readers must agree between A (row pairs) and
B (row parities). Layout 2 needs no such pairing; the broadcast axis follows from the blocks (a block that
depends only on `program_id(0)` is a row stream). `GP_LAYOUT` is chosen from the mesh and can be forced.
Both are limited to 27 output cores on aie2ps (packet ids of the gathered output).

## 3.3 hip2aie

| step | int8 (chapter 1) | floats |
|---|---|---|
| run | i8 MFMA, dot4 | + `v_mfma_f32_32x32x8bf16_1k`, `_32x32x8f16`, `_32x32x2f32` (lane layouts checked on the MI210: 0 / 1024 wrong each); `__hip_bfloat16` / `__half` types; float buffers filled with exact values |
| prove | element for element | within the output type's rounding + 2^-14 of the sum of |products| |
| map | GP_DTYPE 1 | (bf16, bf16) 2, (fp16, fp16) 3, (bf16, fp32) 4, (fp32, fp32) 5 |
| emit plan | gemm_plan's body with the knobs | the same body: `#define GP_DTYPE`, `GP_HW_ROWS`, `GP_HW_COLS`, `GP_LAYOUT`, ... |
| emit scalar | the source's statements | the same, spelled for the core (`__float2bfloat16(acc)` -> `(bfloat16)(acc)`, `_Float16` -> `float16`); 32 x 32 tiles; bf16 / fp16 only (bf32 / fp32: plan) |

```bash
cd src
# a HIP bf16 MFMA kernel on a 2 x 2 mesh
python3 -m frontend.hip2aie translate ../example/hip2aie/hip/gemm_hip_fp.cpp \
    --kernel 'gemm_fp_mf<__hip_bfloat16, __hip_bfloat16>' --dim M=7680 --dim N=128 --dim K=2560 \
    --level plan --mesh 2x2 -o /tmp/h2a_bf16_2x2 --run -board palmyra-14 -host gomphus12
# a C fp16 loop, its own statements on a 2 x 2 mesh (float16 windows)
python3 -m frontend.hip2aie translate ../example/hip2aie/cpu/gemm_cpu_fp.c --function gemm_cpu_fp16 \
    --dim M=512 --dim N=128 --dim K=256 --level scalar --mesh 2x2 -o /tmp/h2a_fp16_2x2 --build
```

## 3.4 Results (palmyra-14, 1000 MHz, 2026-11-28; every row GOLDEN PASS)

**int8 on every mesh shape** (gemm_plan, 7680 x N x 2560 unless noted; % of that mesh's peak):

| mesh | layout | N | steady | % peak |
|---|---|---|---|---|
| 4 x 4 | 1 shared | 512 | 1.435 ms | **85.65 %** (after every change; was 85.62 % before them) |
| 4 x 4 | 2 broadcast (forced) | 256 | 0.722 ms | 85.08 % |
| 4 x 2 | 1 | 256 | 1.417 ms | 86.74 % |
| 4 x 6 | 1 | 768 | 1.446 ms | 84.98 % (output start split: 360 -> 2 x 180) |
| 3 x 3 | 2 | 192 | 0.922 ms | 88.81 % |
| 2 x 2 | 2 | 128 | 1.363 ms | 90.13 % (8192 x 128: 90.21 %, 64 tiles / core) |
| 2 x 4 | 2 | 256 | 1.369 ms | 89.75 % |
| 1 x 2 | 2 | 128 (M 4096) | 1.449 ms | 90.46 % |
| 1 x 1 | -- | -- | -- | refused (see 3.5) |

**Floating point** (4 x 4 unless noted):

| dtype | shape | steady | % of the dtype's peak | note |
|---|---|---|---|---|
| bf16 | 7680 x 512 x 2560 | 6.926 ms | 35.5 % | 2 x 2 mesh: 25.3 % |
| fp16 | 7680 x 512 x 2560 | 6.926 ms | 35.5 % | 3 x 3 mesh: 25.2 % |
| bf32 | 4096 x 512 x 2560 | 4.587 ms | 28.6 % | out_crc `1ceb3222` = the MI210's |
| fp32 | 4096 x 512 x 2560 | 977.8 ms | 0.27 % | correct (max error 0.4 % of the tolerance); the emulated fp32 mmul |

A 2 x 4 blocking with an *array* of mmul accumulators (`cc[2][4]`) was tried for the 16-bit types and was
8x slower (58 ms): chess does not keep indexed mmul objects in registers. The explicit 2 x 2 stays.

**hip2aie** (translated, built, run; every row GOLDEN PASS):

| source | level, mesh | % peak |
|---|---|---|
| HIP v6 int8 (`gemm_mf<64,128,64,1>`) | plan 4 x 4 | 85.72 % |
| HIP v6 int8 | plan 2 x 4 | 89.71 % |
| HIP bf16 MFMA | plan 4 x 4 | 35.5 % |
| HIP fp16 MFMA | plan 2 x 2 | 25.3 % |
| HIP bf32 MFMA | plan 4 x 4 | 28.6 % (crc = MI210) |
| C fp32 loops | plan 4 x 4 | 0.27 % |
| C fp16 loops | scalar 2 x 2 (float16 windows) | GOLDEN PASS, 997 ms |

On the MI210 the float HIP kernels (`gemm_hip_fp.cpp`, 4096 x 512 x 2560) all pass: `mf` 16.6 % (bf16),
16.9 % (fp16), 16.1 % (bf32) of the 181 TFLOPS 16-bit peak, 27.8 % (fp32) of 45.3 TFLOPS.

**Nothing else moved.** The pre-change aiehlc binary and the final one generate byte-identical code for the
conv2d stem (`test_conv2d.cc`: kernel.cc / host.cc / routing.cc; board 0.528 vs 0.526 ms, both 802,816 /
802,816), YOLO26n's conv library (`aiek_cnnconv.cc`: all 29 archive members) and the int8 gemm_plan. The
ResNet-18 engine does not use aiehlc's code generation: 2.086 ms per image, logits bit-exact with TVM.

## 3.5 Limits

- **1 x 1** is refused (gemm_plan `static_assert`, hip2aie `Unsupported`): with one core no `program_id`
  moves a block, so the kernel analysis assigns no mesh axis, no GEMM tiling (`#routing.tiling`, output
  rounds) is derived, and the output shim waits forever. 1 x 2 works.
- Layout 2 needs rows <= columns; layout 1 exactly 4 rows. At most 27 output cores (packet ids); a channel
  start of more than 4 x 256 tiles is a build error.
- At most 64 output tiles per core (M / rows / 64 for layout 2, M / 2 / 64 for layout 1).
- One window element type per kernel, and the kernel wiring carries a 32-bit window as `int32` (its
  acquire / release helpers and the call into the kernel): a kernel declaring `input_window_float` ports does
  not compile for the core yet. gemm_plan always uses byte windows. hip2aie's scalar level runs int8, bf16 and
  fp16 (typed windows) and refuses bf32 / fp32: in byte windows the generic (non-plan) path derived only the K
  rounds of those float tiles (`the core window is 4096 elements x 6 round(s) ... kernel's blocks ... x 48`);
  `--level plan` runs them.
- `vector` (hip2aie) is int8 only. The float microkernels are correctness-first (25-36 %); fp32 is emulated by
  the AIE2PS toolchain (`mac_4x8_8x4_fp32` = 8 element-wise MACs + 16 shuffles per call) and runs at 0.27 %.
