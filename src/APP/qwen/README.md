<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# qwen — Qwen3.5-9B on VEK385_2 (baremetal A78 + AIE)

A 9B language model answering on one VEK385_2 board, with no OS and no llama.cpp. (VEK385_2 is the board the
scripts call `palmyra`: board options stay `-board palmyra` / `palmyra-N`, the farm names stay `palmyra-14`, `palmyra-22`.) The weight matrices run on
the AIE array as int4 x int8 GEMVs. Everything else runs on one A78 core: embedding, RMSNorm, the Gated
DeltaNet recurrence, attention, MTP speculative decoding and sampling. The whole thing is a C engine linked
with an aiehlc library.

Measured on a farm VEK385_2 (farm board palmyra-14, 2026-11-28, 1 GHz AIE, weights int4 group 64), prompts
en / zh / poem, the tokens identical in every configuration:

| configuration | decode tok/s | one 4096 x 4096 launch |
|---|---|---|
| 4 x 4 mesh, 4 shim columns, default PDI | 8.9 / 8.7 / 7.7 | 0.338 ms, 26.4 GB/s of weights |
| 4 x 8 mesh, 8 shim columns by DRAM channel (DDR zones), 4 KB-interleave PDI | 10.5 / 10.2 / 9.0 | 0.279 ms, 31.9 GB/s |
| the same + a 48 K draft vocabulary ordered on chat text (fewer verify passes) | 11.9 / 10.8 / 10.0 | 0.279 ms |
| the same + y scattered during the next launch + the first draft's second choice as a branch token | 12.8 / 12.7 / 11.2 | 0.285 ms |
| the same + launch groups (up to 4 launches of a matrix per host call, `--launch-group 4`) -- the exact engine, `-D QW_LM_ROWS=0` | 12.95 / 12.9 / 11.3 | 0.276 ms |
| the same + the verify lm_head on the first 96 K rows of the frequency order (not exact) | 13.75 / 13.7 / 12.0 | 0.276 ms |
| the same + near-tie draft acceptance (margin 1.0; the wording differs from greedy) | 14.3 / 13.8 / 13.7 | 0.276 ms |
| **default (`--mesh 4x8`): the same on the board's DEFAULT PDI + a third draft after three fully accepted passes** | **14.7 / 14.2 / 14.7** (exact mode 13.3 / 13.3 / 11.7) | 0.268 ms |
| **`--mesh 4x4`** (16 cores, 4 shim columns, default PDI, the same engine) | **12.1 / 11.8 / 12.1** (exact mode 11.0 / 11.0 / 9.6) | 0.335 ms |

The chat page on the 4 x 8 mesh: 13.9–21.3 tok/s by how predictable the answer is (a count 21.3, a translation
20.8, a list 18.8, code 16.5–17.2, explanations 13.9–14.9).

**Two meshes, one parameter.** `bash src/APP/qwen/board/qwen_deploy.sh --mesh 4x8|4x4 --model $MODEL --work $WORK
--board palmyra-14 --host gomphus12` builds the library for that mesh (its compile parameters: `QG_MR` / `QG_MC`
and, for 4 x 8, the shim columns and DDR zones), converts the weights to that library's layout, loads them and
prints the chat server's command line. The mesh is a property of the library, and the blob follows the library's
plan: each mesh keeps its own library and ~5 GB blob under `$WORK`, the board's DDR holds one of them, and
switching is one more run of the script (~2 minutes when both exist). Both meshes run on the board's default PDI.

| | |
|---|---|
| end to end on the board | ~9 tok/s (prefill 0.75–1.04 s for a 20–27 token prompt); the chat page's test question 12 tok/s |
| per decode step (~180 ms) | AIE ~80 % (verify 477 launches + the drafts), CPU ~20 % on 7 cores |
| AIE GEMM, weights streamed / activations resident, Qwen shapes | 85–87 % of the int8 peak (goal 1, GEMMOP chapter 12) |

The plan, the budget and the log are in [`doc/plan/qwen_palmyra.md`](../../../doc/plan/qwen_palmyra.md).

## Where each op runs: AIE vs APU (A78)

Qwen3.5-9B: 32 decoder layers = 24 Gated DeltaNet (linear attention) + 8 full attention (every 4th layer), hidden
4096, MLP 12288, 248,320-token vocabulary, plus one MTP layer for the drafts. The rule: **every int4 weight matrix
runs on the AIE** (`m->matmul` = `qw_matmul_aie`; only a non-int4 matrix would fall back to the CPU), plus, with
`-D QW_ATTN_AIE`, the full-attention heads. Everything else runs on the A78 cores.

