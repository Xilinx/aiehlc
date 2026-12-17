/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* TCP protocol (netboot_proto.h) on lwIP RAW. One request per connection.
 * The callbacks only move bytes; the work (SHA, placement, launch) runs from
 * server_poll() in the main loop, outside lwIP's call stack.
 *
 * Version 2: as soon as the 64 B header is in, server_poll() answers with a
 * netboot_ack (admitted / busy + time left / past its max / stuck), before any
 * payload, and closes the connection unless admitted. A second connection
 * while one is in progress gets a SERVING ack instead of a reset.
 *
 * LOAD_RUN streams (elfload.c): once the request is admitted (version 2) or its
 * header is in (version 1) the app core is freed, and every payload segment is
 * hashed and placed at its PT_LOAD address as it arrives -- an ELF need not fit
 * in staging. One up to NB_STAGING_SIZE is also copied there for RERUN. A
 * sha256 mismatch answers rc -2 "sha256 mismatch ... NEED_RELOAD" and marks the
 * app area invalid. The wire format (netboot_proto.h) is unchanged. */
#include <stdio.h>
#include <string.h>

#include "lwip/tcp.h"
#include "netboot.h"
#include "netboot_serve.h"
#include "xil_cache.h"
#include "xil_printf.h"

struct conn {
    struct tcp_pcb *pcb;
    struct netboot_req req;
    uint32_t hdr_got;
    uint64_t payload_got;
    uint64_t t_first_ms;
    int ready; /* request complete, waiting for server_poll */
    int acked; /* version 2: admission ack sent */
    /* INFER: posted to the mailbox, then the answer streamed back */
    int infer;
    uint32_t infer_seq;
    uint64_t t_post_ms;
    const uint8_t *out_ptr;
    uint32_t out_left;
    int out_started;
    int streaming; /* LOAD_RUN: s_stream begun, payload is being placed */
    int hdr_bad;   /* header_ok() failed */
    int prep_rc;   /* nb_stream_prepare() failed: answer with this rc */
    uint64_t dropped; /* payload bytes that arrived before the stream could begin */
    uint64_t rd_left; /* MEM_READ: bytes still to send after the reply header */
    const uint8_t *rd_p;
    uint8_t *dst;    /* MSG / DATA: where the admitted payload goes (msgbox_admit) */
    uint32_t posted; /* MSG / DATA / QUIT with NETBOOT_F_WAIT: the notification being waited on */
    uint64_t wait_until_ms;
};

static struct conn s_c;
static int s_busy;
static struct nb_stream s_stream;
static char s_prep_msg[256];

static void conn_reset(void) {
    memset(&s_c, 0, sizeof(s_c));
    s_busy = 0;
}

static void send_ack(struct tcp_pcb *pcb, const struct netboot_ack *ack0, const char *msg) {
    struct netboot_ack ack = *ack0;
    ack.msg_len = msg ? (uint32_t)strlen(msg) : 0;
    tcp_write(pcb, &ack, sizeof(ack), TCP_WRITE_FLAG_COPY);
    if (ack.msg_len)
        tcp_write(pcb, msg, (u16_t)ack.msg_len, TCP_WRITE_FLAG_COPY);
    tcp_output(pcb);
}

static void close_pcb(struct tcp_pcb *pcb) {
    tcp_arg(pcb, NULL);
    tcp_recv(pcb, NULL);
    tcp_err(pcb, NULL);
    if (tcp_close(pcb) != ERR_OK)
        tcp_abort(pcb);
}

static int is_msg_cmd(uint32_t cmd) { return cmd >= NETBOOT_CMD_MSG && cmd <= NETBOOT_CMD_RECV; }
static int has_payload(uint32_t cmd) {
    return cmd == NETBOOT_CMD_LOAD_RUN || cmd == NETBOOT_CMD_MSG || cmd == NETBOOT_CMD_DATA;
}

