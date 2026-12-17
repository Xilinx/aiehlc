/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* The message box between the netboot supervisor (A78 core 0) and a running app (core 1): netload's MSG / DATA /
 * QUIT requests become notifications the app reads through the client library (client/nb_client.h), and what the
 * app sends back goes into a ring that netload's RECV reads. Shared by supervisor/msgbox.c and client/nb_client.c.
 *
 * Discovery: an app that links the client library defines `nb_msg_info`; the supervisor fills it at load time
 * (magic NB_MSG_MAGIC, the box's address), as it does for `nb_aux_info`. An app without the symbol is untouched,
 * and the supervisor refuses MSG / DATA / RECV while no app has opened the box (so LOAD_RUN, RERUN, KILL, STATUS
 * and every app that does not use the box behave as before).
 *
 * The box lives in supervisor memory; both cores are in A78 cluster 0 (coherent), so plain loads / stores with
 * barriers suffice. Flow: the supervisor posts one notification at a time (seq + 1) and waits for the app's
 * ack_seq before it admits the next one. */
#ifndef NB_MSGBOX_H
#define NB_MSGBOX_H

#include <stdint.h>

#define NB_MSG_MAGIC 0x474D424EU /* "NBMG" */
#define NB_MSG_VERSION 1
#define NB_MSG_INBOX (64U << 10) /* bytes of one MSG */
#define NB_MSG_OUT (256U << 10)  /* the reply ring */

/* notification types (nb_msgbox.type) */
enum nb_note_type {
    NB_NOTE_NONE = 0,
    NB_NOTE_MSG = 1,  /* len bytes in the box's inbox */
    NB_NOTE_DATA = 2, /* len bytes written into the app's registered data buffer */
    NB_NOTE_QUIT = 3, /* the host asks the app to finish (return from main: its core parks as usual) */
};

struct nb_msgbox {
    uint32_t magic, version;
    /* written by the app */
    volatile uint32_t app_ready; /* 1: an app has the box open and takes notifications */
    volatile uint32_t ack_seq;   /* the last notification the app is done with */
    volatile uint64_t data_buf;  /* the app's buffer for DATA (0: none) */
    volatile uint64_t data_cap;
    volatile uint64_t out_head; /* bytes the app has written into out[] so far (monotonic) */
    /* written by the supervisor */
    volatile uint32_t seq;  /* the current notification's number (0: none yet) */
    volatile uint32_t type; /* enum nb_note_type */
    volatile uint64_t len;
    volatile uint32_t tag;      /* a number the host chose (netload --tag) */
    volatile uint32_t posted;   /* notifications posted since the box was opened */
    volatile uint64_t out_read; /* bytes of out[] the host has read (RECV): the app does not overwrite past it */
    uint8_t pad[8];
    uint8_t inbox[NB_MSG_INBOX];
    uint8_t out[NB_MSG_OUT];
} __attribute__((aligned(64)));

/* what the supervisor patches into an app's `nb_msg_info` */
struct nb_msg_info_t {
    uint32_t magic, version;
    uint64_t box; /* struct nb_msgbox * */
};

#endif
