# 1. How CUDA becomes an aiehlc kernel-only program

This chapter shows **what each CUDA construct becomes on the AIE** and **how the optimizations of a fast
CUDA kernel carry over**, on the real code: `example/cuda2aie/cuda/gemm_cuda.cu` (int8) and
`gemm_cuda_fp.cu` (bf16 / fp16 / bf32 / fp32). Everything is what `src/frontend/cuda2aie` does; the numbers
are in [02_milestones.md](02_milestones.md), the full support list in [op_support.md](op_support.md).

cuda2aie is a front end of hip2aie (`src/frontend/hip2aie`): only the device model is new. The analysis,
the mapping and the emitter are shared, so a CUDA kernel and a HIP kernel with the same facts produce the
same AIE program -- the CUDA v4 below and the HIP v6 of `tutorial/hip2aie` both become gemm_plan's shared
2 x 8 dataflow plan.

## 1.1 Two execution models

| | CUDA on an NVIDIA GPU (Quadro P2000, sm_61) | aiehlc kernel-only on the AIE (4 x 4 mesh) |
|---|---|---|
| unit of work | a **block** of up to 1024 threads, many blocks per kernel | a **core**: 16 fixed places |
| who picks the work | the GPU deals blocks to 8 SMs | `aie::program_id(0 / 1)` names the core; the core **loops** over its own tiles |
| parallelism inside | 32-lane warps, 128 lanes per SM | one VLIW core issuing one 512-MAC `mac_8x8_8x8` per cycle |
| int8 engine | `__dp4a`: 4 MAC per lane per clock (Pascal has no tensor cores; wmma needs sm_70+) | `aie::mmul<8, 8, 8, int8, int8>` |
| fast memory | shared memory (48 KB per block), registers | core data memory (64 KB, 32 KB of port buffers) |
| how data arrives | each thread **loads** from global memory (through L2) | the **DMA** delivers blocks in an order fixed at build time |
| synchronization | `__syncthreads()`, `__syncwarp()` | locks implied by `load_buffer` / `release` / `store_buffer` / `commit` |
| reuse across workers | implicit: the L2 cache | explicit: a dataflow plan (shared streams, MemTile staging) |
| launch cost | microseconds | milliseconds if the kernel is reloaded (persistent kernels avoid it) |

On a GPU a load *is* the access. On the AIE, `aie::load_buffer(a, {row, k}, {64, 128})` is an **assertion**
about which block arrives next, from which aiehlc derives the DMA. Translating CUDA means deciding the blocks
every core takes, in order -- cuda2aie decides them from what the CUDA kernel is observed to do.

## 1.2 The pipeline: run, prove, read, map, emit

```
gemm_cuda.cu ──rewrite <<< >>>──▶ C++ ──trace──▶ access trace ──recognize──▶ facts ──map──▶ decisions ──emit──▶ c2a_*.cc
                 (line numbers kept)    (x86 run of the launch)   (proven / read)     (cuda2aie_report.md)    (aiehlc)
```

**Rewrite.** `gemm_dp<128, 2><<<dim3(N / 128, M / 128), dim3(256)>>>(A, B, C, M, N, K);` is not C++, so the
trace compiles a copy of the file in which every launch is a call, on the same line:

```cpp
hipemu_launch(gemm_dp<128, 2>, dim3(N / 128, M / 128), dim3(256), A, B, C, M, N, K);
```

**Trace.** The file is compiled against cuda2aie's `<cuda_runtime.h>` / `<mma.h>` / `<cuda_fp16.h>` /
`<cuda_bf16.h>` (`src/frontend/cuda2aie/emu/`) and the launch runs at a small shape (7680 x 512 x 2560 runs as
512 x 256 x 768): every CUDA thread is a fiber, `warpSize` is 32, `__syncthreads()` is a block barrier, a
shuffle / ballot / `__syncwarp()` is a rendezvous of the warp's live lanes, `__dp4a` is counted, and every
load and store goes to the recorder (`-fsanitize=thread` hooks without the TSan runtime). `__shared__` arrays
live in their own section, so shared-memory traffic is told apart from global memory.

**Prove** what was computed: every candidate contraction (size roles, operand layouts, epilogue) is
computed in numpy and compared with the kernel's actual output. For `gemm_dp<128, 2>` exactly one matches:

```
C[M x N] = wrap(A[M x K] . B^T), int8 x int8 -> int32 accumulate -> int8; layouts A MK, B NK, C MN
```

**Read** the organization from the trace (`cuda2aie_report.md` of the v4 translation):

| fact | how it is read | v4 `gemm_dp<128, 2>` |
|---|---|---|
| block tile | the rectangle of C each block writes | 128 x 128 |
| block -> tile | affine fit over `blockIdx` | i0 = 128 blockIdx.y, j0 = 128 blockIdx.x |
| threads / warps | the launch, `warpSize` | 256 threads, 8 warps |
| K chunk | the K range read between two barriers | 32 bytes |
| staging | shared memory written in the phase that reads global memory | yes, 16,880 B |
| double buffering | a phase that writes one shared region while reading another | yes |
| operand re-layout | shared rows (512 B) vs global K rows (32 B) | k4-major: a transpose for 128-bit loads |
| padding | stride vs length of the shared rows | 512 B rows at a 528 B stride |
| compute | instruction counters | `dp4a`, 64 outputs per thread in registers |
| reuse | blocks sharing a strip, at the real shape | A strip: 4 blocks, B strip: 60 blocks |

## 1.3 Line by line: the naive kernel (v0) -> the `scalar` level

`--level scalar` keeps the source's own statements. The CUDA kernel:

```cuda
__global__ void gemm_v0(const int8_t *A, const int8_t *B, int8_t *C, int M, int N, int K) {
    const int j = blockIdx.x * blockDim.x + threadIdx.x; // column of C (row of B)
    const int i = blockIdx.y * blockDim.y + threadIdx.y; // row of C
    if (i >= M || j >= N)
        return;
    int acc = 0;
    for (int k = 0; k < K; k++)
        acc += (int)A[(size_t)i * K + k] * (int)B[(size_t)j * K + k];
    C[(size_t)i * N + j] = (int8_t)acc;
}
```

The generated AIE kernel (`cuda2aie translate gemm_cuda.cu --kernel gemm_v0 --level scalar --mesh 2x2`,
`c2a_scalar.cc`, verbatim):

```cpp
__global__ void c2a_scalar(aie::port<input_window_int8 *, aie::IFM, aie::shape<KA_M, KA_K>> a,
                       aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<KA_N, KA_K>> b,
                       aie::port<output_window_int8 *, aie::OFM, aie::shape<KA_M, KA_N>> c) {
    ...
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    static int32_t part[KA_TM * KA_TN]; // partial sums across K chunks
    for (int s = 0; s < KA_R; s++) {
        const int i0 = (pm * KA_R + s) * KA_TM, j0 = pn * KA_TN;
        int8_t *y = (int8_t *)aie::store_buffer(c, {i0, j0}, {KA_TM, KA_TN});
        for (int kc = 0; kc < KA_NK; kc++) {
            const int k0 = kc * KA_KC;
            const int8_t *xa = (const int8_t *)aie::load_buffer(a, {i0, k0}, {KA_TM, KA_KC}, {.depth = 2});
            const int8_t *xb = (const int8_t *)aie::load_buffer(b, {j0, k0}, {KA_TN, KA_KC}, {.depth = 2});
#define A_BLK(i_, k_) xa[((i_) - i0) * KA_KC + ((k_) - k0)]
#define B_BLK(j_, k_) xb[((j_) - j0) * KA_KC + ((k_) - k0)]
#define C_BLK(i_, j_) y[((i_) - i0) * KA_TN + ((j_) - j0)]
            for (int i = i0; i < i0 + KA_TM; i++)
                for (int j = j0; j < j0 + KA_TN; j++) {
                    int acc = 0; // source line 54
                    if (kc)
                        acc = part[(i - i0) * KA_TN + (j - j0)];
                    for (int k = k0; k < k0 + KA_KC; k++)
                        acc += (int)A_BLK(i, k) * (int)B_BLK(j, k); // source line 56
                    part[(i - i0) * KA_TN + (j - j0)] = acc;
                    if (kc == KA_NK - 1)
                        C_BLK(i, j) = (int8_t)acc; // source line 57
                }
            ...
            aie::release(a);
            aie::release(b);
        }
        aie::commit(c);
    }
}
```

