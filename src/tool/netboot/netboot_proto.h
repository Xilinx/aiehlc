/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* Wire protocol shared by the netboot supervisor (board) and netload.py (host).
 * Little endian, packed. Keep in step with netload.py's struct formats.
 *
 * One request per TCP connection:
 *   host  -> board  struct netboot_req (64 B)
 *   board -> host   struct netboot_ack (48 B + msg)    version >= 2 only, sent as
 *                   soon as the header is in, BEFORE any payload: is the request
 *                   admitted, and if not, how long until it would be
 *   host  -> board  payload (LOAD_RUN, only when the ack verdict is OK)
 *   board -> host   struct netboot_rep (48 B + msg)    only when admitted
 * A version-1 request gets no ack (the old exchange, unchanged). */
#ifndef NETBOOT_PROTO_H
#define NETBOOT_PROTO_H

#include <stdint.h>

#define NETBOOT_PORT 5155
#define NETBOOT_REQ_MAGIC 0x3154424EU /* 'NBT1' */
#define NETBOOT_REP_MAGIC 0x3152424EU /* 'NBR1' */
#define NETBOOT_ACK_MAGIC 0x3141424EU /* 'NBA1' */
#define NETBOOT_VERSION 2             /* the supervisor also accepts version 1 */

#define NETBOOT_DEFAULT_MAX_RUN_MS 60000U /* a run's limit when the request says 0 */

enum netboot_cmd {
    NETBOOT_CMD_LOAD_RUN = 1, /* payload = ELF; place, start on the app core */
    NETBOOT_CMD_RERUN = 2,    /* re-place the staged ELF and start again */
    NETBOOT_CMD_KILL = 3,     /* force the app core down */
    NETBOOT_CMD_STATUS = 4,
    /* App mailbox (the running app's `nb_mailbox` object, its symbol size = the window; nothing else is reachable):
     * netboot_req.reserved = byte offset inside the mailbox, elf_size = byte count. Only while the app that defines
     * it runs. WRITE: the payload is copied there, then the range is cleaned to DDR. READ: the reply (rc 0,
     * bytes_rx = count, msg_len 0) is followed by count raw bytes. A supervisor without these answers rc -1
     * "unknown command". */
    NETBOOT_CMD_MEM_WRITE = 5,
    NETBOOT_CMD_MEM_READ = 6,
    /* the message box (nb_msgbox.h), for a running app that opened it with the client library; never change
     * the app core's state. Version 2 only. */
    NETBOOT_CMD_MSG = 7,   /* payload (<= NB_MSG_INBOX) -> the box's inbox, notification NB_NOTE_MSG; reserved = tag */
    NETBOOT_CMD_DATA = 8,  /* payload -> the app's registered data buffer, notification NB_NOTE_DATA; reserved = tag */
    NETBOOT_CMD_QUIT = 9,  /* notification NB_NOTE_QUIT, no payload: the app should return from main */
    NETBOOT_CMD_RECV = 10, /* the app's output: elf_size = bytes already consumed (UINT64_MAX = right after
                            * what the last RECV returned); reply msg = the next bytes (binary), bytes_rx = the new
                            * offset, entry = what the app has written in all */
    NETBOOT_CMD_INFER = 11, /* payload (elf_size bytes) -> the serving app's mailbox (netboot_serve.h);
                             * reply: rc = app status, place_ms = app inference us, msg = its output.
                             * Was 5, then 7, before the app mailbox commands took 5 and 6 and the message box
                             * 7..10: a supervisor and a client (aie_serve.py) must come from the same tree. */
};
#define NETBOOT_MBOX_MAX 0x10000000ULL /* largest accepted nb_mailbox (256 MiB) */

/* netboot_req.flags */
#define NETBOOT_F_FORCE 0x1U /* terminate an app that ran past its max_run_ms to take the core */
#define NETBOOT_F_WAIT                                                                                                 \
    0x2U /* MSG / DATA / QUIT: reply once the app took the notification; RECV: wait for output.                        \
          * max_run_ms = how long to wait (0 = 1 s) */

enum netboot_state {
    NETBOOT_ST_IDLE = 0,
    NETBOOT_ST_RUNNING = 1,
    NETBOOT_ST_KILLED = 2,  /* by KILL or by a forced run */
    NETBOOT_ST_TIMEOUT = 3, /* ran past its max_run_ms (the core may still be running) */
    NETBOOT_ST_EXITED = 4,  /* app returned from main; core parked and reusable */
};

/* netboot_ack.verdict */
enum netboot_verdict {
    NETBOOT_ACK_OK = 0,       /* admitted: send the payload (LOAD_RUN), then read the reply */
    NETBOOT_ACK_BUSY = 1,     /* an app is running within its max: retry after retry_after_ms */
    NETBOOT_ACK_OVERTIME = 2, /* the app ran past its max: resend with NETBOOT_F_FORCE to terminate it */
    NETBOOT_ACK_STUCK = 3,    /* forced, but this PDI cannot stop the app core: park it over JTAG
                               * (stop, rst -proc, pc = park_addr, con) or re-bootstrap the board */
    NETBOOT_ACK_SERVING = 4,  /* another client's request is in progress: retry after retry_after_ms */
    NETBOOT_ACK_REJECT = -1,  /* malformed request */
};

/* netboot_ack.core */
enum netboot_core { NETBOOT_CORE_FREE = 0, NETBOOT_CORE_PARKED = 1, NETBOOT_CORE_BUSY = 2 };

struct netboot_req { /* 64 bytes */
    uint32_t magic;
    uint32_t version;
    uint32_t cmd;
    uint32_t flags; /* NETBOOT_F_* */
    uint64_t elf_size;
    uint32_t max_run_ms; /* this run's limit; 0 = NETBOOT_DEFAULT_MAX_RUN_MS (version 1: "timeout_ms") */
    uint32_t reserved;
    uint8_t sha256[32];
} __attribute__((packed));

struct netboot_ack { /* 48 bytes, then msg_len bytes of text */
    uint32_t magic;
    int32_t verdict;         /* enum netboot_verdict */
    uint32_t state;          /* enum netboot_state */
    uint32_t core;           /* enum netboot_core */
    uint32_t run_ms;         /* how long the current/last app has run */
    uint32_t max_run_ms;     /* its limit */
    uint32_t remaining_ms;   /* until it reaches the limit (0 when past it) */
    uint32_t retry_after_ms; /* suggested wait before retrying (BUSY / SERVING), 0 otherwise */
    uint32_t can_stop;       /* PLM lets the supervisor stop the app core: 1 yes, 0 refused, 2 not tried yet */
    uint32_t runs;
    uint32_t park_addr; /* this supervisor's nb_park: where a debugger may send a reset app core
                         * so that it parks (stuck-core recovery without a re-bootstrap) */
    uint32_t msg_len;
} __attribute__((packed));

struct netboot_rep { /* 48 bytes, then msg_len bytes of text */
    uint32_t magic;
    int32_t rc;
    uint64_t bytes_rx;
    uint32_t rx_ms;
    uint32_t place_ms;
    uint64_t entry;
    uint32_t state;
    uint32_t run_ms;
    uint32_t runs;
    uint32_t msg_len;
} __attribute__((packed));

#endif
