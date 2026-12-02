/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* Full attention on the AIE: the qwen_gemv kernel's attention mode (aie/qwen_gemv_kernel.cc, QT_*). The K / V
 * cache of every full-attention layer is kept a second time as int8 in the layout one launch streams to the 32
 * cores (512 cache slots per launch, each head's K / V head once per core), so softmax(q . K) V of up to 4 query
 * tokens runs as ceil(slots / 512) launches. Queries, K and V are int8 with a scale per vector; p x V is int8 per
 * 16 slots: the result is close to the fp32 attention, not equal. 4 x 8 mesh only. */
#ifndef QWEN_ATTN_AIE_H
#define QWEN_ATTN_AIE_H

#include "qwen_aie.h"

#ifdef __cplusplus
extern "C" {
#endif

#define QT_MAGIC 0x7fc0a771u
#define QT_D 256    /* head dim */
#define QT_H 16     /* query heads: two cores each */
#define QT_KV 4     /* K / V heads */
#define QT_TOK 16   /* cache slots per chunk */
#define QT_SPAN 512 /* cache slots per launch (32 chunks per core) */
#define QT_Q 4      /* query tokens per launch set */
#define QT_LAUNCH_BYTES ((size_t)(QA_ROWS / 16) * QW_SLICE_CH * QW_CHUNK_BYTES)

typedef struct {
    qa_ctx *a;
    int8_t *kv;    /* [layers][max_launch][QT_LAUNCH_BYTES], the plan's DDR layout */
    uint32_t *map; /* 64-byte unit of the natural launch layout -> its unit in the DDR layout */
    int layers, max_launch;
    int *synced;              /* per layer: cache slots below it are final in kv */
    long launches;            /* attention launches so far */
    double put_s, x_s, aie_s; /* seconds: cache writes, x prep + y read, launches (when a->now is set) */
} qt_ctx;

/* mem: layers x (ctx / QT_SPAN) x QT_LAUNCH_BYTES bytes for the int8 cache (the caller registers it device-only);
 * arrange: the library's aiehlc_plan_arrange (operand 0). Returns 0, or -1 when the plan's layout is not a
 * rearrangement of 64-byte units. */
int qt_init(qt_ctx *t, qa_ctx *a, void *mem, int layers, int ctx, void (*arrange)(int, const void *, void *));
/* cache slots s0 .. s1 - 1 of a layer from the fp32 caches kc / vc ([slot][QT_KV x QT_D]) */
void qt_put(qt_ctx *t, int layer, int s0, int s1, const float *kc, const float *vc);
/* nq (<= QT_Q) query tokens: q [nq][QT_H][QT_D] (normalized, rotated); token i sees the slots below lim[i] and the
 * slot extra[i] (-1: none). out [nq][QT_H][QT_D]. ref != 0: the same arithmetic on the CPU instead of launches. */
void qt_attend(qt_ctx *t, int layer, int nq, const float *q, const int *lim, const int *extra, float *out, int ref);

#ifdef __cplusplus
}
#endif
#endif
