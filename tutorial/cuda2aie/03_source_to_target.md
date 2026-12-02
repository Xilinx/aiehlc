# 3. One kernel with every optimization: the CUDA source and the AIE code it becomes

Chapter 1 explains the translation part by part. This chapter shows it on whole files: the CUDA kernel that
uses every optimization of the ladder, and -- unabridged -- the AIE programs cuda2aie writes for it. Every
comment in the generated code that ends in `<- gemm_cuda.cu <lines> <role>` names the CUDA lines that construct
stands for. [Chapter 4](04_primitives.md) then takes the CUDA primitives one at a time.

The code blocks are copied from `tutorial/cuda2aie/listings/`, which `tutorial/hip2aie/make_listings.py` fills
by running the translator (x86 only, no GPU, no board):

```bash
python3 tutorial/hip2aie/make_listings.py          # translate, copy into listings/, refresh these code blocks
python3 tutorial/hip2aie/make_listings.py --check  # are the chapters in sync with the listings?
```

**Where the line numbers come from.** Not from a search of the text: cuda2aie runs the launch on x86 (chapter
1.2) and the emulation runtime notes the call site of every load, store, `__syncthreads()`, `__dp4a`, wmma
operation and warp collective; `llvm-symbolizer` turns the addresses into lines, inline frames included -- an
access inside the lambda `fetch` lands on the lambda's line *and* on the line that called it. Declarations,
which execute nothing (`__shared__` arrays, `__launch_bounds__`, the `blockIdx` arithmetic), are located in
the kernel's text and marked `in the text` in the report. The CUDA device primitives of the emulation
(`__dp4a`, shuffles, wmma) are force-inlined so their call sites are your lines, not the header's. Shared
memory used only after the K loop's last barrier is classed as the epilogue (the wmma kernel of 3.5 stages
its fp32 tiles through `Cs` that way).

## 3.1 The source: `gemm_dp<128, 2>` (v4 of the ladder, 88.5 % of the P2000's `__dp4a` peak)

| optimization | lines |
|---|---|
| block -> output tile (`blockIdx`); thread (tx, ty) owns 8 x 8 outputs | 145-146 |
| `__shared__` staging buffers, two of them (`STAGES`), rows padded by `DP_PAD` = 4 int32 | 137, 142-144 |
| 16-byte `int4` global loads into registers (`fetch`) | 156-165 (the loads: 159, 164) |
| transposing stores into shared memory, k4-major (`stash`) | 166-184 (169-172, 180-183) |
| double buffering + register prefetch: chunk k + 1 fetched before chunk k is computed, stashed after it | 217-235 (`fetch` 223, compute 224, `stash(cur ^ 1)` 227) |
| `__syncthreads()` | 219, 228 |
| 128-bit shared reads of the operands | 193, 203 |
| `__dp4a` with register blocking: 8 x 8 int32 accumulators per thread | 149-154, 209-213 |
| epilogue: low byte of 4 sums as one `char4` store | 236-247 (the store: 245) |
| `__launch_bounds__(256)` | 140 |
| the launch `<<<dim3(N / 128, M / 128), dim3(256)>>>` | 284 |

<!-- listing: example/cuda2aie/cuda/gemm_cuda.cu from="#define DP_KC 32" to="}" numbered -->
```cuda
135  #define DP_KC 32
136  #define DP_BN 128
137  #define DP_PAD 4
138  
139  template <int BM, int STAGES>
140  __global__ void __launch_bounds__(256) gemm_dp(const int8_t *A, const int8_t *B, int8_t *C, int M, int N, int K) {
141      constexpr int TM = BM / 16, K4 = DP_KC / 4;
142      constexpr int AROW = BM + DP_PAD, BROW = DP_BN + DP_PAD;
143      __shared__ __align__(16) int As[STAGES][K4][AROW];
144      __shared__ __align__(16) int Bs[STAGES][K4][BROW];
145      const int t = threadIdx.x, tx = t % 16, ty = t / 16;
146      const int i0 = blockIdx.y * BM, j0 = blockIdx.x * DP_BN;
147      // global -> shared: A chunk = BM rows x 32 B = BM * 2 int4; thread t moves row t / 2 (x BM / 128), half t % 2
148      const int lr = t / 2, lh = t % 2;
149      int acc[TM][8];
150  #pragma unroll
151      for (int p = 0; p < TM; p++)
152  #pragma unroll
153          for (int q = 0; q < 8; q++)
154              acc[p][q] = 0;
155      int4 ra[BM / 128 > 0 ? BM / 128 : 1], rb;
156      auto fetch = [&](int k0) {
157  #pragma unroll
158          for (int s = 0; s < BM / 128; s++)
159              ra[s] = *(const int4 *)(A + (size_t)(i0 + lr + 128 * s) * K + k0 + 16 * lh);
160          if (BM == 64) {
161              if (t < 128)
162                  ra[0] = *(const int4 *)(A + (size_t)(i0 + lr) * K + k0 + 16 * lh);
163          }
164          rb = *(const int4 *)(B + (size_t)(j0 + lr) * K + k0 + 16 * lh);
165      };
166      auto stash = [&](int buf) {
167  #pragma unroll
168          for (int s = 0; s < BM / 128; s++) {
169              As[buf][4 * lh + 0][lr + 128 * s] = ra[s].x;
170              As[buf][4 * lh + 1][lr + 128 * s] = ra[s].y;
171              As[buf][4 * lh + 2][lr + 128 * s] = ra[s].z;
172              As[buf][4 * lh + 3][lr + 128 * s] = ra[s].w;
173          }
174          if (BM == 64 && t < 128) {
175              As[buf][4 * lh + 0][lr] = ra[0].x;
176              As[buf][4 * lh + 1][lr] = ra[0].y;
177              As[buf][4 * lh + 2][lr] = ra[0].z;
178              As[buf][4 * lh + 3][lr] = ra[0].w;
179          }
180          Bs[buf][4 * lh + 0][lr] = rb.x;
181          Bs[buf][4 * lh + 1][lr] = rb.y;
182          Bs[buf][4 * lh + 2][lr] = rb.z;
183          Bs[buf][4 * lh + 3][lr] = rb.w;
184      };
185      auto compute = [&](int buf) {
186  #pragma unroll
187          for (int k4 = 0; k4 < K4; k4++) {
188              int a[TM], b[8];
189  #pragma unroll
190              for (int h = 0; h < 2; h++) {
191                  const int *ap = &As[buf][k4][h * BM / 2 + ty * TM / 2];
192                  if (TM == 8) { // 4 rows per half: one 128-bit load
193                      const int4 x = *(const int4 *)ap;
194                      a[h * TM / 2 + 0] = x.x;
195                      a[h * TM / 2 + 1] = x.y;
196                      a[h * TM / 2 + 2] = x.z;
197                      a[h * TM / 2 + 3] = x.w;
198                  } else { // 2 rows per half: one 64-bit load
199                      const int2 x = *(const int2 *)ap;
200                      a[h * TM / 2 + 0] = x.x;
201                      a[h * TM / 2 + 1] = x.y;
202                  }
203                  const int4 y = *(const int4 *)&Bs[buf][k4][h * 64 + tx * 4];
204                  b[4 * h + 0] = y.x;
205                  b[4 * h + 1] = y.y;
206                  b[4 * h + 2] = y.z;
207                  b[4 * h + 3] = y.w;
208              }
209  #pragma unroll
210              for (int p = 0; p < TM; p++)
211  #pragma unroll
212                  for (int q = 0; q < 8; q++)
213                      acc[p][q] = __dp4a(a[p], b[q], acc[p][q]);
214          }
215      };
216      const int nk = K / DP_KC;
217      fetch(0);
218      stash(0);
219      __syncthreads();
220      for (int kc = 0; kc < nk; kc++) {
221          const int cur = STAGES == 2 ? kc % 2 : 0;
222          if (STAGES == 2 && kc + 1 < nk)
223              fetch((kc + 1) * DP_KC);
224          compute(cur);
225          if (STAGES == 2) {
226              if (kc + 1 < nk)
227                  stash(cur ^ 1);
228              __syncthreads();
229          } else if (kc + 1 < nk) {
230              __syncthreads();
231              fetch((kc + 1) * DP_KC);
232              stash(0);
233              __syncthreads();
234          }
235      }
236      // epilogue: low byte of each accumulator, 4 consecutive columns as one 32-bit store
237  #pragma unroll
238      for (int p = 0; p < TM; p++) {
239          const int row = i0 + (p < TM / 2 ? ty * TM / 2 + p : BM / 2 + ty * TM / 2 + p - TM / 2);
240  #pragma unroll
241          for (int h = 0; h < 2; h++) {
242              const int col = j0 + h * 64 + tx * 4;
243              char4 v = make_char4((signed char)acc[p][4 * h], (signed char)acc[p][4 * h + 1],
244                                   (signed char)acc[p][4 * h + 2], (signed char)acc[p][4 * h + 3]);
245              *(char4 *)(C + (size_t)row * N + col) = v;
246          }
247      }
248  }
```
<!-- /listing -->

