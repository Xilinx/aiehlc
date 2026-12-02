# cuda2aie report: gemm_cuda_fp.cu:278 (gemm_wm<__half, __half>) -> level `plan`

## Recognized (proven on the trace shape M=512 x N=128 x K=768)

- operation: Ch[M x N] = round(Ah[M x K] . B^T), fp16 x fp16 -> fp32 accumulate -> fp16; layouts A MK, B NK, C MN
- block tile 64 x 64, 128 threads (4 warps), warp tile (32, 32)
- block -> tile: i0 = {'c': 0, 'x': 0, 'y': 64, 'z': 0}, j0 = {'c': 0, 'x': 64, 'y': 0, 'z': 0}
- K chunk 32, 2.00 barrier phases per chunk, LDS staged True, double buffered False, LDS 14336 B, LDS rows (64, 80)
- compute wmma_16x16x16f16 (12288 instructions), register block (2, 2), 32 outputs per thread
- scalar body: none (no scalar reduction loop `acc += ... A[..] ... B[..]` in `gemm_wm`)
- note: blockIdx.z has one block at the trace shape: its tile step is not identified

## Decisions (M=7680 x N=128 x K=2560)

| topic | source | source lines | AIE | why |
|---|---|---|---|---|
| operation | Ch[M x N] = round(Ah[M x K] . B^T), fp16 x fp16 -> fp32 accumulate -> fp16; layouts A MK, B NK, C MN | gemm_cuda_fp.cu:209 (2-byte accesses in the x86 trace); gemm_cuda_fp.cu:210 (2-byte accesses in the x86 trace); gemm_cuda_fp.cu:222 (wmma_16x16x16f16); gemm_cuda_fp.cu:124 (2-byte accesses in the x86 trace); gemm_cuda_fp.cu:229,233 | the same contraction: fp16 operands, fp32 accumulation, fp16 out | proven on the trace shape: the kernel's own output equals this contraction within the rounding of its output type and 2^-14 of the sum of \|products\| |
| data type | fp16 in, fp16 out, fp32 accumulation | gemm_cuda_fp.cu:222 (wmma_16x16x16f16) | fp16: aie::mmul<8, 8, 8, float16, float16, accfloat> (two mac_4x8_8x8 = 256 MAC per cycle) | the core's floating point matrix instruction of the same element type; fp32 partial sums, rounded to the output type (nearest even) at the last K chunk |
| mesh | 2 x 2 cores | - | plan layout 2 (row / column broadcast) | not 4 rows: the shared 2 x 8 grid needs A's and B's readers to agree (4 rows); each core takes A from its mesh row's multicast stream and B from its column's, on its own two S2MM channels |
| layouts | A MK, B NK, C MN | gemm_cuda_fp.cu:209 (2-byte accesses in the x86 trace); gemm_cuda_fp.cu:210 (2-byte accesses in the x86 trace); gemm_cuda_fp.cu:124 (2-byte accesses in the x86 trace) | A [M][K] and B [N][K] ports (K contiguous) | a DMA block is rows of contiguous bytes; an element transpose is not a DMA operation, so a K-major operand is transposed once on the host, outside the timed launches |
| work division | block tile 64 x 64, i0 = 64 * blockIdx.y, j0 = 64 * blockIdx.x | gemm_cuda_fp.cu:201 (in the text); gemm_cuda_fp.cu:200 (in the text) | core (pm, pn) computes rows pm x 3840 .. of the 64 columns pn x 64 ..: 60 output tiles of 64 x 64 each | 64 x 64 fp32 / int32 partial sums (16 KB) is the core tile that leaves room for the operand buffers |
| grid -> cores | CUDA: (2, 8, 1) blocks at the trace shape, scheduled by the GPU in waves over its SMs | gemm_cuda_fp.cu:278 (the traced launch); gemm_cuda_fp.cu:201 (in the text) | aie::program_id(0 / 1) names the core; the core loops over its own tiles | 4 cores are 4 fixed places: the scheduler's waves become a loop on each core |
| K staging | K staged in 32-element chunks through __shared__ (14336 B of shared memory), single-buffered | gemm_cuda_fp.cu:197-199 (in the text); gemm_cuda_fp.cu:209 (2-byte accesses in the x86 trace); gemm_cuda_fp.cu:210 (2-byte accesses in the x86 trace); gemm_cuda_fp.cu:209-210 (2-byte accesses in the x86 trace); gemm_cuda_fp.cu:212,224 | aie::load_buffer of a 64 x 32-element block per K chunk (80 chunks), the partial sums held in core memory across chunks | core memory is the AIE's shared memory; the chunk is bounded by the port budget (32 KB) |
| overlap of load and compute | single-buffered shared memory (occupancy hides latency: several blocks per SM) | gemm_cuda_fp.cu:212,224 | {.depth = 2}: ping-pong buffers, the DMA fills one while the core computes the other | on the GPU double buffering costs occupancy (LDS per block) and may lose; an AIE core runs one kernel, so overlap only comes from the DMA ping-pong -- always on, whatever the source chose |
| compute | wmma_16x16x16f16 (12288 instructions at the trace shape), 2 x 2 wmma tiles per warp | gemm_cuda_fp.cu:222 (wmma_16x16x16f16); gemm_cuda_fp.cu:217,219 (2/32-byte accesses in the x86 trace) | aie::mmul<8, 8, 8, float16, float16, accfloat> (two mac_4x8_8x8 = 256 MAC per cycle) in a 2 x 2 accumulator block | the matrix instruction of each machine; register blocking re-uses each loaded operand vector for 2 MACs, which an AIE core needs to issue one VMAC per cycle |
| operand layout | wmma fragments are gathered from shared memory rows by each lane | gemm_cuda_fp.cu:209-210 (2-byte accesses in the x86 trace); gemm_cuda_fp.cu:217,219 (2/32-byte accesses in the x86 trace) | the host packs A and B once into mmul operand order (8 x 8 blocks), outside the launches | the GPU shuffles through LDS on every load; the AIE vector load wants contiguous bytes per mmul operand, and the shuffle is not a DMA operation |
| bank conflicts | shared memory rows of 64 B at a 80 B stride (16 B of padding against bank conflicts) | gemm_cuda_fp.cu:197-199 (in the text); gemm_cuda_fp.cu:209-210 (2-byte accesses in the x86 trace); gemm_cuda_fp.cu:217,219 (2/32-byte accesses in the x86 trace) | {.parts = 2}: each chunk in two row parts placed in different memory banks; the two cores reading a shared block walk its parts in opposite order | the AIE's analog: two readers of one block would collide on a bank; splitting the chunk across banks is what the padding does on the GPU |
| operand reuse | every A row strip is read by 2 blocks and every B row strip by 120 blocks (served from the GPU's L2 cache) | gemm_cuda_fp.cu:201 (in the text); gemm_cuda_fp.cu:209 (2-byte accesses in the x86 trace); gemm_cuda_fp.cu:210 (2-byte accesses in the x86 trace) | {.share = aie::share::broadcast}: one multicast stream per mesh row for A (MemTile ring of 10) and one per mesh column for B; B held in the MemTiles across launches {.stage = memtile, .keep = true} | the AIE has no cache: reuse must be planned. A shared or multicast stream is read from DDR once for all its cores, the ring decouples DDR from the cores, a resident B (its slice fits a 512 KB MemTile) is never re-read |
| launch | CUDA launches the same kernel repeatedly on the same operands (a launch costs microseconds on the GPU) | gemm_cuda_fp.cu:278 (the traced launch); gemm_cuda_fp.cu:194 (in the text) | #pragma persistent_kernel + control-packet configuration: the kernel stays loaded, a launch releases a go lock | an AIE launch that reloads the kernel and reprograms DMAs costs milliseconds (doc/performance/register_write_cost.md); keeping it resident is the AIE's 'cheap launch' |

## Source lines by role (gemm_cuda_fp.cu; from the trace's call sites, declarations from the text)

| role | line | source text | note |
|---|---|---|---|
| shared memory used by the epilogue (after the K loop) | 229 | `wmma::store_matrix_sync(Cs[w], acc[p][q], 16, wmma::mem_row_major);` |  |
| shared memory used by the epilogue (after the K loop) | 233 | `put(C + (size_t)r * N + c, Cs[w][e]);` |  |
| global-memory loads of A | 209 | `As[r * WM_LD + c] = A[(size_t)(i0 + r) * K + k0 + c];` | 2-byte accesses in the x86 trace |
| global-memory loads of B | 210 | `Bs[r * WM_LD + c] = B[(size_t)(j0 + r) * K + k0 + c];` | 2-byte accesses in the x86 trace |
| the epilogue: stores of C | 124 | `__device__ __forceinline__ void put(__half *p, float v) { *p = __float2half(v); }` | 2-byte accesses in the x86 trace |
| stores into shared memory (staging) | 209 | `As[r * WM_LD + c] = A[(size_t)(i0 + r) * K + k0 + c];` | 2-byte accesses in the x86 trace |
| stores into shared memory (staging) | 210 | `Bs[r * WM_LD + c] = B[(size_t)(j0 + r) * K + k0 + c];` | 2-byte accesses in the x86 trace |
| shared-memory reads feeding the math | 217 | `wmma::load_matrix_sync(fa[p], As + (wm_ * 32 + 16 * p) * WM_LD + kk, WM_LD);` | 2/32-byte accesses in the x86 trace |
| shared-memory reads feeding the math | 219 | `wmma::load_matrix_sync(fb[q], Bs + (wn * 32 + 16 * q) * WM_LD + kk, WM_LD);` | 2/32-byte accesses in the x86 trace |
| block barriers (__syncthreads) | 212 | `__syncthreads();` |  |
| block barriers (__syncthreads) | 224 | `__syncthreads();` |  |
| matrix / dot instruction | 222 | `wmma::mma_sync(acc[p][q], fa[p], fb[q], acc[p][q]);` | wmma_16x16x16f16 |
| warp collectives (shuffles, votes, __syncwarp) | 230 | `__syncwarp();` |  |
| warp collectives (shuffles, votes, __syncwarp) | 235 | `__syncwarp();` |  |
| shared-memory (LDS) arrays | 197 | `__shared__ __align__(32) T As[64 * WM_LD];` | in the text |
| shared-memory (LDS) arrays | 198 | `__shared__ __align__(32) T Bs[64 * WM_LD];` | in the text |
| shared-memory (LDS) arrays | 199 | `__shared__ __align__(32) float Cs[4][16 * 16];` | in the text |
| block index (which tile a block computes) | 201 | `const int i0 = blockIdx.y * 64, j0 = blockIdx.x * 64;` | in the text |
| thread index (which part of the tile a thread moves / computes) | 200 | `const int t = threadIdx.x, w = t / 32, lane = t % 32, wm_ = w / 2, wn = w % 2;` | in the text |
| __launch_bounds__ (occupancy hint) | 194 | `__global__ void __launch_bounds__(128) gemm_wm(const T *A, const T *B, TO *C, int M, int N, int K) {` | in the text |
| the kernel launch | 278 | `gemm_wm<__half, __half><<<dim3(N / 64, M / 64), dim3(128)>>>(Ah, Bh, Ch, M, N, K);` | the traced launch |
