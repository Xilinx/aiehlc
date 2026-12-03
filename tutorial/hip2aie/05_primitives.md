# 5. Primitive by primitive: how each HIP construct is mapped

[Chapter 4](04_source_to_target.md) showed whole files. This chapter takes the HIP primitives one at a time:
the source form (with line numbers in `example/hip2aie/hip/gemm_hip.cpp`), what the x86 trace records about
it, the rule that maps it (the function in `src/frontend/hip2aie/` that makes the decision), and the AIE code
it becomes (lines of the generated files in [listings/](listings/)). The same `<-` comments link the two
sides in the generated code.

A word on the method first, because it decides what "mapped" means. hip2aie does not translate statement by
statement (except at the `scalar` level, 5.14). It **runs** the kernel, **proves** what it computes, **reads**
how it is organized from the accesses, and re-emits an AIE program that has the same organization by intent.
So the mapping of a primitive is: *which fact does the trace show, and which AIE construct serves the same
purpose?*

| # | HIP primitive | AIE construct | decided in |
|---|---|---|---|
| 5.1 | `hipLaunchKernelGGL`, grid / block size | `<<<mesh>>>`, `aie::program_id`, the core's tile loop | `mapping._division`, `_staging` |
| 5.2 | `blockIdx`, `threadIdx`, `blockDim` | `aie::program_id(0 / 1)` + tile index | `recognize.organization` (affine fit), `mapping._division` |
| 5.3 | global loads (scalar or 16-byte vector) | `aie::load_buffer` blocks (the DMA) | `mapping._staging` |
| 5.4 | `__shared__` arrays | core memory: the `load_buffer` / `store_buffer` blocks | `mapping._staging` |
| 5.5 | stores into `__shared__` (staging) | nothing to write: the DMA fills core memory | `mapping._staging` |
| 5.6 | `__syncthreads()` | the locks in `load_buffer` / `release` / `store_buffer` / `commit` | `recognize.organization` (phases), `emit_aie` |
| 5.7 | double-buffered LDS + register prefetch | `{.depth = 2}` (ping-pong), `GEMM_NEXT_CHUNK` | `mapping._staging` |
| 5.8 | LDS row padding | `{.parts = 2}` (bank split) | `mapping._compute` |
| 5.9 | LDS fragment reads per lane | host pack into mmul order + `aie::load_v` | `mapping._compute` |
| 5.10 | MFMA / `sdot4` | `aie::mmul<8, 8, 8, int8, int8>` | `mapping._compute` |
| 5.11 | register blocking, accumulators across K | 2 x 2 (vector) / 8 (plan) accumulators, partial sums in core memory | `mapping._compute` |
| 5.12 | epilogue: cast + store of C | `to_vector<int8_t>` into the output block, `aie::commit` | `recognize.recognize_gemm` (proof), `emit_aie` |
| 5.13 | the L2 cache's reuse across blocks | `.share`, `.stage`, `.ring`, `.keep` | `mapping._reuse` |
| 5.14 | per-output scalar statements | kept verbatim (`scalar` level) | `scalarbody.extract`, `emit_aie._l0` |
| 5.15 | `__launch_bounds__`, occupancy, block size | not carried over | `mapping._staging` (reported) |
| 5.16 | cheap repeated launches | `#pragma persistent_kernel` | `mapping._reuse` |

## 5.1 The launch: grid and block

**Source** (285): `hipLaunchKernelGGL((gemm_mf<128, 128, 64, 2>), dim3(N / 128, M / 128), dim3(256), 0, 0, A, B, C, M, N, K);`

**Trace.** The harness copies this statement and runs it at a small shape (512 x 256 x 768): 4 x 2 blocks of
256 fibers. The trace records which C rectangle each block writes.

**Rule.** A GPU grid is a work list the hardware deals out in waves; an AIE mesh is a fixed set of cores. The
grid therefore becomes **a loop on each core** over its own output tiles, and the launch becomes
`kernel<<<mesh>>>` on a `device.partition(...)` of R x C cores (`--mesh`, default 4 x 4).

**Target** (`listings/v4_vector/h2a_vector.cc`):

```cpp
    for (int s = 0; s < KA_R; s++) {   // the GPU's waves of blocks become this loop over the core's own tiles
    ...
    h2a_vector<<<mesh>>>(A, B, C);     // the launch <- gemm_hip.cpp 285 launch
```

## 5.2 `blockIdx` / `threadIdx`: who computes what

**Source** (186-187): `const int t = threadIdx.x, lane = t % 64, w = t / 64, ...;`
`const int i0 = blockIdx.y * BM, j0 = blockIdx.x * BN;`