The launch the trace runs (`--kernel 'gemm_dp<128, 2>'` picks it; `<<<>>>` is rewritten into a call on the same
line before the x86 compile):

<!-- listing: example/cuda2aie/cuda/gemm_cuda.cu from="    case 4:" to="break;" numbered -->
```cuda
283      case 4:
284          gemm_dp<128, 2><<<dim3(N / 128, M / 128), dim3(256)>>>(A, B, C, M, N, K);
285          break;
```
<!-- /listing -->

## 3.2 The target, level `vector`

```bash
cd src && python3 -m frontend.cuda2aie translate ../example/cuda2aie/cuda/gemm_cuda.cu --kernel 'gemm_dp<128, 2>' \
    --dim M=7680 --dim N=512 --dim K=2560 --level vector -o /tmp/c4_vector
```

Read it against 3.1: the `blockIdx` arithmetic (146) became `aie::program_id`; the grid (284) the loop over the
core's 30 tiles; `fetch` + `stash` + the `__shared__` arrays (159 / 169-172 / 143) one `aie::load_buffer` per
operand and K chunk; the two buffers and the prefetch (223 / 227) `.depth = 2`; `__syncthreads()` (219, 228)
`aie::release`; `__dp4a` with its 8 x 8 register block (213) `aie::mmul<8, 8, 8>` in a 2 x 2 block; the k4-major
re-layout and the 128-bit shared reads (169-183, 193, 203) a host pack into mmul order plus `aie::load_v`; the
`char4` store of the low bytes (245) `to_vector<int8_t>` into the output block and `aie::commit`.

