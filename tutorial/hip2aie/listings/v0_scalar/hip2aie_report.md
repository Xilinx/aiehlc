# hip2aie report: gemm_hip.cpp:273 (gemm_v0) -> level `scalar`

## Recognized (proven on the trace shape M=512 x N=256 x K=768)

- operation: C[M x N] = wrap(A[M x K] . B^T), int8 x int8 -> int32 accumulate -> int8; layouts A MK, B NK, C MN
- block tile 16 x 16, 256 threads (4 waves), wave tile (4, 16)
- block -> tile: i0 = {'c': 0, 'x': 0, 'y': 16, 'z': 0}, j0 = {'c': 0, 'x': 16, 'y': 0, 'z': 0}
- K chunk 768, 0.00 barrier phases per chunk, LDS staged False, double buffered False, LDS 0 B, LDS rows -
- compute scalar (100663296 instructions), register block -, 1 outputs per thread
- scalar body: `acc += (int)A[(size_t)i * K + k] * (int)B[(size_t)j * K + k];` (line 54)
- note: blockIdx.z has one block at the trace shape: its tile step is not identified

## Decisions (M=7680 x N=512 x K=2560)

| topic | source | source lines | AIE | why |
|---|---|---|---|---|
| operation | C[M x N] = wrap(A[M x K] . B^T), int8 x int8 -> int32 accumulate -> int8; layouts A MK, B NK, C MN | gemm_hip.cpp:54 (1-byte accesses in the x86 trace); gemm_hip.cpp:54 (1-byte accesses in the x86 trace); gemm_hip.cpp:55 (1-byte accesses in the x86 trace) | the same contraction: int8 operands, int32 accumulation, int8 out | proven on the trace shape: the kernel's own output equals this contraction element for element |
| layouts | A MK, B NK, C MN | gemm_hip.cpp:54 (1-byte accesses in the x86 trace); gemm_hip.cpp:54 (1-byte accesses in the x86 trace); gemm_hip.cpp:55 (1-byte accesses in the x86 trace) | A [M][K] and B [N][K] ports (K contiguous) | a DMA block is rows of contiguous bytes; an element transpose is not a DMA operation, so a K-major operand is transposed once on the host, outside the timed launches |
| work division | block tile 16 x 16, i0 = 16 * blockIdx.y, j0 = 16 * blockIdx.x | gemm_hip.cpp:48-49 (in the text); gemm_hip.cpp:48-49 (in the text) | core (pm, pn): mesh row pm owns 30 64-row tiles, column pn one 64-column tile; 2 launch(es) of 256 columns cover N = 512 | the generic (non-plan) path derives one DMA program from two traced loop levels (tiles x K chunks), so a core holds one column tile per launch |
| grid -> cores | HIP: (16, 32, 1) blocks at the trace shape, scheduled by the GPU in waves over its CUs | gemm_hip.cpp:273 (the traced launch); gemm_hip.cpp:48-49 (in the text) | aie::program_id(0 / 1) names the core; the core loops over its own tiles | 16 cores are 16 fixed places: the scheduler's waves become a loop on each core |
| K staging | each output reads its whole K row straight from global memory (no staging) | gemm_hip.cpp:54 (1-byte accesses in the x86 trace); gemm_hip.cpp:54 (1-byte accesses in the x86 trace) | aie::load_buffer of a 64 x 64-element block per K chunk (40 chunks), the partial sums held in core memory across chunks | core memory is the AIE's LDS; the chunk is bounded by the port budget (32 KB); a core cannot read DDR, so staging is implied, not optional |
| overlap of load and compute | none | - | {.depth = 2}: ping-pong buffers, the DMA fills one while the core computes the other | on the GPU double buffering costs occupancy (LDS per block) and may lose; an AIE core runs one kernel, so overlap only comes from the DMA ping-pong -- always on, whatever the source chose |
| compute | HIP statements `int acc = 0;`, `acc += (int)A[(size_t)i * K + k] * (int)B[(size_t)j * K + k];`, `C[(size_t)i * N + j] = (int8_t)acc;` | - | the same statements on the core, subscripts rewritten to the held blocks (`acc += (int)A_BLK(i, k) * (int)B_BLK(j, k);`, `C_BLK(i, j) = (int8_t)acc;`) | the user's arithmetic (types, casts, epilogue) is kept verbatim; only where the operands live changes; replaced: const int j = blockIdx.x * blockDim.x + threadIdx.x;; const int i = blockIdx.y * blockDim.y + threadIdx.y;; if (i >= M \|\| j >= N) return; |
| operand reuse | every A row strip is read by 32 blocks and every B row strip by 480 blocks (served from the GPU's L2 cache) | gemm_hip.cpp:48-49 (in the text); gemm_hip.cpp:54 (1-byte accesses in the x86 trace); gemm_hip.cpp:54 (1-byte accesses in the x86 trace) | none planned: each core's blocks come from DDR through its own DMA (the generic path) | the next level (plan) turns this reuse into shared, staged streams |
| launch | a HIP call | gemm_hip.cpp:273 (the traced launch) | the kernel is loaded per launch | the generic path's launch without a persistent kernel |

## Source lines by role (gemm_hip.cpp; from the trace's call sites, declarations from the text)

| role | line | source text | note |
|---|---|---|---|
| global-memory loads of A | 54 | `acc += (int)A[(size_t)i * K + k] * (int)B[(size_t)j * K + k];` | 1-byte accesses in the x86 trace |
| global-memory loads of B | 54 | `acc += (int)A[(size_t)i * K + k] * (int)B[(size_t)j * K + k];` | 1-byte accesses in the x86 trace |
| the epilogue: stores of C | 55 | `C[(size_t)i * N + j] = (int8_t)acc;` | 1-byte accesses in the x86 trace |
| block index (which tile a block computes) | 48 | `const int j = blockIdx.x * blockDim.x + threadIdx.x; // column of C (row of B)` | in the text |
| block index (which tile a block computes) | 49 | `const int i = blockIdx.y * blockDim.y + threadIdx.y; // row of C` | in the text |
| thread index (which part of the tile a thread moves / computes) | 48 | `const int j = blockIdx.x * blockDim.x + threadIdx.x; // column of C (row of B)` | in the text |
| thread index (which part of the tile a thread moves / computes) | 49 | `const int i = blockIdx.y * blockDim.y + threadIdx.y; // row of C` | in the text |
| the kernel launch | 273 | `hipLaunchKernelGGL(gemm_v0, dim3(N / 16, M / 16), dim3(16, 16), 0, 0, A, B, C, M, N, K);` | the traced launch |
