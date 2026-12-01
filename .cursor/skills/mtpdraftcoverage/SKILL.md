---
name: mtpdraftcoverage
description: Qwen engine speculative decoding (MTP drafts) accepts too few drafts; choosing the draft vocabulary size (QW_MTP_VOCAB) or the lm_order corpus; using a verify pass's spare token column (branch token, qw_commit_branch); "can the verify lm_head use a short list" (no).
---

# MTP drafts: vocabulary coverage and the branch token

Drafts are verified by the main model, so anything that changes WHICH tokens are drafted is exact: the
emitted tokens cannot change, only the number of verify passes. That makes the draft side the place to
tune freely; the verify side (the full lm_head) is not.

## Symptom 1: a third of the drafts can never be accepted

`QW_MTP_VOCAB` limits the draft's lm_head to the first rows of the frequency-ordered vocabulary
(`tools/qwen_draftvocab.py` -> `lm_order.npy` -> the blob's lm_head row order). With an order built from
encyclopedia text alone, the first 16 K rows held 71 % of the tokens the model emitted: answer-style
content words and sentence-initial tokens are rare there (the first token of an answer sat at row 92,894).

Check it: take the token ids of a few real answers and look up their rows in `lm_order.npy`
(`pos[order] = arange`); print the share below 16 K / 32 K / 48 K / 64 K.

Fix: build the order from text like the model's output (instruction / answer sets in every language served,
plus general text) and size the draft vocabulary by coverage, not by habit. Measured: 48 K rows hold
95-100 % and reach the acceptance of the whole vocabulary; verify passes 34 / 35 / 40 -> 29 / 32 / 35 on
three prompts. A new order needs a new blob (the row order is in it).

Not worth it (measured): a two-stage draft head (the rest of the rows only when the frequent rows look
unsure) and stopping the draft chain on low confidence -- the draft's best logit separates accepted from
rejected drafts too weakly (medians 23.2 vs 19.9). Three drafts instead of two: no gain.

## Symptom 2: a token column of the verify pass is unused

A launch computes 4 token columns for the price of one; two drafts use three. The fourth carries the first
draft's second choice as a **branch token**: an alternative token at draft 1's position.

- `m->branch_t` (set before `qw_forward_ex`, reset by it): the pass's LAST token is a branch off the token
  after `ckpt_t`.
- It reads the conv state / DeltaNet state checkpointed after `ckpt_t` and the attention cache up to
  `ckpt_t` plus itself (its K / V in cache slot `pos + branch_t`, RoPE at the branch position), and writes no
  shared state. Its DeltaNet update is only recorded (record slot `branch_t - ckpt_t - 1`).
- `qw_commit_branch()` when draft 1 is wrong and the branch is the true token: rollback, replay that one
  record, move its K / V to its position. The pass then yields the branch token and the token after it.

Measured: the second choice is the true token in 18 of 38 first-draft rejections; verify passes 29 / 32 / 35
-> 27 / 27 / 31, tokens identical. The terms of every sum are in the order an ordinary pass would use, so
the branch column is bit-identical to running that token normally -- keep it that way when changing it.

## A third draft only when the text is predictable

`QW_MTP_ADAPT` (3): after that many passes in a row whose drafts all held, a pass carries three drafts (the
spare token slot, so no branch) and stays that way while the two regular ones still hold. After ONE full pass
the third draft mostly fails on ordinary text and the lost branch costs more (measured slower); after three it
is neutral there and lifts a count / list / translation over the 3-tokens-per-pass cap (17.8 -> 21.3 tok/s on
the chat page). Exact: drafts are verified.

## The verify lm_head short list (not exact; default since the user allowed non-identical tokens)

`QW_LM_ROWS` (98304): the verify pass computes the first rows of the frequency-ordered lm_head only (24 of 61
launches); `qw_model.lm_n` is the logits stride. No bound proves a row cannot win, and no confidence threshold
separates the misses (their best in-list logit looks like any other), so there is no fallback: a token beyond
the list is not emitted. Size it from data: log the row of the model's choice over real answers (0 of ~300
beyond 96 K, 2.3 % beyond 64 K on the chat-text order; on the encyclopedia order even 64 K changed every
prompt). `QW_LM_ROWS=0` is the exact engine. Any view of the lm_head must keep whole launch groups
(`qw_mat.srow`, skill planlaunchmmio).

`QW_ACCEPT_MARGIN` (1.0, allowed by the user): accept a draft within that many logits of the best token. About
one token in ten is then a near tie, so the wording differs from greedy decoding; 0.5 gained nothing, 1.5 / 2.0
no more than 1.0, three drafts with it nothing.

**One switch for the exact decoder:** `-D QW_EXACT=1`, or per run `qw_prompt_exact` in the prompt object (the
chat server's `--exact`, the page's "exact" box, `"exact": true` in `/api/chat`). Keep every non-exact shortcut
behind it: `qwen_main.c` clears `lm_rows` and `accept_margin` in one place.
