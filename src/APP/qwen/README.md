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
- **VEK385_2, not VEK385 rev A / B.** The rev A / B A78 sees 2 + 2 GB (the other DDR windows hang it, and AIE reads there
  are ~25 % wrong), so the 4.98 GB blob does not fit. On VEK385_2 DDR_LOW1 is 6 GB on the 2026-11-25 PDI.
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
