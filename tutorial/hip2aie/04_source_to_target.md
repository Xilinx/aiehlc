# 4. One kernel with every optimization: the HIP source and the AIE code it becomes

Chapters 1-3 explain the translation in tables. This chapter shows it on whole files: one HIP kernel that uses
every optimization hip2aie knows, and -- unabridged -- the AIE programs hip2aie writes for it. Every comment
in the generated code that ends in `<- gemm_hip.cpp <lines> <role>` names the HIP lines that construct stands
for, so you can read the two listings side by side. [Chapter 5](05_primitives.md) then takes the primitives
one at a time.

Nothing below is written by hand: the code blocks are copied from `tutorial/hip2aie/listings/`, which
`tutorial/hip2aie/make_listings.py` fills by running the translator on the example (x86 only, no GPU and no
board needed):

```bash
python3 tutorial/hip2aie/make_listings.py          # translate, copy into listings/, refresh these code blocks
python3 tutorial/hip2aie/make_listings.py --check  # are the chapters in sync with the listings?
```

## 4.1 Where the `<-` line numbers come from

They are **not** found by searching the source text. hip2aie runs the kernel on x86 (chapter 1.2), and the
emulation runtime notes the call site of every event:

- every load and store (the `-fsanitize=thread` hooks that record the access also take their return address,
  i.e. the instrumented instruction in your code);
- every `__syncthreads()`, every MFMA / dot instruction, every warp shuffle (the runtime function the primitive
  maps to takes its caller's address).

At the end of the run the addresses are turned into `file:line` with `llvm-symbolizer`, **inline frames
included**, so an access inside a helper (`gload`, `mfma_chunk`) lands on the helper's line *and* on the line
that called it. `provenance.py` groups the lines by role -- "global loads of A", "stores into LDS",
"barriers", "the matrix instruction", "where the loads are issued" -- and each AIE construct cites the roles
it replaces. Only declarations, which execute nothing (`__shared__` arrays, `__launch_bounds__`, the
`blockIdx` arithmetic), are located in the text of the kernel; the report marks them `in the text`.

The access width printed in the report (`16-byte accesses in the x86 trace`) is what the x86 build did; it is
shown, never used as a fact (a compiler may split a vector copy).

## 4.2 The source: `gemm_mf<128, 128, 64, 2>` (v4 of the ladder)

The templated MFMA kernel of `example/hip2aie/hip/gemm_hip.cpp` with `STAGES = 2` is the one version that has
all of the ladder's optimizations at once (chapter 2: on the MI210 it is *not* the fastest -- the second LDS
buffer costs occupancy -- which is exactly why it is the interesting one to translate):

| optimization | lines |
|---|---|
| block -> output tile (`blockIdx`), threads / waves split the tile (`threadIdx`) | 186-187 |
| `__shared__` staging buffers, two of them (`STAGES`), rows padded by `MF_PAD` = 16 B | 133, 178, 184-185 |
| 16-byte vector global loads into registers (`gload`) | 193-204 (the loads: 197, 202) |
| stores of those registers into LDS (`sstore`) | 205-216 (the stores: 209, 214) |
| double buffering + register prefetch: chunk k + 1 is loaded before chunk k is computed and stored after it | 228-241 (`gload` 234, compute 237, `sstore(cur ^ 1)` 239) |
| `__syncthreads()` | 230, 240 |
| LDS fragment reads, 16 B per lane | 145, 148 |
| MFMA `v_mfma_i32_32x32x8i8` with register blocking (`MT x NT` accumulators per wave, each fragment used `NT` / `MT` times) | 150-153, 188-191 |
| epilogue: the int8 cast and the store of C | 163 |
| `__launch_bounds__(256)` | 177 |
| the launch: grid `N / 128 x M / 128`, 256 threads | 285 |

The helpers (the LDS padding constant, the MFMA chunk, the store of C):

<!-- listing: example/hip2aie/hip/gemm_hip.cpp from="#define MF_BK 64" to="}" numbered -->
```cpp
132  #define MF_BK 64
133  #define MF_PAD 16
134  
135  template <int BK>
136  __device__ __forceinline__ void mfma_chunk(const int8_t *__restrict__ as, const int8_t *__restrict__ bs, int lane,
137                                             int32x16 (&acc)[2][2], int MT, int NT) {
138      // as: this wave's first A row in LDS, bs: its first B row (row stride BK + 16); MT x NT tiles of 32 x 32.
139      // Lane half h takes bytes [h BK/2, (h+1) BK/2) of its row = BK/8 MFMA steps of 4 bytes.
140      constexpr int LD = BK + MF_PAD, NV = BK / 32; // 16-B LDS reads per row and lane
141      const int r = lane % 32, h = lane / 32;
142      int32x4 af[2][NV], bf[2][NV];
143      for (int mt = 0; mt < MT; mt++)
144          for (int q = 0; q < NV; q++)
145              af[mt][q] = *(const int32x4 *)(as + (mt * 32 + r) * LD + h * (BK / 2) + 16 * q);
146      for (int nt = 0; nt < NT; nt++)
147          for (int q = 0; q < NV; q++)
148              bf[nt][q] = *(const int32x4 *)(bs + (nt * 32 + r) * LD + h * (BK / 2) + 16 * q);
149      for (int s = 0; s < BK / 8; s++)
150          for (int mt = 0; mt < MT; mt++)
151              for (int nt = 0; nt < NT; nt++)
152                  acc[mt][nt] = __builtin_amdgcn_mfma_i32_32x32x8i8(af[mt][s / 4][s % 4], bf[nt][s / 4][s % 4],
153                                                                    acc[mt][nt], 0, 0, 0);
154  }
```
<!-- /listing -->