Line by line:

| CUDA (v0) | AIE (`c2a_scalar.cc`) | why |
|---|---|---|
| `__global__ void gemm_v0(const int8_t *A, ..., int M, int N, int K)` | `__global__ void c2a_scalar(aie::port<..., aie::shape<KA_M, KA_K>> a, ...)` | AIE ports carry the tensor shapes; the sizes become build-time constants |
| `j = blockIdx.x * blockDim.x + threadIdx.x;` | (replaced) `pn = aie::program_id(1)`, `j` loops over the core's 64 columns | 4 fixed cores instead of 32,768 threads; reported as *replaced* |
| `i = blockIdx.y * blockDim.y + threadIdx.y;` | (replaced) `pm = aie::program_id(0)`, `s` loops over the core's row tiles, `i` over 64 rows | -- |
| `if (i >= M \|\| j >= N) return;` | (replaced) | the tiles cover C exactly (shape rules) |
| `int acc = 0;` | `int acc = 0;` + `if (kc) acc = part[..];` | kept verbatim; the sum now spans K chunks |
| `for (int k = 0; k < K; k++)` | `for (kc ..)` `load_buffer` x 2, then `for (k = k0; k < k0 + KA_KC; k++)` | a core cannot read DDR: K arrives in 64-byte DMA blocks, double-buffered |
| `acc += (int)A[(size_t)i * K + k] * (int)B[(size_t)j * K + k];` | `acc += (int)A_BLK(i, k) * (int)B_BLK(j, k);` | kept verbatim (casts included); the subscripts are **checked** against the proven layout (`i * K + k` = `K * i + 1 * k` for an M x K A), then rewritten into the held block |
| `C[(size_t)i * N + j] = (int8_t)acc;` | `if (kc == KA_NK - 1) C_BLK(i, j) = (int8_t)acc;` | kept; runs after the last chunk |
| (nothing) | `aie::release(a/b)`, `aie::commit(c)` | generated: a buffer can be refilled / an output tile can be sent |

## 1.4 Line by line: the 84 %-of-peak CUDA kernel (v4) -> the `plan` level

