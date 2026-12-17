/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* App side of the netboot message box; see nb_client.h. No BSP dependency: the A78 generic timer for the
 * timeouts, barriers for the box (in supervisor memory, same coherent cluster). */
#include "nb_client.h"

#include <string.h>

/* Filled by the supervisor when it places the app (supervisor/elfload.c patch_msg_info). An initializer keeps it
 * in .data: crt0 would zero a .bss copy after the patch. */
__attribute__((used, aligned(8))) struct nb_msg_info_t nb_msg_info = {0x4E4F4E45U /* "ENON": not filled */, 0, 0};

static struct nb_msgbox *s_box;
static uint32_t s_seen; /* the last notification handed to the app */

#if defined(__aarch64__)
#define NB_DMB() __asm__ volatile("dmb ish" ::: "memory")
#define NB_RELAX() __asm__ volatile("yield" ::: "memory")
static uint64_t now_ticks(void) {
    uint64_t v;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v));
    return v;
}
static uint64_t ticks_per_ms(void) {
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? f / 1000U : 0;
}
#else /* host build of the library (tests) */
#include <time.h>
#define NB_DMB() __sync_synchronize()
#define NB_RELAX() __sync_synchronize()
static uint64_t now_ticks(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}
static uint64_t ticks_per_ms(void) { return 1000000ULL; }
#endif

/* A deadline in timer ticks; 0 = none. A stopped counter (cntfrq 0) waits forever rather than not at all. */
static uint64_t deadline(uint32_t timeout_ms) {
    uint64_t t = ticks_per_ms();
    return timeout_ms && t ? now_ticks() + (uint64_t)timeout_ms * t : 0;
}
static int expired(uint64_t d) { return d && now_ticks() >= d; }

int nb_client_open(void) {
    volatile struct nb_msg_info_t *i = &nb_msg_info;
    if (i->magic != NB_MSG_MAGIC || i->version != NB_MSG_VERSION || !i->box)
        return -1;
    struct nb_msgbox *b = (struct nb_msgbox *)(uintptr_t)i->box;
    if (b->magic != NB_MSG_MAGIC)
        return -1;
    s_box = b;
    s_seen = b->seq; /* anything posted before open is not ours (the box is reset per run: 0) */
    b->ack_seq = s_seen;
    NB_DMB();
    b->app_ready = 1;
    NB_DMB();
    return 0;
}

int nb_client_available(void) { return s_box != NULL; }

int nb_client_data_buffer(void *buf, uint64_t cap) {
    if (!s_box)
        return -1;
    s_box->data_cap = 0; /* never a buffer with the old capacity */
    NB_DMB();
    s_box->data_buf = (uint64_t)(uintptr_t)buf;
    NB_DMB();
    s_box->data_cap = buf ? cap : 0;
    NB_DMB();
    return 0;
}

int nb_client_poll(struct nb_note *n) {
    if (!s_box)
        return -1;
    uint32_t seq = s_box->seq;
    if (seq == s_seen)
        return 0;
    NB_DMB(); /* the notification's fields after its seq */
    n->seq = seq;
    n->type = s_box->type;
    n->tag = s_box->tag;
    n->len = s_box->len;
    n->data = n->type == NB_NOTE_MSG    ? s_box->inbox
              : n->type == NB_NOTE_DATA ? (const uint8_t *)(uintptr_t)s_box->data_buf
                                        : NULL;
    s_seen = seq;
    return 1;
}

int nb_client_wait(struct nb_note *n, uint32_t timeout_ms) {
    if (!s_box)
        return -1;
    uint64_t d = deadline(timeout_ms);
    for (;;) {
        int r = nb_client_poll(n);
        if (r)
            return r;
        if (expired(d))
            return 0;
        NB_RELAX();
    }
}

void nb_client_done(const struct nb_note *n) {
    if (!s_box || !n)
        return;
    NB_DMB(); /* everything read from the inbox before the host may overwrite it */
    s_box->ack_seq = n->seq;
    NB_DMB();
}

int64_t nb_client_send(const void *buf, uint64_t len, uint32_t timeout_ms) {
    if (!s_box)
        return -1;
    const uint8_t *p = (const uint8_t *)buf;
    uint64_t d = deadline(timeout_ms), done = 0, head = s_box->out_head;
    while (done < len) {
        uint64_t room = NB_MSG_OUT - (head - s_box->out_read);
        if (room == 0) {
            if (expired(d))
                break;
            NB_RELAX();
            continue;
        }
        uint64_t pos = head % NB_MSG_OUT, k = len - done;
        if (k > room)
            k = room;
        if (k > NB_MSG_OUT - pos)
            k = NB_MSG_OUT - pos;
        memcpy(s_box->out + pos, p + done, k);
        done += k, head += k;
        NB_DMB(); /* the bytes before the head that publishes them */
        s_box->out_head = head;
    }
    NB_DMB();
    return (int64_t)done;
}

int nb_client_puts(const char *s) { return (int)nb_client_send(s, strlen(s), 0); }

void nb_client_close(void) {
    if (!s_box)
        return;
    NB_DMB();
    s_box->app_ready = 0;
    NB_DMB();
    s_box = NULL;
}