<!-- listing: example/hip2aie/hip/gemm_hip.cpp from="__device__ __forceinline__ void mfma_store" to="}" numbered -->
```cpp
156  __device__ __forceinline__ void mfma_store(int8_t *C, int N, int row0, int col0, int lane, int32x16 (&acc)[2][2],
157                                             int MT, int NT) {
158      const int c = lane % 32, h = lane / 32;
159      for (int mt = 0; mt < MT; mt++)
160          for (int nt = 0; nt < NT; nt++)
161              for (int v = 0; v < 16; v++) {
162                  const int row = row0 + mt * 32 + 8 * (v / 4) + 4 * h + v % 4;
163                  C[(size_t)row * N + col0 + nt * 32 + c] = (int8_t)acc[mt][nt][v];
164              }
165  }
```
<!-- /listing -->

The kernel:

<!-- listing: example/hip2aie/hip/gemm_hip.cpp from="template <int BM, int BN, int BK, int STAGES>" to="}" numbered -->
```cpp
176  template <int BM, int BN, int BK, int STAGES>
177  __global__ void __launch_bounds__(256) gemm_mf(const int8_t *A, const int8_t *B, int8_t *C, int M, int N, int K) {
178      constexpr int MT = BM / 64, NT = BN / 64, LD = BK + MF_PAD;
179      constexpr int CPR = BK / 16;                                            // 16-B pieces per row
180      constexpr int LA = (BM * CPR + 255) / 256, LB = (BN * CPR + 255) / 256; // per thread
181      // A guard only where 256 threads do not split the pieces evenly: a runtime `if` around every load makes
182      // the compiler wait for each load before the next (s_waitcnt vmcnt(0) per branch) -- the prefetch dies.
183      constexpr bool GA = BM * CPR % 256 != 0, GB = BN * CPR % 256 != 0;
184      __shared__ __attribute__((aligned(16))) int8_t As[STAGES][BM * LD];
185      __shared__ __attribute__((aligned(16))) int8_t Bs[STAGES][BN * LD];
186      const int t = threadIdx.x, lane = t % 64, w = t / 64, wm = w / 2, wn = w % 2;
187      const int i0 = blockIdx.y * BM, j0 = blockIdx.x * BN;
188      int32x16 acc[2][2];
189      for (int a = 0; a < MT; a++)
190          for (int b = 0; b < NT; b++)
191              acc[a][b] = (int32x16){0};
192      int32x4 ra[LA], rb[LB];
193      auto gload = [&](int k0) {
194          for (int q = 0; q < LA; q++) {
195              const int e = t + 256 * q, r = e / CPR, c = (e % CPR) * 16;
196              if (!GA || e < BM * CPR)
197                  ra[q] = *(const int32x4 *)(A + (size_t)(i0 + r) * K + k0 + c);
198          }
199          for (int q = 0; q < LB; q++) {
200              const int e = t + 256 * q, r = e / CPR, c = (e % CPR) * 16;
201              if (!GB || e < BN * CPR)
202                  rb[q] = *(const int32x4 *)(B + (size_t)(j0 + r) * K + k0 + c);
203          }
204      };
205      auto sstore = [&](int buf) {
206          for (int q = 0; q < LA; q++) {
207              const int e = t + 256 * q, r = e / CPR, c = (e % CPR) * 16;
208              if (!GA || e < BM * CPR)
209                  *(int32x4 *)(As[buf] + r * LD + c) = ra[q];
210          }
211          for (int q = 0; q < LB; q++) {
212              const int e = t + 256 * q, r = e / CPR, c = (e % CPR) * 16;
213              if (!GB || e < BN * CPR)
214                  *(int32x4 *)(Bs[buf] + r * LD + c) = rb[q];
215          }
216      };
217      const int nk = K / BK;
218      const int8_t *wa = nullptr, *wb = nullptr;
219      if (STAGES == 1) {
220          for (int kc = 0; kc < nk; kc++) {
221              gload(kc * BK);
222              sstore(0);
223              __syncthreads();
224              mfma_chunk<BK>(As[0] + wm * (BM / 2) * LD, Bs[0] + wn * (BN / 2) * LD, lane, acc, MT, NT);
225              __syncthreads();
226          }
227      } else {
228          gload(0);
229          sstore(0);
230          __syncthreads();
231          for (int kc = 0; kc < nk; kc++) {
232              const int cur = kc & 1;
233              if (kc + 1 < nk)
234                  gload((kc + 1) * BK);
235              wa = As[cur] + wm * (BM / 2) * LD;
236              wb = Bs[cur] + wn * (BN / 2) * LD;
237              mfma_chunk<BK>(wa, wb, lane, acc, MT, NT);
238              if (kc + 1 < nk)
239                  sstore(cur ^ 1);
240              __syncthreads();
241          }
242      }
243      mfma_store(C, N, i0 + wm * (BM / 2), j0 + wn * (BN / 2), lane, acc, MT, NT);
244  }
```
<!-- /listing -->

