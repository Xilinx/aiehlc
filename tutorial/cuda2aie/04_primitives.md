# 4. Primitive by primitive: how each CUDA construct is mapped

[Chapter 3](03_source_to_target.md) showed whole files. This chapter takes the CUDA primitives one at a time:
the source form (lines of `example/cuda2aie/cuda/gemm_cuda.cu`, `gemm_cuda_fp.cu` for the floating point
ones), what cuda2aie's x86 device model does with it and what the trace records, the rule that maps it, and
the AIE code it becomes (lines of the generated files in [listings/](listings/), where the same `<-` comments
point back). The full list of supported, emulated and refused constructs is the
[support list](op_support.md); the HIP counterpart of this chapter is
[tutorial/hip2aie/05_primitives.md](../hip2aie/05_primitives.md) -- the mapping code is the same
(`src/frontend/hip2aie/mapping.py`, `kind = "cuda"`).

The method decides what "mapped" means: cuda2aie **runs** the kernel, **proves** what it computes, **reads**
how it is organized, and re-emits an AIE program with the same organization by intent. Only the `scalar`
level (4.16) keeps source statements.

| # | CUDA primitive | AIE construct |
|---|---|---|
| 4.1 | `kernel<<<grid, block>>>(args)` | `<<<mesh>>>`, `aie::program_id`, the core's tile loop |
| 4.2 | `blockIdx`, `threadIdx`, `blockDim`, `warpSize` | `aie::program_id(0 / 1)` + tile index |
| 4.3 | global loads, `int4` / `char4` vector types, `__ldg` | `aie::load_buffer` blocks (the DMA) |
| 4.4 | `__shared__` arrays and the stores into them | core memory: the `load_buffer` / `store_buffer` blocks |
| 4.5 | `__syncthreads()` | the locks in `load_buffer` / `release` / `store_buffer` / `commit` |
| 4.6 | double buffering + register prefetch (`fetch` / `stash` lambdas) | `{.depth = 2}`, `GEMM_NEXT_CHUNK` |
| 4.7 | shared-memory padding | `{.parts = 2}` |
| 4.8 | operand re-layout in shared memory (k4-major) + 128-bit shared reads | host pack into mmul order + `aie::load_v` |
| 4.9 | `__dp4a` | `aie::mmul<8, 8, 8, int8, int8>` |
| 4.10 | register blocking (8 x 8 `int` accumulators per thread) | 2 x 2 / 8 `aie::mmul` accumulators, partial sums in core memory |
| 4.11 | `nvcuda::wmma` fragments, `load_matrix_sync`, `mma_sync`, `store_matrix_sync` | `aie::mmul` of the same element type |
| 4.12 | warp collectives: `__shfl*_sync`, `__ballot_sync`, `__syncwarp` | none (no warps) |
| 4.13 | epilogue: casts, `char4` store, `__float2half_rn` / `__float2bfloat16_rn` | `to_vector<T>` into the output block, `aie::commit`; conversions become casts |
| 4.14 | L2 reuse across blocks | `.share`, `.stage`, `.ring`, `.keep` |
| 4.15 | `__launch_bounds__`, occupancy, `#pragma unroll`, block size | not carried over |
| 4.16 | per-output scalar statements | kept verbatim (`scalar` level) |
| 4.17 | cheap repeated launches | `#pragma persistent_kernel` |
| 4.18 | `atomicAdd`, host API | emulated; not part of a recognized GEMM / not translated |

## 4.1 `kernel<<<grid, block>>>(args)`

**Source** (284): `gemm_dp<128, 2><<<dim3(N / 128, M / 128), dim3(256)>>>(A, B, C, M, N, K);`

