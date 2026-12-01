# 2. Milestones: every step, measured

One operation throughout -- `C[M x N] = (int8)(A[M x K] . B[N x K]^T)`, int32 accumulation -- with the same
data, sampling rule and crc32 on every machine (`gplan_ref.h`). Every row below printed `GOLDEN PASS`; at
7680 x 512 x 2560 every one printed `ref_crc=fac2dd74 out_crc=fac2dd74`, the MI210, the CPU and the AIE
alike.

Peaks: **MI210** int8 matrix cores 104 CUs x 512 MAC/clock x 2 x 1.7 GHz = **181.0 TOPS**.
**AIE (VEK385_2, palmyra-14)** 16 cores x 512 MAC/cycle at the measured 1000 MHz = 8.19 TMAC/s
(7680 x 512 x 2560 = 10.07 G MAC: 1.229 ms at peak).

## Part A -- HIP on the MI210 (`example/hip2aie/hip/gemm_hip.cpp`)

`./gemm_hip all M N K`, median of 10-50 timed launches after 5 warm-ups (hipEvent), 2026-11-28.

| step | kernel | 8192³ | % peak | 7680 x 512 x 2560 | % peak |
|---|---|---|---|---|---|
| A0 | v0 naive: one thread per output | 1743 ms | 0.35 % | 31.9 ms | 0.35 % |
| A1 | v1 LDS tiling, 32 x 32 block | 75.8 ms | 8.0 % | 1.43 ms | 7.8 % |
| A2 | v2 register blocking 4 x 4 + `v_dot4_i32_i8` | 25.1 ms | 24.2 % | 0.469 ms | 23.7 % |
| A3 | v3 MFMA `32x32x8i8`, 128 x 128 block, BK 64 | **8.69 ms** | **69.9 %** | 0.217 ms | 51.1 % |
| A4 | v4 = v3 + double-buffered LDS (40 KB -> 1 block / CU) | 10.1 ms | 60.0 % | 0.235 ms | 47.3 % |
| A5 | v5 double-buffered, BK 32 (24 KB -> 2 blocks / CU) | 10.4 ms | 58.2 % | 0.221 ms | 50.4 % |
| A6 | v6 64 x 128 block | 12.4 ms | 49.2 % | 0.187 ms | 59.6 % |
| A7 | v7 128 x 64 block | 9.36 ms | 64.9 % | **0.186 ms** | **59.7 %** |
| A8 | v8 64 x 128, BK 32 double-buffered (guarded loads) | 15.4 ms | 39.5 % | 0.246 ms | 45.2 % |
| A9 | v9 128 x 128 block, BK 128 (36 KB LDS) | 11.9 ms | 50.8 % | 0.297 ms | 37.4 % |

**A0 -> A1, LDS tiling (x22).** v0 reads each operand byte once per output from global memory; v1 stages a
32 x 32 tile of A and B in LDS and reuses each byte 32 times. Still scalar: one `v_mad` per MAC.

**A1 -> A2, register blocking + dot4 (x3).** Each thread keeps 4 x 4 outputs in registers, so each LDS read
feeds 4 MACs, and `v_dot4_i32_i8` does 4 int8 MACs per instruction.

**A2 -> A3, matrix cores (x2.9).** `v_mfma_i32_32x32x8i8` computes a 32 x 32 x 8 product per wave per
instruction (8,192 MAC). The lane layout decides everything: lane `l` brings A row `l % 32` and B column
`l % 32`, and lane half `l / 32` picks the k slot. Because the sum over k does not care *which* k a slot
carries (as long as A and B agree), each lane half takes 32 *consecutive* bytes of its row: two 16-byte LDS
reads feed 8 MFMAs. LDS rows are padded to 80 B so that the 16-byte reads of 8 consecutive rows hit
different bank groups. At 8192³ this is the best kernel: 69.9 %.

**A3 -> A4, double buffering -- and why it loses here.** The textbook next step (two LDS buffers, the next
chunk's global loads issued before this chunk's MFMAs) needs 40 KB of LDS per block: only one block fits a
CU (64 KB), so 4 waves per CU instead of 12. v3 hides memory latency by switching between three blocks; v4
must hide it with its own prefetch, and does so less well: 60 % vs 70 %. v5 halves the chunk (BK 32, 24 KB,
two blocks per CU) and recovers some (58-50 %), but never beats v3. **Lesson for chapter 1:** on the GPU the
benefit of double buffering is traded against occupancy; on the AIE nothing competes with it.

**The trap on the way (skill `hipguardserialize`).** A first templated v4 measured 38 %. A runtime guard
`if (e < BM * CPR)` around each cooperative load made the compiler wrap every load in a branch and wait
(`s_waitcnt vmcnt(0)`) before the next one -- the four loads of a chunk ran in series and the prefetch
overlapped nothing. Making the guard a compile-time constant where 256 threads split the tile evenly
restored 60 %. v8 (64 x 128, BK 32: 128 pieces for 256 threads) still needs the guard and stays at 39-45 %.

**A6 / A7, the shape decides the block.** At 7680 x 512 x 2560 a 128 x 128 block gives only 4 x 60 = 240
blocks for 104 CUs -- 2.3 waves, the last one mostly idle, and K = 2560 is short. A 64 x 128 or 128 x 64 block
gives 480 blocks and **59.7 %** -- while at 8192³ (4,096 blocks either way) the bigger block's better reuse
wins (v3). The AIE translation below starts from v6, the 64 x 128 kernel, which is the one a HIP programmer
tuning for this shape would hand over.

**Goal 1: >= 50 % of the MI210 peak** -- 69.9 % (8192³, v3) and 59.7 % (7680 x 512 x 2560, v7).

## Part B -- hip2aie: HIP and C on the AIE (palmyra-14, 7680 x 512 x 2560)