The launch the trace runs (`--kernel 'gemm_mf<128, 128, 64, 2>'` picks it by its callee):

<!-- listing: example/hip2aie/hip/gemm_hip.cpp from="    case 4:" to="break;" numbered -->
```cpp
284      case 4:
285          hipLaunchKernelGGL((gemm_mf<128, 128, 64, 2>), dim3(N / 128, M / 128), dim3(256), 0, 0, A, B, C, M, N, K);
286          break;
```
<!-- /listing -->

## 4.3 The target, level `vector`: one kernel per core, `aie::mmul`, generic dataflow

```bash
cd src && python3 -m frontend.hip2aie translate ../example/hip2aie/hip/gemm_hip.cpp \
    --kernel 'gemm_mf<128, 128, 64, 2>' --dim M=7680 --dim N=512 --dim K=2560 --level vector -o /tmp/v4_vector
```

The file header lists every decision with the lines it comes from (the reasons are in
[the report](listings/v4_vector/hip2aie_report.md)); the kernel follows. Read it against the table of 4.2: the
`blockIdx` arithmetic (187) became `aie::program_id`; the grid (285) became the loop over the core's 30 tiles;
`gload` + `sstore` + the `__shared__` arrays (197 / 209 / 184) became one `aie::load_buffer` per operand and
K chunk; the two LDS buffers and the prefetch (234 / 239) became `.depth = 2`; `__syncthreads()` (230, 240)
became `aie::release`; the MFMA with its accumulator block (152) became `aie::mmul<8, 8, 8>` in a 2 x 2 block;
the lanes' fragment reads (145, 148) became a host pack into mmul order plus `aie::load_v`; the cast and store
of C (163) became `to_vector<int8_t>` into the output block and `aie::commit`.

