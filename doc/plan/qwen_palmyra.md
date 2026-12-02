<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# Plan: Qwen3.5-9B / Qwen3.8-9B-Distill on VEK385_2 (baremetal A78 + AIE), >= 6 token/s

VEK385_2 is the board the scripts call `palmyra` (`-board palmyra` / `palmyra-N`; farm boards `palmyra-14`,
`palmyra-22`). This file keeps its name so links to it stay valid.

Goals (2026-11-26):

1. The GEMM in the "activations resident, weights streamed once" form, measured on Qwen's real layer shapes,
   target 80 % of the 16-core int8 peak; written up in the GEMMOP report.
2. A 9B Qwen (Qwen3.5-9B, or the Qwen3.8-9B-Distill built on it) answering on VEK385_2 at >= 6 token/s, and
   answering fast (short time to the first token).
3. Baremetal and the aiehlc framework; llama.cpp ported to baremetal only if it is the shortest way.

## 1. The model (Qwen3.5-9B `config.json`, text part)

| | |
|---|---|
| layers | 32: 24 Gated DeltaNet (linear attention) + 8 gated full attention (every 4th) |
| hidden / FFN | 4096 / 12288 (SiLU-gated) |
| full attention | 16 q heads, 4 kv heads, head dim 256, output gate, partial RoPE (0.25 of the dims) |
| linear attention | 16 key heads, 32 value heads, dims 128, causal conv1d kernel 4, fp32 state |
| vocabulary | 248,320; embedding and lm_head not tied (1.0 B parameters each) |
| MTP | one extra layer (speculative decoding) |

Parameters (computed): 8.9 B text (embedding 1.0, lm_head 1.0, FFN 4.8, linear attention 1.6, full
attention 0.5) + 0.4 B vision (not loaded). Per decoded token everything but the embedding is read:
~7.9 B parameters.

## 2. Budget

Decode reads every weight once per token, so its speed is bytes / DDR bandwidth.

| weights | bytes / token | tok/s at 26 GB/s (measured AIE read) |
|---|---|---|
| int4, one fp16 scale per 32 (4.5 bit) | 4.4 GB | 5.9 |
| int4, one fp16 scale per 64 (4.25 bit) | 4.2 GB | 6.2 |
| + MTP: draft (MTP layer + lm_head 0.7 GB) + verify 2 tokens per weight pass (4.2 GB) | ~2.9 GB per accepted token at 70 % acceptance | ~9 |

6 tok/s from plain int4 decode needs the DDR at 100 %: the plan is int4 (group 64) on the AIE at the DDR's
speed **plus** MTP speculative decoding. KV cache is small (8 full-attention layers x 4 heads x 256 x 2 x 2 B =
32 KB / token); the DeltaNet state is 24 x 32 x 128 x 128 x 4 B = 48 MB (read + written per token).

## 3. Board facts to establish first

| fact | status |
|---|---|
| DDR beyond 2 GB: `0x8_0000_0000` measured as a mirror of `0x0` (netboot doc section 12) -- a 9B model needs >= 5 GB | probing every DDR window (`ddrprobe`, xsdb) |
| weights into DDR: netboot streams an ELF > its staging area straight to its segments (<= 4 GB per ELF) | data ELFs, one segment each; the app finds them by address + header |
| A78 cores the app can use (core 0 runs the supervisor) | to check |

## 4. Architecture

```
host (x86)                        VEK385_2
----------                        -------
convert.py: safetensors bf16 ->   DDR: weight blob (int4 + scales, AIE tiled layout), header, vocab
  int4 blob + header + vocab      A78 (baremetal, aiehlc host): token loop -- embedding lookup, RMSNorm,
tokenize the prompt (python)        DeltaNet recurrence + conv, attention + KV, MTP draft, sampling, detokenize
qwen_ref.py: torch reference      AIE (persistent kernel): small-M GEMM -- int4 weights streamed from DDR once
  (layer-by-layer check)            per pass, M = 1..32 activations resident in every core
```