/* reply() with a binary body of n bytes; bytes_rx / entry as given (message-box commands). */
static void reply_bin(int32_t rc, uint64_t bytes_rx, uint64_t entry, const void *body, uint32_t n) {
    struct netboot_rep rep;
    memset(&rep, 0, sizeof(rep));
    rep.magic = NETBOOT_REP_MAGIC;
    rep.rc = rc;
    rep.bytes_rx = bytes_rx;
    rep.entry = entry;
    rep.state = g_nb.state;
    rep.run_ms = g_nb.state == NETBOOT_ST_RUNNING ? (uint32_t)(nb_now_ms() - g_nb.run_start_ms) : 0;
    rep.runs = g_nb.runs;
    rep.msg_len = n;
    struct tcp_pcb *pcb = s_c.pcb;
    if (pcb) {
        tcp_write(pcb, &rep, sizeof(rep), TCP_WRITE_FLAG_COPY);
        for (uint32_t off = 0; off < n;) { /* n <= NB_RECV_MAX fits the send buffer */
            uint32_t k = n - off > 0x8000U ? 0x8000U : n - off;
            tcp_write(pcb, (const uint8_t *)body + off, (u16_t)k, TCP_WRITE_FLAG_COPY);
            off += k;
        }
        tcp_output(pcb);
        close_pcb(pcb);
    }
    conn_reset();
}

static void reply(int32_t rc, uint32_t rx_ms, uint32_t place_ms, const char *msg) {
    struct netboot_rep rep;
    memset(&rep, 0, sizeof(rep));
    rep.magic = NETBOOT_REP_MAGIC;
    rep.rc = rc;
    rep.bytes_rx = s_c.payload_got;
    rep.rx_ms = rx_ms;
    rep.place_ms = place_ms;
    rep.entry = g_nb.entry;
    rep.state = g_nb.state;
    rep.run_ms = g_nb.state == NETBOOT_ST_RUNNING ? (uint32_t)(nb_now_ms() - g_nb.run_start_ms) : 0;
    rep.runs = g_nb.runs;
    rep.msg_len = msg ? (uint32_t)strlen(msg) : 0;
    struct tcp_pcb *pcb = s_c.pcb;
    if (pcb) {
        tcp_write(pcb, &rep, sizeof(rep), TCP_WRITE_FLAG_COPY);
        if (rep.msg_len)
            tcp_write(pcb, msg, (u16_t)rep.msg_len, TCP_WRITE_FLAG_COPY);
        tcp_output(pcb);
        close_pcb(pcb);
    }
    conn_reset();
}

/* MEM_READ: the reply header, then the bytes as the send buffer allows (server_poll continues) */
static void reply_read(void) {
    struct netboot_rep rep;
    memset(&rep, 0, sizeof(rep));
    rep.magic = NETBOOT_REP_MAGIC;
    rep.bytes_rx = s_c.req.elf_size;
    rep.state = g_nb.state;
    rep.runs = g_nb.runs;
    const uint8_t *p = NB_PHYS(g_nb.mbox_base + s_c.req.reserved);
    Xil_DCacheFlushRange((INTPTR)p, (INTPTR)s_c.req.elf_size); /* the app's latest bytes, from DDR */
    tcp_write(s_c.pcb, &rep, sizeof(rep), TCP_WRITE_FLAG_COPY);
    s_c.rd_p = p;
    s_c.rd_left = s_c.req.elf_size;
}

static void read_pump(void) {
    struct tcp_pcb *pcb = s_c.pcb;
    while (s_c.rd_left) {
        u16_t room = tcp_sndbuf(pcb);
        if (room < 512 || tcp_sndqueuelen(pcb) >= TCP_SND_QUEUELEN - 2)
            break;
        u16_t n = (u16_t)(s_c.rd_left < room ? s_c.rd_left : room);
        if (tcp_write(pcb, s_c.rd_p, n, TCP_WRITE_FLAG_COPY) != ERR_OK)
            break;
        s_c.rd_p += n, s_c.rd_left -= n;
    }
    tcp_output(pcb);
    if (!s_c.rd_left) {
        close_pcb(pcb);
        conn_reset();
    }
}

static void on_err(void *arg, err_t err) {
    (void)arg;
    xil_printf("[netboot] connection error %d, request dropped\r\n", (int)err);
    conn_reset(); /* lwIP already freed the pcb */
}

