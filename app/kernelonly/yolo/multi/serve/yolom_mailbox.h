/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* The mailbox of the serving variant of a multi-instance ELF (README.md here): what a host reads and writes in the
 * app's `nb_mailbox` object through the netboot supervisor (MEM_READ / MEM_WRITE, src/tool/netboot/README.md).
 * All integers little endian, offsets from the start of the object. The same layout in python: yolom_layout.py
 * (test/test_serve.py compares the two).
 *
 *   0      yolom_hdr (256 bytes; written by the board, magic last)
 *   256    nslots x yolom_slot (64 bytes each)
 *   in_off   nslots x in_stride bytes: the image of a slot, uint8 RGB [in_h][in_w][3], letterboxed by the host
 *   out_off  nslots x out_stride bytes: the head tensors of a slot, int8, concatenated in the order of heads[] */
#ifndef YOLOM_MAILBOX_H
#define YOLOM_MAILBOX_H
#include <stdint.h>

#define YOLOM_MAGIC 0x4D4C4F59u /* "YOLM" */
#define YOLOM_QUIT 0x54495551u  /* "QUIT": the host writes it to yolom_hdr.quit, the app returns from main */
#define YOLOM_VERSION 1u
#define YOLOM_HDR_BYTES 256u
#define YOLOM_SLOT_BYTES 64u
#define YOLOM_SLOT_TABLE_OFF 256u
#define YOLOM_MAX_HEADS 6
#define YOLOM_MBOX_MAX 0x10000000ULL /* the supervisor's limit of an nb_mailbox object */

#define YOLOM_IN_RGB8 1u /* in_format: uint8 RGB, HWC, in_h x in_w x 3, already letterboxed */
#define YOLOM_OUT_CHW 1u /* out_format: every head plain int8 [c][h][w] */
#define YOLOM_OUT_P8 2u  /* out_format: every head in the engine's layout, int8 [ceil(c / 8)][h][w][8] */

enum { YOLOM_FREE = 0, YOLOM_READY = 1, YOLOM_RUNNING = 2, YOLOM_DONE = 3, YOLOM_ERROR = 4 }; /* yolom_slot.state */
enum { YOLOM_E_INPUT = 1, YOLOM_E_PASS = 2, YOLOM_E_INSTANCE = 3, YOLOM_E_INTERNAL = 4 };     /* yolom_slot.error */
#define YOLOM_F_KEEP 1u /* flags: the image stays valid, the host may set READY again without writing it */
#define YOLOM_F_LOOP                                                                                                   \
    2u /* flags: the board itself sets the slot READY again instead of DONE (with YOLOM_F_KEEP;                        \
          a load generator without host traffic: the host clears the flag to end it) */

/* yolom_hdr.debug, written by a host: what a serving pass costs without one of its copies. 0 in service: with
 * YOLOM_D_NO_IMAGE, _NO_HEADS or _DRY the answers are not valid. See README.md, "What serving costs". */
#define YOLOM_D_NO_IMAGE 1u /* the image of a slot is not converted: the pass runs what its image buffer holds */
#define YOLOM_D_NO_HEADS 2u /* the heads are not copied to the slot */
#define YOLOM_D_SYNC 4u     /* both copies between two passes instead of beside them */
#define YOLOM_D_PLAIN 8u    /* the head rows by memcpy (the destination lines are read from DDR first) */
#define YOLOM_D_DRY                                                                                                    \
    16u /* both copies as they are, but from and to a few KB of cached memory: their                                   \
           instructions at the DMA polls without their DDR traffic */
#define YOLOM_D_ONLY(mask) ((uint32_t)(mask) << 16) /* the bits above for these instances only (0: for all) */

typedef struct {
    uint32_t c, h, w; /* real channels, grid */
    float scale;      /* real value = (q - zero_point) * scale */
    int32_t zero_point;
    uint32_t bytes; /* bytes of this head in a slot's output */
} yolom_head;

typedef struct {
    uint32_t magic, version, nslots, slot_table_off;       /*   0 */
    uint32_t in_off, in_stride, in_format, in_h, in_w;     /*  16 */
    uint32_t out_off, out_stride, out_format;              /*  36 */
    uint32_t ninstances, batch;                            /*  48 */
    uint64_t heartbeat, images_done, passes_done, busy_us; /*  56 */
    uint32_t nheads, pad0;                                 /*  88 */
    yolom_head heads[YOLOM_MAX_HEADS];                     /*  96 */
    uint32_t debug;                                        /* 240  host: YOLOM_D_*, measurements only (0) */
    uint32_t pad1[2];
    uint32_t quit; /* 252 */
} yolom_hdr;

typedef struct {
    uint32_t state;       /*  0  host: FREE -> READY, DONE / ERROR -> FREE; board: READY -> RUNNING -> DONE / ERROR */
    uint32_t instance;    /*  4  board: the instance that ran it */
    uint64_t req_id;      /*  8  host, before READY; opaque to the board */
    uint32_t flags;       /* 16  host: YOLOM_F_* */
    uint32_t error;       /* 20  board: YOLOM_E_* with state ERROR */
    uint64_t t_claim_us;  /* 24  board clock (microseconds since the app started) */
    uint64_t t_done_us;   /* 32 */
    uint32_t pass_us;     /* 40  duration of the pass that ran it */
    uint32_t pass_images; /* 44  images of that pass */
    uint32_t pad[4];
} yolom_slot;

_Static_assert(sizeof(yolom_head) == 24, "yolom_head");
_Static_assert(sizeof(yolom_hdr) == YOLOM_HDR_BYTES, "yolom_hdr");
_Static_assert(sizeof(yolom_slot) == YOLOM_SLOT_BYTES, "yolom_slot");
_Static_assert(__builtin_offsetof(yolom_hdr, heartbeat) == 56 && __builtin_offsetof(yolom_hdr, nheads) == 88 &&
                   __builtin_offsetof(yolom_hdr, heads) == 96 && __builtin_offsetof(yolom_hdr, debug) == 240 &&
                   __builtin_offsetof(yolom_hdr, quit) == 252,
               "yolom_hdr offsets");
_Static_assert(__builtin_offsetof(yolom_slot, req_id) == 8 && __builtin_offsetof(yolom_slot, flags) == 16 &&
                   __builtin_offsetof(yolom_slot, t_claim_us) == 24 && __builtin_offsetof(yolom_slot, pass_us) == 40,
               "yolom_slot offsets");

/* the image area starts on a 4 KB boundary after the slot table, the head area follows it */
#define YOLOM_IN_OFF(nslots) ((YOLOM_SLOT_TABLE_OFF + (uint32_t)(nslots) * YOLOM_SLOT_BYTES + 4095u) & ~4095u)
#define YOLOM_OUT_OFF(nslots, in_stride) (YOLOM_IN_OFF(nslots) + (uint32_t)(nslots) * (uint32_t)(in_stride))
#define YOLOM_BYTES(nslots, in_stride, out_stride)                                                                     \
    ((uint64_t)YOLOM_IN_OFF(nslots) + (uint64_t)(nslots) * ((uint64_t)(in_stride) + (uint64_t)(out_stride)))
#endif