v4 (`gemm_dp<128, 2>`, 84.5 % of the P2000's dp4a peak) has no per-output statement to keep: an output's sum
is spread over K chunks, shared-memory buffers and `__dp4a` in registers. What transfers is its **structure**
(read from the trace) and its **intent**; the program is gemm_plan's kernel
(`example/tileprogram/ccode/gemm_plan/gemm_plan_body.cc`) with the recognized shape, dtype and mesh as knobs
(`c2a_plan.cc` = `#define GP_M 7680 ... #include "gemm_plan_body.cc"`). Part by part:

**Work division**

```cuda
// CUDA                                                  // AIE (gemm_plan_body.cc)
const int i0 = blockIdx.y * BM, j0 = blockIdx.x * DP_BN;  const int pm = aie::program_id(0), pn = aie::program_id(1);
                                                          for (int t = 0; t < SH_TILES; t++) {      // 60 tiles of 64 x 64
                                                              arow = GP_AROW(t);  // A strip pm >> 1, B strip pn + 4 (pm & 1)
```

The 240 blocks the GPU deals to 8 SMs become a loop of 60 output tiles on each of the 16 cores; the
128 x 128 block becomes a 64 x 64 core tile (its int32 partial sums are 16 KB of the 64 KB core memory).

**Staging a K chunk**

```cuda
// CUDA: global -> registers -> shared (k4-major), 32 bytes of K per chunk
ra[s] = *(const int4 *)(A + (size_t)(i0 + lr) * K + k0 + 16 * lh);
As[buf][4 * lh + 0][lr] = ra[s].x;  ...                   // transpose into k4-major rows
__syncthreads();
```

```cpp
// AIE: the DMA brings the block, the core waits on its lock
auto xa = aie::load_buffer(a, {arow, k * KA_KC}, {KA_TM, KA_KC}, OPTS_A);   // 64 rows x 128 bytes
auto xb = aie::load_buffer(b, {brow, k * KA_KC}, {KA_TN, KA_KC}, OPTS_B);
...
aie::release(a);  aie::release(b);                       // the buffer may be refilled
```

with `OPTS_A = {.share = aie::share::neighbor, .stage = aie::stage::memtile_ring, .ring = 10, .depth = 2,
.parts = 2}` and `OPTS_B = {.share = neighbor, .stage = memtile, .keep = true, ...}`.

**Double buffering**

```cuda
if (STAGES == 2 && kc + 1 < nk) fetch((kc + 1) * DP_KC);  // next chunk into registers
compute(cur);                                             // __dp4a on this chunk
if (kc + 1 < nk) stash(cur ^ 1);                          // into the other buffer
__syncthreads();
```

becomes `.depth = 2` (two core buffers; the DMA fills one while the core computes the other) plus
`GEMM_NEXT_CHUNK(k)`, which takes chunk k before giving chunk k - 1 back, so the first operand vectors of the
next chunk load while the last MACs of this one run.

**The math**

```cuda
const int4 x = *(const int4 *)&As[buf][k4][h * BM / 2 + ty * TM / 2];   // 4 rows of A, one k4
const int4 y = *(const int4 *)&Bs[buf][k4][h * 64 + tx * 4];            // 4 columns of B
acc[p][q] = __dp4a(a[p], b[q], acc[p][q]);                             // 8 x 8 per thread
```

```cpp
typedef aie::mmul<8, 8, 8, int8_t, int8_t> KaMM4;           // one mac_8x8_8x8: 512 MAC per cycle
KaMM4 X0, X1, X2, X3, Y0, Y1, Y2, Y3;                        // 2 x (2 x 2) accumulator blocks
aie::vector<int8_t, 64> va0 = aie::load_v<64>(Al), vb0 = aie::load_v<64>(Bl), ...;
// gemm_plan_tile.h K4_BLK(c, A0, B0, A1, B1): each operand vector feeds 2 MACs
(c##0).mac(A0, B0);  (c##1).mac(A0, B1);  (c##2).mac(A1, B0);  (c##3).mac(A1, B1);
```

The CUDA thread re-uses each operand register for 8 `__dp4a` (8 x 8 register blocking); the core re-uses
each operand vector for 2 MACs (2 x 2 blocks) and keeps two blocks in flight (8 accumulators) so it can issue
one VMAC per cycle.

**Operand layout and padding**

The CUDA kernel transposes its operands into k4-major shared rows (`As[k4][row]`, 528-byte stride for 512 bytes
of data) so a thread fetches 4 rows of one k4 with one 128-bit load without bank conflicts. On the AIE the
same intent -- operands contiguous in the order the MAC consumes them -- is a **host pack** into mmul operand
order, done once outside the launches (an int8 transpose is not a DMA operation), and the bank-conflict
intent becomes `.parts = 2`: each chunk in two halves in different memory banks, the two cores sharing a
block walking them in opposite order.

**Reuse and launches**

The CUDA kernel says nothing about reuse: the L2 cache serves each A strip to the 4 blocks of its row and each
B strip to 60 blocks. The AIE has no cache, so the reuse factor read from the trace becomes the plan's
streams: one `neighbor`-shared stream per strip (read from DDR once for two cores), A through a 10-deep
MemTile ring, B resident in the MemTiles across launches. Repeated launches (microseconds on the GPU)
become `#pragma persistent_kernel` + control-packet configuration.

## 1.5 Floating point and tensor cores

`gemm_cuda_fp.cu`'s v0 kernels translate like the int8 v0 (`--level scalar` keeps
`acc += __bfloat162float(A[..]) * __bfloat162float(B[..]);`, and `__float2bfloat16(acc)` becomes
`(bfloat16)(acc)` on the core). Its `sg` (the SGEMM a Pascal GPU wants) and `wm` (wmma) kernels translate at
`--level plan` into gemm_plan with `GP_DTYPE` 2 / 3 / 4 / 5 and the core's float `aie::mmul`. A wmma kernel is
read like an MFMA one: the warp tile (32 x 32), 2 x 2 `wmma` tiles per warp, fragments gathered from shared
memory.

## 1.6 Limits

See [op_support.md](op_support.md). In short: GEMMs only (proven, or refused with the reason); launch
arguments must be plain variables; no inline PTX, dynamic shared memory or cooperative groups; the
schedule must not depend on the data values (true for GEMMs).