<!-- listing: tutorial/hip2aie/listings/v4_vector/h2a_vector.cc from="// GENERATED by" to="}" -->
```cpp
// GENERATED by hip2aie (src/frontend/hip2aie) from gemm_hip.cpp:285 (gemm_mf<128, 128, 64, 2>) -- level `vector`.
// C[7680 x 512] = A[7680 x 2560] . B[512 x 2560]^T, int8 (int32 accumulation, low byte out), mesh 4 x 4.
// The decisions (why: hip2aie_report.md next to this file):
//   operation                  the same contraction: int8 operands, int32 accumulation, int8 out
//                                <- gemm_hip.cpp 197 A loads; 202 B loads; 152 mfma_32x32x8i8; 163 C stores
//   layouts                    A [M][K] and B [N][K] ports (K contiguous)
//                                <- gemm_hip.cpp 197 A loads; 202 B loads; 163 C stores
//   work division              core (pm, pn): mesh row pm owns 30 64-row tiles, column pn one 64-column tile; 2 launch(es) of 256 columns cover N = 512
//                                <- gemm_hip.cpp 187 blockIdx; 186 threadIdx
//   grid -> cores              aie::program_id(0 / 1) names the core; the core loops over its own tiles
//                                <- gemm_hip.cpp 285 launch; 187 blockIdx
//   K staging                  aie::load_buffer of a 64 x 64-element block per K chunk (40 chunks), the partial sums held in core memory across chunks
//                                <- gemm_hip.cpp 184-185 __shared__; 197 A loads; 202 B loads; 209,214 LDS stores; 230,240 __syncthreads
//   overlap of load and compute {.depth = 2}: ping-pong buffers, the DMA fills one while the core computes the other
//                                <- gemm_hip.cpp 228,234 load calls; 229,239 LDS store calls; 230,240 __syncthreads
//   compute                    aie::mmul<8, 8, 8, int8, int8> (one mac_8x8_8x8 = 512 MAC per cycle) in a 2 x 2 accumulator block
//                                <- gemm_hip.cpp 152 mfma_32x32x8i8; 237 K-loop body; 145,148 LDS fragment reads
//   operand layout             the host packs A and B once into mmul operand order (8 x 8 blocks), outside the launches
//                                <- gemm_hip.cpp 209,214 LDS stores; 145,148 LDS fragment reads
//   operand reuse              none planned: each core's blocks come from DDR through its own DMA (the generic path)
//                                <- gemm_hip.cpp 187 blockIdx; 197 A loads; 202 B loads
//   launch                     control-packet ELF load + launch knobs (pragmas); the kernel is reloaded per launch
//                                <- gemm_hip.cpp 285 launch; 177 __launch_bounds__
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

__global__ void h2a_vector(aie::port<input_window_int8 *, aie::IFM, aie::shape<KA_M, KA_K>> a,
                       aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<KA_N, KA_K>> b,
                       aie::port<output_window_int8 *, aie::OFM, aie::shape<KA_M, KA_N>> c) {
    // the core's place replaces the block index <- gemm_hip.cpp 187 blockIdx; 186 threadIdx
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    const int kb = KA_KC / 8, nk = KA_K / KA_KC, nti = KA_TN / 8;
    // partial sums in core memory replace the accumulator registers held across the K loop <- gemm_hip.cpp 237 K-loop body
    alignas(64) static int32_t acc[KA_TM * KA_TN];
    // the matrix instruction <- gemm_hip.cpp 152 mfma_32x32x8i8
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM; // MFMA's counterpart: one mac_8x8_8x8, 512 MAC / cycle
    // the GPU's waves of blocks become this loop over the core's own tiles <- gemm_hip.cpp 285 launch
    for (int s = 0; s < KA_R; s++) {
        // the output tile (sent by aie::commit below) <- gemm_hip.cpp 163 C stores
        int8_t *y = aie::store_buffer(c, {(pm * KA_R + s) * KA_TM, pn * KA_TN}, {KA_TM, KA_TN}, {.align = 64});
        // the K loop over staged chunks <- gemm_hip.cpp 237 K-loop body; 230,240 __syncthreads
        for (int j = 0; j < nk; j++) {
            // staging: global loads + shared-memory stores + the shared arrays become one DMA block <- gemm_hip.cpp 197 A loads; 209,214 LDS stores; 184-185 __shared__
            // .depth = 2 (ping-pong) carries the double buffer / prefetch <- gemm_hip.cpp 228,234 load calls; 229,239 LDS store calls
            const int8_t *x = aie::load_buffer(a, {(pm * KA_R + s) * KA_TM, j * KA_KC}, {KA_TM, KA_KC},
                                               {.depth = 2, .align = 64});
            // B's staging <- gemm_hip.cpp 202 B loads
            const int8_t *w = aie::load_buffer(b, {pn * KA_TN, j * KA_KC}, {KA_TN, KA_KC}, {.depth = 2, .align = 64});
            // 2 x 2 accumulator block (the MFMA register block's counterpart); partial sums in core memory
            // register blocking: each loaded operand feeds several matrix instructions <- gemm_hip.cpp 152 mfma_32x32x8i8
            // the operand fragments the lanes read from shared memory: aie::load_v of host-packed blocks <- gemm_hip.cpp 145,148 LDS fragment reads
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
                    // the epilogue: the low byte of each sum <- gemm_hip.cpp 163 C stores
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
            // the barrier that hands a staged buffer back for refilling <- gemm_hip.cpp 230,240 __syncthreads
            aie::release(a);
            aie::release(b);
        }
        // the stores of C: the tile goes out by DMA <- gemm_hip.cpp 163 C stores
        aie::commit(c);
    }
}
```
<!-- /listing -->

The host side of the same file: the fragment gathering became a one-time pack, and the launch.

<!-- listing: tutorial/hip2aie/listings/v4_vector/h2a_vector.cc from="static void h2a_vector_run" to="}" -->
```cpp
static void h2a_vector_run(int8_t *A, int8_t *B, int8_t *C) {
    __Runtime_ctrl_high_throughput_enable(1);
    __Runtime_ctrl_pmap_enable(0);
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({2, 6, 0, 6}, 4, 4); // + the control-packet column
    // the launch <- gemm_hip.cpp 285 launch
    h2a_vector<<<mesh>>>(A, B, C);
}
```
<!-- /listing -->

<!-- listing: tutorial/hip2aie/listings/v4_vector/h2a_vector.cc from="int main()" to="}" -->
```cpp
int main() {
    const long M = KA_M, N = (long)KA_N * H2A_NL, K = KA_K;
    printf("=== h2a_vector (hip2aie level vector): C[%ld x %ld] = A[%ld x %ld] . B^T, int8, mesh 4 x 4, %d launch(es) / GEMM ===\n",
           M, N, M, K, H2A_NL);
    int8_t *A = (int8_t *)malloc(M * K), *B = (int8_t *)malloc(N * K);
    gpref_init_i8(A, B, M, N, K);
    // the lanes' fragment gathering from shared memory becomes a one-time host pack <- gemm_hip.cpp 145,148 LDS fragment reads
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
            h2a_vector_run(Ap, Bp[h], out.Ch[h]);
        XTime_GetTime(&t1);
        ms[it] = gp_ms(t0, t1);
        if (it == 0)
            mhz = h2a_aie_clock(2);
    }
    h2a_perf("h2a_vector", ms, H2A_ITERS, (double)M * N * K, mhz, 512.0 * 16);
    for (int h = 0; h < H2A_NL; h++)
        Xil_DCacheInvalidateRange((UINTPTR)out.Ch[h], M * KA_N);
    return h2a_golden(GPREF_INT8, A, B, M, N, K, l1_got, &out) ? 0 : 1;
}
```
<!-- /listing -->