Each row is `python -m frontend.hip2aie translate ... --level L [--features F] --run -board palmyra-14 -host
gomphus12`: translated, built by aiehlc, run on the board; steady = median launch (call 1, which also loads
the kernel, excluded).

| step | source -> level | what changes | steady | % AIE peak |
|---|---|---|---|---|
| B0 | C `gemm_cpu` -> `scalar` | the C statements on the cores, blocks generated | 2348 ms | 0.052 % |
| B0' | HIP v0 -> `scalar` | the naive kernel's statements, thread indices -> tile loops | 2347 ms | 0.052 % |
| B1 | HIP v6 -> `vector` | MFMA -> `aie::mmul<8,8,8>` 2 x 2, host-packed operands, control-packet launch | 4.293 ms | 28.6 % |
| B2 | HIP v6 -> `plan`, no features | + reuse planned: neighbour-shared operands, A through a MemTile ring of 2, B re-streamed, one part, kernel reloaded per launch | 1.870 ms | 65.7 % |
| B3 | + `ring` | A's MemTile ring 2 -> 10 buffers | 1.885 ms | 65.2 % |
| B4 | + `keep` | B held in the MemTiles across launches | 1.649 ms | 74.5 % |
| B5 | + `persistent` | `#pragma persistent_kernel`: the kernel stays loaded, a launch releases a go lock | 1.608 ms | 76.4 % |
| **B6** | **+ `parts` (= default `plan`)** | each chunk in two row parts in different banks, opposite walk order | **1.441 ms** | **85.3 %** |
| B7 | C `gemm_cpu` -> `plan` | the CPU loops lifted to the same plan | 1.435 ms | 85.7 % |
| B8 | C `gemm_cpu_bkn` (B as K x N) -> `plan` | + the host transposes B once (not a DMA operation) | 1.434 ms | 85.7 % |

**B0 / B0', the direct transfer (goal 5).** The user's own statements run on the AIE unchanged except for
their subscripts. It is correct on the first build -- aiehlc's kernel analysis traces the generated kernel
and derives the DMA from the generated `load_buffer` calls -- and it is slow for the same reason the naive
GPU kernel is: one scalar MAC at a time on a machine built for 512 per cycle. That is the honest meaning
of "compile CPU code to the AIE directly": the data movement is solved, the arithmetic is not.

**B0 -> B1, the matrix instruction (x547).** MFMA maps to `aie::mmul<8, 8, 8, int8, int8>` -- one
`mac_8x8_8x8`, 512 MAC per cycle -- with each loaded operand vector feeding two MACs (the MFMA register
block's counterpart). Operands are packed by the host into 8 x 8 mmul order once, because the shuffle the
GPU does through LDS is not something a DMA can do. The launch uses the control-packet plane. What remains:
every core streams its own blocks from DDR -- each A row is fetched 8 times (4 cores per launch, 2 launches),
each B row 120 times (30 tiles x 4 mesh rows) -- and the kernel is reloaded on every launch.

**B1 -> B2..B6, the plan: the GPU's cache made explicit.** On the MI210, 4 blocks read every A strip and 120
read every B strip; the L2 cache makes that free. The AIE has no cache, so hip2aie turns the reuse factor
read from the trace into a dataflow plan, one feature at a time:

- **share + MemTile staging (B2, 28.6 % -> 65.7 %, x2.3):** one stream per operand strip, hosted in one
  core's memory and read by its two neighbours; A passes through a MemTile FIFO ring, B through a MemTile.
  This is the step that replaces the cache: every operand stream now feeds two cores, and the MemTiles
  absorb the re-reads that the generic path sent to DDR per core tile.
- **ring 10 (B3, 65.2 % -- no gain):** a deeper A ring does nothing *yet*. Measured, not assumed: at this
  point B is still re-streamed from DDR every launch and the kernel is reloaded, so A's ring depth is not
  what limits the launch. The feature stays because it pays off once the other two costs are gone (the
  full plan uses it); the ablation shows the order in which limits appear.
- **keep (B4, -> 74.5 %, +9.3 points):** B's column slice fits a 512 KB MemTile, so it is loaded once and
  held across launches -- the AIE version of "B stays in L2".
- **persistent (B5, -> 76.4 %, +1.9):** the GPU's launch costs microseconds, an AIE launch that reloads the
  kernel costs milliseconds; the persistent kernel makes later launches release a go lock instead.
- **parts (B6, -> 85.3 %, +8.9):** the LDS padding's intent -- no bank conflicts -- for the two cores that
  read one shared block. Without it, the two readers of every hosted chunk collide on the same memory bank
  in every cycle they both load; that collision was the last large loss.

**Goal 2: >= 80 % of the AIE peak** -- 85.3 % (1.441 ms per 10.07 G MAC) from the HIP v6 source, with no
hand edits; the hand-written `gemm_plan.cc` measured 85.38 % on the same board the same day. **B7 / B8**
show that a plain C loop nest reaches the same plan (85.7 %, also with B stored K x N and transposed by the
host): the source language stops mattering once the operation and its reuse are known.

## Part C -- side by side

| | MI210 (HIP) | AIE (hip2aie from that HIP) |
|---|---|---|
| naive | 0.35 % (v0) | 0.052 % (v0 -> scalar) |
| + fast memory / blocks | 7.8 % (v1 LDS) | (blocks are implied on the AIE) |
| + matrix instruction | 51-60 % (v3, v6, v7) | 28.6 % (vector) |
| + reuse made explicit, cheap launch | (the cache does it) | 85.3 % (plan) |

On the GPU the big step is the matrix instruction; reuse is the cache's job. On the AIE the matrix
instruction alone reaches 28.6 %, and the remaining factor of three comes from planning the reuse the GPU
never had to write down.