static int header_ok(char *msg, size_t n) {
    const struct netboot_req *r = &s_c.req;
    if (r->magic != NETBOOT_REQ_MAGIC || r->version < 1 || r->version > NETBOOT_VERSION) {
        snprintf(msg, n, "bad magic/version");
        return 0;
    }
    if (r->cmd == NETBOOT_CMD_INFER && (r->elf_size == 0 || r->elf_size > NB_MBOX_IN_MAX)) {
        snprintf(msg, n, "infer payload %llu exceeds the mailbox %llu", (unsigned long long)r->elf_size,
                 (unsigned long long)NB_MBOX_IN_MAX);
        return 0;
    }
    if (r->cmd == NETBOOT_CMD_MEM_WRITE || r->cmd == NETBOOT_CMD_MEM_READ) {
        if (!g_nb.mbox_size || !(g_nb.state == NETBOOT_ST_RUNNING || g_nb.state == NETBOOT_ST_TIMEOUT) || !apu_busy() ||
            apu_parked(NULL)) {
            snprintf(msg, n, "no mailbox: no running app defines nb_mailbox");
            return 0;
        }
        if (r->elf_size == 0 || r->reserved > g_nb.mbox_size || r->elf_size > g_nb.mbox_size - r->reserved) {
            snprintf(msg, n, "mailbox range +%u..+%llu outside 0..%llu", (unsigned)r->reserved,
                     (unsigned long long)(r->reserved + r->elf_size), (unsigned long long)g_nb.mbox_size);
            return 0;
        }
    }
    if (is_msg_cmd(r->cmd) && r->version < 2) {
        snprintf(msg, n, "message-box commands need protocol version 2");
        return 0;
    }
    if (r->cmd == NETBOOT_CMD_LOAD_RUN && (r->elf_size == 0 || r->elf_size > NB_ELF_MAX)) {
        snprintf(msg, n, "elf_size %llu outside 1..%llu", (unsigned long long)r->elf_size,
                 (unsigned long long)NB_ELF_MAX);
        return 0;
    }
    return 1;
}

/* LOAD_RUN admitted and the app core free: from now on payload is placed. */
static void stream_start(void) {
    uint64_t n = s_c.req.elf_size;
    int keep = n <= NB_STAGING_SIZE; /* RERUN needs the copy */
    g_nb.staged_size = 0;            /* staging is about to be overwritten */
    g_nb.last_elf_size = n;
    elf_stream_begin(&s_stream, n, keep ? NB_PHYS(NB_STAGING_BASE) : NULL, keep ? NULL : NB_PHYS(NB_STAGING_BASE),
                     NB_STAGING_SIZE);
    s_c.streaming = 1;
}

/* Version 1 has no admission step: free the core and begin as soon as the
 * header is in, before the first payload byte (it may share the segment). */
static void on_header(void) {
    static char msg[160];
    s_c.hdr_bad = !header_ok(msg, sizeof(msg));
    if (s_c.hdr_bad || s_c.req.version >= 2 || s_c.req.cmd != NETBOOT_CMD_LOAD_RUN)
        return;
    s_c.prep_rc = nb_stream_prepare(s_prep_msg, sizeof(s_prep_msg));
    if (s_c.prep_rc == 0)
        stream_start();
}

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    if (!p) { /* peer closed before the request completed */
        if (!s_c.ready) {
            tcp_close(pcb);
            conn_reset();
        }
        return ERR_OK;
    }
    if (s_c.t_first_ms == 0)
        s_c.t_first_ms = nb_now_ms();
    for (struct pbuf *q = p; q; q = q->next) {
        const uint8_t *src = (const uint8_t *)q->payload;
        uint32_t len = q->len;
        if (s_c.hdr_got < sizeof(s_c.req)) {
            uint32_t take = sizeof(s_c.req) - s_c.hdr_got;
            take = take < len ? take : len;
            memcpy((uint8_t *)&s_c.req + s_c.hdr_got, src, take);
            s_c.hdr_got += take, src += take, len -= take;
            if (s_c.hdr_got == sizeof(s_c.req))
                on_header();
        }
        const int infer = s_c.req.cmd == NETBOOT_CMD_INFER;
        if (len && s_c.hdr_got == sizeof(s_c.req) && (has_payload(s_c.req.cmd) || infer)) {
            uint64_t room = s_c.req.elf_size - s_c.payload_got;
            uint32_t take = (uint32_t)(len < room ? len : room);
            if (infer) {
                if (s_c.req.elf_size <= NB_MBOX_IN_MAX)
                    memcpy((uint8_t *)(uintptr_t)NB_MBOX_IN + s_c.payload_got, src, take);
            } else if (s_c.req.cmd != NETBOOT_CMD_LOAD_RUN) { /* MSG / DATA: straight into the box / data buffer */
                if (s_c.dst)
                    memcpy(s_c.dst + s_c.payload_got, src, take);
                else
                    s_c.dropped += take;
            } else if (s_c.streaming) {
                if (elf_stream_feed(&s_stream, src, take) != 0)
                    s_c.ready = 1; /* rejected (headers, bounds): answer now */
            } else {
                s_c.dropped += take;
            }
            s_c.payload_got += take;
        } else if (len && s_c.hdr_got == sizeof(s_c.req) && s_c.req.cmd == NETBOOT_CMD_MEM_WRITE) {
            uint64_t room = s_c.req.elf_size - s_c.payload_got;
            uint32_t take = (uint32_t)(len < room ? len : room);
            /* range checked by header_ok (v1) / admit (v2) before anything lands: hdr_bad drops it */
            if (!s_c.hdr_bad && (s_c.req.version < 2 || s_c.acked))
                memcpy(NB_PHYS(g_nb.mbox_base + s_c.req.reserved + s_c.payload_got), src, take);
            else
                s_c.dropped += take;
            s_c.payload_got += take;
        }
    }
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    const int pl = has_payload(s_c.req.cmd) || s_c.req.cmd == NETBOOT_CMD_INFER ||
                   s_c.req.cmd == NETBOOT_CMD_MEM_WRITE;
    if (s_c.hdr_got == sizeof(s_c.req) && (!pl || s_c.payload_got >= s_c.req.elf_size || s_c.hdr_bad || s_c.prep_rc ||
                                           (s_c.req.cmd == NETBOOT_CMD_INFER && s_c.req.elf_size > NB_MBOX_IN_MAX)))
        s_c.ready = 1;
    return ERR_OK;
}