**Trace.** For every block, the rectangle of C it writes. `recognize.organization` fits the first row /
column of those rectangles as an affine function of `blockIdx` (`i0 = 128 blockIdx.y`, `j0 = 128 blockIdx.x`)
and reads the wave tile from the per-wave writes (64 x 64 here: 4 waves in 2 x 2). The thread arithmetic itself
is not translated: it describes how 256 lanes cooperate, and a core has no lanes.

**Rule.** The tile a block computes becomes the tile a core computes per step, re-sized to what core memory
holds: 64 x 64 (a 64 x 64 int32 partial sum is 16 KB of the 64 KB). `aie::program_id(0)` / `(1)` name the
core's mesh row / column; the core's tiles are rows `pm` of the mesh times its 30 tiles, column `pn`.

**Target:**

```cpp
    // the core's place replaces the block index <- gemm_hip.cpp 187 blockIdx; 186 threadIdx
    const int pm = aie::program_id(0), pn = aie::program_id(1);
```

## 5.3 Global loads -- scalar or 16-byte vectors

**Source** (197, 202, inside `gload`): `ra[q] = *(const int32x4 *)(A + (size_t)(i0 + r) * K + k0 + c);`

**Trace.** Each load is recorded with its block, its barrier phase and its byte range; the union over a phase
gives "rows `i0 .. i0 + 127` of A, bytes `k0 .. k0 + 63`" -- the K chunk (64 here). The site record says
these loads are made at line 197, called from 228 (before the loop) and 234 (inside it).

**Rule.** A core cannot load from DDR at all. What a GPU thread does with a load, the AIE does with a **DMA
block**: one `aie::load_buffer(port, {row, k}, {rows, cols})` per operand and K chunk. The width of the GPU
load (16 bytes, for full memory transactions) does not transfer: the DMA moves whole contiguous rows anyway.

**Target:**

```cpp
            // staging: global loads + shared-memory stores + the shared arrays become one DMA block <- gemm_hip.cpp 197 A loads; 209,214 LDS stores; 184,185 __shared__
            const int8_t *x = aie::load_buffer(a, {(pm * KA_R + s) * KA_TM, j * KA_KC}, {KA_TM, KA_KC},
                                               {.depth = 2, .align = 64});
```

## 5.4 `__shared__` arrays

**Source** (184-185): `__shared__ __attribute__((aligned(16))) int8_t As[STAGES][BM * LD];`