**In short, per forward pass** (one pass of n tokens: up to 32 in prefill, up to 4 in a decode verify pass; the counts
do not depend on n, the work inside each op does):

| | op kinds | op instances per forward | share of a decode step |
|---|---|---|---|
| AIE | 7 weight matmuls (+ 1: full-attention heads with `QW_ATTN_AIE`) | 129 matmuls = 477 launches of 4096 x 4096 (+ 8 attention layers) | ~80 % |
| A78 | 18 (norms, gates, DeltaNet recurrence, conv, RoPE, KV cache, attention when not on the AIE, sampling, ...) | ~347 (+ x quantization and y scatter around each of the 129 matmuls) | ~20 % on 7 cores |

Per MTP draft: 6 matmuls on the AIE (+ the MTP layer's attention with `QW_ATTN_AIE`), the rest of the MTP layer on
the A78.

**AIE ops** (int4 weights x int8 activations, `aie/qwen_gemv_kernel.cc`; one launch = 4096 rows x 4096 columns):

| op | weight (rows x cols) | per forward | launches each | launches per forward |
|---|---|---|---|---|
| DeltaNet in_proj (q, k, v, z) `la.qkvz` | 12288 x 4096 | 24 | 3 | 72 |
| DeltaNet out_proj `la.out` | 4096 x 4096 | 24 | 1 | 24 |
| full-attention q (with gate), k, v `fa.qkv` | 10240 x 4096 (12288 padded) | 8 | 3 | 24 |
| full-attention o_proj `fa.o` | 4096 x 4096 | 8 | 1 | 8 |
| MLP gate + up `mlp.gu` | 24576 x 4096 | 32 | 6 | 192 |
| MLP down `mlp.down` | 4096 x 12288 | 32 | 3 | 96 |
| lm_head | 248320 x 4096 (fast mode: first 96 K rows) | 1 | 61 (fast: 24) | 61 (fast: 24) |
| **total weight matmuls** | | **129** | | **477** (fast: 440) |
| full-attention heads: q.K, softmax, p.V (`-D QW_ATTN_AIE`, once the cache holds >= `QW_ATTN_MIN` = 192 slots) | K / V cache, int8 | 8 | ceil(slots / 512) per 4 query tokens | |
| MTP draft: `mtp.fc` (4096 x 8192), its qkv, o, gate + up, down, lm_head on the 48 K draft vocabulary | | 6 per draft | | |

**A78 ops** (`engine/qwen_engine.c`, NEON, the parallel parts split over 7 cores):

| op | where | per forward |
|---|---|---|
| embedding lookup (int4 row, dequantized) | input | 1 |
| RMSNorm (input + post-attention) | every layer | 64 |
| residual adds | every layer | 64 |
| SwiGLU: silu(gate) x up | every MLP | 32 |
| final RMSNorm | output | 1 |
| DeltaNet a / b projection (fp32 GEMV, 64 x 4096 -- too small to launch) | DeltaNet layers | 24 |
| DeltaNet causal conv1d (kernel 4) + SiLU | DeltaNet layers | 24 |
| DeltaNet q / k L2 norm | DeltaNet layers | 24 |
| DeltaNet decay and beta (softplus, exp, sigmoid) | DeltaNet layers | 24 |
| DeltaNet state recurrence (32 heads x 128 x 128, rank-1 update, two banks for rollback) | DeltaNet layers | 24 |
| DeltaNet gated RMSNorm x silu(z) | DeltaNet layers | 24 |
| q_norm / k_norm (RMSNorm per head) | full-attention layers | 8 |
| RoPE on q and k | full-attention layers | 8 |
| K / V cache write (and, with `QW_ATTN_AIE`, its int8 copy in the launch layout, `qt_put`) | full-attention layers | 8 |
| attention heads q.K, softmax, p.V -- **only without `QW_ATTN_AIE` or below `QW_ATTN_MIN`** | full-attention layers | 8 |
| attention output gate: x sigmoid(gate) | full-attention layers | 8 |
| x quantization to int8 + y scatter (around every AIE matmul) | every AIE matmul | 129 |
| sampling: argmax, draft acceptance, commit / rollback / branch replay | output | 1 |

The DeltaNet recurrence is the largest A78 part: it is sequential per token and per head and reads and writes a
64 KB fp32 state per head (32 heads x 24 layers = 48 MB). Moving more of these parts (the K / V
quantization, the norms) onto the AIE is possible: the KCO lookup table freed ~8.4 KB of the core's program memory
(skill **kcotiletable**).

## Layout

| dir | file | what |
|---|---|---|
| `tools/` | `qwen_convert.py` | safetensors (bf16) → weight blob `.qwb` (v7): Q4G64 int4, each launch put in the plan's DDR order by the compiler's `aiehlc_plan_arrange` (`--plan-header`), bf16 scales, 1.75 GB segments, lm_head rows by token frequency (`--lm-order`) |
| | `qwen_draftvocab.py` | token frequency order from text corpora → the MTP draft's 16 K vocabulary |
| | `qwen_tok.py` | chat template + tokenizer: a prompt → token ids / header; board log → text |
| | `qwen_ref.py` | transformers reference; `--engine` compares the C engine against it |
| `aie/` | `qwen_gemv_kernel.cc` | the AIE kernel, written as the data is laid out: w = `[row block][k chunk][8704 B]` read by the linear core index `4·pm + pn`, x loaded whole, y = row blocks; the compiler derives the per-core MemTile-ring streams, x broadcast, rings and BD dims (skill **naturalkernelplan**); y[4096][M≤4] = W[4096x4096]·x, `mmul<4,16,16,int8,int4>`; `QG_PERSISTENT` = persistent kernel |
| | `qwen_gemv_lib.cc` | library entry (no `main()`) → `libqwen_gemv_lib.a`, exports `qwen_gemv_launch(w, x, y)` |
| | `qwen_gemv.cc`, `qwen_gemv_host.h` | standalone self-test ELF (golden check) |
| `engine/` | `qwen_engine.c/.h` | the C engine: Gated DeltaNet (two-bank state, commit / rollback, lazy decay) + gated attention, MTP drafts, NEON helpers |
| | `qwen_aie.c/.h` | every weight matmul as AIE launches: x quantization (NEON), cache flush / invalidate, timing |
| | `qwen_blob.h` | the blob format |
| | `qwen_x86.c` | the engine on x86 (AIE emulated / CPU / null modes) |
| `board/` | `qwen_main.c` | the baremetal app: open the blob segments, prefill, generate, `QWT <id>` per token, `QW PERF / PROF / AIE` lines |
| | `qwen_smp.c/.h` | worker A78 cores (clusters 1..3) for the engine's CPU parts: a resident stub + mailbox, reused across app loads (skill **a78workercores**) |
| | `qwen_load.c`, `qwen_board.py` | loader ELFs that put the blob into DDR_LOW1; ELF link helper |
| `web/` | `qwen_web.py`, `index.html` | chat page (port 8101): per question a prompt object is linked and run on the board, tokens are streamed, the AIE / A78 / DDR panel is colored from the measured times, answers are rendered as Markdown |

## The same matmul on the A78 cores (`a78/`)

`a78/qwen_gemv_a78.c` is the weight matmul without the AIE: NEON dot products on the int4 weights, the row blocks
split over the seven A78 cores the app has (`-D QW_A78` instead of `-D QW_AIE`, no aiehlc library; it reads the
blob the CPU way, so it needs the 4 x 4 mesh's blob -- no launch groups, no DDR zones). Bit-identical to the
reference `qw_matmul_cpu` (`-D QW_A78_CHECK`). Measured on VEK385_2 (palmyra-14, 2026-11-30), en / zh / poem:

| board | weight matmuls on | no speculative decoding | default (drafts, branch, fast mode) | one 4096 x 4096 matrix |
|---|---|---|---|---|
| VEK385_2 | seven A78 cores | 4.07 / 4.08 / 4.08 tok/s | 4.9 / 5.2 / 5.2 tok/s | 0.49 ms for 1 token, 0.93 ms for 4 |
| VEK385_2 | the AIE, 4 x 8 mesh | 7.77 | 14.7 / 14.2 / 14.7 | 0.268 ms for up to 4 |
| VEK385 rev B | seven A78 cores | 5.53 / 5.52 / 5.53 | 6.8 / 7.3 / 7.3 | 0.32 ms for 1 token, 0.60 ms for 4 |
| VEK385 rev B | the AIE, 4 x 8 mesh, two blob copies | 8.55 | 16.7 / 16.3 / 16.7 | 0.238 ms for up to 4 |

(VEK385 rev B: vek385-25, the 6400 all-GMIO PDI; its A78 run had the 4 x 4 blob in the C0C1 group.)

The A78s read memory about as fast as the AIE does (seven cores: 27 GB/s; eight shim columns: 33 GB/s), but
they also have to unpack the nibbles and do the products: a pass over the weights takes 0.245 s (16.7 GB/s),
and every extra token column costs compute, so speculative decoding gains 1.2-1.3 x there against 1.9 x on the
AIE, where the columns of a launch are nearly free. A first implementation, not tuned.

Its tokens are the reference's, not always the AIE's: with `-D QW_A78_VERIFY` 1,500 consecutive matmuls (a
prefill and two tokens) were bit-identical to `qw_matmul_cpu`, yet without speculation the en and poem answers
leave the AIE's after 3-4 tokens (zh is identical for all 64). The AIE kernel sums in another fp32 order, and
a near tie between two tokens falls the other way.

## Run it

Boards: farm VEK385_2 boards (farm names `palmyra-N`), held with `python3 script/test/hws.py --board <farm host> up`
(e.g. palmyra-14 @ gomphus12). Every board command below takes `-board palmyra-N -host <farm host>`.

```bash
# 1. the AIE library (aiehlc library mode, persistent kernel); its aiehlc_plan.h fixes the weights' DDR order
AIEHLC_DEFINES="-DQG_PERSISTENT=1" source script/aiehlc.sh --aie-version 5 \
        --runtime-source-file $PWD/src/APP/qwen/aie/qwen_gemv_lib.cc
mkdir -p $LIB && cp aout/worklocal/build/libqwen_gemv_lib.a aout/worklocal/aiehlc_plan.h \
        thirdparty/alib/lib/libxaienginea78.a $LIB/

#    The 8-column build (4 x 8 cores; every mesh column reads through a shim column of its own DRAM channel,
#    the weights page-interleaved per column, skill planddrzones; qwen_deploy.sh --mesh 4x8 does all of this):
#    AIEHLC_PALMYRA_COLS=36 AIEHLC_PLAN_SHIM_COLS="1,2,3,4,5,0,14,16" \
#    AIEHLC_PLAN_DDR_ZONES="4096:0,1,0,3,3,1,2,2" \
#    AIEHLC_DEFINES="-DQG_PERSISTENT=1 -DQG_MR=4 -DQG_MC=8 -DQG_PCOL=0 -DQG_PCOL_END=16" source script/aiehlc.sh ...
#    It was designed for a 4 KB-interleave PDI but measures 3 % faster on the board's default PDI (128 B
#    interleave): no BOOT_IMAGE needed.

# 2. weights -> blob (host; the model and the blob stay out of the repo). Every launch is put in the order
#    the plan's shim BDs read, by the generated aiehlc_plan_arrange -- rebuild the blob when the plan changes
#    lm_order.npy: the vocabulary by frequency, for the draft's short list. Use text like the model's answers
#    (instruction / answer sets in every language served, plus general text): with encyclopedia text alone the
#    first 16 K rows held only 71 % of the emitted tokens and a third of the drafts could never be accepted
python3 src/APP/qwen/tools/qwen_draftvocab.py $MODEL lm_order.npy chat_en.txt chat_zh.txt corpus_en.txt corpus_zh.txt
python3 src/APP/qwen/tools/qwen_convert.py $MODEL qwen35_9b.qwb --lm-order lm_order.npy \
        --plan-header $LIB/aiehlc_plan.h --launch-group 4   # 4: a matrix's launches in groups (32-core mesh)

# 3. blob -> the board's DDR_LOW1 (0x8_0000_0000; DDR keeps it until the board is power cycled)
python3 src/APP/qwen/board/qwen_board.py loaders qwen35_9b.qwb loaders/ \
        --bases 0x800000000,0x870000000,0x8E0000000
python3 src/APP/qwen/board/qwen_board.py load loaders/ --board palmyra-14 --host gomphus12

# 4. the chat page (builds the engine objects once, then one ELF per question)
python3 src/APP/qwen/web/qwen_web.py --model $MODEL --lib $LIB \
        --board palmyra-14 --host gomphus12 --port 8101 \
        --mesh 4x8 --shim-cols 1,2,3,4,5,0,14,16 --ddr-peak 35   # what the page's hardware panel draws: give
        # the library's mesh (QG_MR x QG_MC), its AIEHLC_PLAN_SHIM_COLS and the deployment's read rate; a 4 x 4
        # library on the default PDI is --mesh 4x4 --shim-cols "" --ddr-peak 26
```

A single app run without the page: `qwen_tok.py $MODEL encode "question" --header qwen_prompt.h --ngen 64`,
then `qwen_board.py elf` on `board/qwen_main.c` + the engine sources with
`-D QW_AIE -D QW_SEGS=0x800000000ULL,0x870000000ULL,0x8E0000000ULL` (`QW_VERIFY=1` checks the blob's sums
first), linked with `--obj $LIB/libqwen_gemv_lib.a -L $LIB -l xaienginea78`, and run with
`apppaltest.py --netload`.

## Traps

- **Rebuild the library with a current `hostcompile.sh`.** The generated host.cc references `routing` only
  weakly, and an archive built before the fix did not bring `routing.o` along: the first launch hung unless
  the link carried `-Wl,--undefined=_Z7routingP12XAie_DevInst`. Skill **aiehlclibraryrouting**.
- **VEK385 rev B runs it too, faster (2026-11-30, vek385-25, the LPDDR5X-6400 all-GMIO PDI pair): 16.7 / 16.3 / 16.7
  tok/s** against 14.7 / 14.2 / 14.7 on VEK385_2, the same library and blob, the tokens identical. That PDI gives
  20 GiB in two groups of memory controllers (C0C1: `0x0` 2 GiB + `0x8_0000_0000` 6 GiB; C2C3:
  `0x500_0000_0000` 8 GiB; rev A: 10 GiB, 2 GiB at `0x8_`). One group alone reads slower than VEK385_2 (11.9
  tok/s, 0.357 ms per launch), so the blob is loaded twice -- `qwen_board.py loaders ... --bases
  0x50000000000,0x50070000000,0x500E0000000` for the second copy -- and the app is built with
  `-D QW_ALT_BASE=0x50000000000ULL -D QW_ALT_COLS=0x14021ULL`: the shims of those array columns read the copy
  (`__Runtime_plan_ddr_alt`), 0.238 ms per launch. Which four columns makes no difference (16.3-16.6).
  Board commands: `-board vek385-N -host <farm host>`, `VEK385_REV=b VEK385_BOOT_PDI=... VEK385_PLD_PDI=...
  PAL_CONSOLE=com1 NETBOOT_DMA_BASE=""`. Skill **qwenvek385revb**. Rev A cannot hold two copies (not tried: the
  blob would have to be split between the groups); the old VEK385 PDIs showed the A78 2 + 2 GB only.
- **netboot places segments in DDR_LOW0 only**, so a loader carries its chunk there and copies it up.
- **x / y buffers are cached** with an explicit flush / invalidate around each launch. Uncached A78 stores
  run at ~0.5 GB/s. Forgetting the flush gives stale x (MTP acceptance drops to 0 %).
- **A polynomial `expf` or an fp16 DeltaNet state was slower** than libm / fp32 on the A78. The NEON
  `exp4` / `silu_vec` / `dot` helpers are what gained.
- **A blob built for a plan with DDR zones can only be read by the AIE.** Its launches are page-interleaved,
  so the CPU fallback (`matmul_rows`) refuses it instead of reading garbage; build a blob without zones for
  an x86 / CPU-only run.
- **The kernel's cheaper epilogue (`QG_EPI2`) is not bit-identical**: one of three test prompts produced other
  tokens. It stays off.
- **A launch in the app was 0.03–0.05 ms slower than the self-test** until the runtime stopped rewriting
  whole shim BDs and re-starting every tile channel per launch (skill **planlaunchmmio**).
- **A blob with a launch group must be launched in those groups** (the engine does: `qa_ctx.group` from the
  blob header). A view of a matrix's first rows (the draft's lm_head) keeps the stored matrix's groups
  (`qw_mat.srow`); grouped by the view's own size it reads mis-laid weights, which shows only as fewer accepted
  drafts. `--launch-group 4` needs the 32-core mesh (y ring of 8 launches: 8 x 8 BD iterations).
- **The default build is not the exact greedy decoder** (allowed for speed, 2026-11-28). Two things differ:
  `QW_LM_ROWS` (98304) limits the verify pass's lm_head to the first rows of the frequency-ordered vocabulary (a
  token further down is never emitted), and `QW_ACCEPT_MARGIN` (1.0) accepts a draft the model rates within
  that many logits of its best token (about one token in ten is then a near tie: the wording differs from
  greedy decoding). **One switch turns both off:** build with `-D QW_EXACT=1`, start the chat page's server with
  `--exact`, tick the page's "exact" box, or send `"exact": true` in an `/api/chat` request (per question: the
  prompt object carries `qw_prompt_exact`). Exact: 12.9 / 12.9 / 11.3 tok/s; default: 14.3 / 13.8 / 13.7.