/* Another client's request is still in progress (one at a time): tell this one
 * when to come back instead of resetting it. A version-1 client reads this as a
 * bad reply magic, which it already treated as an error. */
static void refuse_serving(struct tcp_pcb *pcb) {
    static char msg[160];
    struct netboot_ack ack;
    nb_fill_ack(&ack);
    ack.verdict = NETBOOT_ACK_SERVING;
    uint64_t age = s_c.t_first_ms ? nb_now_ms() - s_c.t_first_ms : 0;
    ack.retry_after_ms = 500U;
    snprintf(msg, sizeof(msg), "supervisor busy with another client's request (%llu ms in): retry shortly",
             (unsigned long long)age);
    send_ack(pcb, &ack, msg);
    close_pcb(pcb);
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
    if (err != ERR_OK || !pcb)
        return ERR_VAL;
    if (s_busy) { /* one request at a time */
        refuse_serving(pcb);
        return ERR_OK;
    }
    conn_reset();
    s_busy = 1;
    s_c.pcb = pcb;
    tcp_arg(pcb, &s_c);
    tcp_recv(pcb, on_recv);
    tcp_err(pcb, on_err);
    return ERR_OK;
}

int server_init(void) {
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_ANY);
    if (!pcb)
        return -1;
    if (tcp_bind(pcb, IP_ANY_TYPE, NETBOOT_PORT) != ERR_OK)
        return -2;
    pcb = tcp_listen(pcb);
    if (!pcb)
        return -3;
    tcp_accept(pcb, on_accept);
    return 0;
}

static void handle_load_run(uint32_t rx_ms) {
    static char msg[256];
    if (s_c.prep_rc) {
        reply(s_c.prep_rc, rx_ms, 0, s_prep_msg);
        return;
    }
    if (!s_c.streaming || s_c.dropped) {
        reply(-1, rx_ms, 0, "payload arrived before the request was admitted (version 2: wait for the ack)");
        return;
    }
    uint64_t t0 = nb_now_ms(), entry = 0;
    int rc = elf_stream_finish(&s_stream, s_c.req.sha256, &entry, msg, sizeof(msg));
    if (rc != 0) {
        g_nb.staged_size = 0;
        if (s_stream.wrote)
            g_nb.app_valid = 0; /* the old image is partly overwritten */
        xil_printf("[netboot] LOAD_RUN %llu B rejected, rc %d: %s\r\n", (unsigned long long)s_c.req.elf_size,
                   rc == -2 ? -2 : -3, msg);
        reply(rc == -2 ? -2 : -3, rx_ms, (uint32_t)(nb_now_ms() - t0), msg);
        return;
    }
    g_nb.staged_size = s_stream.stage ? s_c.req.elf_size : 0;
    xil_printf("[netboot] LOAD_RUN %llu B received and placed in %u ms (stream=1, staging copy %s), sha256 ok\r\n",
               (unsigned long long)s_c.req.elf_size, rx_ms, s_stream.stage ? "kept" : "none");
    uint32_t place_ms = (uint32_t)(nb_now_ms() - t0);
    rc = nb_launch_streamed(&s_stream, entry, s_c.req.max_run_ms, &place_ms, msg, sizeof(msg));
    reply(rc, rx_ms, place_ms, msg);
}

