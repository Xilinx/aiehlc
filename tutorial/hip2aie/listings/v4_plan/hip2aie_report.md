# hip2aie report: gemm_hip.cpp:285 (gemm_mf<128, 128, 64, 2>) -> level `plan`

## Recognized (proven on the trace shape M=512 x N=256 x K=768)

- operation: C[M x N] = wrap(A[M x K] . B^T), int8 x int8 -> int32 accumulate -> int8; layouts A MK, B NK, C MN
- block tile 128 x 128, 256 threads (4 waves), wave tile (64, 64)
- block -> tile: i0 = {'c': 0, 'x': 0, 'y': 128, 'z': 0}, j0 = {'c': 0, 'x': 128, 'y': 0, 'z': 0}
- K chunk 64, 1.08 barrier phases per chunk, LDS staged True, double buffered True, LDS 40944 B, LDS rows (64, 80)
- compute mfma_32x32x8i8 (12288 instructions), register block (2, 2), 64 outputs per thread
- scalar body: none (no scalar reduction loop `acc += ... A[..] ... B[..]` in `gemm_mf`)
- note: blockIdx.z has one block at the trace shape: its tile step is not identified

## Decisions (M=7680 x N=512 x K=2560)

| topic | source | source lines | AIE | why |
|---|---|---|---|---|
| operation | C[M x N] = wrap(A[M x K] . B^T), int8 x int8 -> int32 accumulate -> int8; layouts A MK, B NK, C MN | gemm_hip.cpp:197 (16-byte accesses in the x86 trace); gemm_hip.cpp:202 (16-byte accesses in the x86 trace); gemm_hip.cpp:152 (mfma_32x32x8i8); gemm_hip.cpp:163 (1-byte accesses in the x86 trace) | the same contraction: int8 operands, int32 accumulation, int8 out | proven on the trace shape: the kernel's own output equals this contraction element for element |
| mesh | 4 x 4 cores | - | plan layout 1 (shared 2 x 8) | 4 rows: A strips are row pairs and B strips row parities, every hosted chunk is read by two cores from each other's memory |
| layouts | A MK, B NK, C MN | gemm_hip.cpp:197 (16-byte accesses in the x86 trace); gemm_hip.cpp:202 (16-byte accesses in the x86 trace); gemm_hip.cpp:163 (1-byte accesses in the x86 trace) | A [M][K] and B [N][K] ports (K contiguous) | a DMA block is rows of contiguous bytes; an element transpose is not a DMA operation, so a K-major operand is transposed once on the host, outside the timed launches |
| work division | block tile 128 x 128, i0 = 128 * blockIdx.y, j0 = 128 * blockIdx.x | gemm_hip.cpp:187 (in the text); gemm_hip.cpp:186 (in the text) | 2 x 8 logical grid on the 4 x 4 mesh: core (pm, pn) computes A strip pm >> 1 x B strip pn + 4 (pm & 1), 60 output tiles of 64 x 64 each | 64 x 64 fp32 / int32 partial sums (16 KB) is the core tile that leaves room for the operand buffers; 2 x 8 strips make every operand stream readable by exactly two neighbour cores |
| grid -> cores | HIP: (2, 4, 1) blocks at the trace shape, scheduled by the GPU in waves over its CUs | gemm_hip.cpp:285 (the traced launch); gemm_hip.cpp:187 (in the text) | aie::program_id(0 / 1) names the core; the core loops over its own tiles | 16 cores are 16 fixed places: the scheduler's waves become a loop on each core |
| K staging | K staged in 64-element chunks through __shared__ (40944 B of LDS), double-buffered | gemm_hip.cpp:184-185 (in the text); gemm_hip.cpp:197 (16-byte accesses in the x86 trace); gemm_hip.cpp:202 (16-byte accesses in the x86 trace); gemm_hip.cpp:209,214 (16-byte accesses in the x86 trace); gemm_hip.cpp:230,240 | aie::load_buffer of a 64 x 128-element block per K chunk (20 chunks), the partial sums held in core memory across chunks | core memory is the AIE's LDS; the chunk is bounded by the port budget (32 KB) |
| overlap of load and compute | double-buffered LDS + register prefetch | gemm_hip.cpp:228,234; gemm_hip.cpp:229,239; gemm_hip.cpp:230,240 | {.depth = 2}: ping-pong buffers, the DMA fills one while the core computes the other | on the GPU double buffering costs occupancy (LDS per block) and may lose; an AIE core runs one kernel, so overlap only comes from the DMA ping-pong -- always on, whatever the source chose |
| compute | mfma_32x32x8i8 (12288 instructions at the trace shape), 2 x 2 MFMA tiles per wave | gemm_hip.cpp:152 (mfma_32x32x8i8); gemm_hip.cpp:237; gemm_hip.cpp:145,148 (32-byte accesses in the x86 trace) | aie::mmul<8, 8, 8, int8, int8> (one mac_8x8_8x8 = 512 MAC per cycle) in a 2 x 2 accumulator block, two blocks interleaved (8 accumulator registers) | the matrix instruction of each machine; register blocking re-uses each loaded operand vector for 2 MACs, which an AIE core needs to issue one VMAC per cycle |
| operand layout | MFMA fragments are gathered from LDS rows by each lane | gemm_hip.cpp:209,214 (16-byte accesses in the x86 trace); gemm_hip.cpp:145,148 (32-byte accesses in the x86 trace) | the host packs A and B once into mmul operand order (8 x 8 blocks), outside the launches | the GPU shuffles through LDS on every load; the AIE vector load wants contiguous bytes per mmul operand, and the shuffle is not a DMA operation |
| bank conflicts | LDS rows of 64 B at a 80 B stride (16 B of padding against bank conflicts) | gemm_hip.cpp:184-185 (in the text); gemm_hip.cpp:209,214 (16-byte accesses in the x86 trace); gemm_hip.cpp:145,148 (32-byte accesses in the x86 trace) | {.parts = 2}: each chunk in two row parts placed in different memory banks; the two cores reading a shared block walk its parts in opposite order | the AIE's analog: two readers of one block would collide on a bank; splitting the chunk across banks is what the padding does on the GPU |
| operand reuse | every A row strip is read by 4 blocks and every B row strip by 60 blocks (served from the GPU's L2 cache) | gemm_hip.cpp:187 (in the text); gemm_hip.cpp:197 (16-byte accesses in the x86 trace); gemm_hip.cpp:202 (16-byte accesses in the x86 trace) | {.share = aie::share::neighbor}: one stream per operand strip, hosted in one core and read by its two neighbours; A through a MemTile FIFO ring of 10 buffers {.stage = memtile_ring, .ring = 10}; B held in the MemTiles across launches {.stage = memtile, .keep = true} | the AIE has no cache: reuse must be planned. A shared or multicast stream is read from DDR once for all its cores, the ring decouples DDR from the cores, a resident B (its slice fits a 512 KB MemTile) is never re-read |
| launch | HIP launches the same kernel repeatedly on the same operands (a launch costs microseconds on the GPU) | gemm_hip.cpp:285 (the traced launch); gemm_hip.cpp:177 (in the text) | #pragma persistent_kernel + control-packet configuration: the kernel stays loaded, a launch releases a go lock | an AIE launch that reloads the kernel and reprograms DMAs costs milliseconds (doc/performance/register_write_cost.md); keeping it resident is the AIE's 'cheap launch' |

## Source lines by role (gemm_hip.cpp; from the trace's call sites, declarations from the text)

| role | line | source text | note |
|---|---|---|---|
| global-memory loads of A | 197 | `ra[q] = *(const int32x4 *)(A + (size_t)(i0 + r) * K + k0 + c);` | 16-byte accesses in the x86 trace |
| global-memory loads of B | 202 | `rb[q] = *(const int32x4 *)(B + (size_t)(j0 + r) * K + k0 + c);` | 16-byte accesses in the x86 trace |
| the epilogue: stores of C | 163 | `C[(size_t)row * N + col0 + nt * 32 + c] = (int8_t)acc[mt][nt][v];` | 1-byte accesses in the x86 trace |
| stores into shared memory (staging) | 209 | `*(int32x4 *)(As[buf] + r * LD + c) = ra[q];` | 16-byte accesses in the x86 trace |
| stores into shared memory (staging) | 214 | `*(int32x4 *)(Bs[buf] + r * LD + c) = rb[q];` | 16-byte accesses in the x86 trace |
| shared-memory reads feeding the math | 145 | `af[mt][q] = *(const int32x4 *)(as + (mt * 32 + r) * LD + h * (BK / 2) + 16 * q);` | 32-byte accesses in the x86 trace |
| shared-memory reads feeding the math | 148 | `bf[nt][q] = *(const int32x4 *)(bs + (nt * 32 + r) * LD + h * (BK / 2) + 16 * q);` | 32-byte accesses in the x86 trace |
| block barriers (__syncthreads) | 230 | `__syncthreads();` |  |
| block barriers (__syncthreads) | 240 | `__syncthreads();` |  |
| matrix / dot instruction | 152 | `acc[mt][nt] = __builtin_amdgcn_mfma_i32_32x32x8i8(af[mt][s / 4][s % 4], bf[nt][s / 4][s % 4],` | mfma_32x32x8i8 |
| where the global loads are issued (several places = prefetch) | 228 | `gload(0);` |  |
| where the global loads are issued (several places = prefetch) | 234 | `gload((kc + 1) * BK);` |  |
| where the shared-memory stores are issued | 229 | `sstore(0);` |  |
| where the shared-memory stores are issued | 239 | `sstore(cur ^ 1);` |  |
| where the matrix helper is called (the K loop body) | 237 | `mfma_chunk<BK>(wa, wb, lane, acc, MT, NT);` |  |
| shared-memory (LDS) arrays | 184 | `__shared__ __attribute__((aligned(16))) int8_t As[STAGES][BM * LD];` | in the text |
| shared-memory (LDS) arrays | 185 | `__shared__ __attribute__((aligned(16))) int8_t Bs[STAGES][BN * LD];` | in the text |
| block index (which tile a block computes) | 187 | `const int i0 = blockIdx.y * BM, j0 = blockIdx.x * BN;` | in the text |
| thread index (which part of the tile a thread moves / computes) | 186 | `const int t = threadIdx.x, lane = t % 64, w = t / 64, wm = w / 2, wn = w % 2;` | in the text |
| __launch_bounds__ (occupancy hint) | 177 | `__global__ void __launch_bounds__(256) gemm_mf(const int8_t *A, const int8_t *B, int8_t *C, int M, int N, int K) {` | in the text |
| the kernel launch | 285 | `hipLaunchKernelGGL((gemm_mf<128, 128, 64, 2>), dim3(N / 128, M / 128), dim3(256), 0, 0, A, B, C, M, N, K);` | the traced launch |
