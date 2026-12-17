/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* Serving mailbox: a resident app on the app core (core 1) answers INFER
 * requests that arrive at the supervisor (core 0) over TCP.
 *
 *   host --INFER(payload)--> supervisor: payload -> NB_MBOX_IN, in_len, req_seq++
 *   app  (polls req_seq != done_seq): reads NB_MBOX_IN, runs, writes NB_MBOX_OUT,
 *        out_len, status, then done_seq = req_seq
 *   supervisor (polls done_seq == req_seq): replies netboot_rep + out_len bytes
 *
 * Both cores of the A78 cluster map DDR inner-shareable cacheable, so plain
 * loads/stores are coherent; a dmb orders the data before the sequence word.
 * The region sits just below the supervisor; an app must keep its heap below
 * NB_MBOX_BASE (the yolo engine's 1 GB heap ends far below). */
#ifndef NETBOOT_SERVE_H
#define NETBOOT_SERVE_H

#include <stdint.h>

#define NB_MBOX_BASE 0x76000000ULL
#define NB_MBOX_MAGIC 0x424D424EU /* 'NBMB' */
#define NB_MBOX_IN (NB_MBOX_BASE + 0x1000ULL)
#define NB_MBOX_IN_MAX (15ULL << 20)
#define NB_MBOX_OUT (NB_MBOX_BASE + (16ULL << 20))
#define NB_MBOX_OUT_MAX (16ULL << 20)
#define NB_SERVE_TIMEOUT_MS 20000U /* the app must answer within this */

struct nb_mbox {
    volatile uint32_t magic;    /* app: NB_MBOX_MAGIC once it serves */
    volatile uint32_t ready;    /* app: 1 = serving, 0 = gone */
    volatile uint32_t req_seq;  /* supervisor: bumped per request */
    volatile uint32_t done_seq; /* app: = req_seq when the answer is in place */
    volatile uint32_t in_len;   /* supervisor */
    volatile uint32_t out_len;  /* app */
    volatile int32_t status;    /* app: 0 ok, < 0 error (message in text) */
    volatile uint32_t infer_us; /* app: time of the inference itself */
    volatile uint32_t served;   /* app: requests answered */
    volatile uint32_t pad[7];
    char text[192]; /* app: model name / last error, NUL terminated */
};

static inline struct nb_mbox *nb_mbox(void) { return (struct nb_mbox *)(uintptr_t)NB_MBOX_BASE; }
static inline void nb_dmb(void) { __asm__ volatile("dmb ish" ::: "memory"); }

#endif