* **AIE kernel: small-M int4 GEMM.** Decode is M = 1 (2 with MTP), prefill takes the prompt 32 tokens per
  weight pass. Every core owns a slice of the output rows; the activations (int8 + scale, or bf16) are resident;
  weight blocks stream from >= 4 shim channels. int4 x int8 `mmul` exists on AIE2PS (`aie2p/mmul_8_4.hpp`) but
  unpacks to int8 (int8 rate), which is plenty: decode needs ~3 weights / cycle / core.
* **CPU part.** Everything that is not a weight matrix: per token ~100 MB of state traffic, ~10-20 ms.
* **Launches.** ~4 weight passes per layer (fused qkvz / gate+up), ~130 per token; a persistent-kernel launch
  costs ~12 us -> < 2 ms per token.
* **Prefill = answer fast.** 32 tokens per pass: a 100-token prompt in 4 passes (~0.7 s). The goal-1 GEMM
  (80 % peak) is the path for long prompts.

## 5. Milestones (each ends in a measurement)

| # | milestone | done when |
|---|---|---|
| G1 | GEMM, weights streamed / activations resident, Qwen shapes | board % of peak per shape, GEMMOP chapter |
| M0 | board DDR size, data-ELF load | probe result; a 4 GB blob loaded and checksummed |
| M1 | x86 C engine + converter, checked against the torch reference | same greedy tokens as bf16 torch on test prompts (int4: logits close, text sane) |
| M2 | the same C on the baremetal A78, CPU only | runs, tok/s (CPU bandwidth baseline) |
| M3 | AIE small-M int4 GEMM in the token loop | tok/s, bit-exact vs the CPU path |
| M4 | MTP speculative decoding, prefill in 32-token passes | >= 6 tok/s, time to first token |

## 6. Log

* 2026-11-26: G1 first try 6144 x 512 x 4096 (W as A, 512 tokens as B): B per MemTile is exactly 512 KiB, one
  MemTile BD holds 524,284 B -> the plan streamed B (re-read per output tile). Fix: a held B loads through a
  chain of BDs (`plandma.cpp` `deriveResident`, runtime `__Runtime_tile_bd_config` one-sided locks).
  M = 12288 in one launch exceeds the 64 output tiles per core (6-bit OOO counter): a layer is 2 launches.
* 2026-11-26: G1 done -- with the BD chain the weights-streamed GEMM reaches 86.55 % (6144 x 512 x 4096),
  86.15 % (5120), 85.41 % (4096) on VEK385_2; 36.20 % before the fix. GEMMOP chapter 12.
* 2026-11-26: M0 -- DDR_LOW1 (`0x8_0000_0000`) is 6 GB of real DDR on the 2026-11-25 PDI, readable and
  writable by the AIE; the blob goes there in 3 segments of <= 1.75 GB via loader ELFs (checksummed).
  VEK385 ruled out: its A78 hangs on the 0x500_/0x600_/0x700_ windows and AIE accesses there are ~25 % wrong.
* 2026-11-26: M1-M3 -- the C engine matches the torch reference's greedy tokens on x86; on the board every
  weight matmul runs as qwen_gemv launches (4096 rows x K 4096 x M <= 4, persistent kernel 0.355 ms).
* 2026-11-26: M4 -- MTP speculative decoding (post-norm hidden, two-bank DeltaNet state with commit /
  rollback, 16 K draft vocabulary from frequency-ordered lm_head rows). Lazy decay (3 FMA per state element),
  NEON x quantization (x prep 1.24 -> 0.20 s), NEON exp / SiLU / dot. Decode 6.49 / 5.90 / 5.28 tok/s on the
  en / zh / poem prompts (palmyra-14); output identical to plain greedy. Did not help: fp16 state, a scalar
  polynomial exp, MTP gap fill.
* 2026-11-27: library-mode routing fix (`hostcompile.sh` merges routing.o into host.o; no more
  `--undefined`), verified on palmyra-14: 17,462 launches, 6.52 tok/s.
  Next: the other A78 cores for the CPU part (DeltaNet), an M = 8 prefill kernel for the time to first token.