<!-- listing: tutorial/cuda2aie/listings/v4_vector/c2a_vector.cc from="// GENERATED by" to="}" -->
```cpp
// GENERATED by cuda2aie (src/frontend/cuda2aie, on hip2aie's mapping) from gemm_cuda.cu:284 (gemm_dp<128, 2>) -- level `vector`.
// C[7680 x 512] = A[7680 x 2560] . B[512 x 2560]^T, int8 (int32 accumulation, low byte out), mesh 4 x 4.
// The decisions (why: cuda2aie_report.md next to this file):
//   operation                  the same contraction: int8 operands, int32 accumulation, int8 out
//                                <- gemm_cuda.cu 159 A loads; 164 B loads; 213 dp4a; 245 C stores
//   layouts                    A [M][K] and B [N][K] ports (K contiguous)
//                                <- gemm_cuda.cu 159 A loads; 164 B loads; 245 C stores
//   work division              core (pm, pn): mesh row pm owns 30 64-row tiles, column pn one 64-column tile; 2 launch(es) of 256 columns cover N = 512
//                                <- gemm_cuda.cu 146 blockIdx; 145 threadIdx
//   grid -> cores              aie::program_id(0 / 1) names the core; the core loops over its own tiles
//                                <- gemm_cuda.cu 284 launch; 146 blockIdx
//   K staging                  aie::load_buffer of a 64 x 64-element block per K chunk (40 chunks), the partial sums held in core memory across chunks
//                                <- gemm_cuda.cu 143-144 __shared__; 159 A loads; 164 B loads; 169-172,180-183 shared stores; 219,228 __syncthreads
//   overlap of load and compute {.depth = 2}: ping-pong buffers, the DMA fills one while the core computes the other
//                                <- gemm_cuda.cu 217,223 load calls; 218,227 shared store calls; 219,228 __syncthreads
//   compute                    aie::mmul<8, 8, 8, int8, int8> (one mac_8x8_8x8 = 512 MAC per cycle) in a 2 x 2 accumulator block
//                                <- gemm_cuda.cu 213 dp4a; 193,203 shared fragment reads
//   operand layout             the host packs A and B once into mmul operand order (8 x 8 blocks), outside the launches
//                                <- gemm_cuda.cu 169-172,180-183 shared stores; 193,203 shared fragment reads
//   operand reuse              none planned: each core's blocks come from DDR through its own DMA (the generic path)
//                                <- gemm_cuda.cu 146 blockIdx; 159 A loads; 164 B loads
//   launch                     control-packet ELF load + launch knobs (pragmas); the kernel is reloaded per launch
//                                <- gemm_cuda.cu 284 launch; 140 __launch_bounds__
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma control_plan_op_control_packet
#pragma control_packet_mode(aot)
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
#include "hip2aie_aie.h"

#define KA_TM 64
#define KA_TN 64
#define KA_KC 64
#define KA_K 2560
#define KA_R 30
#define KA_M (4 * KA_TM * KA_R)
#define KA_N (4 * KA_TN)
#define H2A_NL 2
#define H2A_ITERS 4

__global__ void c2a_vector(aie::port<input_window_int8 *, aie::IFM, aie::shape<KA_M, KA_K>> a,
                       aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<KA_N, KA_K>> b,
                       aie::port<output_window_int8 *, aie::OFM, aie::shape<KA_M, KA_N>> c) {
    // the core's place replaces the block index <- gemm_cuda.cu 146 blockIdx; 145 threadIdx
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    const int kb = KA_KC / 8, nk = KA_K / KA_KC, nti = KA_TN / 8;
    alignas(64) static int32_t acc[KA_TM * KA_TN];
    // the matrix instruction <- gemm_cuda.cu 213 dp4a
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM; // MFMA's counterpart: one mac_8x8_8x8, 512 MAC / cycle
    // the GPU's waves of blocks become this loop over the core's own tiles <- gemm_cuda.cu 284 launch
    for (int s = 0; s < KA_R; s++) {
        // the output tile (sent by aie::commit below) <- gemm_cuda.cu 245 C stores
        int8_t *y = aie::store_buffer(c, {(pm * KA_R + s) * KA_TM, pn * KA_TN}, {KA_TM, KA_TN}, {.align = 64});
        // the K loop over staged chunks <- gemm_cuda.cu 219,228 __syncthreads
        for (int j = 0; j < nk; j++) {
            // staging: global loads + shared-memory stores + the shared arrays become one DMA block <- gemm_cuda.cu 159 A loads; 169-172,180-183 shared stores; 143-144 __shared__
            // .depth = 2 (ping-pong) carries the double buffer / prefetch <- gemm_cuda.cu 217,223 load calls; 218,227 shared store calls
            const int8_t *x = aie::load_buffer(a, {(pm * KA_R + s) * KA_TM, j * KA_KC}, {KA_TM, KA_KC},
                                               {.depth = 2, .align = 64});
            // B's staging <- gemm_cuda.cu 164 B loads
            const int8_t *w = aie::load_buffer(b, {pn * KA_TN, j * KA_KC}, {KA_TN, KA_KC}, {.depth = 2, .align = 64});
            // 2 x 2 accumulator block (the MFMA register block's counterpart); partial sums in core memory
            // register blocking: each loaded operand feeds several matrix instructions <- gemm_cuda.cu 213 dp4a
            // the operand fragments the lanes read from shared memory: aie::load_v of host-packed blocks <- gemm_cuda.cu 193,203 shared fragment reads
            for (int mh = 0; mh < KA_TM / 16; mh++)
                for (int nh = 0; nh < KA_TN / 16; nh++) {
                    const int8_t *__restrict pa0 = x + (2 * mh) * kb * 64, *__restrict pa1 = pa0 + kb * 64;
                    const int8_t *__restrict pb0 = w + (2 * nh) * kb * 64, *__restrict pb1 = pb0 + kb * 64;
                    int32_t *__restrict ac = acc + (mh * (KA_TN / 16) + nh) * 256;
                    MM c00, c01, c10, c11;
                    if (j == 0) {
                        c00.mul(aie::load_v<64>(pa0), aie::load_v<64>(pb0));
                        c01.mul(aie::load_v<64>(pa0), aie::load_v<64>(pb1));
                        c10.mul(aie::load_v<64>(pa1), aie::load_v<64>(pb0));
                        c11.mul(aie::load_v<64>(pa1), aie::load_v<64>(pb1));
                    } else {
                        aie::accum<acc32, 64> q00, q01, q10, q11;
                        q00.from_vector(aie::load_v<64>(ac));
                        q01.from_vector(aie::load_v<64>(ac + 64));
                        q10.from_vector(aie::load_v<64>(ac + 128));
                        q11.from_vector(aie::load_v<64>(ac + 192));
                        c00 = MM(q00), c01 = MM(q01), c10 = MM(q10), c11 = MM(q11);
                        c00.mac(aie::load_v<64>(pa0), aie::load_v<64>(pb0));
                        c01.mac(aie::load_v<64>(pa0), aie::load_v<64>(pb1));
                        c10.mac(aie::load_v<64>(pa1), aie::load_v<64>(pb0));
                        c11.mac(aie::load_v<64>(pa1), aie::load_v<64>(pb1));
                    }
                    for (int ki = 1; ki < kb; ki++) {
                        const aie::vector<int8_t, 64> a0 = aie::load_v<64>(pa0 + ki * 64);
                        const aie::vector<int8_t, 64> a1 = aie::load_v<64>(pa1 + ki * 64);
                        const aie::vector<int8_t, 64> b0 = aie::load_v<64>(pb0 + ki * 64);
                        const aie::vector<int8_t, 64> b1 = aie::load_v<64>(pb1 + ki * 64);
                        c00.mac(a0, b0);
                        c01.mac(a0, b1);
                        c10.mac(a1, b0);
                        c11.mac(a1, b1);
                    }
                    // the epilogue: the low byte of each sum <- gemm_cuda.cu 245 C stores
                    if (j == nk - 1) {
                        int8_t *t = y + ((2 * mh) * nti + 2 * nh) * 64;
                        aie::store_v(t, c00.to_vector<int8_t>(0));
                        aie::store_v(t + 64, c01.to_vector<int8_t>(0));
                        aie::store_v(t + nti * 64, c10.to_vector<int8_t>(0));
                        aie::store_v(t + nti * 64 + 64, c11.to_vector<int8_t>(0));
                    } else {
                        aie::store_v(ac, c00.to_vector<int32_t>());
                        aie::store_v(ac + 64, c01.to_vector<int32_t>());
                        aie::store_v(ac + 128, c10.to_vector<int32_t>());
                        aie::store_v(ac + 192, c11.to_vector<int32_t>());
                    }
                }
            // the barrier that hands a staged buffer back for refilling <- gemm_cuda.cu 219,228 __syncthreads
            aie::release(a);
            aie::release(b);
        }
        // the stores of C: the tile goes out by DMA <- gemm_cuda.cu 245 C stores
        aie::commit(c);
    }
}
```
<!-- /listing -->

