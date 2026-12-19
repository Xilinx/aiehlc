/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* PL (hard VCU2) H.264 decode for the pipeline: the interface only. The implementation -- the VCU2
 * control layer (decoder MCU boot, mailbox protocol, sessions) with the decoder firmware and the
 * camera stream embedded -- is NOT part of this repository (its licenses differ); build.sh links
 * it from the object named by PIPE_VCU_OBJ. One caller at a time: none of this is thread-safe.
 * Every int function returns < 0 after a failure; pipe_vcu_error() is the reason code. */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Boot the decoder and open n sessions (one per camera). [nc_base, +nc_size) must be mapped
 * NON-cacheable (firmware, the memory it asks for, the stream); [frm_base, +frm_size) holds the
 * NV12 frame buffers. Both below 2 GB, above 0x0800_0000. */
int pipe_vcu_init(uint64_t nc_base, uint64_t nc_size, uint64_t frm_base, uint64_t frm_size, int n);
int pipe_vcu_naus(void);     /* pictures in the embedded stream (it loops) */
int pipe_vcu_feed(int sess); /* push the session's next picture */
int pipe_vcu_poll(void);     /* serve the firmware's requests and events; call often */
/* The session's oldest decoded picture not taken yet: its handle (>= 0), -1 none yet, -2 failed.
 * index counts the session's pictures from 0. inval != 0: the frame buffers are mapped cacheable,
 * so every cache line of the picture is invalidated first (the decoder writes DDR behind the
 * caches; a line cached from the buffer's earlier use would be read as stale data). */
int pipe_vcu_get(int sess, const uint8_t **y, const uint8_t **uv, int *pitch, int *index, int inval);
int pipe_vcu_put(int sess, int handle); /* give the picture's buffer back to the decoder */
void pipe_vcu_stop(void);               /* decoder MCU into reset: call before the app ends */
uint32_t pipe_vcu_error(void);
const char *pipe_vcu_log(void); /* firmware console text (length: stat 16) */
uint32_t pipe_vcu_stat(int k);  /* 0 firmware memory bytes, 1 errors, 2 last error, 3 buffers per session,
                                   4 boot us, 5 longest reply us, 6 requests, 7 messages, 8 events, 9 pictures shown,
                                   10 parsed, 11 decoded, 12 width, 13 decoder buffer count, 14 stream pictures,
                                   15 first picture bytes, 16 firmware text bytes */
#ifdef __cplusplus
}
#endif
