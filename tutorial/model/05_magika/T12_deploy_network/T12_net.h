// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
// T12: a TCP server inside the ELF (lwIP on the board's Ethernet port, GEM0). Implemented in T12_net.c.
//
// One request = 8 bytes of header, then the tokens of n files:
//     uint32 magic "MKF1" | uint32 n | n x 2048 uint16 tokens (4096 bytes per file)        n = 0: quit
// One reply   = uint32 n, then per file: int32 label index | float32 score.
#ifndef MK_NET_H
#define MK_NET_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define MK_NET_MAGIC 0x31464B4DU // "MKF1"
#define MK_NET_FILE_BYTES 4096   // 2048 tokens, uint16 each
// Bring the port up with the fixed address of the build (MK_NET_IP) and listen on MK_NET_PORT.
// max_files: the largest request the server takes. 0 = listening, < 0 = failed.
int mk_net_init(int max_files);
// Run lwIP once (received frames, timers). Returns n >= 0 when a whole request has arrived (*tokens = its
// n x 2048 tokens, valid until mk_net_reply), and -1 otherwise. Call it in a loop; it never blocks.
int mk_net_poll(const uint16_t **tokens);
// Send the reply of the request mk_net_poll returned and get ready for the next request. 0 = sent.
int mk_net_reply(const void *buf, uint32_t len);
#ifdef __cplusplus
}
#endif
#endif