* 2026-11-27: the qwen_gemv kernel is written naturally (w = [row block][k chunk][8704 B] by the linear core
  index, x whole, y = row blocks; no hand view, no x halves, no output_tile_major) -- four framework limits
  lifted (skill naturalkernelplan). The converter no longer writes the shim order by hand: every launch goes
  through the generated aiehlc_plan_arrange (--plan-header), blob v7. palmyra-14: self-test GOLDEN PASS 0.352 ms
  / 25.3 GB/s (was 0.355 / 25.1); en / zh / poem tokens identical to the old kernel, 6.53 / 5.93 / 5.32 tok/s
  (was 6.48 / 5.89 / 5.28). palmyra-22 (web) reloaded with v7 and the new library: 7.28 tok/s.
* 2026-11-27: PDI sweep on palmyra-14 (2MC, LPDDR5 6400 / 8533, 128 B / 4 KB interleave): 128 B beats 4 KB by
  4-7 % (a core's weights are one contiguous range, which 128 B spreads over the 4 DRAM channels); 8533 = 6400
  (the NoC limits, not DRAM). The default BOOT.BIN (md5 ef1d417e) is already 2MC 8533 / 128 B -- the best of them.
* 2026-11-27 (goal: 20 tok/s): what was tried and measured on palmyra-14.
  - Multi-token speculation: k MTP drafts chained on the MTP layer's own hidden, verified in one weight pass
    (the kernel already takes M = 4); a partial accept replays the kept tokens' DeltaNet updates from records
    (`qw_commit_partial`, bit-exact: same `dn_update`). Tokens identical for k = 1, 2, 3 on en / zh / poem.
    k = 2 is best: 6.60 / 6.46 / 5.69 tok/s (k = 1: 6.53 / 5.94 / 5.32; k = 3 slower: drafts 3 rarely hold).
    Default `QW_MTP_K` = 2; the web page 8.03 tok/s (was 7.29).
  - DeltaNet head-outer loop (a head's state stays in cache across a pass's tokens): correct, no gain -- the
    recurrence already runs at the A78's NEON FMA peak. Only more cores (or the AIE) can speed it up.
  - Mesh shape (`QG_MR` / `QG_MC`, x spread by `qwen_gemv_put_x`): 2 x 8 and 1 x 8 now build and pass GOLDEN
    (three compiler fixes, skill widemeshgather) but are not faster: 4 x 4 0.352 ms, 2 x 8 0.368 ms; without
    compute 0.342 / 0.363 / 0.356 ms (4 x 4 / 2 x 8 / 1 x 8). 97 % of a launch is wait_io. The floor is the
    board's total DDR read rate (~26 GB/s for contiguous per-column reads), not columns, streams or cores.
  - Kernel epilogue variants (`QG_EPI2` exact, 23 % less compute per core on 2 x 4; `QG_EPI3` bf16, fast but
    not exact): no effect on 4 x 4, which sits on the DDR floor.
  - The ceiling: a verify pass reads 4.2 GB; at 26 GB/s that is 160 ms, at the PDI team's best 8-column figure
    (37 GB/s, per-column DRAM-channel placement) 113 ms. With ~1.85 tokens per pass (k = 2) the DDR alone caps
    decode at ~11.5 tok/s today and ~16 tok/s at 37 GB/s, before any CPU time. 20 tok/s needs fewer bytes per
    token (lower-bit weights, a smaller model) or better drafts -- not reachable by scheduling alone.
* 2026-11-27: worker A78 cores (`board/qwen_smp.c`, skill a78workercores): the six cores of clusters 1..3 run
  DeltaNet's per-head pass and conv, the a / b projection, the MLP activation, the attention heads, the partial
  commit's replay and the x quantization in parts. Tokens and MTP acceptance identical to the single-core run:
  en / zh / poem 8.04 / 7.85 / 6.91 tok/s (single core, k = 2: 6.59 / 6.45 / 5.68), prefill 1.35 / 1.14 /
  0.97 s. Per run: AIE launches 7.85 s of 9.18 s (85 %), glue 0.51 s, DeltaNet 0.39 s (was 1.89), attention
  0.09 s (was 0.33). Tried and dropped: a worker scattering y while the next launch runs (wrong tokens: a
  second core reading the output buffer sees stale lines at its tail; not root-caused).
  With the CPU at 15 %, decode is the DDR read: 4.2 GB per verify pass at ~26 GB/s. Next levers: per-column
  DRAM-channel placement of the weight reads (the PDI team's 30 -> 37 GB/s), fewer launches per pass (the
  ~13 % fixed part of a launch), and anything that reads fewer bytes per token.
* 2026-11-28: the launch itself. All numbers palmyra-14, en / zh / poem, tokens and MTP acceptance identical
  to the baseline in every row.
  - **Per-launch register writes** (skill planlaunchmmio). The app's launch was 0.381 ms where the self-test
    measured 0.352: every launch rewrote the 16 weight shim BDs in full (the address moves), re-started 40
    tile channels and set 16 go locks over the config bus, ~190 accesses of ~372 ns. Now: go locks and tile
    channel starts for the next 8 launches in one write (a core / a tile task only waits for data), a moved
    shim BD gets its low address word alone, and input shims are not polled once the outputs are in.
    4 x 4, default PDI: 0.381 -> 0.338 ms, **8.91 / 8.70 / 7.66 tok/s** (was 8.04 / 7.85 / 6.91). The plan
    examples gained too (gemm_plan 85.7 -> 87.0 % of peak) or are unchanged; all GOLDEN PASS.
  - **8 shim columns by DRAM channel** (the DDR team's plan, `AIEHLC_PLAN_DDR_ZONES` / `AIEHLC_PLAN_SHIM_COLS`,
    skill planddrzones; PDI `palmyra_2mc_8533_ilv4k_vr2`). With the 2 x 8 mesh the data path alone ran at
    0.27 ms but the 16 cores became the limit (0.343 ms; app 8.45 / 8.25 / 7.27, slower than 4 x 4). A
    **4 x 8 mesh (32 cores)** removes that: 0.272-0.297 ms in the self-test, the app **9.84 / 9.61 / 8.47**.
  - **One copy of x** (the compiler: mesh columns whose part of a stream holds the same bytes share one DDR
    region -- `sharedShimColumn`): x preparation 0.31 -> 0.11 s per run, **10.03 / 9.80 / 8.64**.
  - Input-shim polls dropped: 0.294 -> 0.281 ms per launch, 10.39 / 10.17 / 8.96; go locks for 32 launches and
    two start-queue entries (16 launches) at a time: 0.279 ms (31.9 GB/s), **10.46 / 10.23 / 9.01 tok/s**.
    In an 81-launch self-test the launches spread 0.258-0.30 ms (mean 0.280) with no register work between
    them -- the 8-stream DDR read itself varies.
    The chat page (palmyra-23, same configuration): 12.0 tok/s on its test question.
  - **Worker-core barrier bug found and fixed** (skill a78workercores): the trampoline signalled a part done
    without a barrier after its stores, so the caller could read a part's last lines before they were visible.
    This is what made the worker-side y scatter of 2026-11-27 "see stale lines"; the jobs that were in use
    happened not to show it. With `dsb ish` a diagnostic that compares every stored block finds 0 differences.
    The scatter itself stays on the launching core: in parts it needs every core to drop the whole buffer
    from its own cache first, and then costs the same 0.44 s per run.
  - Runtime, second round: the write-once lookup keeps a cursor (the BD-config phase 13.1 k -> 8.2 k A78 cycles
    per launch), and the tile channels' next start entries are pushed while the host waits for the outputs
    (the every-16th-launch spike of 50-80 us is gone; self-test mean 0.280 -> 0.273 ms). The app's mean stays
    ~0.280 ms: its launches spread 0.26-0.30 ms on this PDI whatever the host does.
  - **Draft vocabulary** (exact: drafts are verified). 30 % of the tokens the model emitted were outside the
    16 K draft rows -- the order came from encyclopedia text, where answer-style words and sentence-initial
    tokens are rare (the first token of the en answer sat at row 92,894) -- so a third of the drafts could
    never be accepted. Drafting over 96 K rows of the old order: verify passes 34 / 35 / 40 -> 29 / 32 / 35,
    11.5 / 10.4 / 9.6 tok/s. A new order from instruction / answer text + the old corpora (both languages)
    holds 95-100 % of the emitted tokens in 48 K rows: **11.95 / 10.83 / 9.98 tok/s** with `QW_MTP_VOCAB`
    49152 (now the default; blob `qwen35_9b_z48c`). k = 3 drafts and a two-stage draft head (the rest of the
    rows only when the frequent rows look unsure) did not gain: the draft's best logit separates accepted
    from rejected drafts too weakly (medians 23.2 vs 19.9).
  - **y ring** (`__Runtime_plan_out_ring`): the output BDs iterate over two launches before they wrap, so
    launch i's y sits in its own half of every core's area and is scattered by the runtime's wait hook while
    launch i + 1 runs. Glue 0.45 -> 0.20 s per run, 12.13 / 10.99 / 10.13 tok/s.
  - **Branch token** (exact, no extra launch): a verify pass has four token columns and two drafts use three.
    The fourth carries the first draft's SECOND choice as an alternative token at draft 1's position: it reads
    the DeltaNet state / conv state checkpointed after the current token and the attention cache up to it,
    writes no shared state, and is committed by replay (`qw_commit_branch`) when draft 1 is wrong and it is
    the true token -- 18 of 38 first-draft rejections on the three prompts. **12.78 / 12.72 / 11.18 tok/s**,
    verify passes 29 / 32 / 35 -> 27 / 27 / 31, tokens identical. Evaluated offline and dropped: giving the
    spare columns to two branches instead of draft 2 when draft 1 looks unsure (no gain at any threshold);
    refreshing the MTP cache entry after an accepted branch (no gain).
  - **What is left on the launch, measured** (4 x 8, zoned, palmyra-14):
    - The spread of the launches (0.254-0.30 ms, same without compute) is not the two columns of a DRAM channel
      reading regions 1.1 MB apart (interleaving them page by page in one region: the same spread) and not the
      host's status polling (a gap between polls: the same spread). It stays with the DDR path.
    - Merged launches: a launch of 8192 rows (`QG_U` 16, the rows per launch are a kernel parameter now) takes
      0.522 ms against 2 x 0.273 -- 4.4 % per merged pair. **Built as launch groups**: the weights of up to four
      consecutive launches of a matrix are laid out stream-major (every column's part of the group's launches
      one after the other: the generated `aiehlc_plan_arrange_group`, `qwen_convert.py --launch-group 4`), the
      runtime's `__Runtime_plan_group(n, ..)` makes the grouped shim BDs n times as long (the length is one
      register write) and takes n launches' starts and go credits, and y is a ring of 2 x 4 launches. Self-test
      (every launch checked): groups of 2 / 3 / 4 at 0.269 / 0.258 / 0.265 ms per launch, mixed sizes pass. A
      matrix's LAST launch stays on its own, so that its y is the only one copied out after the call (all
      launches in one group: the launches got 3 % faster and the glue 50 % slower). App: 0.281 -> 0.276 ms per
      launch, **12.95 / 12.89 / 11.32 tok/s** (blob `qwen35_9b_h4`).
      Bug on the way: the draft's lm_head is a VIEW of the first 48 K rows; grouped by the view's own launch
      count (12 -> 4 + 4 + 3 + 1) it read weights laid out for the stored matrix's groups (4 + 4 + 4 ..), which
      only showed as one draft fewer accepted -- the tokens still verified. `qw_mat.srow` keeps the stored
      matrix's rows; the groups follow it.
    - The DDR team's 24-column layout does not fit this kernel: it wants 24 independent weight streams. The
      plan reads ONE stream per mesh column (8 here), and a 1 x 24 mesh neither splits 4096 rows evenly
      (256 row blocks / 24) nor builds (one row of 24 cores is one output gather: 24 packet ids, more BDs than
      a shim has). 12 or 16 columns are slower than 8 in their measurements.
    - More than four token columns per launch: twice the compute per core (the 32 cores would become the limit
      again) and twice the resident x, which no longer fits the core's port-buffer memory.
  - A short list for the VERIFY head is not exact (no bound proves a row cannot win; on the encyclopedia order
    it changed the tokens on every prompt). **Allowed by the user on 2026-11-28 ("non-identical tokens")** and
    now the default, on the chat-text order: `QW_LM_ROWS` 98304 = 24 of the head's 61 launches. In ~300 emitted
    tokens of three answers no choice of the model lay beyond row 96 K (2.3 % beyond 64 K), and no confidence
    threshold separates those cases (their best in-list logit looks like any other), so there is no fallback:
    a token further down the order is not emitted. **13.75 / 13.66 / 12.01 tok/s**; the three test prompts'
    tokens are unchanged, one of the chat page's test questions took a different path. `QW_LM_ROWS=0` is the
    exact engine (12.93 / 12.89 / 11.31).
  - `QW_ACCEPT_MARGIN` accepts a draft the model rates within that many logits of its best token. 9 of 57
    rejected drafts are within 0.5, 16 within 1.0. Measured 0.5: no faster (the text takes another path);
    1.0: 14.3 / 13.8 / 13.7; 1.5: 15.0 / 14.4 / 12.8; 2.0: 13.8 / 14.4 / 13.3; three drafts with it: 13.3-13.7
    on average. **Allowed by the user on 2026-11-28 and the default at 1.0** (about one token in ten is then a
    near tie; the wording differs from greedy decoding): **14.30 / 13.82 / 13.70 tok/s**, the chat page 14.3.
  - **One switch back to the exact greedy decoder** (asked for by the user): build `-D QW_EXACT=1`, the chat
    server's `--exact`, the page's "exact" box or `"exact": true` per request (the prompt object's
    `qw_prompt_exact`, a weak symbol). It turns off both the lm_head short list and the near-tie acceptance:
    12.95 / 12.88 / 11.32 tok/s, tokens identical to the baseline.
  - The bound: a verify pass reads 4.2 GB for ~2.1 tokens now. With no CPU time and no launch overhead the
    DDR team's 38 GB/s (8 columns) gives ~19 tok/s, their 42.7 GB/s (24 columns) ~21; measured in-launch rate
    today 32-34.5 GB/s.
  - Measured and dropped: `QG_EPI2` (the scales as 64-lane vectors: 10 % less compute, GOLDEN PASS, but the zh
    prompt's tokens differ -- the fp32 rounding order changes); two other epilogue forms (wrong results);
    2 x 8 and 4 x 4 on the zoned layout (core-bound / no better than the default PDI). On the default PDI the
    4 x 4 launch is data-bound: 0.334 ms with compute, 0.325 without.
  - Board facts: on the 4 KB-interleave PDI a buffer at `0x9_4000_0000` is read at half speed (12 GB/s) at
    any page offset; the blob's region from `0x8_0000_0000` behaves like low DDR. The blob for a zoned plan is
    16 KB aligned per launch.
  - Where the time is now (en, 7.1 s): AIE launches 5.8 s (82 %), y scatter + x 0.45 s, DeltaNet 0.39 s, the
    rest (attention, MTP head, sampling) 0.45 s. A full-vocabulary lm_head is 61 of a verify pass's 477
    launches. Next: more shim columns (the DDR team's 24-column figure, 42 GB/s, needs several shim columns per
    mesh column), merged launches (fill / drain of the pipeline per launch).
* 2026-11-28 (evening; new goal: switch 4 x 4 / 4 x 8 by a parameter, 4 x 8 >= 14 tok/s and 18+ on the chat page,
  4 x 4 >= 9 tok/s). All on palmyra-14, en / zh / poem.
  - `board/qwen_deploy.sh --mesh 4x8|4x4`: one script builds the library for the mesh (its compile parameters),
    converts the blob to that library's plan, loads it and prints the chat server's line. Switched 4 x 4 -> 4 x 8
    -> 4 x 4 -> 4 x 8 on the board with it. The chat page draws the mesh the server is told (`--mesh`,
    `--shim-cols`, `--ddr-peak`, `/api/info`); it used to say "16 cores, 4 x 4" whatever ran.
  - 4 x 4 (default PDI, the whole current engine): fast **12.12 / 11.78 / 12.12**, exact 11.01 / 10.98 / 9.62.
    Launch groups of 2 pass there (self-test GOLDEN) and gain nothing: its preset uses single launches.
  - **The default PDI is faster for 4 x 8 too.** A quoting bug in the script's bootstrap step left the board on
    the default PDI with the zoned 4 x 8 blob: 0.268 ms per launch instead of 0.276, fast **14.66 / 14.25 / 14.67**,
    exact 13.34 / 13.29 / 11.67. The belief that the zoned layout needs the 4 KB-interleave PDI was never
    measured. Both boards are on the default PDI now; no `BOOT_IMAGE`.
  - Adaptive third draft (`QW_MTP_ADAPT` 3): after three passes in a row whose drafts all held, a pass carries
    three drafts (the spare slot, no branch) and stays that way while two still hold. Exact (drafts are
    verified). After ONE full pass it is slower on ordinary text (12.2 -> 11.5 on 4 x 4); after three it is
    neutral there and lifts predictable text over the 3-tokens-per-pass cap: the chat page's count 17.8 -> 21.3,
    translation 17.2 -> 20.8, list 16.7 -> 18.8 tok/s; code 16.5-17.2, explanations 13.9-14.9. Not every chat
    answer is above 18.

* 2026-11-30: VEK385 rev B (vek385-25 @ portobello11, LPDDR5X-6400 all-GMIO PDI pair, 20 GiB). The library, blob
  and loaders of the 4 x 8 mesh run unchanged (the blob at `0x8_0000_0000`, 6 GiB there): 11.87 tok/s (en),
  0.357 ms per launch -- one group of memory controllers (C0C1) gives ~25 GB/s. With a second copy of the blob
  in the other group (C2C3, `0x500_0000_0000`) and four of the eight shim columns reading it
  (`__Runtime_plan_ddr_alt`, `QW_ALT_BASE` / `QW_ALT_COLS`): **16.74 / 16.26 / 16.74 tok/s**, 0.238 ms per
  launch, tokens identical to VEK385_2. Four choices of the four columns: 16.3-16.6 (no difference), so the DDR
  is no longer what limits the launch. Needed on the way: the console is `com1` on rev B; netboot's GEM
  buffers work in low DDR on this PDI (`NETBOOT_DMA_BASE=""`); the loader maps destinations above the BSP's
  4 TB itself (`qwen_load.c map_high`). Not done: rev A (10 GiB: the blob would have to be split between the
  groups), what limits the 0.238 ms now.
* 2026-11-30: the weight matmul on the A78 cores alone (`src/APP/qwen/a78/qwen_gemv_a78.c`, `-D QW_A78`), to
  answer "would seven A78s reach the AIE's token rate, since they read DDR as fast". Seven cores in parallel
  read 27 GB/s (two already 25; write 34, copy 12), the AIE's eight shim columns 33. The NEON kernel (nibbles
  sign-extended by shifts, 4 k x 16 rows transposed by zips, SDOT, up to 4 token columns on the unpacked
  weights; bit-identical to `qw_matmul_cpu`) gives, on palmyra-14 with the 4 x 4 blob: 4.08 tok/s without
  speculative decoding (AIE 7.77) and 4.9 / 5.2 / 5.2 with it (AIE 4 x 4: 12.1 / 11.8 / 12.1, 4 x 8:
  14.7 / 14.2 / 14.7). One 4096 x 4096 matrix: 0.49 ms for one token, 0.93 ms for four (AIE: 0.268-0.335 ms
  for up to four). So the answer is no: a pass costs 0.245 s (16.7 GB/s, compute-bound, not the 27 GB/s),
  and extra token columns cost compute, which is what makes speculation pay on the AIE. Untuned.