/* MSG / DATA / QUIT: the payload is in place (admission checked the app is ready for it): post the
 * notification. With NETBOOT_F_WAIT the reply waits (server_poll keeps calling) until the app took it. */
#define NB_WAIT_DEFAULT_MS 1000U
static uint64_t wait_ms(void) { return s_c.req.max_run_ms ? s_c.req.max_run_ms : NB_WAIT_DEFAULT_MS; }

static void handle_note(void) {
    static const uint32_t type_of[] = {
        [NETBOOT_CMD_MSG] = NB_NOTE_MSG, [NETBOOT_CMD_DATA] = NB_NOTE_DATA, [NETBOOT_CMD_QUIT] = NB_NOTE_QUIT};
    if (!s_c.posted) {
        if (s_c.dropped || (has_payload(s_c.req.cmd) && s_c.payload_got != s_c.req.elf_size)) {
            static const char m[] = "payload incomplete or sent before the ack";
            reply_bin(-1, s_c.payload_got, 0, m, sizeof(m) - 1);
            return;
        }
        s_c.posted = msgbox_post(type_of[s_c.req.cmd], s_c.dst, s_c.payload_got, s_c.req.reserved);
        s_c.wait_until_ms = nb_now_ms() + wait_ms();
        if (!(s_c.req.flags & NETBOOT_F_WAIT)) {
            reply_bin(0, s_c.payload_got, s_c.posted, NULL, 0);
            return;
        }
    }
    int a = msgbox_acked(s_c.posted);
    if (a == 0 && nb_now_ms() < s_c.wait_until_ms)
        return; /* still waiting: server_poll calls again */
    static const char *why[] = {"posted, not taken within the wait", "taken by the app", "the app went away"};
    const char *m = why[a == 1 ? 1 : a < 0 ? 2 : 0];
    reply_bin(a == 1 ? 0 : a < 0 ? -7 : -6, s_c.payload_got, s_c.posted, m, (uint32_t)strlen(m));
}

/* RECV: the app's output after the host's offset; with NETBOOT_F_WAIT wait for some. */
#define NB_RECV_MAX 16384U
static void handle_recv(void) {
    static uint8_t buf[NB_RECV_MAX];
    uint64_t off = s_c.req.elf_size == UINT64_MAX ? msgbox_read_pos() : s_c.req.elf_size, head = 0;
    if (!s_c.wait_until_ms)
        s_c.wait_until_ms = nb_now_ms() + wait_ms();
    int64_t n = msgbox_read(off, buf, NB_RECV_MAX, &head);
    if (n < 0) {
        static char m[120];
        snprintf(m, sizeof(m), "offset %llu beyond the %llu B the app wrote (a new run starts at 0)",
                 (unsigned long long)off, (unsigned long long)head);
        reply_bin(-1, head, head, m, (uint32_t)strlen(m));
        return;
    }
    if (n == 0 && (s_c.req.flags & NETBOOT_F_WAIT) && msgbox_is_open() && nb_now_ms() < s_c.wait_until_ms)
        return;
    reply_bin(msgbox_is_open() ? 0 : 1, off + (uint64_t)n, head, buf, (uint32_t)n);
}

