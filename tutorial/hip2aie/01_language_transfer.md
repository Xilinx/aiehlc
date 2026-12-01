# 1. How HIP and C become aiehlc kernel-only programs

This chapter explains **how the language is transferred** (what each HIP / C construct becomes on the AIE)
and **how the HIP optimizations are transferred** (which ones carry over, in what form, and which do not).
Everything here is what `src/frontend/hip2aie` actually does; the measured results are in
[02_milestones.md](02_milestones.md).

## 1.1 Two execution models

| | HIP on the MI210 | aiehlc kernel-only on the AIE (4 x 4 mesh) |
|---|---|---|
| unit of work | a **block** of up to 1024 threads, many blocks per kernel | a **core**: 16 of them, fixed places |
| who picks the work | the GPU scheduler deals blocks to 104 CUs in waves | `aie::program_id(0 / 1)` names the core; the core **loops** over its own tiles |
| parallelism inside | 64-lane waves, 4 SIMDs per CU, occupancy | one VLIW core issuing one 512-MAC `mac_8x8_8x8` per cycle |
| fast memory | LDS (64 KB per CU), registers | core data memory (64 KB, of which 32 KB holds port buffers) |
| how data arrives | each thread **loads** from global memory (through L2) | the **DMA** delivers blocks in an order fixed at build time; the core takes the next block |
| synchronization | `__syncthreads()` | locks between DMA and core, implied by `load_buffer` / `release` / `store_buffer` / `commit` |
| reuse across workers | implicit: the L2 cache | explicit: a dataflow plan (shared streams, MemTile staging) |
| matrix instruction | MFMA, e.g. `v_mfma_i32_32x32x8i8` | `aie::mmul<8, 8, 8, int8, int8>` |
| launch cost | microseconds | milliseconds if the kernel is reloaded (persistent kernels avoid it) |

The decisive difference is the fourth row. On a GPU a load *is* the access. On the AIE,
`aie::load_buffer(a, {row, k}, {64, 128})` is an **assertion** about which block arrives next; aiehlc reads
these assertions (its kernel analysis traces the kernel on x86) and *derives* the DMA from them. Translating
HIP into this model therefore means: decide the blocks every core takes, in order, and write them down as
block calls. hip2aie does that from what the HIP kernel is observed to do.

## 1.2 The pipeline: run, prove, read, map, emit

```
gemm_hip.cpp ──trace──▶ access trace ──recognize──▶ semantics + organization ──map──▶ decisions ──emit──▶ h2a_*.cc
                (x86 run of the launch)   (proven / read)                 (hip2aie_report.md)        (aiehlc)
```

**Trace.** hip2aie does not parse the kernel's arithmetic. It compiles the user's file with an x86
replacement of `<hip/hip_runtime.h>` and **runs** the launch statement copied from the source at a small
shape (7680 x 512 x 2560 runs as 512 x 256 x 768):

- every HIP thread is a fiber; `__syncthreads()` is a barrier between fibers of the block, and an MFMA is a
  *wave rendezvous* -- the 64 lanes deposit their operands and the last one computes the wave's result by
  the instruction's lane layout (both int8 layouts were checked on the MI210: 0 wrong);
- every load and store is recorded: the user code is compiled with `-fsanitize=thread`, but linked without
  the TSan runtime -- hip2aie's own `__tsan_read16` & co. receive each access;
- `__shared__` arrays live in their own section, so LDS traffic is told apart from global memory.

**Prove the semantics.** The two inputs and the output are known from the trace (read-only vs written).
Every candidate contraction -- which size is M, N, K; A stored M x K or K x M; B N x K or K x N; epilogue
wrap / saturate / none -- is computed in numpy and compared with the kernel's actual output. Exactly one
matches:

```
C[M x N] = wrap(A[M x K] . B^T), int8 x int8 -> int32 accumulate -> int8; layouts A MK, B NK, C MN
```

**Read the organization** from the trace of `gemm_mf<64, 128, 64, 1>` (HIP v6):

| fact | how it is read | value |
|---|---|---|
| block tile | the rectangle of C each block writes | 64 x 128 |
| block -> tile | affine fit of each block's first row / column over `blockIdx` | i0 = 64 blockIdx.y, j0 = 128 blockIdx.x |
| wave tile | the rectangle each wave writes | 32 x 64 |
| K chunk | the K range read from A / B between two barriers | 64, 2 barrier phases per chunk |
| staging | LDS written in the phase that reads global memory | yes, 15,344 B |
| double buffering | a phase that writes one LDS region while reading another | no (v5: yes) |
| LDS padding | the stride vs the length of the written LDS rows | 64 B rows at an 80 B stride |
| compute | instruction counters | `mfma_32x32x8i8`, 1 x 2 tiles per wave |
| reuse | blocks sharing an A / B strip, at the real shape | A strip: 4 blocks, B strip: 120 blocks |