## 4.4 The target, level `plan`: the dataflow plan (the fast one)

```bash
cd src && python3 -m frontend.hip2aie translate ../example/hip2aie/hip/gemm_hip.cpp \
    --kernel 'gemm_mf<128, 128, 64, 2>' --dim M=7680 --dim N=512 --dim K=2560 --level plan -o /tmp/v4_plan
```

At this level the generated program is short: the facts become **knobs** of gemm_plan's kernel
(`example/tileprogram/ccode/gemm_plan/gemm_plan_body.cc`), the one plan kernel every source -- HIP, CUDA, C --
is lowered to, so that equal facts give the same program. The knobs that come from the source carry their
lines:

<!-- listing: tutorial/hip2aie/listings/v4_plan/h2a_plan.cc -->
```cpp
// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// GENERATED by hip2aie (src/frontend/hip2aie) from gemm_hip.cpp:285 (gemm_mf<128, 128, 64, 2>) -- level `plan`.
// C[7680 x 512] = A[7680 x 2560] . B[512 x 2560]^T, int8 (int32 accumulation, low byte out), mesh 4 x 4.
// The decisions (why: hip2aie_report.md next to this file):
//   operation                  the same contraction: int8 operands, int32 accumulation, int8 out
//                                <- gemm_hip.cpp 197 A loads; 202 B loads; 152 mfma_32x32x8i8; 163 C stores
//   mesh                       plan layout 1 (shared 2 x 8)
//   layouts                    A [M][K] and B [N][K] ports (K contiguous)
//                                <- gemm_hip.cpp 197 A loads; 202 B loads; 163 C stores
//   work division              2 x 8 logical grid on the 4 x 4 mesh: core (pm, pn) computes A strip pm >> 1 x B strip pn + 4 (pm & 1), 60 output tiles of 64 x 64 each
//                                <- gemm_hip.cpp 187 blockIdx; 186 threadIdx
//   grid -> cores              aie::program_id(0 / 1) names the core; the core loops over its own tiles
//                                <- gemm_hip.cpp 285 launch; 187 blockIdx
//   K staging                  aie::load_buffer of a 64 x 128-element block per K chunk (20 chunks), the partial sums held in core memory across chunks
//                                <- gemm_hip.cpp 184-185 __shared__; 197 A loads; 202 B loads; 209,214 LDS stores; 230,240 __syncthreads
//   overlap of load and compute {.depth = 2}: ping-pong buffers, the DMA fills one while the core computes the other
//                                <- gemm_hip.cpp 228,234 load calls; 229,239 LDS store calls; 230,240 __syncthreads
//   compute                    aie::mmul<8, 8, 8, int8, int8> (one mac_8x8_8x8 = 512 MAC per cycle) in a 2 x 2 accumulator block, two blocks interleaved (8 accumulator registers)
//                                <- gemm_hip.cpp 152 mfma_32x32x8i8; 237 K-loop body; 145,148 LDS fragment reads
//   operand layout             the host packs A and B once into mmul operand order (8 x 8 blocks), outside the launches
//                                <- gemm_hip.cpp 209,214 LDS stores; 145,148 LDS fragment reads
//   bank conflicts             {.parts = 2}: each chunk in two row parts placed in different memory banks; the two cores reading a shared block walk its parts in opposite order
//                                <- gemm_hip.cpp 184-185 __shared__; 209,214 LDS stores; 145,148 LDS fragment reads
//   operand reuse              {.share = aie::share::neighbor}: one stream per operand strip, hosted in one core and read by its two neighbours; A through a MemTile FIFO ring of 10 buffers {.stage = memtile_ring, .ring = 10}; B held in the MemTiles across launches {.stage = memtile, .keep = true}
//                                <- gemm_hip.cpp 187 blockIdx; 197 A loads; 202 B loads
//   launch                     #pragma persistent_kernel + control-packet configuration: the kernel stays loaded, a launch releases a go lock
//                                <- gemm_hip.cpp 285 launch; 177 __launch_bounds__
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma control_plan_op_control_packet
#pragma control_packet_mode(aot)
#pragma KERNELCONFIGOFFLOAD
#pragma output_tile_major
// the kernel stays loaded; a launch releases a go lock <- gemm_hip.cpp 285 launch
#pragma persistent_kernel
#define GP_M 7680
#define GP_N 512
#define GP_K 2560
// the element type of the matrix instruction <- gemm_hip.cpp 152 mfma_32x32x8i8
#define GP_DTYPE 1 /* int8 */
#define GP_HW_ROWS 4
#define GP_HW_COLS 4
#define GP_LAYOUT 1
// A's MemTile ring: the reuse of A the GPU's cache served <- gemm_hip.cpp 197 A loads
#define GP_RING 10
// B held in the MemTiles: the reuse of B the GPU's cache served <- gemm_hip.cpp 202 B loads
#define GP_KEEP true
// bank-split chunks: the shared-memory padding <- gemm_hip.cpp 184-185 __shared__; 209,214 LDS stores
#define GP_PARTS 2
#define GP_LAUNCHES 8
// the kernel (aie::load_buffer / store_buffer blocks with the plan's options), launch and host driver
#include "gemm_plan_body.cc"
```
<!-- /listing -->