<!-- listing: tutorial/cuda2aie/listings/v4_vector/c2a_vector.cc from="int main()" to="}" -->
```cpp
int main() {
    const long M = KA_M, N = (long)KA_N * H2A_NL, K = KA_K;
    printf("=== c2a_vector (cuda2aie level vector): C[%ld x %ld] = A[%ld x %ld] . B^T, int8, mesh 4 x 4, %d launch(es) / GEMM ===\n",
           M, N, M, K, H2A_NL);
    int8_t *A = (int8_t *)malloc(M * K), *B = (int8_t *)malloc(N * K);
    gpref_init_i8(A, B, M, N, K);
    // the lanes' fragment gathering from shared memory becomes a one-time host pack <- gemm_cuda.cu 193,203 shared fragment reads
    /* operands packed into mmul order once, outside the launches */
    int8_t *Ap = (int8_t *)__Runtime_alloc_uncached(M * K);
    h2a_pack(A, Ap, M, K, KA_TM, KA_KC, 0);
    l1_out out;
    int8_t *Bp[H2A_NL];
    for (int h = 0; h < H2A_NL; h++) {
        Bp[h] = (int8_t *)__Runtime_alloc_uncached((long)KA_N * K);
        h2a_pack(B + (long)h * KA_N * K, Bp[h], KA_N, K, KA_TN, KA_KC, 1);
        out.Ch[h] = (int8_t *)__Runtime_alloc_uncached(M * KA_N);
        memset(out.Ch[h], 0, M * KA_N);
        __Runtime_buffer_device_written(out.Ch[h], M * KA_N);
    }
    double ms[H2A_ITERS], mhz = 0;
    for (int it = 0; it < H2A_ITERS; it++) {
        XTime t0, t1;
        XTime_GetTime(&t0);
        for (int h = 0; h < H2A_NL; h++)
            c2a_vector_run(Ap, Bp[h], out.Ch[h]);
        XTime_GetTime(&t1);
        ms[it] = gp_ms(t0, t1);
        if (it == 0)
            mhz = h2a_aie_clock(2);
    }
    h2a_perf("c2a_vector", ms, H2A_ITERS, (double)M * N * K, mhz, 512.0 * 16);
    for (int h = 0; h < H2A_NL; h++)
        Xil_DCacheInvalidateRange((UINTPTR)out.Ch[h], M * KA_N);
    return h2a_golden(GPREF_INT8, A, B, M, N, K, l1_got, &out) ? 0 : 1;
}
```
<!-- /listing -->

## 3.3 The target, level `plan` (the fast one)

```bash
cd src && python3 -m frontend.cuda2aie translate ../example/cuda2aie/cuda/gemm_cuda.cu --kernel 'gemm_dp<128, 2>' \
    --dim M=7680 --dim N=512 --dim K=2560 --level plan -o /tmp/c4_plan
```

The facts become knobs of gemm_plan's kernel -- the same knobs hip2aie emits for HIP v6 / v4 (equal facts,
same program):