**Map** each fact to an AIE decision (1.4), **emit** the program (1.3), and write
`hip2aie_report.md` with every decision and its reason.

## 1.3 The language: construct by construct

### A thread computing one output (naive HIP, or CPU loops) -> the `scalar` level

The C source:

```c
void gemm_cpu(const int8_t *A, const int8_t *B, int8_t *C, int M, int N, int K) {
    for (int i = 0; i < M; i++)
        for (int j = 0; j < N; j++) {
            int acc = 0;
            for (int k = 0; k < K; k++)
                acc += A[i * K + k] * B[j * K + k];
            C[i * N + j] = (int8_t)acc;
        }
}
```

hip2aie finds the three statements that matter -- the accumulator declaration, the reduction, the
epilogue -- and works out the role of each loop variable from the subscripts: `i` appears with `A` (it is
A's row), `j` with `B`, `k` in both (the reduction). Each subscript is **checked** against the layout the
semantic proof found (`i * K + k` must be `K * i + 1 * k` for an M x K A), then rewritten into the block the
core holds. The statements themselves are kept verbatim. Generated kernel (abridged):

```cpp
for (int s = 0; s < KA_R; s++) {                                     // the core's 64 x 64 tiles
    const int i0 = (pm * KA_R + s) * KA_TM, j0 = pn * KA_TN;
    int8_t *y = aie::store_buffer(c, {i0, j0}, {KA_TM, KA_TN});
    for (int kc = 0; kc < KA_NK; kc++) {                             // K in 64-wide chunks
        const int k0 = kc * KA_KC;
        const int8_t *xa = aie::load_buffer(a, {i0, k0}, {KA_TM, KA_KC}, {.depth = 2});
        const int8_t *xb = aie::load_buffer(b, {j0, k0}, {KA_TN, KA_KC}, {.depth = 2});
        for (int i = i0; i < i0 + KA_TM; i++)
            for (int j = j0; j < j0 + KA_TN; j++) {
                int acc = 0;                                         // source line 22
                if (kc)
                    acc = part[(i - i0) * KA_TN + (j - j0)];
                for (int k = k0; k < k0 + KA_KC; k++)
                    acc += A_BLK(i, k) * B_BLK(j, k);                // source line 25
                part[(i - i0) * KA_TN + (j - j0)] = acc;
                if (kc == KA_NK - 1)
                    C_BLK(i, j) = (int8_t)acc;                       // source line 26
            }
        aie::release(a);
        aie::release(b);
    }
    aie::commit(c);
}
```

What changed, and why:

| source | AIE | why |
|---|---|---|
| `for (i) for (j)` over all of C | `program_id` + a loop over the core's 64 x 64 tiles | 16 fixed cores; a 64 x 64 int32 partial-sum tile (16 KB) leaves room for the operand buffers |
| `for (k = 0; k < K; k++)` | strip-mined into 64-wide chunks, one `load_buffer` per chunk | a core cannot read DDR; K arrives in DMA blocks |
| `int acc = 0;` per output | kept, plus `acc = part[..]` after the first chunk | the reduction now spans several blocks |
| `A[i * K + k]` | `A_BLK(i, k)` = the held 64 x 64 block | the operand lives in core memory |
| `C[i * N + j] = (int8_t)acc;` | kept, `C_BLK` writes the output block, `commit` sends it | the epilogue runs once, after the last chunk |
| (nothing) | `release` / `commit` | generated: they tell the DMA a buffer can be refilled / sent |

The naive HIP kernel (v0) goes through the same path: its `const int j = blockIdx.x * blockDim.x +
threadIdx.x;`, the matching line for `i`, and the bounds check are reported as *replaced* -- the core's
tile loops take their place -- and `acc += (int)A[(size_t)i * K + k] * (int)B[(size_t)j * K + k];` survives
with its casts.

### A cooperative tiled kernel (LDS + MFMA) -> the `vector` and `plan` levels

An MFMA kernel has no per-output statement to keep: an output's sum is spread over lanes, registers and
`__syncthreads()` phases. What transfers is its **structure** (read from the trace) and its **compute
primitive**:

| HIP construct (v6) | AIE construct |
|---|---|
| `blockIdx.x / .y` choosing a 64 x 128 tile | `aie::program_id(0 / 1)` + the core's tile loop (64 x 64 tiles) |
| the K loop over 64-byte chunks, `__shared__ As / Bs` filled cooperatively | one `aie::load_buffer` per operand per K chunk (128 bytes), into core memory |
| `__syncthreads()` between filling and using LDS | the lock pair inside `load_buffer` (wait for the DMA) / `release` (give the buffer back) |
| `__builtin_amdgcn_mfma_i32_32x32x8i8`, 1 x 2 tiles per wave | `aie::mmul<8, 8, 8, int8_t, int8_t>` in 2 x 2 accumulator blocks |
| lanes gathering MFMA fragments from LDS rows | the host packs A and B into mmul operand order once (an int8 shuffle is not a DMA operation) |
| `C[...] = (int8_t)acc[...][v]` per lane | `to_vector<int8_t>(0)` into the output block, `aie::commit` |

## 1.4 The optimizations: transferred by intent, not by form

Each HIP optimization exists to solve a problem of the GPU. hip2aie asks what problem it solves and maps
that **intent** onto the AIE mechanism that solves the same problem, or drops it when the AIE does not
have the problem. The table is `mapping.py`, printed per translation into `hip2aie_report.md`:

| HIP optimization (its intent) | on the AIE | transferred as |
|---|---|---|
| **LDS tiling** (re-use each loaded operand across a block's outputs) | core memory is the only memory the core can compute from | `load_buffer` blocks of 64 rows x K chunk; always present, even for the naive source |
| **Double-buffered LDS + register prefetch** (overlap memory with compute) | DMA and core run concurrently only through ping-pong buffers; nothing competes for the memory (no occupancy) | `{.depth = 2}`, **always** -- on the MI210 it lost to occupancy (v4 60 % vs v3 70 %), on the AIE it is free |
| **High occupancy** (several blocks per CU hide latency) | one kernel per core, no other work to switch to | not transferred; the ring and `.depth` hide latency instead |
| **MFMA** (matrix cores) | the core's matrix MAC | `aie::mmul<8, 8, 8>`: one `mac_8x8_8x8`, 512 MAC per cycle |
| **Register blocking** (each loaded fragment feeds several MFMAs) | the core can load 2 vectors and issue 1 VMAC per cycle | 2 x 2 accumulator blocks (each operand feeds 2 MACs), two interleaved (8 accumulators) at the plan level |
| **LDS row padding** (no bank conflicts between lanes) | two cores reading one shared block collide on a memory bank | `{.parts = 2}`: each chunk in two row parts in different banks, the two readers walk them in opposite order |
| **L2-cache reuse** (an A strip is read by all 4 blocks of its row, a B strip by 120 blocks -- the cache deduplicates) | no cache: every byte must be planned | `{.share = aie::share::neighbor}` (one stream read by two neighbour cores) + `{.stage = memtile_ring, .ring = 10}` for A + `{.stage = memtile, .keep = true}` for B (its column slice fits a 512 KB MemTile) |
| **16-byte coalesced global loads** (full memory transactions) | the shim DMA moves whole rows | dropped: the derived BDs already move contiguous rows |
| **Block size choice** (64 x 128 for this shape: more blocks than CUs) | the core tile is set by core memory, the mesh by the device | the tile becomes 64 x 64; the HIP choice is reported, not copied |
| **Cheap repeated launches** (GPU launch ~ microseconds) | reloading a kernel and reprogramming DMAs costs milliseconds | `#pragma persistent_kernel` + control-packet configuration |

Three rows deserve a closer look, because the naive "translate the form" would be wrong:

1. **Double buffering.** In the HIP ladder, the double-buffered v4 (40 KB of LDS per block, so one block per
   CU) runs at 60 %, below the single-buffered v3 (20 KB, three blocks per CU) at 70 %: on the GPU,
   occupancy hides latency better. Copying that *outcome* ("no double buffer") to the AIE would be a
   mistake -- a core has no other blocks to switch to. hip2aie maps the *intent* and always emits
   `.depth = 2`.
2. **The cache.** HIP never says anything about reuse; the hardware cache provides it. The trace shows it
   (the same A rows are read by 4 blocks, the same B rows by 120), and the plan level turns that reuse
   factor into explicit streams. This is the step that takes the AIE from 28.6 % (`vector`) to 85.3 % (`plan`), chapter 2.
3. **Padding.** On the GPU, padding spreads one block's rows over banks so that 64 lanes do not collide.
   The AIE's collision is between the two *cores* that share a block, so the same intent becomes a bank
   split of the chunk plus an opposite walk order.

## 1.5 Limits

- hip2aie recognizes int8 x int8 -> int8 GEMMs (int32 accumulation). Anything else stops with
  `not a GEMM: ...` and the reason, rather than producing a wrong program.
- `scalar` needs a per-output reduction statement; `vector` / `plan` write the low byte (the C cast).
- `plan` covers the shared-operand layout on a 4 x 4 mesh (N = 512); `scalar` / `vector` need M and N
  multiples of 256 and split N > 256 into several launches.
- A K-major operand is transposed once on the host (reported as a decision).
- Data-dependent indexing would break the trace's assumption that the schedule does not depend on the
  values; GEMMs do not do it.
