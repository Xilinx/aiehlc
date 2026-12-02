# cuda2aie report: gemm_cuda.cu:284 (gemm_dp<128, 2>) -> level `plan`

## Recognized (proven on the trace shape M=512 x N=256 x K=768)

- operation: C[M x N] = wrap(A[M x K] . B^T), int8 x int8 -> int32 accumulate -> int8; layouts A MK, B NK, C MN
- block tile 128 x 128, 256 threads (8 warps), warp tile -
- block -> tile: i0 = {'c': 0, 'x': 0, 'y': 128, 'z': 0}, j0 = {'c': 0, 'x': 128, 'y': 0, 'z': 0}
- K chunk 32, 1.04 barrier phases per chunk, LDS staged True, double buffered True, LDS 16880 B, LDS rows (512, 528)
- compute dp4a (25165824 instructions), register block -, 64 outputs per thread
- scalar body: none (no scalar reduction loop `acc += ... A[..] ... B[..]` in `gemm_dp`)
- note: a wave's outputs are strided (rows 0..71 not all owned): no wave tile
- note: blockIdx.z has one block at the trace shape: its tile step is not identified

## Decisions (M=7680 x N=512 x K=2560)

| topic | source | source lines | AIE | why |
|---|---|---|---|---|
| operation | C[M x N] = wrap(A[M x K] . B^T), int8 x int8 -> int32 accumulate -> int8; layouts A MK, B NK, C MN | gemm_cuda.cu:159 (4-byte accesses in the x86 trace); gemm_cuda.cu:164 (4-byte accesses in the x86 trace); gemm_cuda.cu:213 (dp4a); gemm_cuda.cu:245 (4-byte accesses in the x86 trace) | the same contraction: int8 operands, int32 accumulation, int8 out | proven on the trace shape: the kernel's own output equals this contraction element for element |
| mesh | 4 x 4 cores | - | plan layout 1 (shared 2 x 8) | 4 rows: A strips are row pairs and B strips row parities, every hosted chunk is read by two cores from each other's memory |
| layouts | A MK, B NK, C MN | gemm_cuda.cu:159 (4-byte accesses in the x86 trace); gemm_cuda.cu:164 (4-byte accesses in the x86 trace); gemm_cuda.cu:245 (4-byte accesses in the x86 trace) | A [M][K] and B [N][K] ports (K contiguous) | a DMA block is rows of contiguous bytes; an element transpose is not a DMA operation, so a K-major operand is transposed once on the host, outside the timed launches |
| work division | block tile 128 x 128, i0 = 128 * blockIdx.y, j0 = 128 * blockIdx.x | gemm_cuda.cu:146 (in the text); gemm_cuda.cu:145 (in the text) | 2 x 8 logical grid on the 4 x 4 mesh: core (pm, pn) computes A strip pm >> 1 x B strip pn + 4 (pm & 1), 60 output tiles of 64 x 64 each | 64 x 64 fp32 / int32 partial sums (16 KB) is the core tile that leaves room for the operand buffers; 2 x 8 strips make every operand stream readable by exactly two neighbour cores |
| grid -> cores | CUDA: (2, 4, 1) blocks at the trace shape, scheduled by the GPU in waves over its SMs | gemm_cuda.cu:284 (the traced launch); gemm_cuda.cu:146 (in the text) | aie::program_id(0 / 1) names the core; the core loops over its own tiles | 16 cores are 16 fixed places: the scheduler's waves become a loop on each core |
| K staging | K staged in 32-element chunks through __shared__ (16880 B of shared memory), double-buffered | gemm_cuda.cu:143-144 (in the text); gemm_cuda.cu:159 (4-byte accesses in the x86 trace); gemm_cuda.cu:164 (4-byte accesses in the x86 trace); gemm_cuda.cu:169-172,180-183 (4-byte accesses in the x86 trace); gemm_cuda.cu:219,228 | aie::load_buffer of a 64 x 128-element block per K chunk (20 chunks), the partial sums held in core memory across chunks | core memory is the AIE's shared memory; the chunk is bounded by the port budget (32 KB) |
| overlap of load and compute | double-buffered shared memory + register prefetch | gemm_cuda.cu:217,223; gemm_cuda.cu:218,227; gemm_cuda.cu:219,228 | {.depth = 2}: ping-pong buffers, the DMA fills one while the core computes the other | on the GPU double buffering costs occupancy (LDS per block) and may lose; an AIE core runs one kernel, so overlap only comes from the DMA ping-pong -- always on, whatever the source chose |
| compute | dp4a (25165824 instructions at the trace shape), register blocking: 64 outputs per thread held in registers | gemm_cuda.cu:213 (dp4a); gemm_cuda.cu:193,203 (4-byte accesses in the x86 trace) | aie::mmul<8, 8, 8, int8, int8> (one mac_8x8_8x8 = 512 MAC per cycle) in a 2 x 2 accumulator block, two blocks interleaved (8 accumulator registers) | the matrix instruction of each machine; register blocking re-uses each loaded operand vector for 2 MACs, which an AIE core needs to issue one VMAC per cycle |
| operand layout | CUDA re-lays the operands out in shared memory (rows of 512 B where a K chunk row of global memory is 32 B): a transpose for its vector loads | gemm_cuda.cu:169-172,180-183 (4-byte accesses in the x86 trace); gemm_cuda.cu:193,203 (4-byte accesses in the x86 trace) | the host packs A and B once into mmul operand order (8 x 8 blocks), outside the launches | the GPU shuffles through LDS on every load; the AIE vector load wants contiguous bytes per mmul operand, and the shuffle is not a DMA operation |
| bank conflicts | shared memory rows of 512 B at a 528 B stride (16 B of padding against bank conflicts) | gemm_cuda.cu:143-144 (in the text); gemm_cuda.cu:169-172,180-183 (4-byte accesses in the x86 trace); gemm_cuda.cu:193,203 (4-byte accesses in the x86 trace) | {.parts = 2}: each chunk in two row parts placed in different memory banks; the two cores reading a shared block walk its parts in opposite order | the AIE's analog: two readers of one block would collide on a bank; splitting the chunk across banks is what the padding does on the GPU |
| operand reuse | every A row strip is read by 4 blocks and every B row strip by 60 blocks (served from the GPU's L2 cache) | gemm_cuda.cu:146 (in the text); gemm_cuda.cu:159 (4-byte accesses in the x86 trace); gemm_cuda.cu:164 (4-byte accesses in the x86 trace) | {.share = aie::share::neighbor}: one stream per operand strip, hosted in one core and read by its two neighbours; A through a MemTile FIFO ring of 10 buffers {.stage = memtile_ring, .ring = 10}; B held in the MemTiles across launches {.stage = memtile, .keep = true} | the AIE has no cache: reuse must be planned. A shared or multicast stream is read from DDR once for all its cores, the ring decouples DDR from the cores, a resident B (its slice fits a 512 KB MemTile) is never re-read |
| launch | CUDA launches the same kernel repeatedly on the same operands (a launch costs microseconds on the GPU) | gemm_cuda.cu:284 (the traced launch); gemm_cuda.cu:140 (in the text) | #pragma persistent_kernel + control-packet configuration: the kernel stays loaded, a launch releases a go lock | an AIE launch that reloads the kernel and reprograms DMAs costs milliseconds (doc/performance/register_write_cost.md); keeping it resident is the AIE's 'cheap launch' |

## Source lines by role (gemm_cuda.cu; from the trace's call sites, declarations from the text)

| role | line | source text | note |
|---|---|---|---|
| global-memory loads of A | 159 | `ra[s] = *(const int4 *)(A + (size_t)(i0 + lr + 128 * s) * K + k0 + 16 * lh);` | 4-byte accesses in the x86 trace |
| global-memory loads of B | 164 | `rb = *(const int4 *)(B + (size_t)(j0 + lr) * K + k0 + 16 * lh);` | 4-byte accesses in the x86 trace |
| the epilogue: stores of C | 245 | `*(char4 *)(C + (size_t)row * N + col) = v;` | 4-byte accesses in the x86 trace |
| stores into shared memory (staging) | 169 | `As[buf][4 * lh + 0][lr + 128 * s] = ra[s].x;` | 4-byte accesses in the x86 trace |
| stores into shared memory (staging) | 170 | `As[buf][4 * lh + 1][lr + 128 * s] = ra[s].y;` | 4-byte accesses in the x86 trace |
| stores into shared memory (staging) | 171 | `As[buf][4 * lh + 2][lr + 128 * s] = ra[s].z;` | 4-byte accesses in the x86 trace |
| stores into shared memory (staging) | 172 | `As[buf][4 * lh + 3][lr + 128 * s] = ra[s].w;` | 4-byte accesses in the x86 trace |
| stores into shared memory (staging) | 180 | `Bs[buf][4 * lh + 0][lr] = rb.x;` | 4-byte accesses in the x86 trace |
| stores into shared memory (staging) | 181 | `Bs[buf][4 * lh + 1][lr] = rb.y;` | 4-byte accesses in the x86 trace |
| stores into shared memory (staging) | 182 | `Bs[buf][4 * lh + 2][lr] = rb.z;` | 4-byte accesses in the x86 trace |
| stores into shared memory (staging) | 183 | `Bs[buf][4 * lh + 3][lr] = rb.w;` | 4-byte accesses in the x86 trace |
| shared-memory reads feeding the math | 193 | `const int4 x = *(const int4 *)ap;` | 4-byte accesses in the x86 trace |
| shared-memory reads feeding the math | 203 | `const int4 y = *(const int4 *)&Bs[buf][k4][h * 64 + tx * 4];` | 4-byte accesses in the x86 trace |
| block barriers (__syncthreads) | 219 | `__syncthreads();` |  |
| block barriers (__syncthreads) | 228 | `__syncthreads();` |  |
| matrix / dot instruction | 213 | `acc[p][q] = __dp4a(a[p], b[q], acc[p][q]);` | dp4a |
| where the global loads are issued (several places = prefetch) | 217 | `fetch(0);` |  |
| where the global loads are issued (several places = prefetch) | 223 | `fetch((kc + 1) * DP_KC);` |  |
| where the shared-memory stores are issued | 218 | `stash(0);` |  |
| where the shared-memory stores are issued | 227 | `stash(cur ^ 1);` |  |
| shared-memory (LDS) arrays | 143 | `__shared__ __align__(16) int As[STAGES][K4][AROW];` | in the text |
| shared-memory (LDS) arrays | 144 | `__shared__ __align__(16) int Bs[STAGES][K4][BROW];` | in the text |
| block index (which tile a block computes) | 146 | `const int i0 = blockIdx.y * BM, j0 = blockIdx.x * DP_BN;` | in the text |
| thread index (which part of the tile a thread moves / computes) | 145 | `const int t = threadIdx.x, tx = t % 16, ty = t / 16;` | in the text |
| __launch_bounds__ (occupancy hint) | 140 | `__global__ void __launch_bounds__(256) gemm_dp(const int8_t *A, const int8_t *B, int8_t *C, int M, int N, int K) {` | in the text |
| the kernel launch | 284 | `gemm_dp<128, 2><<<dim3(N / 128, M / 128), dim3(256)>>>(A, B, C, M, N, K);` | the traced launch |