**Trace.** The emulation places every `__shared__` array in its own linker section, so each access is known to
be LDS (the report's `LDS 40944 B` and `LDS rows (64, 80)` -- row length and stride -- come from these accesses).

**Rule.** The core's data memory is the AIE's LDS -- and the *only* memory a core computes from. The staging
buffer is therefore always present on the AIE, even for a source without `__shared__` (v0, C): it is the
`load_buffer` block. Its size is bounded by the port budget (32 KB of the 64 KB), not by the source's choice.

## 5.5 Stores into `__shared__`

**Source** (209, 214, inside `sstore`): `*(int32x4 *)(As[buf] + r * LD + c) = ra[q];`

**Trace.** LDS writes in the phase that reads global memory: the evidence for "staged".

**Rule.** Nothing to emit: on the AIE the DMA writes core memory directly. The load (5.3) and this store
become the same `load_buffer` -- the comment above it cites both lines.

## 5.6 `__syncthreads()`

**Source** (230, 240).

**Trace.** The fibers of a block meet at the barrier; the trace numbers the **phases** between barriers, so it
knows which loads, LDS stores and LDS reads belong together, and how many barriers a K chunk takes
(`barrier phases per chunk` in the report: 1.08 for v4 -- one per chunk, 12 chunks at the trace shape, plus
the prologue's -- and 2 for the single-buffered v3 / v6).

**Rule.** A barrier protects a buffer between the threads that fill it and the threads that read it. On the
AIE the filler is the DMA and the reader is the core; the protection is a **lock pair** per buffer, which the
block calls contain: `load_buffer` waits until the DMA has filled the block, `release` gives it back for
refilling, `store_buffer` waits for a free output buffer, `commit` hands it to the DMA. There is no barrier to
write.

**Target:**

```cpp
            // the barrier that hands a staged buffer back for refilling <- gemm_hip.cpp 230,240 __syncthreads
            aie::release(a);
            aie::release(b);
```

## 5.7 Double buffering and register prefetch

**Source** (228-241): two LDS buffers (`STAGES = 2`); `gload((kc + 1) * BK)` at 234 before the MFMAs of chunk
`kc` at 237, `sstore(cur ^ 1)` at 239 after them, one barrier per chunk.

**Trace.** A phase that writes one LDS region while it reads the other (`double buffered True`); the call
sites show the loads issued from two places (228 and 234) and the stores from two (229 and 239).

**Rule.** The intent is overlap: memory traffic behind the math. The AIE gets it from **ping-pong buffers** --
the DMA fills one buffer of a port while the core computes on the other -- which is `{.depth = 2}` on the
block. hip2aie emits it **always**: on the MI210 the second buffer costs occupancy and v4 is slower than v3
(chapter 2); a core runs one kernel and has nothing else to hide latency with. The plan level goes one step
further: `GEMM_NEXT_CHUNK(k)` takes chunk k before it releases chunk k - 1 (the prefetch).

**Target:**

```cpp
            // .depth = 2 (ping-pong) carries the double buffer / prefetch <- gemm_hip.cpp 228,234 load calls; 229,239 LDS store calls
```

and in the plan kernel (`listings/v4_plan/gemm_plan_body.cc`):

```cpp
        // the next chunk is prefetched before this one is consumed <- gemm_hip.cpp 228,234 load calls
        GEMM_NEXT_CHUNK(1);
```

## 5.8 LDS row padding

**Source** (133, 178): `#define MF_PAD 16`, `LD = BK + MF_PAD` -- rows of 64 bytes at an 80-byte stride.

**Trace.** The LDS rows' length vs their stride (`LDS rows (64, 80)` in the report).

**Rule.** Padding spreads the rows over the LDS banks so that 64 lanes reading 16 bytes each do not collide.
The AIE's collision is a different one: at the plan level two **cores** read each shared block. The same
intent becomes `{.parts = 2}` -- each chunk in two row halves in different memory banks -- and the two readers
walk the halves in opposite order. At the `vector` level each core has its own block, nothing collides, and
nothing is emitted.

**Target** (`h2a_plan.cc`):

```cpp
// bank-split chunks: the shared-memory padding <- gemm_hip.cpp 184,185 __shared__; 209,214 LDS stores
#define GP_PARTS 2
```

## 5.9 LDS fragment reads

**Source** (145, 148): `af[mt][q] = *(const int32x4 *)(as + (mt * 32 + r) * LD + h * (BK / 2) + 16 * q);`

**Trace.** LDS reads in the compute phase, per lane.

**Rule.** Each lane gathers the operand bytes the MFMA lane layout needs -- a shuffle done on every chunk. The
AIE's vector load wants the bytes of one mmul operand contiguous, and a shuffle is not a DMA operation; so the
host **packs** A and B once into mmul order (8 x 8 blocks), outside the timed launches, and the kernel reads
operands with `aie::load_v<64>`.

**Target:**

```cpp
    // the lanes' fragment gathering from shared memory becomes a one-time host pack <- gemm_hip.cpp 145,148 LDS fragment reads
    /* operands packed into mmul order once, outside the launches */
    int8_t *Ap = (int8_t *)__Runtime_alloc_uncached(M * K);
    h2a_pack(A, Ap, M, K, KA_TM, KA_KC, 0);
```

## 5.10 The matrix instruction: MFMA (and `sdot4`)

**Source** (152): `acc[mt][nt] = __builtin_amdgcn_mfma_i32_32x32x8i8(af[..], bf[..], acc[mt][nt], 0, 0, 0);`

**Trace.** The emulation runs the MFMA as a wave rendezvous with the documented lane layout (checked on the
MI210) and counts it (`mfma_32x32x8i8`); the site says line 152, called from 237. v2's
`__builtin_amdgcn_sdot4` is counted the same way.

**Rule.** The matrix engine of each machine: `aie::mmul<8, 8, 8, int8_t, int8_t>`, one `mac_8x8_8x8` = 512
MAC per cycle per core. (For bf16 / fp16 / fp32 MFMAs, chapter 3: `aie::mmul` of the same element type.)

**Target:**

```cpp
    // the matrix instruction <- gemm_hip.cpp 152 mfma_32x32x8i8
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM; // MFMA's counterpart: one mac_8x8_8x8, 512 MAC / cycle
```

## 5.11 Register blocking and the accumulators across K

**Source** (150-153, 188-191): each wave holds `MT x NT` = 2 x 2 accumulators of 32 x 32 (`int32x16
acc[2][2]`, 16 registers per lane each) for the whole K loop; every A fragment feeds `NT` MFMAs, every B
fragment `MT`.

**Trace.** The wave tile (64 x 64) and the 32 x 32 MFMA tiles per wave: `register block (2, 2)` in the report,
64 outputs per thread.

**Rule.** A core loads two vectors and issues one VMAC per cycle, so each loaded operand must feed two
MACs: a 2 x 2 block of `aie::mmul` accumulators (vector level), two such blocks interleaved -- 8 accumulators
-- at the plan level. The accumulators cannot live across a whole K loop the way the GPU's registers do (the
core has 8 accumulator registers for a 64 x 64 tile of 4,096 sums), so the partial sums go to core memory
between K chunks.

**Target:**

```cpp
    // partial sums in core memory replace the accumulator registers held across the K loop <- gemm_hip.cpp 237 K-loop body
    alignas(64) static int32_t acc[KA_TM * KA_TN];
    ...
            // register blocking: each loaded operand feeds several matrix instructions <- gemm_hip.cpp 152 mfma_32x32x8i8
```

## 5.12 The epilogue: cast and store of C

**Source** (163): `C[(size_t)row * N + col0 + nt * 32 + c] = (int8_t)acc[mt][nt][v];`

**Trace.** The output buffer's final contents. The semantic proof (`recognize.recognize_gemm`) compares
them with every candidate contraction: `wrap` (the low byte, what `(int8_t)` does) matches element for element.

**Rule.** The `vector` / `plan` microkernels write the low byte -- the proven epilogue. A saturating epilogue
is refused there (only `scalar` keeps the source's own epilogue statement). The store becomes the output
block: `aie::store_buffer` reserves it, `aie::commit` sends it.

**Target:**

```cpp
                    // the epilogue: the low byte of each sum <- gemm_hip.cpp 163 C stores
                    if (j == nk - 1) {
                        int8_t *t = y + ((2 * mh) * nti + 2 * nh) * 64;
                        aie::store_v(t, c00.to_vector<int8_t>(0));
```

## 5.13 The L2 cache: reuse across blocks

**Source.** Nothing -- HIP never says it. With a 128 x 128 block, every A row strip is read by `N / 128` = 4
blocks and every B strip by `M / 128` = 60 blocks; the L2 cache deduplicates the DDR traffic.

**Trace.** At the real shape, how many blocks read each A / B strip (from the block map, 5.2).

**Rule.** The AIE has no cache: reuse must be **planned**. At the `plan` level the reuse becomes streams:
`.share = neighbor` (one stream per strip, read by two neighbour cores), A through a MemTile FIFO ring
(`.stage = memtile_ring, .ring = 10`), B held in the MemTiles across launches (`.stage = memtile, .keep =
true`; its slice fits a 512 KB MemTile). For this kernel it is the step from 24.6 % (`vector`) to
87.0 % (`plan`) of the AIE peak (chapter 4.6).

**Target** (`h2a_plan.cc`):

```cpp
// A's MemTile ring: the reuse of A the GPU's cache served <- gemm_hip.cpp 197 A loads
#define GP_RING 10
// B held in the MemTiles: the reuse of B the GPU's cache served <- gemm_hip.cpp 202 B loads
#define GP_KEEP true
```

## 5.14 Per-output statements (`scalar` level)

**Source** (v0, 52-55, or C `gemm_cpu`): `int acc = 0;`, `acc += (int)A[(size_t)i * K + k] * (int)B[(size_t)j * K + k];`, `C[(size_t)i * N + j] = (int8_t)acc;`

**Rule** (`scalarbody.extract`). The accumulator declaration, the reduction and the epilogue are found in the
kernel body; each subscript is **checked** against the proven layout (`i * K + k` must be `K * i + k` for an
M x K A) and rewritten into the held block (`A_BLK(i, k)`); the statements are kept verbatim, casts included.
The thread-index lines and the bounds check (48-51) are reported as *replaced* -- the core's tile loops take
their place.

**Target** (`listings/v0_scalar/h2a_scalar.cc`):

```cpp
                    int acc = 0; // source line 52
                    ...
                        acc += (int)A_BLK(i, k) * (int)B_BLK(j, k); // source line 54
                    ...
                        C_BLK(i, j) = (int8_t)acc; // source line 55
```

## 5.15 Not carried over: `__launch_bounds__`, occupancy, block size

**Source** (177): `__global__ void __launch_bounds__(256) gemm_mf(...)`; the block size 128 x 128.

**Rule.** They tune how many blocks share a compute unit and how the grid covers the shape. A core runs one
kernel; its tile is set by core memory (64 x 64) and the mesh by `--mesh`. They are reported (the `launch` and
`work division` decisions cite them), not copied.

## 5.16 Cheap launches -> persistent kernel

**Source** (285): a GPU launch costs microseconds, so the benchmark launches the kernel again and again.

**Rule.** An AIE launch that reloads the kernel and reprograms the DMAs costs milliseconds
(`doc/performance/register_write_cost.md`). The plan level keeps the kernel resident: `#pragma
persistent_kernel` and control-packet configuration; a launch releases a go lock.

**Target** (`h2a_plan.cc`):

```cpp
// the kernel stays loaded; a launch releases a go lock <- gemm_hip.cpp 285 launch
#pragma persistent_kernel
```

## 5.17 What is refused

hip2aie refuses with a message rather than emitting a wrong program: an operation that is not a GEMM (no
contraction reproduces the output), a C stored N x M, data-dependent indexing (the trace assumes the schedule
does not depend on the values), and the level / data-type combinations listed in chapter 3 (e.g.
`--level scalar` on an MFMA kernel: there is no per-output statement to keep -- use `vector` or `plan`).
