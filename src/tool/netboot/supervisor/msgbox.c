/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* The message box (nb_msgbox.h): netload MSG / DATA / QUIT become notifications for a running app that opened
 * the box through the client library, and RECV reads what the app wrote back. It lives here, in supervisor
 * memory, for the life of the supervisor; every launch resets it before the app core starts. Nothing here touches
 * the app core's life cycle: LOAD_RUN / RERUN / KILL / STATUS and the watchdog are unchanged. */
#include <stdio.h>
#include <string.h>

#include "netboot.h"
#include "xil_cache.h"

#ifdef NB_HOST_TEST /* test/streamload_x86.sh */
#define NB_DSB() __sync_synchronize()
#define NB_DMB() __sync_synchronize()
#define NB_SEV() __sync_synchronize()
#else
#define NB_DSB() __asm__ volatile("dsb ish" ::: "memory")
#define NB_DMB() __asm__ volatile("dmb ish" ::: "memory")
#define NB_SEV() __asm__ volatile("dsb ish\n\tsev" ::: "memory")
#endif

/* A running app that has not opened the box yet is "busy" (retry) for this long, then "rejected". */
#define NB_MSG_OPEN_GRACE_MS 30000U

static struct nb_msgbox s_box;
static uint64_t s_sent; /* end of what the last RECV returned: where an offset-less RECV continues */

void msgbox_reset(void) {
    memset(&s_box, 0, offsetof(struct nb_msgbox, inbox));
    s_sent = 0;
    s_box.magic = NB_MSG_MAGIC;
    s_box.version = NB_MSG_VERSION;
    NB_DSB();
}

void msgbox_fill(struct nb_msg_info_t *info) {
    info->magic = NB_MSG_MAGIC;
    info->version = NB_MSG_VERSION;
    info->box = (uint64_t)(uintptr_t)&s_box;
}

/* The app is running (not parked, not killed) and has the box open. */
static int box_open(void) {
    return (g_nb.state == NETBOOT_ST_RUNNING || g_nb.state == NETBOOT_ST_TIMEOUT) && !apu_parked(NULL) &&
           s_box.app_ready == 1;
}

int msgbox_is_open(void) { return box_open(); }

/* Admission of MSG / DATA / QUIT / RECV whose header just arrived. MSG / DATA get where their payload goes
 * (*dst); a notification is admitted only once the app is done with the previous one. */
int msgbox_admit(uint32_t cmd, uint64_t len, uint8_t **dst, uint32_t *retry_ms, char *msg, size_t n) {
    *dst = NULL;
    *retry_ms = 0;
    if (cmd == NETBOOT_CMD_RECV && s_box.out_head > s_box.out_read)
        return NETBOOT_ACK_OK; /* output of this run left to drain, also after the app returned */
    if (!box_open() && g_nb.state == NETBOOT_ST_RUNNING && !apu_parked(NULL) &&
        nb_now_ms() - g_nb.run_start_ms < NB_MSG_OPEN_GRACE_MS) {
        *retry_ms = 50; /* the app may still be initializing before nb_client_open() */
        snprintf(msg, n, "the app has not opened the message box yet (run %llu ms old): retry shortly",
                 (unsigned long long)(nb_now_ms() - g_nb.run_start_ms));
        return NETBOOT_ACK_BUSY;
    }
    if (!box_open()) {
        snprintf(msg, n,
                 "no app has the message box open (state %u, %s): the running app must call nb_client_open() "
                 "(src/tool/netboot/client/nb_client.h)",
                 (unsigned)g_nb.state,
                 apu_parked(NULL) ? "app core parked"
                 : apu_busy()     ? "app core busy"
                                  : "idle");
        return NETBOOT_ACK_REJECT;
    }
    if (cmd == NETBOOT_CMD_RECV)
        return NETBOOT_ACK_OK;
    if (s_box.ack_seq != s_box.seq) {
        *retry_ms = 20;
        snprintf(msg, n, "the app has not taken notification %u yet (acked %u): retry shortly", (unsigned)s_box.seq,
                 (unsigned)s_box.ack_seq);
        return NETBOOT_ACK_BUSY;
    }
    if (cmd == NETBOOT_CMD_MSG) {
        if (len > NB_MSG_INBOX) {
            snprintf(msg, n, "message of %llu B is larger than the inbox (%u B): send it as DATA",
                     (unsigned long long)len, (unsigned)NB_MSG_INBOX);
            return NETBOOT_ACK_REJECT;
        }
        *dst = s_box.inbox;
    } else if (cmd == NETBOOT_CMD_DATA) {
        if (!s_box.data_buf || len > s_box.data_cap) {
            snprintf(msg, n, "DATA of %llu B: the app's data buffer takes %llu B (nb_client_data_buffer)",
                     (unsigned long long)len, (unsigned long long)s_box.data_cap);
            return NETBOOT_ACK_REJECT;
        }
        *dst = NB_PHYS(s_box.data_buf);
    }
    return NETBOOT_ACK_OK;
}

/* The payload is in place: make it visible and post the notification. Returns its seq. */
uint32_t msgbox_post(uint32_t type, const uint8_t *data, uint64_t len, uint32_t tag) {
    if (data && len)
        Xil_DCacheFlushRange((INTPTR)data, (INTPTR)len); /* the app may map its data buffer uncached */
    s_box.type = type;
    s_box.len = len;
    s_box.tag = tag;
    s_box.posted++;
    NB_DMB(); /* the notification before its seq */
    s_box.seq = s_box.seq + 1;
    NB_SEV();
    return s_box.seq;
}

/* 1 the app is done with notification `seq`, -1 it went away, 0 not yet. */
int msgbox_acked(uint32_t seq) {
    if ((int32_t)(s_box.ack_seq - seq) >= 0)
        return 1;
    return box_open() ? 0 : -1;
}

/* RECV: the host has consumed `offset` bytes of the app's output; copy up to `cap` of the next ones into buf.
 * Returns the byte count (0 none yet), -1 offset beyond what the app wrote. *head = the app's total. */
int64_t msgbox_read(uint64_t offset, uint8_t *buf, uint64_t cap, uint64_t *head) {
    NB_DMB();
    uint64_t h = s_box.out_head;
    *head = h;
    if (offset > h)
        return -1;
    if (offset > s_box.out_read)
        s_box.out_read = offset; /* frees ring space for the app */
    uint64_t n = h - offset;
    if (n > cap)
        n = cap;
    for (uint64_t i = 0; i < n;) {
        uint64_t pos = (offset + i) % NB_MSG_OUT, run = NB_MSG_OUT - pos;
        if (run > n - i)
            run = n - i;
        memcpy(buf + i, s_box.out + pos, run);
        i += run;
    }
    s_sent = offset + n;
    return (int64_t)n;
}

uint64_t msgbox_read_pos(void) { return s_sent; }

/* One line for STATUS. */
void msgbox_describe(char *msg, size_t n) {
    if (!box_open()) {
        snprintf(msg, n, "message box closed");
        return;
    }
    snprintf(msg, n, "message box open (notification %u, acked %u, out %llu B, read %llu B, data buffer %llu B)",
             (unsigned)s_box.seq, (unsigned)s_box.ack_seq, (unsigned long long)s_box.out_head,
             (unsigned long long)s_box.out_read, (unsigned long long)s_box.data_cap);
}
