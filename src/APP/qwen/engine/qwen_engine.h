/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* Qwen3.5 text decoder (Gated DeltaNet + gated attention) over a qwen weight blob.
 * Portable C99: the same file runs on x86 (check against the torch reference) and on the baremetal A78. */
#ifndef QWEN_ENGINE_H
#define QWEN_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#include "qwen_blob.h"

#ifdef __cplusplus
extern "C" {
#endif

#define QW_MAX_SEG 8 /* blob segments */

typedef float qw_state_t; /* the DeltaNet recurrent state (fp16 storage measured slower on the A78) */

typedef struct {
    const char *name;
    int type, rows, cols;
    int prow; /* Q4G64: rows padded to a multiple of 4096 (blocks exist for all of them) */
    int srow; /* the stored matrix's prow (0: prow). A view of a matrix's first rows (the draft's lm_head) has a
               * smaller prow; the launch groups are the stored matrix's */
    const uint8_t *data;
} qw_mat;

/* y[t][rows] = W . x[t][cols] for t < n (W4A8: x quantized per 64 to int8, int32 per group, fp32 scaled sum). */
typedef void (*qw_matmul_fn)(void *ctx, const qw_mat *w, const float *x, int n, float *y);

typedef struct {
    qw_mat in_norm, post_norm, mlp_gu, mlp_down;
    int full;
    /* linear attention */
    qw_mat qkvz, ab, conv, A_log, dt_bias, la_norm, la_out;
    /* full attention */
    qw_mat qkv, q_norm, k_norm, o;
} qw_layer;

typedef struct {
    const uint8_t *seg[QW_MAX_SEG]; /* the blob's segments */
    int nseg;
    size_t seg_bytes;
    /* the blob's launch group: a Q4G64 matrix's launches are laid out in groups of this many (per K slice, from
     * its first launch; the last group may be smaller), each read as ONE transfer per shim channel. An engine
     * must launch them that way (qa_ctx.group) -- a group's launches cannot be launched one by one. */
    int launch_group;
    int layers, hidden, ffn, heads, kv_heads, head_dim, vocab;
    int la_kh, la_vh, la_kd, la_vd, conv_k, mtp;
    float eps, theta, rope_frac;
    qw_mat embed, final_norm, lm_head;
    const int32_t *lm_perm; /* lm_head row -> token id (rows in frequency order), or NULL */
    qw_layer *layer;
    /* state */
    int max_ctx;
    float *kcache, *vcache; /* [full layer][ctx][kv_heads * head_dim] */
    qw_state_t *la_state;   /* [2][la layer][v heads][k dim][v dim]: two banks, la_cur[layer] is live */
    unsigned char *la_cur;
    float *la_sigma;         /* [2][la layer][v heads]: the state is sigma x the stored matrix (lazy decay) */
    float *conv_state;       /* [la layer][conv channels][conv_k - 1] */
    int n_full, n_la, *slot; /* layer -> its index among full / linear layers */
    /* scratch (sized for max_batch tokens) */
    int max_batch;
    float *x, *xn, *buf0, *buf1, *buf2;
    float *logits;  /* [QW_MAX_LOG][vocab]: the last nlog tokens of a forward */
    float *hid;     /* [max_batch][hidden]: every token's last hidden state, after the final norm */
    float *hid_pre; /* [max_batch][hidden]: the same before the final norm */
    /* speculative decoding: tokens after ckpt_t of a forward update the DeltaNet state into the other bank
     * (qw_commit makes it live, qw_rollback drops it); the conv state is checkpointed by copy */
    float *conv_ckpt;
    int ckpt_t;
    /* a branch token of the next qw_forward_ex (its last token, an alternative to the token after ckpt_t; -1:
     * none -- reset by every forward), see qw_commit_branch */
    int branch_t;
    int spec_branch; /* qw_generate: carry the first draft's second choice as a branch token (exact) */
    int mtp_second;  /* the last draft's second choice (with spec_branch) */
    /* what the tokens after ckpt_t did to each DeltaNet layer, to keep only the first j of them
     * (qw_commit_partial): [la layer][QW_MAX_SPEC] x (k: key dims, kv: value dims, sig / keep: v heads, in: conv
     * channels) */
    float *rec_k, *rec_kv, *rec_sig, *rec_keep, *rec_in;
    int spec_k;     /* drafts per speculative step, 1 .. QW_MAX_SPEC (qw_generate) */
    int spec_adapt; /* > 0: one more draft (up to QW_MAX_SPEC) after this many passes in a row whose drafts were all
                     * accepted; 0: always spec_k drafts */
    /* DeltaNet scratch, [max_batch] x (conv channels / key dims / key dims): a forward's tokens, so the head loop
     * can run outside the token loop (one pass over each head's state per forward) */
    float *dn_conv, *dn_q, *dn_k;
    /* MTP (multi-token prediction) head: one full-attention layer with its own KV cache */
    qw_layer mtp_layer;
    qw_mat mtp_fc, mtp_norm_e, mtp_norm_h, mtp_norm;
    float *mtp_k, *mtp_v, *mlogits;
    int mtp_hid_pre; /* feed the MTP the hidden state before (1) or after (0) the final norm */
    int mtp_pos_off; /* the MTP layer's position: the hidden's position + mtp_pos_off */
    int lm_rows;     /* 0: exact. > 0: the next token is picked among the first lm_rows rows of the frequency-ordered
                      * lm_head only (NOT exact: a rarer token cannot be emitted) -- fewer lm_head launches per pass */
    int lm_n;        /* rows of the last lm_head call (the stride of logits) */
    /* > 0 (NOT greedy-exact): a draft is also accepted when the model rates it within this many logits of its
     * best token. 0: only the best token (the greedy sequence, given lm_rows). */
    float accept_margin;
    int32_t *lm_row; /* token id -> lm_head row (built on first use) */
    int mtp_vocab;   /* the draft picks among token ids < mtp_vocab only (0: all): fewer lm_head rows per draft */
    int mtp_fill;    /* after an accepted draft, also enter the skipped (token, hidden) pair in the MTP's KV cache */
    qw_matmul_fn matmul;
    void *matmul_ctx;
    /* optional worker cores: par(fn, ctx) runs fn(ctx, p, n) for p = 0 .. n - 1 in parallel and returns when all
     * are done (parts are independent; the board's qw_smp_run). NULL: the CPU parts run serially. */
    void (*par)(void (*fn)(void *ctx, int part, int nparts), void *ctx);
    /* optional: the full-attention heads on an accelerator once a pass reaches attn_min cache slots (the board's
     * AIE attention, engine/qwen_attn_aie.c). attn_sync brings the accelerator's copy of a layer's K / V cache
     * up to slot pos + n; attn_run computes nq (<= 4) query tokens: q [nq][heads][head_dim] normalized and
     * rotated, token i sees the slots below lim[i] and the slot extra[i] (-1: none); out [nq][heads][head_dim]. */
    void (*attn_sync)(void *ctx, int layer, const float *kc, const float *vc, int pos, int n);
    void (*attn_run)(void *ctx, int layer, int nq, const float *q, const int *lim, const int *extra, float *out);
    void *attn_ctx;
    int attn_min;
    /* attn_check != 0: every accelerated attention is also computed here in fp32 and compared (sums of squares of
     * the difference and of the fp32 result, before the gates; the accelerator's result is the one used) */
    int attn_check;
    double attn_err2, attn_ref2;
    double attn_diag[8]; /* check: error sums of the variants, score error sum / count, the largest score */
    long attn_calls;
    /* optional profile: seconds per part (QW_P_*), when now is set */
    double (*now)(void);
    double prof[12];
} qw_model;

enum {
    QW_P_MATMUL,
    QW_P_AB,
    QW_P_DELTANET,
    QW_P_ATTN,
    QW_P_MLPACT,
    QW_P_NORM,
    QW_P_LM,
    QW_P_DN_CONV,
    QW_P_DN_HEADS,
    QW_P_N
};

#define QW_MAX_LOG 4  /* logits rows of one forward: the verified tokens of a speculative step */
#define QW_MAX_SPEC 3 /* drafts per speculative step (QW_MAX_LOG - 1) */

/* Bind a blob in memory (not copied). Returns 0, or -1 with a message in err. */
int qw_open(qw_model *m, const void *blob, size_t size, int max_ctx, int max_batch, char *err, size_t errn);
/* The same for a blob whose segments (QWC_SEG_MB each, header in segment 0) sit at seg[0 .. nseg - 1]. */
int qw_open_seg(qw_model *m, const void *const *seg, int nseg, int max_ctx, int max_batch, char *err, size_t errn);
void qw_close(qw_model *m);
void qw_reset(qw_model *m);
/* Run n tokens starting at position pos; logits of the last one in m->logits (vocab floats). */
int qw_forward(qw_model *m, const int *tok, int n, int pos);
/* The same with logits for the last nlog (<= QW_MAX_LOG) tokens (m->logits[i * vocab], oldest first), and the
 * recurrent state checkpointed after token ckpt_t (-1: none) for qw_rollback. */
int qw_forward_ex(qw_model *m, const int *tok, int n, int pos, int nlog, int ckpt_t);
/* After a qw_forward_ex(ckpt_t) whose last token was a branch (m->branch_t set before the call) that is the true
 * token after the checkpoint token: the state after [.., checkpoint token, branch token]. */
void qw_commit_branch(qw_model *m, int pos, int ckpt_t, int branch_t);
/* After a qw_forward_ex with ckpt_t >= 0: keep its tokens after ckpt_t (commit) or drop them (rollback). */
void qw_commit(qw_model *m);
void qw_rollback(qw_model *m);
/* After a qw_forward_ex with ckpt_t = 0 over 1 + nspec tokens: keep the first j tokens after the checkpoint (j = 0:
 * qw_rollback, j = nspec: qw_commit); the DeltaNet state is replayed bit-exactly from the recorded updates. */
void qw_commit_partial(qw_model *m, int j, int nspec);
/* MTP: n pairs (next token tok[i], hidden hid[i] of the token before it at position pos + i); fills the MTP
 * KV cache and, when want, returns the argmax of the last pair's logits (m->mlogits): the draft. */
int qw_mtp(qw_model *m, const int *tok, const float *hid, int n, int pos, int want);
int qw_argmax(const float *v, int n);
/* the greedy token of lm_head logits (row index mapped through lm_perm) */
int qw_token(const qw_model *m, const float *logits, int rows);

typedef struct {
    int emitted, steps, drafted, accepted;
    int branched; /* of accepted: branch tokens (the first draft's second choice) */
    int near;     /* of accepted: drafts within accept_margin of the best token, not the best */
    double prefill_s, decode_s;
} qw_gen_stats;
typedef void (*qw_emit_fn)(void *ctx, int tok);
/* Greedy generation: prefill the prompt (max_batch tokens per forward), then emit up to ngen tokens, stopping
 * after a token in stop[]. spec: the MTP drafts one token per step and the main model verifies it together with
 * the previous one (one weight pass for two tokens); the output is the plain greedy output. now: a clock (s). */
int qw_generate(qw_model *m, const int *prompt, int n, int ngen, int spec, const int *stop, int nstop, qw_emit_fn emit,
                void *ctx, double (*now)(void), qw_gen_stats *st);

/* The CPU W4A8 matmul (the reference the AIE kernel is checked against). */
void qw_matmul_cpu(void *ctx, const qw_mat *w, const float *x, int n, float *y);
/* Pieces of it for another CPU implementation: the chunk (QW_CHUNK_G groups of 16 rows x 64 k, then their scales)
 * holding group g of row block rb, and the activation quantizer (per 64: int8 q, scale s). */
const uint8_t *qw_q4_chunk(const qw_mat *w, int rb, int g);
void qw_quant_act(const float *x, int K, int8_t *q, float *s);
/* benchmark: seconds of the full-attention heads of the first full layer for n tokens at position pos; fill: new
 * pseudo-random cache and queries first; accel: through m->attn_run. out: [n][heads x head_dim] or NULL */
double qw_attn_bench(qw_model *m, int pos, int n, float *out, int accel, int fill);
float qw_f16(uint16_t h);
float qw_bf16(uint16_t h);

#ifdef __cplusplus
}
#endif
#endif