/* Version 2: answer the header before the payload. 1 = admitted, go on. */
static int admit(void) {
    static char msg[256];
    struct netboot_ack ack;
    if (!header_ok(msg, sizeof(msg))) {
        nb_fill_ack(&ack);
        ack.verdict = NETBOOT_ACK_REJECT;
    } else {
        nb_admit(s_c.req.cmd, s_c.req.flags, &ack, msg, sizeof(msg));
        if (ack.verdict == NETBOOT_ACK_OK && is_msg_cmd(s_c.req.cmd)) {
            uint32_t retry = 0;
            ack.verdict = msgbox_admit(s_c.req.cmd, s_c.req.elf_size, &s_c.dst, &retry, msg, sizeof(msg));
            ack.retry_after_ms = retry;
        }
        if (ack.verdict == NETBOOT_ACK_OK && s_c.req.cmd == NETBOOT_CMD_LOAD_RUN) {
            int rc = nb_stream_prepare(msg, sizeof(msg)); /* before the first byte is placed */
            if (rc != 0) {
                nb_fill_ack(&ack);
                ack.verdict = rc == -5 ? NETBOOT_ACK_STUCK : NETBOOT_ACK_REJECT;
            } else {
                stream_start();
            }
        }
    }
    send_ack(s_c.pcb, &ack, msg);
    s_c.acked = 1;
    if (ack.verdict == NETBOOT_ACK_OK) {
        s_c.t_first_ms = nb_now_ms(); /* rx_ms: the payload, not the admission */
        return 1;
    }
    xil_printf("[netboot] request (cmd %u) not admitted, verdict %d: %s\r\n", (unsigned)s_c.req.cmd, (int)ack.verdict,
               msg);
    close_pcb(s_c.pcb);
    conn_reset();
    return 0;
}

/* INFER: hand the payload (already in NB_MBOX_IN) to the serving app. */
static void infer_post(void) {
    struct nb_mbox *mb = nb_mbox();
    if (g_nb.state != NETBOOT_ST_RUNNING || mb->magic != NB_MBOX_MAGIC || !mb->ready) {
        reply(-4, 0, 0, "no serving app on the app core (start one that sets the netboot_serve.h mailbox)");
        return;
    }
    mb->in_len = (uint32_t)s_c.req.elf_size;
    nb_dmb();
    s_c.infer_seq = mb->req_seq + 1U;
    mb->req_seq = s_c.infer_seq;
    nb_dmb();
    s_c.infer = 1;
    s_c.t_post_ms = nb_now_ms();
}

/* INFER: once the app answered, stream netboot_rep + its output (as much as
 * the send buffer takes per poll), then close. */
static void infer_pump(void) {
    struct nb_mbox *mb = nb_mbox();
    struct tcp_pcb *pcb = s_c.pcb;
    if (!s_c.out_started) {
        if (mb->done_seq != s_c.infer_seq) {
            if (nb_now_ms() - s_c.t_post_ms > NB_SERVE_TIMEOUT_MS)
                reply(-5, 0, 0, "the serving app did not answer in time");
            return;
        }
        nb_dmb();
        struct netboot_rep rep;
        memset(&rep, 0, sizeof(rep));
        rep.magic = NETBOOT_REP_MAGIC;
        rep.rc = mb->status;
        rep.bytes_rx = s_c.payload_got;
        rep.rx_ms = (uint32_t)(nb_now_ms() - s_c.t_post_ms);
        rep.place_ms = mb->infer_us;
        rep.entry = g_nb.entry;
        rep.state = g_nb.state;
        rep.runs = mb->served;
        s_c.out_ptr = mb->status == 0 ? (const uint8_t *)(uintptr_t)NB_MBOX_OUT : (const uint8_t *)mb->text;
        s_c.out_left = mb->status == 0 ? mb->out_len : (uint32_t)strnlen(mb->text, sizeof(mb->text));
        if (s_c.out_left > NB_MBOX_OUT_MAX)
            s_c.out_left = 0;
        rep.msg_len = s_c.out_left;
        tcp_write(pcb, &rep, sizeof(rep), TCP_WRITE_FLAG_COPY);
        s_c.out_started = 1;
    }
    while (s_c.out_left) {
        uint32_t room = tcp_sndbuf(pcb);
        if (room < 1024U)
            break;
        uint32_t n = s_c.out_left < room ? s_c.out_left : room;
        n = n < 16384U ? n : 16384U;
        if (tcp_write(pcb, s_c.out_ptr, (u16_t)n, TCP_WRITE_FLAG_COPY | TCP_WRITE_FLAG_MORE) != ERR_OK)
            break;
        s_c.out_ptr += n;
        s_c.out_left -= n;
    }
    tcp_output(pcb);
    if (!s_c.out_left) {
        close_pcb(pcb);
        conn_reset();
    }
}