<!-- listing: tutorial/cuda2aie/listings/v4_plan/c2a_plan.cc -->
```cpp
// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// GENERATED by cuda2aie (src/frontend/cuda2aie, on hip2aie's mapping) from gemm_cuda.cu:284 (gemm_dp<128, 2>) -- level `plan`.
// C[7680 x 512] = A[7680 x 2560] . B[512 x 2560]^T, int8 (int32 accumulation, low byte out), mesh 4 x 4.
// The decisions (why: cuda2aie_report.md next to this file):
//   operation                  the same contraction: int8 operands, int32 accumulation, int8 out
//                                <- gemm_cuda.cu 159 A loads; 164 B loads; 213 dp4a; 245 C stores
//   mesh                       plan layout 1 (shared 2 x 8)
//   layouts                    A [M][K] and B [N][K] ports (K contiguous)
//                                <- gemm_cuda.cu 159 A loads; 164 B loads; 245 C stores
//   work division              2 x 8 logical grid on the 4 x 4 mesh: core (pm, pn) computes A strip pm >> 1 x B strip pn + 4 (pm & 1), 60 output tiles of 64 x 64 each
//                                <- gemm_cuda.cu 146 blockIdx; 145 threadIdx
//   grid -> cores              aie::program_id(0 / 1) names the core; the core loops over its own tiles
//                                <- gemm_cuda.cu 284 launch; 146 blockIdx
//   K staging                  aie::load_buffer of a 64 x 128-element block per K chunk (20 chunks), the partial sums held in core memory across chunks
//                                <- gemm_cuda.cu 143-144 __shared__; 159 A loads; 164 B loads; 169-172,180-183 shared stores; 219,228 __syncthreads
//   overlap of load and compute {.depth = 2}: ping-pong buffers, the DMA fills one while the core computes the other
//                                <- gemm_cuda.cu 217,223 load calls; 218,227 shared store calls; 219,228 __syncthreads
//   compute                    aie::mmul<8, 8, 8, int8, int8> (one mac_8x8_8x8 = 512 MAC per cycle) in a 2 x 2 accumulator block, two blocks interleaved (8 accumulator registers)
//                                <- gemm_cuda.cu 213 dp4a; 193,203 shared fragment reads
//   operand layout             the host packs A and B once into mmul operand order (8 x 8 blocks), outside the launches
//                                <- gemm_cuda.cu 169-172,180-183 shared stores; 193,203 shared fragment reads
//   bank conflicts             {.parts = 2}: each chunk in two row parts placed in different memory banks; the two cores reading a shared block walk its parts in opposite order
//                                <- gemm_cuda.cu 143-144 __shared__; 169-172,180-183 shared stores; 193,203 shared fragment reads
//   operand reuse              {.share = aie::share::neighbor}: one stream per operand strip, hosted in one core and read by its two neighbours; A through a MemTile FIFO ring of 10 buffers {.stage = memtile_ring, .ring = 10}; B held in the MemTiles across launches {.stage = memtile, .keep = true}
//                                <- gemm_cuda.cu 146 blockIdx; 159 A loads; 164 B loads
//   launch                     #pragma persistent_kernel + control-packet configuration: the kernel stays loaded, a launch releases a go lock
//                                <- gemm_cuda.cu 284 launch; 140 __launch_bounds__
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma control_plan_op_control_packet
#pragma control_packet_mode(aot)
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
// the kernel stays loaded; a launch releases a go lock <- gemm_cuda.cu 284 launch
#pragma persistent_kernel
#define GP_M 7680
#define GP_N 512
#define GP_K 2560
// the element type of the matrix instruction <- gemm_cuda.cu 213 dp4a
#define GP_DTYPE 1 /* int8 */
#define GP_HW_ROWS 4
#define GP_HW_COLS 4
#define GP_LAYOUT 1
// A's MemTile ring: the reuse of A the GPU's cache served <- gemm_cuda.cu 159 A loads
#define GP_RING 10
// B held in the MemTiles: the reuse of B the GPU's cache served <- gemm_cuda.cu 164 B loads
#define GP_KEEP true
// bank-split chunks: the shared-memory padding <- gemm_cuda.cu 143-144 __shared__; 169-172,180-183 shared stores
#define GP_PARTS 2
#define GP_LAUNCHES 8
// the kernel (aie::load_buffer / store_buffer blocks with the plan's options), launch and host driver
#include "gemm_plan_body.cc"
```
<!-- /listing -->

and the kernel, from the annotated copy of `gemm_plan_body.cc` written next to it (the int8 branch):