* 2026-11-30: UFS from baremetal, read only (could the weights live on the board instead of coming over the
  network?). The BSP's `ufspsxc` driver works as it is (`XUfsPsxc_Initialize`, `XUfsPsxc_ReadPolled`; `xilffs`
  has a UFS back end too). VEK385 rev B (vek385-25): HS-G4-B, **1.0 GB/s** (64 MB reads, any command size from
  64 KB up) -- the 5 GB blob in ~5 s against ~2 minutes over netboot. VEK385_2 (palmyra-14): the PHY
  calibration words in the eFuse cache are zero, the driver refuses every HS gear (status 0x424), PWM-G4 gives
  9.3 MB/s (PWM-G1, the state after init, 0.6 MB/s). Traps: set the gear before reading; a logical unit that
  is not ready (unit 2 on palmyra-14) keeps `ReadPolled` in its TEST UNIT READY loop for good; the units are
  small as provisioned (20 GB / 1 GB / 4 GB on vek385-25, 1 / 1 / 4 GB on palmyra-14). Nothing was written:
  the farm board's unit 0 holds data in its first 7.2 GB and the user decided against writing there. NVMe has
  no baremetal driver in the BSP (only `xdmapcie`).

* 2026-11-30: baremetal NVMe (`src/tool/nvme/`) and a UFS store library (`src/tool/ufs/`). NVMe on vek385-33
  (rev B2, WD Blue SN5000 500 GB): the BSP's `xdmapcie` brings the link up and enumerates; the drive answered
  only after (1) the ECAM at `0x1000_0000_0000` was mapped (48-bit regime), (2) bus master was set on the root
  port through bus 0 of the ECAM, (3) the root port's stray prefetchable window `0 .. 0x2F_FFFF` was closed (the
  drive's DMA to low DDR was aborted), (4) each queue got its own page. Read 2.64 GB/s, write + flush
  2.79 GB/s; the write test (256 MB at the 400 GB mark, all zeros before: pattern read back identical, blob
  put / get identical, original content restored) passes. UFS library: read path 1.3 GB/s on vek385-25; write
  path not run. Not done: the Qwen app loading its blob from either (5 GB in ~2 s / ~5 s).