- In exact mode, MTP decoding emits exactly the plain greedy sequence (the drafts are verified), so the text does not depend
  on acceptance.

## Full attention on the AIE (`-D QW_ATTN_AIE`, 4 x 8 mesh)

The eight full-attention layers and the MTP layer compute `softmax(q . K) V` over the whole K / V cache for every
new token. On the A78 cores that grows with the context until it is as much work as the weights: at 2,048 cached
tokens a 4-token pass spends 15.9 ms per layer there. With `-D QW_ATTN_AIE` the heads run on the AIE once a pass
reaches `QW_ATTN_MIN` (192) cache slots -- a second mode of the same persistent `qwen_gemv` kernel, so no kernel
is reloaded and the plan (and the weight blob) is unchanged:

- **Kernel** (`aie/qwen_gemv_kernel.cc`, `QT_*`): the x block carries a header and the queries instead of an
  activation; the weight stream carries 512 cache slots of K and V. Two cores per head, two query tokens each:
  `mmul<4,16,8>` int8 x int8 for the scores and for `p x V`, softmax online (running maximum) over as many launches
  as the cache needs. No fp32 multiply and no scalar float -- they do not fit the core's 16 KB program memory --
  so every scale is a power of two applied to the float's exponent bits, and `2^r` is a bf16 polynomial.