<!-- listing: tutorial/cuda2aie/listings/v4_plan/gemm_plan_body.cc from="// One body for the core" to="// Floating point (gemm_plan_fp.h)" -->
```cpp
// One body for the core and for the compiler's x86 trace: every operand block comes from
// aie::load_buffer, every output tile goes out through aie::store_buffer -- the compiler serves the
// shared ports from the dataflow plan's hosted slots (locks, slot rotation, bank-split parts).
__global__ void gemm_ka(aie::port<input_window_int8 *, aie::IFM, aie::shape<KA_M, KA_K>> a,
                        aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<KA_N, KA_K>> b,
                        aie::port<output_window_int8 *, aie::OFM, aie::shape<KA_M, KA_N * GP_OES>> c) {
// OPTS_A / OPTS_B: .depth = 2 is the double buffer / prefetch <- gemm_cuda.cu 217,223 load calls; 218,227 shared store calls
// .share / .stage / .ring / .keep plan the reuse the GPU's cache served for these loads <- gemm_cuda.cu 146 blockIdx; 159 A loads; 164 B loads
// .parts = 2 splits each chunk over two banks, as the shared-memory padding does <- gemm_cuda.cu 143-144 __shared__; 169-172,180-183 shared stores
// How A and B travel (the dataflow the compiler builds; see the file header).
#if GP_LAYOUT == 2 /* one multicast stream per mesh row (A) / column (B); the axis follows the blocks */
#define OPTS_A                                                                                                         \
    {                                                                                                                  \
        .depth = GP_DEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = GP_RING,         \
        .parts = GP_PARTS, .align = 64                                                                                 \
    }
#if GP_B_RING > 0 || !GP_KEEP
#define OPTS_B                                                                                                         \
    {                                                                                                                  \
        .depth = GP_DEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 2,               \
        .parts = GP_PARTS, .align = 64                                                                                 \
    }
#else
#define OPTS_B                                                                                                         \
    {                                                                                                                  \
        .depth = GP_DEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true,                 \
        .parts = GP_PARTS, .align = 64                                                                                 \
    }
#endif
#else
#define OPTS_A                                                                                                         \
    {                                                                                                                  \
        .depth = GP_DEPTH, .share = aie::share::neighbor, .stage = aie::stage::memtile_ring, .ring = GP_RING,          \
        .parts = GP_PARTS, .align = 64                                                                                 \
    }
#if GP_B_RING > 0 /* B streamed through a MemTile FIFO ring of GP_B_RING buffers per (strip, parity) */
#define OPTS_B                                                                                                         \
    {                                                                                                                  \
        .depth = GP_DEPTH, .share = aie::share::neighbor, .stage = aie::stage::memtile_ring, .ring = GP_B_RING,        \
        .parts = GP_PARTS, .align = 64                                                                                 \
    }
#else
#define OPTS_B                                                                                                         \
    {                                                                                                                  \
        .depth = GP_DEPTH, .share = aie::share::neighbor, .stage = aie::stage::memtile, .keep = GP_KEEP,               \
        .parts = GP_PARTS, .align = 64                                                                                 \
    }
#endif
#endif /* GP_LAYOUT */
// A core's output tiles: (row of A, row of B) of tile t
#if GP_LAYOUT == 1 /* 2 x 8 logical grid on the 4-row mesh: core (pm, pn) computes A strip sa x B strip sb */
#define GP_AROW(t) ((pm >> 1) * (KA_M / 2) + (t) * KA_TM)
#define GP_BROW (pn + GP_HW_COLS * (pm & 1)) * KA_TN
#else /* core (pm, pn): rows pm * M / R .., columns pn * 64 .. */
#define GP_AROW(t) (pm * (KA_M / GP_HW_ROWS) + (t) * KA_TM)
#define GP_BROW (pn * KA_TN)
#endif
// boundary into chunk k: chunk k is taken before chunk k - 1 is given back (blocks 14 / 15 of chunk
// k - 1 run with chunk k's first operands prefetched)
// prefetch: chunk k is taken before chunk k - 1 is released (the barrier) <- gemm_cuda.cu 217,223 load calls; 219,228 __syncthreads
#define GEMM_NEXT_CHUNK(k)                                                                                             \
    {                                                                                                                  \
        const int8_t *nAl, *nAh, *nBl, *nBh;                                                                           \
        auto xa = aie::load_buffer(a, {arow, (k) * KA_KC}, {KA_TM, KA_KC}, OPTS_A);                                    \
        auto xb = aie::load_buffer(b, {brow, (k) * KA_KC}, {KA_TN, KA_KC}, OPTS_B);                                    \
        SH_PARTS(xa, xb, nAl, nAh, nBl, nBh);                                                                          \
        SH_BOUND1(nAl, nBl);                                                                                           \
        aie::release(a);                                                                                               \
        aie::release(b);                                                                                               \
        SH_BOUND2(nAl, nAh, nBl, nBh);                                                                                 \
    }
#if GP_DTYPE == 1
    // the matrix instruction <- gemm_cuda.cu 213 dp4a
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> KaMM4; // one mac_8x8_8x8: 512 int8 MAC / cycle
    // the core's place replaces the block / thread index <- gemm_cuda.cu 146 blockIdx; 145 threadIdx
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    const int brow = GP_BROW;
#if GP_LAYOUT == 1
    // The two cores reading one block walk its two parts in opposite order (different memory banks).
    const int pa = pm & 1, pb = pm >> 1, swz = (pa << 3) ^ (pb << 1);
#else
    const int pa = 0, pb = 0, swz = 0; // each core has its own copy
#endif
    alignas(8192) static int32_t acc[KA_TM * KA_TN];
    int32_t *__restrict ae = acc, *__restrict ao = acc + 2048;
    int arow = 0;
    // A: shared with the neighbour core, staged through a MemTile FIFO ring of 10 buffers.
    // B: shared likewise, kept in a MemTile across launches (weight-resident).
    // register blocking: 8 accumulators, each loaded operand feeds several MACs <- gemm_cuda.cu 213 dp4a
    KaMM4 X0, X1, X2, X3, Y0, Y1, Y2, Y3;
    int32_t *cur, *nxt;
    const int8_t *aY, *aX, *bY, *bYo, *bX, *bXo;
    int dA;
    // the GPU's waves of blocks become this loop over the core's tiles <- gemm_cuda.cu 284 launch
    for (int t = 0; t < SH_TILES; t++) {
        arow = GP_AROW(t);
        // the output tile the stores of C go to <- gemm_cuda.cu 245 C stores
        int8_t *__restrict y = aie::store_buffer(c, {arow, brow}, {KA_TM, KA_TN}, {.align = 64});
        const int8_t *Al, *Ah, *Bl, *Bh;
        {
            // staging of A: global loads + shared-memory stores + arrays <- gemm_cuda.cu 159 A loads; 169-172,180-183 shared stores; 143-144 __shared__
            auto xa = aie::load_buffer(a, {arow, 0}, {KA_TM, KA_KC}, OPTS_A);
            // staging of B <- gemm_cuda.cu 164 B loads
            auto xb = aie::load_buffer(b, {brow, 0}, {KA_TN, KA_KC}, OPTS_B);
            SH_PARTS(xa, xb, Al, Ah, Bl, Bh);
        }
        // the fragments the lanes read from shared memory <- gemm_cuda.cu 193,203 shared fragment reads
        aie::vector<int8_t, 64> va0 = aie::load_v<64>(Al), va1 = aie::load_v<64>(Al + K4_H);
        aie::vector<int8_t, 64> vb0 = aie::load_v<64>(Bl), vb1 = aie::load_v<64>(Bl + K4_H);
        aie::vector<int8_t, 64> wa0 = aie::load_v<64>(Al + 64), wa1 = aie::load_v<64>(Al + K4_H + 64);
        aie::vector<int8_t, 64> wb0 = aie::load_v<64>(Bl + 64), wb1 = aie::load_v<64>(Bl + K4_H + 64);
        SH_RESET(Al, Ah, Bl, Bh);
        K4_LDZ(X, ae);
        K4_LDZ(Y, ae + 256);
        K4_BLK(X, Al, Bl, Al, Bl + 2048);
        SH_INNER_W(K4_STI, K4_LDZ); // chunk 0: accumulators start from zero
        // the next chunk is prefetched before this one is consumed <- gemm_cuda.cu 217,223 load calls
        GEMM_NEXT_CHUNK(1);
        // the K loop <- gemm_cuda.cu 219,228 __syncthreads
        for (int j = 1; j < SH_NK - 1; j++) {
            SH_INNER_W(K4_STI, K4_LD);
            GEMM_NEXT_CHUNK(j + 1);
        }
        // the epilogue: the low byte of each sum into the output tile <- gemm_cuda.cu 245 C stores
        SH_INNER_W(K4_OUT, K4_LD); // last chunk: blocks go straight to the int8 output tile
        K4_OUT(cur, X, 14);
        K4_BLK(Y, aY, bY, aY, bY);
        // the barrier that hands the last chunk back <- gemm_cuda.cu 219,228 __syncthreads
        aie::release(a);
        aie::release(b);
        K4_OUT(cur + 256, Y, 15);
        // the stores of C: the tile goes out by DMA <- gemm_cuda.cu 245 C stores
        aie::commit(c);
    }
#else
    // Floating point (gemm_plan_fp.h): same ports, chunks and dataflow as int8 (KA_KC bytes = GP_KCE elements)
```
<!-- /listing -->

## 3.4 The naive kernel at the `scalar` level