hip2aie writes a copy of `gemm_plan_body.cc` next to it, with the `<-` lines added above each construct of
the branch this program uses (int8). That copy is what aiehlc compiles; here is its kernel. The block options
`OPTS_A` / `OPTS_B` carry four optimizations at once: `.depth = 2` is the double buffer, `.share` / `.stage` /
`.ring` / `.keep` plan the reuse the GPU's L2 cache gave for free (A strip read by 4 blocks, B strip by 60 at
this shape), `.parts = 2` is the LDS padding's counterpart.

<!-- listing: tutorial/hip2aie/listings/v4_plan/gemm_plan_body.cc from="// One body for the core" to="// Floating point (gemm_plan_fp.h)" -->
```cpp
// One body for the core and for the compiler's x86 trace: every operand block comes from
// aie::load_buffer, every output tile goes out through aie::store_buffer -- the compiler serves the
// shared ports from the dataflow plan's hosted slots (locks, slot rotation, bank-split parts).
__global__ void gemm_ka(aie::port<input_window_int8 *, aie::IFM, aie::shape<KA_M, KA_K>> a,
                        aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<KA_N, KA_K>> b,
                        aie::port<output_window_int8 *, aie::OFM, aie::shape<KA_M, KA_N * GP_OES>> c) {
// OPTS_A / OPTS_B: .depth = 2 is the double buffer / prefetch <- gemm_hip.cpp 228,234 load calls; 229,239 LDS store calls
// .share / .stage / .ring / .keep plan the reuse the GPU's cache served for these loads <- gemm_hip.cpp 187 blockIdx; 197 A loads; 202 B loads
// .parts = 2 splits each chunk over two banks, as the shared-memory padding does <- gemm_hip.cpp 184-185 __shared__; 209,214 LDS stores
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
// prefetch: chunk k is taken before chunk k - 1 is released (the barrier) <- gemm_hip.cpp 228,234 load calls; 230,240 __syncthreads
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
    // the matrix instruction <- gemm_hip.cpp 152 mfma_32x32x8i8
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> KaMM4; // one mac_8x8_8x8: 512 int8 MAC / cycle
    // the core's place replaces the block / thread index <- gemm_hip.cpp 187 blockIdx; 186 threadIdx
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    const int brow = GP_BROW;
#if GP_LAYOUT == 1
    // The two cores reading one block walk its two parts in opposite order (different memory banks).
    const int pa = pm & 1, pb = pm >> 1, swz = (pa << 3) ^ (pb << 1);
#else
    const int pa = 0, pb = 0, swz = 0; // each core has its own copy
#endif
    // partial sums across K chunks replace the accumulators held across the K loop <- gemm_hip.cpp 237 K-loop body
    alignas(8192) static int32_t acc[KA_TM * KA_TN];
    int32_t *__restrict ae = acc, *__restrict ao = acc + 2048;
    int arow = 0;
    // A: shared with the neighbour core, staged through a MemTile FIFO ring of 10 buffers.
    // B: shared likewise, kept in a MemTile across launches (weight-resident).
    // register blocking: 8 accumulators, each loaded operand feeds several MACs <- gemm_hip.cpp 152 mfma_32x32x8i8
    KaMM4 X0, X1, X2, X3, Y0, Y1, Y2, Y3;
    int32_t *cur, *nxt;
    const int8_t *aY, *aX, *bY, *bYo, *bX, *bXo;
    int dA;
    // the GPU's waves of blocks become this loop over the core's tiles <- gemm_hip.cpp 285 launch
    for (int t = 0; t < SH_TILES; t++) {
        arow = GP_AROW(t);
        // the output tile the stores of C go to <- gemm_hip.cpp 163 C stores
        int8_t *__restrict y = aie::store_buffer(c, {arow, brow}, {KA_TM, KA_TN}, {.align = 64});
        const int8_t *Al, *Ah, *Bl, *Bh;
        {
            // staging of A: global loads + shared-memory stores + arrays <- gemm_hip.cpp 197 A loads; 209,214 LDS stores; 184-185 __shared__
            auto xa = aie::load_buffer(a, {arow, 0}, {KA_TM, KA_KC}, OPTS_A);
            // staging of B <- gemm_hip.cpp 202 B loads
            auto xb = aie::load_buffer(b, {brow, 0}, {KA_TN, KA_KC}, OPTS_B);
            SH_PARTS(xa, xb, Al, Ah, Bl, Bh);
        }
        // the fragments the lanes read from shared memory <- gemm_hip.cpp 145,148 LDS fragment reads
        aie::vector<int8_t, 64> va0 = aie::load_v<64>(Al), va1 = aie::load_v<64>(Al + K4_H);
        aie::vector<int8_t, 64> vb0 = aie::load_v<64>(Bl), vb1 = aie::load_v<64>(Bl + K4_H);
        aie::vector<int8_t, 64> wa0 = aie::load_v<64>(Al + 64), wa1 = aie::load_v<64>(Al + K4_H + 64);
        aie::vector<int8_t, 64> wb0 = aie::load_v<64>(Bl + 64), wb1 = aie::load_v<64>(Bl + K4_H + 64);
        SH_RESET(Al, Ah, Bl, Bh);
        K4_LDZ(X, ae);
        K4_LDZ(Y, ae + 256);
        K4_BLK(X, Al, Bl, Al, Bl + 2048);
        SH_INNER_W(K4_STI, K4_LDZ); // chunk 0: accumulators start from zero
        // the next chunk is prefetched before this one is consumed <- gemm_hip.cpp 228,234 load calls
        GEMM_NEXT_CHUNK(1);
        // the K loop <- gemm_hip.cpp 237 K-loop body; 230,240 __syncthreads
        for (int j = 1; j < SH_NK - 1; j++) {
            SH_INNER_W(K4_STI, K4_LD);
            GEMM_NEXT_CHUNK(j + 1);
        }
        // the epilogue: the low byte of each sum into the output tile <- gemm_hip.cpp 163 C stores
        SH_INNER_W(K4_OUT, K4_LD); // last chunk: blocks go straight to the int8 output tile
        K4_OUT(cur, X, 14);
        K4_BLK(Y, aY, bY, aY, bY);
        // the barrier that hands the last chunk back <- gemm_hip.cpp 230,240 __syncthreads
        aie::release(a);
        aie::release(b);
        K4_OUT(cur + 256, Y, 15);
        // the stores of C: the tile goes out by DMA <- gemm_hip.cpp 163 C stores
        aie::commit(c);
    }
#else
    // Floating point (gemm_plan_fp.h): same ports, chunks and dataflow as int8 (KA_KC bytes = GP_KCE elements)
```
<!-- /listing -->

