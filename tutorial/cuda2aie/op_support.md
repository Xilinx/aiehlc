# cuda2aie: operation and construct support list

What `src/frontend/cuda2aie` converts, and what it refuses. Three tables: the **operations** it recognizes
(what is computed), the **CUDA constructs** its device model runs (how the source is written), and the
**optimizations** it carries over (how a fast CUDA kernel becomes a fast AIE program). Every "yes" is
exercised by `src/frontend/cuda2aie/test/test_cuda2aie.py` and, where a board number is given, measured on
palmyra-14 (chapter 2). Status words:

- **yes** -- converted, tested, and (for operations) run on the board with `GOLDEN PASS`
- **emulated** -- runs in cuda2aie's x86 device model and is converted; not measured on a GPU here (the test
  GPU is a Pascal Quadro P2000, sm_61, without tensor cores)
- **no** -- refused with a message naming the reason (never a wrong program)

## 1. Operations

cuda2aie runs the kernel and **proves** what it computed: an operation is recognized only if one candidate
contraction reproduces the kernel's own output (element for element for integers; within the output type's
rounding plus 2^-14 of the sum of |products| for floats). The operation is then lowered at one of three
levels: `scalar` (the source's own statements on the cores), `vector` (`aie::mmul`, generic dataflow),
`plan` (explicit dataflow plan, the fast one).

| operation | element types (in -> out, accumulate) | scalar | vector | plan | board (palmyra-14) |
|---|---|---|---|---|---|
| GEMM `C = A . B^T` | int8 -> int8 (int32 acc, low byte = C cast) | yes | yes | yes | plan 4 x 4 **86-87 %** |
| GEMM, int8 out with saturation | int8 -> int8 (clamp) | accepted (the source's own clamp is kept; no test or board run yet) | no (the microkernel writes the low byte) | no | -- |
| GEMM, int32 out | int8 -> int32 | no | no | no | -- |
| GEMM | bf16 -> bf16 (fp32 acc, round to nearest even) | yes | no | yes | plan 4 x 4 35.6 % |
| GEMM | fp16 -> fp16 | yes | no | yes | plan 2 x 2 25 % |
| GEMM ("bf32") | bf16 -> fp32 | no (32-bit windows) | no | yes | plan 4 x 4 28.6 % |
| GEMM | fp32 -> fp32 | no (32-bit windows) | no | yes | plan 4 x 4 0.27 % (AIE2PS emulates fp32 mmul) |
| operand layouts | A `M x K` or `K x M`, B `N x K` or `K x N` | yes | yes | yes | a K-major operand is transposed once on the host |
| output layout | C `M x N` | yes | yes | yes | -- |
| output layout | C `N x M` | no | no | no | -- |
| batched GEMM, GEMV, convolution, element-wise, reduction, softmax, attention | -- | no | no | no | `not a GEMM: ...` (expected 2 read-only buffers and 1 written buffer / no contraction reproduces the output) |
| GEMM with bias / activation epilogue | -- | no | no | no | the proof finds no plain contraction; not recognized |

Shape rules (from the AIE side): mesh `R x C` with R <= 4 and R x C >= 2; `plan` needs N = 2 x C x 64 on a
4-row mesh (shared layout) or C x 64 otherwise (broadcast layout), whole 64-row tiles, at most 64 tiles per
core, K a multiple of the K chunk (128 B; 64 B for 4-byte outputs and small-mesh floats). `scalar` / `vector`
need M a multiple of R x 64 and N of C x 64 (N > C x 64 is split into launches).

## 2. CUDA constructs (the x86 device model, `src/frontend/cuda2aie/emu/`)

| construct | status | how it runs on x86 | what it becomes on the AIE |
|---|---|---|---|
| `__global__`, `__device__`, `__host__`, `__forceinline__`, `__noinline__`, `__launch_bounds__` | yes | attributes dropped | the kernel is re-emitted, not copied |
| `kernel<<<grid, block>>>(args)` (+ shared-memory size, stream) | yes | rewritten into a call, line numbers kept; size / stream ignored | the grid becomes `aie::program_id` + each core's tile loop |
| `threadIdx`, `blockIdx`, `blockDim`, `gridDim` | yes | every thread is a fiber | the per-thread / per-block index arithmetic is replaced (reported) |
| `warpSize` | yes | 32 | -- |
| `__shared__` (static size, any type, `__align__`) | yes | its own section: every access is told apart as shared memory | core memory: `aie::load_buffer` blocks |
| `extern __shared__` (dynamic size) | no | -- | -- |
| `__syncthreads()` | yes | block barrier of the fibers; phases between barriers are recorded | the locks inside `load_buffer` / `release` / `store_buffer` / `commit` |
| `__syncwarp()` | yes | rendezvous of the warp's live lanes | (nothing: no warps) |
| `__shfl_sync`, `__shfl_up_sync`, `__shfl_down_sync`, `__shfl_xor_sync` (32-bit types, `width`) | yes | warp rendezvous, CUDA's segment rules | data movement inside the warp is not carried over: the recognized operation is re-emitted |
| `__ballot_sync`, `__any_sync`, `__all_sync`, `__activemask` | yes | warp rendezvous (active mask = all lanes) | -- |
| `__dp4a(int, int, int)`, `__dp4a(char4, char4, int)` | yes | counted (`dp4a`), signed 4 x int8 dot + wrapping int32 add | `aie::mmul<8, 8, 8, int8, int8>` (512 MAC / cycle) |
| `__dp2a_lo` / `__dp2a_hi` | no | -- | -- |
| `nvcuda::wmma` `m16n16k16` with `signed char` / `unsigned char` (int32 acc), `__half`, `__nv_bfloat16` (fp32 acc); `m16n16k8` `precision::tf32` | emulated | each lane holds the whole tile (exact for the API's whole-tile semantics); one instruction counted per warp | `aie::mmul` of the same element type |
| `wmma::load_matrix_sync` / `store_matrix_sync` (`row_major` / `col_major`, `mem_row_major` / `mem_col_major`), `fill_fragment`, `mma_sync`, `x[i]` element loops | emulated | as above | -- |
| inline PTX (`asm("mma.sync ...")`, `ldmatrix`, `cp.async`) | no | an `asm` statement cannot run on x86 | -- |
| `cooperative_groups`, dynamic parallelism, textures / surfaces | no | -- | -- |
| `atomicAdd` | yes | a plain add (fibers never preempt) | split-K sums are not recognized as GEMMs today |
| other atomics | no | -- | -- |
| `__ldg`, `__restrict__`, `const` | yes | a plain load | -- |
| vector types `char2/4`, `uchar2/4`, `short2/4`, `int2/4`, `uint2/4`, `float2/4` + `make_*` | yes | aligned structs with CUDA's alignment; the x86 compiler may split a copy into per-field loads (`gemm_dp`'s `int4` loads appear as 4-byte accesses in the trace), so the access width is reported, never used as a fact | contiguous block rows (the DMA moves whole rows) |
| `__half` (`cuda_fp16.h`): `__float2half(_rn)`, `__half2float`, `__hadd`, `__hsub`, `__hmul`, `__hfma`, `__half2` basics | yes | `_Float16`, round to nearest even | `float16`; conversions become casts |
| `__nv_bfloat16` (`cuda_bf16.h`): `__float2bfloat16(_rn)`, `__bfloat162float` | yes | 16-bit storage, round to nearest even | `bfloat16`; conversions become casts |
| `__nv_bfloat16` operators (`a * b` on bf16 values) | no | -- | write `__bfloat162float(a) * __bfloat162float(b)` |
| `#pragma unroll` | yes | clang honours it | -- |
| `__constant__`, `__managed__` | yes | plain globals | -- |
| host API: `cudaMalloc(Host)`, `cudaFree(Host)`, `cudaMemcpy`, `cudaMemset`, `cudaEvent*`, `cudaStream*` (create / sync), `cudaGetDeviceProperties`, `cudaDeviceGetAttribute`, `cudaGetLastError`, `cudaDeviceSynchronize`, `cudaFuncSetAttribute` | yes | compile and map onto malloc / memcpy; the user's `main()` is never run | the generated program has its own host driver |
| cuBLAS / cuDNN / CUTLASS calls | no | there is no kernel source to run | -- |
| launch arguments | plain variables only | the harness binds pointers to buffers and sizes to `--dim NAME=VALUE` | -- |

## 3. CUDA optimizations -> AIE (transferred by intent)

| CUDA optimization (its intent) | cuda2aie reads it from | on the AIE |
|---|---|---|
| shared-memory tiling (re-use each loaded operand across a block's outputs) | `__shared__` written in the phase that reads global memory | `aie::load_buffer` blocks of 64 rows x a K chunk -- always present (a core computes only from its own memory) |
| double-buffered shared memory + register prefetch (overlap loads and math) | a phase that writes one shared region while reading another | `{.depth = 2}` ping-pong buffers, always on (no occupancy cost on a core) |
| `__dp4a` / wmma (the int8 / matrix engine) | instruction counters | `aie::mmul<8, 8, 8>` (int8 512 MAC / cycle; bf16 / fp16 256) |
| register blocking (8 x 8 outputs per thread re-use each operand register) | outputs per thread, warp tiles | 2 x 2 accumulator blocks, two interleaved (8 accumulators) |
| operand re-layout in shared memory (k4-major packing for 128-bit loads) | shared rows of a different length than the global K rows | the host packs A and B once into mmul operand order |
| shared-memory row padding (no bank conflicts) | the stride vs the length of the shared rows | `{.parts = 2}`: chunk halves in different banks, the two readers walk them in opposite order |
| L2 reuse across blocks (an A strip is read by every block of its row) | the blocks sharing a strip | `{.share = neighbor | broadcast}` + MemTile ring for A, resident B (`.keep`) |
| 128-bit vectorized global loads | 16-byte accesses | dropped: the shim DMA moves whole rows already |
| `__launch_bounds__`, occupancy tuning | -- | not transferred: one kernel per core |
| block-size choice (128 x 128, 64 x 128) | the rectangle each block writes | the core tile is 64 x 64 (core memory), the mesh is chosen by `--mesh` |
| cheap repeated launches (microseconds) | the launch statement | `#pragma persistent_kernel` + control-packet configuration |

Chapter 1 shows each row on the real code; chapter 2 measures them.