<!-- listing: example/cuda2aie/cuda/gemm_cuda.cu from="__global__ void gemm_v0" to="}" numbered -->
```cuda
49  __global__ void gemm_v0(const int8_t *A, const int8_t *B, int8_t *C, int M, int N, int K) {
50      const int j = blockIdx.x * blockDim.x + threadIdx.x; // column of C (row of B)
51      const int i = blockIdx.y * blockDim.y + threadIdx.y; // row of C
52      if (i >= M || j >= N)
53          return;
54      int acc = 0;
55      for (int k = 0; k < K; k++)
56          acc += (int)A[(size_t)i * K + k] * (int)B[(size_t)j * K + k];
57      C[(size_t)i * N + j] = (int8_t)acc;
58  }
```
<!-- /listing -->

<!-- listing: tutorial/cuda2aie/listings/v0_scalar/c2a_scalar.cc from="__global__ void c2a_scalar" to="}" -->
```cpp
__global__ void c2a_scalar(aie::port<input_window_int8 *, aie::IFM, aie::shape<KA_M, KA_K>> a,
                       aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<KA_N, KA_K>> b,
                       aie::port<output_window_int8 *, aie::OFM, aie::shape<KA_M, KA_N>> c) {
    // the source's sizes (the whole GEMM), for statements that name them
    const int M = KA_M, N = KA_N * H2A_NL, K = KA_K;
    (void)M;
    (void)N;
    (void)K;
    // the core's place replaces the block / thread index <- gemm_cuda.cu 50-51 blockIdx; 50-51 threadIdx
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    static int32_t part[KA_TM * KA_TN]; // partial sums across K chunks
    for (int s = 0; s < KA_R; s++) {
        const int i0 = (pm * KA_R + s) * KA_TM, j0 = pn * KA_TN;
        // the output block the stores of C go to <- gemm_cuda.cu 57 C stores
        int8_t *y = (int8_t *)aie::store_buffer(c, {i0, j0}, {KA_TM, KA_TN});
        for (int kc = 0; kc < KA_NK; kc++) {
            const int k0 = kc * KA_KC;
            // the loads of A, staged as a DMA block <- gemm_cuda.cu 56 A loads
            const int8_t *xa = (const int8_t *)aie::load_buffer(a, {i0, k0}, {KA_TM, KA_KC}, {.depth = 2});
            // the loads of B, staged as a DMA block <- gemm_cuda.cu 56 B loads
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
#undef A_BLK
#undef B_BLK
#undef C_BLK
            aie::release(a);
            aie::release(b);
        }
        aie::commit(c);
    }
}
```
<!-- /listing -->

## 3.5 Tensor cores: the wmma kernel (`gemm_wm<__half, __half>`, plan level, 2 x 2 mesh)

`example/cuda2aie/cuda/gemm_cuda_fp.cu`'s wmma kernel: shared-memory staging, `load_matrix_sync` /
`mma_sync` on 16 x 16 x 16 fp16 tiles with fp32 accumulators, and an epilogue that goes through shared memory
(`store_matrix_sync` into `Cs`, then each lane converts and stores its elements).

<!-- listing: example/cuda2aie/cuda/gemm_cuda_fp.cu from="template <class T, class TO>" to="}" numbered -->
```cuda
127  template <class T, class TO>
128  __global__ void __launch_bounds__(256) gemm_sg(const T *A, const T *B, TO *C, int M, int N, int K) {
129      __shared__ __align__(16) float As[2][SG_BK][SG_LD];
130      __shared__ __align__(16) float Bs[2][SG_BK][SG_LD];
131      const int t = threadIdx.x, tx = t % 16, ty = t / 16, lr = t / 2, lk = 4 * (t % 2);
132      const int i0 = blockIdx.y * SG_BM, j0 = blockIdx.x * SG_BM;
133      float acc[8][8];
134  #pragma unroll
135      for (int p = 0; p < 8; p++)
136  #pragma unroll
137          for (int q = 0; q < 8; q++)
138              acc[p][q] = 0.0f;
139      float ra[4], rb[4];
140      auto fetch = [&](int k0) {
141          load4(A + (size_t)(i0 + lr) * K + k0 + lk, ra);
142          load4(B + (size_t)(j0 + lr) * K + k0 + lk, rb);
143      };
144      auto stash = [&](int buf) {
145  #pragma unroll
146          for (int q = 0; q < 4; q++) {
147              As[buf][lk + q][lr] = ra[q];
148              Bs[buf][lk + q][lr] = rb[q];
149          }
150      };
151      const int nk = K / SG_BK;
152      fetch(0);
153      stash(0);
154      __syncthreads();
155      for (int kc = 0; kc < nk; kc++) {
156          const int cur = kc % 2;
157          if (kc + 1 < nk)
158              fetch((kc + 1) * SG_BK);
159  #pragma unroll
160          for (int k = 0; k < SG_BK; k++) {
161              float a[8], b[8];
162              const float4 a0 = *(const float4 *)&As[cur][k][ty * 4], a1 = *(const float4 *)&As[cur][k][64 + ty * 4];
163              const float4 b0 = *(const float4 *)&Bs[cur][k][tx * 4], b1 = *(const float4 *)&Bs[cur][k][64 + tx * 4];
164              a[0] = a0.x, a[1] = a0.y, a[2] = a0.z, a[3] = a0.w, a[4] = a1.x, a[5] = a1.y, a[6] = a1.z, a[7] = a1.w;
165              b[0] = b0.x, b[1] = b0.y, b[2] = b0.z, b[3] = b0.w, b[4] = b1.x, b[5] = b1.y, b[6] = b1.z, b[7] = b1.w;
166  #pragma unroll
167              for (int p = 0; p < 8; p++)
168  #pragma unroll
169                  for (int q = 0; q < 8; q++)
170                      acc[p][q] += a[p] * b[q];
171          }
172          if (kc + 1 < nk)
173              stash(cur ^ 1);
174          __syncthreads();
175      }
176  #pragma unroll
177      for (int p = 0; p < 8; p++) {
178          const int row = i0 + (p < 4 ? ty * 4 + p : 64 + ty * 4 + p - 4);
179  #pragma unroll
180          for (int q = 0; q < 8; q++)
181              put(C + (size_t)row * N + j0 + (q < 4 ? tx * 4 + q : 64 + tx * 4 + q - 4), acc[p][q]);
182      }
183  }
```
<!-- /listing -->

