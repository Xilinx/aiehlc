# 2. Milestones: every step, measured

Two ladders from one source file. Part A optimizes the CUDA GEMM on an NVIDIA GPU; part B carries each
version to the AIE with cuda2aie. Every row is a real run (2026-11-30) with a `GOLDEN` line from
`gplan_ref.h`: the same data, rule and crc32 on the GPU and on the AIE board.

**How peak is counted.** GPU: Quadro P2000 (Pascal sm_61, 8 SMs) on XSJSSWSIP50, CUDA 12.8,
`nvcc -O3 -arch=sm_61`. Its int8 engine is `__dp4a` (128 lanes x 4 MAC per SM per clock) and its fp32 FMA rate
128 x 2 FLOP; at the CUDA-reported clock of **1480 MHz** that is 12.13 TOPS (int8) and 3.03 TFLOPS (fp32).
Under a sustained load the card is power-capped (75 W, throttle reason `SwPowerCap`) and `nvidia-smi` read
**1468 MHz**; short kernels can boost higher (up to the 1721 MHz maximum), so every GPU percentage is also
given against 1721 MHz -- the true figure lies between the two. AIE: palmyra-14 (VEK385_2), 1000 MHz,
512 int8 MAC per core per cycle (8.19 TMAC/s on 4 x 4), 256 for bf16 / fp16.

## Part A -- CUDA on the P2000 (`example/cuda2aie/cuda/gemm_cuda.cu`)

int8, `C = (int8)(A . B^T)`, at the AIE's shape 7680 x 512 x 2560 (10.07 G MAC) and at 4096³:

| version | what changes | 7680 x 512 x 2560 | % peak (1480 / 1721 MHz) | 4096³ | % peak (1480 / 1721) |
|---|---|---|---|---|---|
| v0 | one thread per output | 420.2 ms | 0.40 / 0.34 % | 2880 ms | 0.39 / 0.34 % |
| v1 | 32 x 32 shared-memory tiles | 33.26 ms | 5.0 / 4.3 % | 228.4 ms | 5.0 / 4.3 % |
| v2 | 64 x 64 block, 4 x 4 per thread, `__dp4a` | 4.355 ms | 38.1 / 32.8 % | 31.21 ms | 36.3 / 31.2 % |
| v3 | 128 x 128 block, 8 x 8 per thread, k4-major shared rows, 128-bit shared loads | 2.013 ms | 82.5 / 70.9 % | 15.07 ms | 75.2 / 64.7 % |
| **v4** | **v3 + double-buffered shared memory** | **1.875 ms** | **88.5 / 76.1 %** | **13.42 ms** | **84.5 / 72.6 %** |
| v5 | 64 x 128 block (twice the blocks) | 2.560 ms | 64.8 / 55.7 % | 18.31 ms | 61.9 / 53.2 % |

Every version: `GOLDEN PASS`, `out_crc fac2dd74` at 7680 x 512 x 2560 (`493300e7` at 4096³).

What each step buys, and why:

- **v0 -> v1 (12x).** Each output row of A was read N times from DRAM; a 32 x 32 tile in shared memory is read
  once per block and re-used 32 times.
- **v1 -> v2 (7.6x).** `__dp4a` does 4 MACs per instruction (the scalar `acc += a * b` does one), and 4 x 4
  outputs per thread re-use each operand register 4 times.
- **v2 -> v3 (2.2x).** 8 x 8 outputs per thread: per 4 bytes of K a thread does 4 shared loads (two 128-bit
  per operand) for 64 `__dp4a` -- the ratio that lets the SM issue dp4a every cycle. The operands are stored
  **k4-major** (`As[k4][row]`: the 4 bytes of K of one row as one int32, rows side by side) so the 4 rows a
  thread needs are one 16-byte load; rows padded by 4 int32 so the transposing stores do not conflict.
- **v3 -> v4 (+7 %).** Double buffering: the next chunk's global loads are issued before this chunk's
  `__dp4a` and stored to the other buffer after them; one barrier per chunk. With 115 registers and 17 KB of
  shared memory per block, two blocks still fit an SM.
- **v5** halves the block rows: twice the blocks, but each operand load feeds half the MACs -- slower here.

Floating point (`gemm_cuda_fp.cu`, 7680 x 512 x 2560), all against the fp32 FMA peak at 1480 MHz (Pascal's
16-bit arithmetic runs at 1/64 rate, so a P2000 computes every dtype in fp32). The float kernels run 7-10 ms,
short enough for the clock to sit anywhere between the power-capped and the boost clock, so the same binary
varies by up to 30 points between runs; the table gives the range of three runs:

| kernel | bf16 | fp16 | bf32 | fp32 |
|---|---|---|---|---|
| v0 (one thread per output) | 1.55 % | 1.55 % | 1.55 % | 1.49 % |
| sg (128 x 128, 8 x 8 per thread, double-buffered, inputs widened to fp32 in shared memory) | 82.4-96.0 % | 92.0-97.4 % | 65.3-95.1 % | 72.0-88.2 % |
| wm (wmma m16n16k16) | needs sm_80 | needs sm_70 | needs sm_80 | -- |

At 4096 x 512 x 2560 (one run each): sg bf16 96.3 %, fp16 59.2 %, bf32 95.0 %, fp32 88.9 % -- the fp16
point is the same clock effect (83.8 % and 92-97 % at 7680 x 512 x 2560 on other runs). All `GOLDEN PASS`; at
7680 x 512 x 2560 the bf16 `out_crc 413a3086` is the AIE's (part B), and at 4096 x 512 x 2560 bf32's
`1ceb3222` is the MI210's. The wm kernels are verified in cuda2aie's
emulation (unit tests: recognized as `wmma_16x16x16f16` / `bf16`, 32 x 32 warp tiles, 2 x 2 wmma tiles).

## Part B -- cuda2aie: the same versions on the AIE (palmyra-14)

```bash
cd src
python3 -m frontend.cuda2aie translate ../example/cuda2aie/cuda/gemm_cuda.cu --kernel 'gemm_dp<128, 2>' \
    --dim M=7680 --dim N=512 --dim K=2560 --level plan --mesh 4x4 -o /tmp/c2a_v4 --run -board palmyra-14 -host gomphus12
```

| source (GPU %) | level, mesh | shape | AIE steady | % of the AIE peak |
|---|---|---|---|---|
| v0 naive (0.40 %) | scalar 2 x 2 | 512 x 128 x 256 | 43.42 ms | 0.019 % (the CUDA statements, unchanged, on the cores) |
| v2 `__dp4a` 4 x 4 (38.1 %) | vector 4 x 4 | 4096 x 512 x 2560 | 2.897 ms | 22.6 % |
| **v4 `gemm_dp<128, 2>` (88.5 %)** | **plan 4 x 4** | **7680 x 512 x 2560** | **1.411 ms** | **87.06 %** (best 87.28 %) |
| v5 `gemm_dp<64, 2>` (64.8 %) | plan 2 x 4 | 7680 x 256 x 2560 | 1.360 ms | 90.32 % of the 2 x 4 peak |

Every row `GOLDEN PASS`; v4's `in_crc 1ccebe9c` / `out_crc fac2dd74` are the GPU's.

Floating point (`gemm_cuda_fp.cu`), % of the AIE's 16-bit peak (256 MAC / cycle / core):

| source | level, mesh | shape | AIE steady | % peak | out_crc |
|---|---|---|---|---|---|
| sg bf16 | plan 4 x 4 | 7680 x 512 x 2560 | 6.913 ms | 35.55 % | `413a3086` = the GPU's |
| wm fp16 (wmma, emulation-verified) | plan 2 x 2 | 7680 x 128 x 2560 | 9.720 ms | 25.28 % | `041a1683` = the GPU's fp16 at that shape |
| sg bf32 | plan 4 x 4 | 4096 x 512 x 2560 | 4.575 ms | 28.65 % | `1ceb3222` = the GPU's and the MI210's |
| v0 fp16 | scalar 2 x 2 | 512 x 128 x 256 | 997.3 ms | 0.002 % | `31d04840` (the CUDA statements on the cores) |

The float numbers are the AIE float microkernel's (gemm_plan_fp.h, "correctness first": tutorial/hip2aie
chapter 3), the same for a HIP source; unlike int8 they stay below 50 % on the AIE, whatever the CUDA level.

The `vector` level is the generic (non-plan) path -- every core fetches its own operands from DDR -- and is
DDR-bound; the `plan` level turns the reuse read from the trace into shared MemTile streams and runs at the
core's speed. Neither number depends on how fast the CUDA source was: the facts (tile, K chunk, staging,
double buffering, reuse) decide the program, and the AIE side is limited by the AIE.

## Part C -- side by side

| | NVIDIA P2000 (CUDA) | AIE 4 x 4 (cuda2aie plan) |
|---|---|---|
| best int8, 7680 x 512 x 2560 | v4: 1.875 ms, 88.5 % (76.1 % at 1721 MHz) | 1.411 ms, 87.06 % |
| what reached it | 8 x 8 register blocking, k4-major shared rows, double buffering | the same facts as a plan: 2 x 2 mmul blocks x 2, host-packed operands, `.depth = 2`, shared MemTile streams, resident B, persistent kernel |
| written by hand | the CUDA kernel | nothing: generated from the CUDA kernel |