### 2026-12-01: full attention on the AIE

Goal (user, 2026-11-30): move the attention layer to the AIE, one layer 2x faster than the APU, the whole token
rate +30 % on palmyra.

- Measured first: at ~90 tokens of context attention is 1.6 % of the time (0.084 s of 5.2 s), so nothing can be
  gained there; it grows linearly with the context -- 15.9 ms per layer for a 4-token pass at 2,048 slots, which is
  why a 2,560-token chat answer ran at 10 tok/s.
- Built as a second mode of the persistent qwen_gemv kernel (no plan change, the blob is reused): x = header +
  queries, w stream = 512 cache slots of int8 K / V per launch, 2 cores per head, online softmax.
- Steps that failed and why: the scalar version (soft-float library: 23.6 KB of a 16 KB program memory, reported
  only as `aiehlc_ctrlpkt: encode failed rc=-1`); the fp32 vector version (emulated multiplies: 22.6 KB);
  power-of-two scales + bf16 polynomial: 16.9 KB, 15.7 KB with clang's unrolling off. Then wrong results from
  aligned vector loads at offset pointers, and 10-32 % error on real prompts from the MTP layer writing into
  layer 0's cache (index -1).
- Result (palmyra-23): one layer 2.5x at 512 slots, 7.8x at 2,048, 11.6x at 4,000; decode +31 % / +43 % / +120 %
  after 945 / 1,551 / 3,131-token prompts; 2.06 % rms against fp32 on a real prompt; short prompts bit-identical.
- Open: the A78 side of an accelerated call still costs ~240 us (x arrange, query quantization, y read) and the
  cache writes ~90 us per slot and layer; precision could reach ~1.2 % with non-power-of-two K steps.