The floating point branch of the plan kernel (`--mesh 2x2`, the broadcast layout), annotated:

<!-- listing: tutorial/cuda2aie/listings/wm_fp16_plan/gemm_plan_body.cc from="    // Floating point (gemm_plan_fp.h)" to="aie::commit(c);" -->
```cpp
    // Floating point (gemm_plan_fp.h): same ports, chunks and dataflow as int8 (KA_KC bytes = GP_KCE elements)
    // fp32 -> bf16 / fp16 rounds by the core's rounding mode, which starts as floor: round to nearest even, as
    // the reference does (gplan_ref.h; floor is one ulp off on half the outputs)
    aie::set_rounding(aie::rounding_mode::conv_even);
    // the core's place replaces the block / thread index <- gemm_cuda_fp.cu 201 blockIdx; 200 threadIdx
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    const int brow = GP_BROW;
#if GP_OES == 4
    // C is fp32: the partial sums live in the output tile itself (held for the whole tile)
#elif defined(AIEHLC_PLAN_ACC)
    // The fp32 partial sums across the K chunks. When they do not fit next to the core's windows the dataflow
    // plan holds them in the memory it owns (AIEHLC_PLAN_ACC, one chunk slot per channel instead of two; build
    // log "[DataflowPlan] core memory: ..."); otherwise -- and in the x86 trace -- a static.
    float *const facc = (float *)AIEHLC_PLAN_ACC;
#else
    alignas(8192) static float facc[KA_TM * KA_TN];
#endif
#if GP_PARTS == 2
#define BF_PART(x, i) ((const GpIn *)(x).part(i))
#else
#define BF_PART(x, i) ((const GpIn *)(x) + (i) * (KA_TM / 2 * GP_KCE))
#endif
    // the GPU's waves of blocks become this loop over the core's tiles <- gemm_cuda_fp.cu 278 launch
    for (int t = 0; t < SH_TILES; t++) {
        const int arow = GP_AROW(t);
        // the output tile the stores of C go to <- gemm_cuda_fp.cu 124 C stores; 229,233 shared-memory epilogue
        int8_t *__restrict yb =
            (int8_t *)aie::store_buffer(c, {arow, brow * GP_OES}, {KA_TM, KA_TN * GP_OES}, {.align = 64});
#if GP_OES == 4
        float *const F = (float *)yb;
#else
        float *const F = facc;
#endif
        // the K loop <- gemm_cuda_fp.cu 212,224 __syncthreads
        for (int k = 0; k < SH_NK; k++) {
            // staging of A: global loads + shared-memory stores + arrays <- gemm_cuda_fp.cu 209 A loads; 209-210 shared stores; 197-199 __shared__
            auto xa = aie::load_buffer(a, {arow, k * KA_KC}, {KA_TM, KA_KC}, OPTS_A);
            // staging of B <- gemm_cuda_fp.cu 210 B loads
            auto xb = aie::load_buffer(b, {brow, k * KA_KC}, {KA_TN, KA_KC}, OPTS_B);
            const GpIn *a0p = BF_PART(xa, 0), *a1p = BF_PART(xa, 1);
            const GpIn *b0p = BF_PART(xb, 0), *b1p = BF_PART(xb, 1);
            // the matrix instruction on the fragments <- gemm_cuda_fp.cu 222 wmma_16x16x16f16; 217,219 shared fragment reads
            gp_fp_chunk(F, yb, a0p, a1p, b0p, b1p, k); // gemm_plan_fp.h
            // the barrier that hands the chunk back <- gemm_cuda_fp.cu 212,224 __syncthreads
            aie::release(a);
            aie::release(b);
        }
        // the stores of C: the tile goes out by DMA <- gemm_cuda_fp.cu 124 C stores; 229,233 shared-memory epilogue
        aie::commit(c);
```
<!-- /listing -->

## 3.6 Every source line and what became of it

| `gemm_cuda.cu` line | source | `vector` target | `plan` target |
|---|---|---|---|
| 140 | `__launch_bounds__(256)` | -- (one kernel per core) | -- |
| 137, 142-144 | `DP_PAD`, `__shared__ int As[STAGES][K4][AROW]` | the `load_buffer` block in core memory | the block + `.parts = 2` (bank split) |
| 145-146 | `threadIdx`, `blockIdx` arithmetic | `aie::program_id(0 / 1)` | same |
| 159, 164 | `int4` global loads of A / B | `aie::load_buffer(a / b, ...)` per K chunk | same, from a shared stream (`.share`, `.stage`) |
| 169-172, 180-183 | k4-major transposing stores into shared memory | the host pack into mmul order | same |
| 217-218, 223, 227 | prologue fetch / stash, prefetch of chunk k + 1, stash into the other buffer | `.depth = 2` | `.depth = 2` + `GEMM_NEXT_CHUNK` |
| 219, 228 | `__syncthreads()` | `aie::release(a / b)` (locks) | same |
| 193, 203 | 128-bit shared reads of operands | `aie::load_v<64>` of the packed block | same |
| 213 | `acc[p][q] = __dp4a(a[p], b[q], acc[p][q])` | `aie::mmul<8, 8, 8, int8, int8>`, 2 x 2 accumulators | 8 accumulators |
| 149-154 | `int acc[TM][8]` held across the K loop | partial sums in core memory between chunks | same |
| 245 | `*(char4 *)(C + ...) = v` (low bytes) | `to_vector<int8_t>(0)` into `aie::store_buffer`, `aie::commit` | same |
| 284 | `gemm_dp<128, 2><<<dim3(N / 128, M / 128), dim3(256)>>>(...)` | the loop over the core's tiles; `<<<mesh>>>` | + `#pragma persistent_kernel` |

Measured on palmyra-14, `GOLDEN PASS`, `out_crc` `fac2dd74` = the GPU's: the annotated `plan` program of 3.3,
built from these listings' generator on 2026-12-01, **87.14 %** of the AIE peak (1.410 ms median; chapter 2's
run of the same knobs: 87.06 %); the wmma kernel -> `plan` 2 x 2 25.3 % (chapter 2).