(`SH_INNER_W`, `K4_BLK`, `K4_OUT` are the 8-accumulator MAC loop of `gemm_plan_tile.h`; the floating point
branch that follows is the same structure with `gp_fp_chunk`.)

## 4.5 The other way in: a per-output loop (`scalar` level)

When the source has a per-output statement -- the naive HIP kernel, or C loops -- hip2aie can keep the
statements themselves. HIP v0:

<!-- listing: example/hip2aie/hip/gemm_hip.cpp from="__global__ void gemm_v0" to="}" numbered -->
```cpp
47  __global__ void gemm_v0(const int8_t *A, const int8_t *B, int8_t *C, int M, int N, int K) {
48      const int j = blockIdx.x * blockDim.x + threadIdx.x; // column of C (row of B)
49      const int i = blockIdx.y * blockDim.y + threadIdx.y; // row of C
50      if (i >= M || j >= N)
51          return;
52      int acc = 0;
53      for (int k = 0; k < K; k++)
54          acc += (int)A[(size_t)i * K + k] * (int)B[(size_t)j * K + k];
55      C[(size_t)i * N + j] = (int8_t)acc;
56  }
```
<!-- /listing -->

and its kernel at `--level scalar` (the `// source line N` comments mark the kept statements, the `<-`
comments the replaced ones):