void server_poll(void) {
    static char msg[256];
    if (!s_busy)
        return;
    if (s_c.infer) {
        infer_pump();
        return;
    }
    if (s_c.rd_p) { /* MEM_READ streaming out */
        if (s_c.pcb)
            read_pump();
        return;
    }
    if (!s_c.acked && s_c.hdr_got == sizeof(s_c.req) && s_c.req.version >= 2 && !admit())
        return;
    if (!s_c.ready)
        return;
    if (!header_ok(msg, sizeof(msg))) {
        reply(-1, 0, 0, msg);
        return;
    }
    uint32_t rx_ms = (uint32_t)(nb_now_ms() - s_c.t_first_ms);
    switch (s_c.req.cmd) {
    case NETBOOT_CMD_LOAD_RUN:
        handle_load_run(rx_ms);
        break;
    case NETBOOT_CMD_RERUN: {
        uint32_t place_ms = 0;
        if (g_nb.staged_size) {
            int rc = nb_launch(s_c.req.max_run_ms, &place_ms, msg, sizeof(msg));
            reply(rc, 0, place_ms, msg);
        } else if (g_nb.last_elf_size > NB_STAGING_SIZE) {
            snprintf(msg, sizeof(msg),
                     "NEED_RELOAD: the last ELF (%llu B) is larger than staging (%llu B); it was placed as it "
                     "streamed in and no copy was kept: send LOAD_RUN again",
                     (unsigned long long)g_nb.last_elf_size, (unsigned long long)NB_STAGING_SIZE);
            xil_printf("[netboot] RERUN refused: %s\r\n", msg);
            reply(-3, 0, 0, msg);
        } else {
            reply(-3, 0, 0, "nothing staged; send LOAD_RUN first (NEED_RELOAD)");
        }
        break;
    }
    case NETBOOT_CMD_INFER:
        infer_post();
        break;
    case NETBOOT_CMD_MEM_WRITE:
        if (s_c.dropped) {
            reply(-1, rx_ms, 0, "payload arrived before the request was admitted (version 2: wait for the ack)");
            break;
        }
        Xil_DCacheFlushRange((INTPTR)NB_PHYS(g_nb.mbox_base + s_c.req.reserved), (INTPTR)s_c.req.elf_size);
        reply(0, rx_ms, 0, NULL);
        break;
    case NETBOOT_CMD_MEM_READ:
        reply_read();
        read_pump();
        break;
    case NETBOOT_CMD_KILL:
        reply(nb_kill("KILL command"), 0, 0, "app core powered down");
        break;
    case NETBOOT_CMD_MSG:
    case NETBOOT_CMD_DATA:
    case NETBOOT_CMD_QUIT:
        handle_note();
        break;
    case NETBOOT_CMD_RECV:
        handle_recv();
        break;
    case NETBOOT_CMD_STATUS: {
        int32_t xrc = 0;
        int parked = apu_parked(&xrc);
        snprintf(msg, sizeof(msg), "pm %s, staged %llu B, app core %s", apu_available() ? "ok" : "UNAVAILABLE",
                 (unsigned long long)g_nb.staged_size,
                 parked       ? "parked"
                 : apu_busy() ? "busy"
                              : "free");
        size_t n = strlen(msg);
        if (parked)
            snprintf(msg + n, sizeof(msg) - n, " (exit rc %d)", (int)xrc);
        else if (apu_busy() && g_nb.runs)
            snprintf(msg + n, sizeof(msg) - n, " (run %u: %llu ms of its %u ms max)", (unsigned)g_nb.runs,
                     (unsigned long long)(nb_now_ms() - g_nb.run_start_ms), (unsigned)g_nb.timeout_ms);
        n = strlen(msg);
        if (g_nb.last_elf_size && !g_nb.app_valid && (parked || !apu_busy()))
            snprintf(msg + n, sizeof(msg) - n, "; app area invalid (NEED_RELOAD)");
        n = strlen(msg);
        if (msgbox_is_open() && n + 2 < sizeof(msg)) {
            snprintf(msg + n, sizeof(msg) - n, "; ");
            msgbox_describe(msg + n + 2, sizeof(msg) - n - 2);
        }
    }
        reply(0, 0, 0, msg);
        break;
    default:
        reply(-1, 0, 0, "unknown command");
    }
}
