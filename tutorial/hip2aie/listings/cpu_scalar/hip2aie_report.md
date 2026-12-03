# hip2aie report: gemm_cpu.c:20 (gemm_cpu) -> level `scalar`

## Recognized (proven on the trace shape M=512 x N=256 x K=768)

- operation: C[M x N] = wrap(A[M x K] . B^T), int8 x int8 -> int32 accumulate -> int8; layouts A MK, B NK, C MN
- block tile 512 x 256, 1 threads (1 waves), wave tile -
- block -> tile: i0 = {'c': 0, 'x': 0, 'y': 0, 'z': 0}, j0 = {'c': 0, 'x': 0, 'y': 0, 'z': 0}
- K chunk 768, 0.00 barrier phases per chunk, LDS staged False, double buffered False, LDS 0 B, LDS rows -
- compute scalar (100663296 instructions), register block -, 131072 outputs per thread
- scalar body: `acc += A[i * K + k] * B[j * K + k];` (line 25)

## Decisions (M=7680 x N=512 x K=2560)

| topic | source | source lines | AIE | why |
|---|---|---|---|---|
| operation | C[M x N] = wrap(A[M x K] . B^T), int8 x int8 -> int32 accumulate -> int8; layouts A MK, B NK, C MN | gemm_cpu.c:25 (1-byte accesses in the x86 trace); gemm_cpu.c:25 (1-byte accesses in the x86 trace); gemm_cpu.c:26 (1-byte accesses in the x86 trace) | the same contraction: int8 operands, int32 accumulation, int8 out | proven on the trace shape: the kernel's own output equals this contraction element for element |
| layouts | A MK, B NK, C MN | gemm_cpu.c:25 (1-byte accesses in the x86 trace); gemm_cpu.c:25 (1-byte accesses in the x86 trace); gemm_cpu.c:26 (1-byte accesses in the x86 trace) | A [M][K] and B [N][K] ports (K contiguous) | a DMA block is rows of contiguous bytes; an element transpose is not a DMA operation, so a K-major operand is transposed once on the host, outside the timed launches |
| work division | the loops over i and j run over the whole C (one thread) | - | core (pm, pn): mesh row pm owns 30 64-row tiles, column pn one 64-column tile; 2 launch(es) of 256 columns cover N = 512 | the generic (non-plan) path derives one DMA program from two traced loop levels (tiles x K chunks), so a core holds one column tile per launch |
| grid -> cores | C: one thread | - | aie::program_id(0 / 1) names the core; the core loops over its own tiles | 16 cores are 16 fixed places: the scheduler's waves become a loop on each core |
| K staging | each output reads its whole K row straight from global memory (no staging) | gemm_cpu.c:25 (1-byte accesses in the x86 trace); gemm_cpu.c:25 (1-byte accesses in the x86 trace) | aie::load_buffer of a 64 x 64-element block per K chunk (40 chunks), the partial sums held in core memory across chunks | core memory is the AIE's LDS; the chunk is bounded by the port budget (32 KB); a core cannot read DDR, so staging is implied, not optional |
| overlap of load and compute | none | - | {.depth = 2}: ping-pong buffers, the DMA fills one while the core computes the other | on the GPU double buffering costs occupancy (LDS per block) and may lose; an AIE core runs one kernel, so overlap only comes from the DMA ping-pong -- always on, whatever the source chose |
| compute | C statements `int acc = 0;`, `acc += A[i * K + k] * B[j * K + k];`, `C[i * N + j] = (int8_t)acc;` | - | the same statements on the core, subscripts rewritten to the held blocks (`acc += A_BLK(i, k) * B_BLK(j, k);`, `C_BLK(i, j) = (int8_t)acc;`) | the user's arithmetic (types, casts, epilogue) is kept verbatim; only where the operands live changes; replaced: the loops over i, j (the AIE core's tile loops take their place) |
| operand reuse | every A row is read 512 times and every B row 7680 times by the loop nest | gemm_cpu.c:25 (1-byte accesses in the x86 trace); gemm_cpu.c:25 (1-byte accesses in the x86 trace) | none planned: each core's blocks come from DDR through its own DMA (the generic path) | the next level (plan) turns this reuse into shared, staged streams |
| launch | a C call | - | the kernel is loaded per launch | the generic path's launch without a persistent kernel |

## Source lines by role (gemm_cpu.c; from the trace's call sites, declarations from the text)

| role | line | source text | note |
|---|---|---|---|
| global-memory loads of A | 25 | `acc += A[i * K + k] * B[j * K + k];` | 1-byte accesses in the x86 trace |
| global-memory loads of B | 25 | `acc += A[i * K + k] * B[j * K + k];` | 1-byte accesses in the x86 trace |
| the epilogue: stores of C | 26 | `C[i * N + j] = (int8_t)acc;` | 1-byte accesses in the x86 trace |
