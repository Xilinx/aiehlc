/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* App side of the netboot message box (../nb_msgbox.h): one API for everything netload sends a running app.
 *
 *   if (nb_client_open() == 0) {                       // started by netboot, supervisor has a message box
 *       nb_client_data_buffer(buf, sizeof buf);        // optional: where `netload data` lands
 *       struct nb_note n;
 *       while (nb_client_wait(&n, 0) > 0) {            // 0 = wait forever
 *           if (n.type == NB_NOTE_QUIT) { nb_client_done(&n); break; }
 *           ... n.data / n.len / n.tag ...             // NB_NOTE_MSG: inbox, NB_NOTE_DATA: your buffer
 *           nb_client_done(&n);                        // the host may send the next one
 *           nb_client_send(reply, len, 0);             // host: `netload recv` / AppChannel.recv()
 *       }
 *       nb_client_close();
 *   }
 *
 * Build: add nb_client.c to the app and -I this directory. Run the app with a long `--max-run-ms` (the netboot
 * watchdog still applies to a resident app). The library defines `nb_msg_info`, which the supervisor fills at load
 * time; under JTAG or an older supervisor nb_client_open() returns -1 and the app runs as before.
 * Single consumer: call it from one core. */
#ifndef NB_CLIENT_H
#define NB_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#include "../nb_msgbox.h"

#ifdef __cplusplus
extern "C" {
#endif

struct nb_note {
    uint32_t type; /* enum nb_note_type: NB_NOTE_MSG / NB_NOTE_DATA / NB_NOTE_QUIT */
    uint32_t seq;  /* 1, 2, ... per run */
    uint32_t tag;  /* netload --tag / AppChannel tag */
    uint64_t len;
    const uint8_t *data; /* MSG: the inbox (valid until nb_client_done); DATA: the registered buffer */
};

int nb_client_open(void); /* 0 the box is open; -1 not started by a netboot supervisor with a message box */
int nb_client_available(void);
int nb_client_data_buffer(void *buf, uint64_t cap); /* where DATA lands; 0 ok, -1 no box */
/* The next notification: 1 got one, 0 timeout, -1 no box. timeout_ms 0 = wait forever. */
int nb_client_wait(struct nb_note *n, uint32_t timeout_ms);
int nb_client_poll(struct nb_note *n);        /* nb_client_wait without waiting */
void nb_client_done(const struct nb_note *n); /* finished with it: the host may post the next one */
/* Append len bytes to the output the host reads with RECV; waits (up to timeout_ms, 0 = forever) while the host has
 * not read the ring far enough. Returns the bytes written, -1 no box. */
int64_t nb_client_send(const void *buf, uint64_t len, uint32_t timeout_ms);
int nb_client_puts(const char *s); /* nb_client_send(s, strlen(s), 0) */
void nb_client_close(void);        /* no more notifications (also implied when main returns) */

#ifdef __cplusplus
}
#endif
#endif