**Device model.** `<<<>>>` is not C++: `source.rewrite_chevrons` rewrites it into
`hipemu_launch(gemm_dp<128, 2>, dim3(N / 128, M / 128), dim3(256), A, B, C, M, N, K)` **on the same line**
(the harness compiles a copy that starts with `#line 1 "gemm_cuda.cu"`, so compiler messages and the trace's
line numbers are the original file's). A shared-memory size or stream argument is accepted and ignored.

**Rule.** The grid is a work list dealt out in waves; the mesh is a fixed set of cores. The grid becomes a
loop on each core over its own tiles, the launch `kernel<<<mesh>>>` on R x C cores (`--mesh`).

**Target** (`listings/v4_vector/c2a_vector.cc`):

```cpp
    // the GPU's waves of blocks become this loop over the core's own tiles <- gemm_cuda.cu 284 launch
    for (int s = 0; s < KA_R; s++) {
```

## 4.2 `blockIdx`, `threadIdx`, warps

**Source** (145-146): `const int t = threadIdx.x, tx = t % 16, ty = t / 16;`
`const int i0 = blockIdx.y * BM, j0 = blockIdx.x * DP_BN;`

**Device model.** Every thread is a fiber; a warp is 32 consecutive fibers (`warpSize` is 32, set by
`cuda_runtime.h`). The trace records the C rectangle each block writes; `recognize.organization` fits
`i0 = 128 blockIdx.y`, `j0 = 128 blockIdx.x`. The thread arithmetic is not translated: it says how 256 threads
share a tile, and a core has no threads. (For `gemm_dp` the report notes *a warp's outputs are strided: no
warp tile* -- each thread owns rows in two halves of the tile, so warps do not own rectangles; nothing on the
AIE depends on it.)

**Rule / target.** The block's tile becomes the core's 64 x 64 tile per step:

```cpp
    // the core's place replaces the block index <- gemm_cuda.cu 146 blockIdx; 145 threadIdx
    const int pm = aie::program_id(0), pn = aie::program_id(1);
```

## 4.3 Global loads and vector types

**Source** (159, 164, in the lambda `fetch`): `ra[s] = *(const int4 *)(A + (size_t)(i0 + lr + 128 * s) * K + k0 + 16 * lh);`

**Device model.** `int4`, `char4`, ... are structs with CUDA's alignment; `__ldg(p)` is `*p`. The trace
records every access; the union per barrier phase gives the K chunk (32 bytes for `gemm_dp`). The access
width in the x86 trace is reported but never used: here the 16-byte copy appears as four 4-byte loads,
because the code then reads `.x .y .z .w` separately and the x86 compiler splits it.

**Rule.** A core cannot read DDR; a GPU load becomes a **DMA block**, `aie::load_buffer` per operand and K
chunk. The 128-bit width (full memory transactions on the GPU) is dropped: the DMA moves whole rows anyway.

**Target:**

```cpp
            // staging: global loads + shared-memory stores + the shared arrays become one DMA block <- gemm_cuda.cu 159 A loads; 169-172,180-183 shared stores; 143,144 __shared__
            const int8_t *x = aie::load_buffer(a, {(pm * KA_R + s) * KA_TM, j * KA_KC}, {KA_TM, KA_KC},
```

## 4.4 `__shared__` arrays and the stores into them

**Source** (143-144): `__shared__ __align__(16) int As[STAGES][K4][AROW];`, stores 169-172 / 180-183 in `stash`.

**Device model.** `__shared__` arrays live in their own section, so every access is known to be shared
memory (report: `LDS 16880 B`, rows `(512, 528)`); the stores in the phase that reads global memory are the
evidence for *staged*.

**Rule.** The core's data memory is the AIE's shared memory -- the only memory a core computes from -- so a
staging block is always present (even for v0). The stores have no counterpart: the DMA writes core memory.

## 4.5 `__syncthreads()`

**Source** (219, 228). **Device model:** a barrier of the block's fibers; the trace numbers the phases between
barriers (`1.04 barrier phases per chunk`: one per chunk, 24 chunks at the trace shape, plus the prologue's).

**Rule.** A barrier protects a buffer between who fills it and who reads it. On the AIE the filler is the DMA
and the reader the core, and the protection is the lock pair inside the block calls: `load_buffer` waits for
a filled block, `release` gives it back, `store_buffer` waits for a free output buffer, `commit` sends it.

**Target:**

```cpp
            // the barrier that hands a staged buffer back for refilling <- gemm_cuda.cu 219,228 __syncthreads
            aie::release(a);
            aie::release(b);
```

## 4.6 Double buffering and register prefetch

**Source** (217-235): `fetch(0); stash(0); __syncthreads();` then per chunk `fetch((kc + 1) * DP_KC)` (223)
before `compute(cur)` (224) and `stash(cur ^ 1)` (227) after it, one barrier per chunk.

**Trace.** A phase that writes one shared region while reading the other; the call sites of the lambdas show
`fetch` called from 217 and 223, `stash` from 218 and 227.

**Rule.** Overlap of memory and math comes on the AIE from ping-pong buffers: `{.depth = 2}`, always (no
occupancy cost on a core). At the plan level `GEMM_NEXT_CHUNK(k)` takes chunk k before releasing chunk k - 1.

**Target:**

```cpp
            // .depth = 2 (ping-pong) carries the double buffer / prefetch <- gemm_cuda.cu 217,223 load calls; 218,227 shared store calls
```

## 4.7 Shared-memory padding

**Source** (137, 142): `#define DP_PAD 4`, `AROW = BM + DP_PAD` -- 512-byte rows at a 528-byte stride.

**Rule.** The padding keeps the transposing stores of a warp's two row halves in different banks. The AIE's
collision is between the two cores that read a shared block (plan level); the same intent becomes
`{.parts = 2}` -- chunk halves in different banks, read in opposite order:

```cpp
// bank-split chunks: the shared-memory padding <- gemm_cuda.cu 143,144 __shared__; 169-172,180-183 shared stores
#define GP_PARTS 2
```

## 4.8 Operand re-layout in shared memory and 128-bit shared reads

**Source.** `stash` (169-172) writes `As[k4][row]`: the 4 bytes `A[row][4 k4 .. 4 k4 + 3]` as one `int`, so
`compute` reads 4 rows' operands with one `int4` (193) and B's with another (203).

**Trace.** Shared rows of 512 B where a K-chunk row of global memory is 32 B: a transpose (report decision
*operand layout*).

**Rule.** Re-laying operands out for the vector unit is what the AIE needs too, but a shuffle is not a DMA
operation: the host packs A and B once into mmul operand order (8 x 8 blocks), and the kernel reads them with
`aie::load_v<64>`:

```cpp
    // the lanes' fragment gathering from shared memory becomes a one-time host pack <- gemm_cuda.cu 193,203 shared fragment reads
    /* operands packed into mmul order once, outside the launches */
```

## 4.9 `__dp4a`

**Source** (213): `acc[p][q] = __dp4a(a[p], b[q], acc[p][q]);`

**Device model.** Four signed int8 products plus the int32, wrapping; counted (`dp4a` in the trace).

**Rule.** The int8 engine of each machine: `aie::mmul<8, 8, 8, int8_t, int8_t>`, one `mac_8x8_8x8` = 512 MAC
per cycle per core (the P2000's `__dp4a` does 4 MAC per instruction).

```cpp
    // the matrix instruction <- gemm_cuda.cu 213 dp4a
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM; // MFMA's counterpart: one mac_8x8_8x8, 512 MAC / cycle
```

## 4.10 Register blocking

**Source** (149-154, 209-213): `int acc[TM][8]` -- 64 accumulators per thread; each `a[p]` feeds 8 `__dp4a`,
each `b[q]` 8.

**Rule.** A core issues one VMAC per cycle only if each loaded operand vector feeds two MACs: a 2 x 2 block of
`aie::mmul` accumulators (vector), two interleaved -- 8 -- at the plan level. A 64 x 64 tile has 4,096 sums
and a core 8 accumulator registers, so partial sums live in core memory between K chunks.

## 4.11 wmma (tensor cores)

**Source** (`gemm_cuda_fp.cu` 202-224): `wmma::fragment<wmma::accumulator, 16, 16, 16, float> acc[2][2];`,
`load_matrix_sync` (217, 219), `mma_sync` (222).

**Device model.** Emulated with the API's whole-tile semantics: each lane holds the whole 16 x 16 tile, which
is exact for `load_matrix_sync` / `mma_sync` / `store_matrix_sync`; one instruction counted per warp
(`wmma_16x16x16f16`). (The test GPU, a Pascal P2000, has no tensor cores; the kernel compiles there behind an
`__CUDA_ARCH__ >= 800` guard.)

**Rule.** `aie::mmul` of the same element type (`float16`, fp32 accumulation). In the plan kernel's floating
point branch:

```cpp
            // the matrix instruction on the fragments <- gemm_cuda_fp.cu 222 wmma_16x16x16f16; 217,219 shared fragment reads
            gp_fp_chunk(F, yb, a0p, a1p, b0p, b1p, k); // gemm_plan_fp.h
```

## 4.12 Warp collectives: `__shfl*_sync`, `__ballot_sync`, `__syncwarp`

**Device model.** A rendezvous of the warp's live lanes; every result is computed before any lane continues,
with CUDA's segment rules for `width` (`__shfl_xor_sync` etc. are exercised by the tests). The trace records
their call sites (the wmma kernel's `__syncwarp` at 230 and 235 appear in its report as warp collectives).

**Rule.** They move values between the lanes of one warp. On the AIE those values are the registers of one
core, and the recognized operation is re-emitted rather than translated statement by statement, so nothing
is emitted for them. They are reported, not refused.

## 4.13 The epilogue

**Source** (236-247): low bytes of four sums packed into a `char4` and stored (245). wmma kernel: fp32 tiles
through shared memory (`store_matrix_sync` into `Cs`, 229), then each lane converts with `__float2half` (124,
called from 233).

**Trace / proof.** The output's final contents are compared with every candidate contraction: `wrap` (the low
byte) for `gemm_dp`; for floats, the output type's rounding (round to nearest even). Shared memory used only
after the K loop's last barrier (229, 233) is classed as the *epilogue*, not as staging.

**Rule.** The output block: `aie::store_buffer` reserves it, `to_vector<int8_t>(0)` (int8) or the core's
rounding to `float16` / `bfloat16` (`aie::set_rounding(conv_even)`) fills it, `aie::commit` sends it.
`__float2half_rn` / `__float2bfloat16_rn` / `__half2float` in a kept statement (`scalar` level) become casts.

```cpp
                    // the epilogue: the low byte of each sum <- gemm_cuda.cu 245 C stores
```

## 4.14 L2 reuse across blocks

**Source.** Nothing: with 128 x 128 blocks every A strip is read by `N / 128` = 4 blocks and every B strip
by `M / 128` = 60; the L2 cache deduplicates. **Rule.** Planned streams at the plan level: `.share =
neighbor`, A through a MemTile ring of 10, B held in the MemTiles (`.keep`) -- the step from the generic
dataflow to 87 % of the AIE peak.

```cpp
// A's MemTile ring: the reuse of A the GPU's cache served <- gemm_cuda.cu 159 A loads
#define GP_RING 10
// B held in the MemTiles: the reuse of B the GPU's cache served <- gemm_cuda.cu 164 B loads
#define GP_KEEP true
```

## 4.15 Not carried over: `__launch_bounds__`, occupancy, `#pragma unroll`, block size

`__launch_bounds__(256)` (140) and the block size tune how many blocks share an SM and how the grid covers the
shape; `#pragma unroll` (150, 152, ...) is honoured by the x86 compiler and has no AIE meaning. A core runs one
kernel; its tile is set by core memory (64 x 64), the mesh by `--mesh`. Reported in the `launch` and
`work division` decisions, not copied.

## 4.16 Per-output statements (`scalar` level)

**Source** (v0, 54-57): `int acc = 0;`, `acc += (int)A[(size_t)i * K + k] * (int)B[(size_t)j * K + k];`,
`C[(size_t)i * N + j] = (int8_t)acc;`

**Rule.** The three statements are found, each subscript is checked against the proven layout and rewritten
into the held block; the statements are kept verbatim. The thread-index lines and the bounds check (50-53)
are replaced by the core's tile loops.

```cpp
                    int acc = 0; // source line 54
                        acc += (int)A_BLK(i, k) * (int)B_BLK(j, k); // source line 56
                        C_BLK(i, j) = (int8_t)acc; // source line 57
```

## 4.17 Cheap launches -> persistent kernel

```cpp
// the kernel stays loaded; a launch releases a go lock <- gemm_cuda.cu 284 launch
#pragma persistent_kernel
```

A CUDA launch costs microseconds; an AIE launch that reloads the kernel and reprograms DMAs costs
milliseconds, so the plan level keeps the kernel resident.

## 4.18 `atomicAdd` and the host API

`atomicAdd` runs as a plain add (fibers never preempt), so a kernel using it traces correctly -- but a split-K
GEMM that sums partial results with atomics is not recognized as a GEMM today. The host API (`cudaMalloc`,
`cudaMemcpy`, events, streams, `cudaGetDeviceProperties`, ...) compiles and maps onto malloc / memcpy so the
file builds on x86; the user's `main()` is never run -- the generated program has its own host driver.