- **Host** (`engine/qwen_attn_aie.c`): `qt_put` keeps an int8 copy of each layer's K / V cache in the layout a
  launch reads (through the library's `aiehlc_plan_arrange`), `qt_attend` runs `ceil(slots / 512)` launches for
  up to 4 query tokens. The engine calls it through `m->attn_sync / attn_run`; rmsnorm, RoPE and the gates stay
  on the A78. Memory: 9 layers x 8 launches x 8.9 MB = 641 MB at `QW_ATTN_BASE` (above the blob).
- **Not exact**: K, V and the queries are int8, the weights 7 bits per 16 slots. Measured on a real prompt
  (`-D QW_ATTN_CHECK`): 2.06 % rms against the fp32 attention (ideal 8-bit steps would give ~1.2 %). The answers
  read the same but are not token-identical; the exact switch (`QW_EXACT`, the chat page's "exact" box) keeps the
  attention in fp32 on the A78. Without `QW_ATTN_AIE`, and below `QW_ATTN_MIN`, tokens are bit-identical to before.

One full-attention layer, a 4-token pass, palmyra-23 (`-D QW_ATTN_BENCH`):

| cache slots | A78, 7 cores | AIE | |
|---|---|---|---|
| 256 | 1.68 ms | 1.06 ms | 1.6x |
| 512 | 3.34 ms | 1.33 ms | 2.5x |
| 1024 | 6.80 ms | 1.63 ms | 4.3x |
| 2048 | 15.9 ms | 2.16 ms | 7.8x |
| 4000 | 35.8 ms | 3.00 ms | 11.6x |

The whole model, 127 generated tokens after a prompt of that length, palmyra-23, 2026-12-01:

| prompt tokens | decode, attention on the A78 | decode, on the AIE | | prefill A78 -> AIE |
|---|---|---|---|---|
| 27 | 14.55 tok/s | 14.55 tok/s (stays on the A78) | -- | 0.94 s |
| 945 | 9.92 tok/s | 13.03 tok/s | +31 % | 38.3 -> 34.0 s |
| 1551 | 8.85 tok/s | 12.70 tok/s | +43 % | 71.9 -> 56.3 s |
| 3131 | 5.63 tok/s | 12.37 tok/s | +120 % | 195.0 -> 116.9 s |

At a short context there is nothing to gain: attention is under 2 % of the time there. Build: add
`engine/qwen_attn_aie.c` and the library directory (for `aiehlc_plan.h`) to the app, `-D QW_ATTN_AIE -D QW_CTX=4096`;
the chat page: `qwen_web.py ... --define QW_ATTN_AIE`. Skill: **qwenattentionaie**.