<!-- listing: tutorial/hip2aie/listings/v0_scalar/h2a_scalar.cc from="__global__ void h2a_scalar" to="}" -->
```cpp
__global__ void h2a_scalar(aie::port<input_window_int8 *, aie::IFM, aie::shape<KA_M, KA_K>> a,
                       aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<KA_N, KA_K>> b,
                       aie::port<output_window_int8 *, aie::OFM, aie::shape<KA_M, KA_N>> c) {
    // the source's sizes (the whole GEMM), for statements that name them
    const int M = KA_M, N = KA_N * H2A_NL, K = KA_K;
    (void)M;
    (void)N;
    (void)K;
    // the core's place replaces the block / thread index <- gemm_hip.cpp 48-49 blockIdx; 48-49 threadIdx
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    static int32_t part[KA_TM * KA_TN]; // partial sums across K chunks
    for (int s = 0; s < KA_R; s++) {
        const int i0 = (pm * KA_R + s) * KA_TM, j0 = pn * KA_TN;
        // the output block the stores of C go to <- gemm_hip.cpp 55 C stores
        int8_t *y = (int8_t *)aie::store_buffer(c, {i0, j0}, {KA_TM, KA_TN});
        for (int kc = 0; kc < KA_NK; kc++) {
            const int k0 = kc * KA_KC;
            // the loads of A, staged as a DMA block <- gemm_hip.cpp 54 A loads
            const int8_t *xa = (const int8_t *)aie::load_buffer(a, {i0, k0}, {KA_TM, KA_KC}, {.depth = 2});
            // the loads of B, staged as a DMA block <- gemm_hip.cpp 54 B loads
            const int8_t *xb = (const int8_t *)aie::load_buffer(b, {j0, k0}, {KA_TN, KA_KC}, {.depth = 2});
#define A_BLK(i_, k_) xa[((i_) - i0) * KA_KC + ((k_) - k0)]
#define B_BLK(j_, k_) xb[((j_) - j0) * KA_KC + ((k_) - k0)]
#define C_BLK(i_, j_) y[((i_) - i0) * KA_TN + ((j_) - j0)]
            for (int i = i0; i < i0 + KA_TM; i++)
                for (int j = j0; j < j0 + KA_TN; j++) {
                    int acc = 0; // source line 52
                    if (kc)
                        acc = part[(i - i0) * KA_TN + (j - j0)];
                    for (int k = k0; k < k0 + KA_KC; k++)
                        acc += (int)A_BLK(i, k) * (int)B_BLK(j, k); // source line 54
                    part[(i - i0) * KA_TN + (j - j0)] = acc;
                    if (kc == KA_NK - 1)
                        C_BLK(i, j) = (int8_t)acc; // source line 55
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

The same for the C function `gemm_cpu` is in [listings/cpu_scalar/](listings/cpu_scalar/h2a_scalar.cc).

## 4.6 Every source line and what became of it

The report's last table lists, for each role, the line and its text
([v4_plan report](listings/v4_plan/hip2aie_report.md)). Collected over the two targets:

| `gemm_hip.cpp` line | source | `vector` target | `plan` target |
|---|---|---|---|
| 177 | `__launch_bounds__(256)` | -- (one kernel per core: no occupancy to tune) | -- |
| 184-185, 133 | `__shared__ ... As[STAGES][BM * LD]`, `MF_PAD` | the `load_buffer` block in core memory | the block + `.parts = 2` (bank split) |
| 186-187 | `threadIdx`, `blockIdx` arithmetic | `aie::program_id(0 / 1)` | same |
| 197, 202 | 16-byte global loads of A / B | `aie::load_buffer(a / b, ...)` per K chunk | same, from a shared stream (`.share`, `.stage`) |
| 209, 214 | stores into LDS | (part of the same `load_buffer`: the DMA writes core memory) | same |
| 228-229, 234, 239 | prologue load, prefetch of chunk k + 1, store into the other buffer | `.depth = 2` | `.depth = 2` + `GEMM_NEXT_CHUNK` (chunk k + 1 taken before k is released) |
| 230, 240 | `__syncthreads()` | `aie::release(a / b)` (locks) | same |
| 145, 148 | LDS fragment reads | host pack into mmul order + `aie::load_v<64>` | same |
| 152 | `__builtin_amdgcn_mfma_i32_32x32x8i8` | `aie::mmul<8, 8, 8, int8, int8>`, 2 x 2 accumulators | 8 accumulators (`X0..3`, `Y0..3`) |
| 188-191 | `int32x16 acc[2][2]` held across the K loop | partial sums in core memory between chunks | same |
| 163 | `C[...] = (int8_t)acc[mt][nt][v]` | `to_vector<int8_t>(0)` into `aie::store_buffer`, `aie::commit` | same (`K4_OUT`) |
| 285 | `hipLaunchKernelGGL(..., dim3(N / 128, M / 128), dim3(256), ...)` | the loop over the core's tiles; `<<<mesh>>>` | + `#pragma persistent_kernel` |

Both programs, run on palmyra-14 (VEK385_2, 2026-12-01), `GOLDEN PASS` with the MI210's `out_crc`
(`fac2dd74`):

| `gemm_mf<128, 128, 64, 2>` -> | median | best |
|---|---|---|
| `--level vector` (4 x 4, generic dataflow) | 4.993 ms = **24.6 %** of the AIE peak | 24.8 % |
| `--level plan` (4 x 4, dataflow plan) | 1.412 ms = **87.0 %** | 87.25 % |

(On the MI210 this kernel is v4 of the ladder; [chapter 2](02_milestones.md) has every version on both
machines.)
