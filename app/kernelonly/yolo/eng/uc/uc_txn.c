/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* Per-image handshake firmware for the AIE2PS shim microcontroller, on top of aie-rt's uC driver
 * (thirdparty/alib/aie-rt/driver/src/uc_driver, linked in by build_uc.sh):
 *   - copy_mm2dm()        fetches a re-arm, recorded by the host as an aie-rt transaction, from DDR
 *   - uc_load_txn_buffer() executes it (WRITE / MASKWRITE / BLOCKWRITE) through the array window
 *   - uc_read32()          polls the output channels and reads back each tile's last write
 * For each of a layer's n re-arms (images 1 .. B-1) the uC waits until the previous image's output
 * shim channels have drained, replays the re-arm, makes sure every tile's writes landed, and then
 * either hands the GO to the host (mode bit 1 clear, the proven path) or writes the cores' GO lock
 * itself (bit 1 set; experimental).
 * Mailbox, shared data memory (uC 0x20000 = host 0xD0000 of the partition's shim tile 0):
 *   [0] magic  [1] go seq (host)  [2] done seq  [3]/[4] table DDR address lo / hi  [5] re-arms n
 *   [6] error  [7] re-arms done   [8..11] output channel status registers (window offsets)
 *   [12..27] the cores' GO lock value registers (window offsets)  [28] busy mask  [29] mode
 *   [30] host's GO count (mode bit 1 clear)  [31] timer window offset (profiling)  [40..44] profile
 *   [34] / [35] (non-zero) the GO is this register write (a start-queue push of an armed control packet)
 *   table slot 60 (word 653 = next layer + 1): the NEXT layer's slot 61, run after this layer's last GO once
 *   words 656 .. 663 read idle; that layer's table (word 655 = its layer + 1) then skips its slot 61
 *   table words 644 .. 647: polled like 640 .. 643 but at the END of the layer; 651 bit 0: slot 61 / 62 released
 *   the cores (no GO after slot 62); 652: re-arm count + 1 overriding [5] (on-chip layers, yoloengine YE_OC_LO)
 *   [36] stage of the running layer: 1 head fetched, 2 layer start done, 3 image 0 armed, 4 prologue done,
 *        5 image loop, 6 end-of-layer poll (debug)
 *   [32] layers in this kick (< 2: one, table at [3]/[4])  [33] layers done  [64 + 2 k], [65 + 2 k] layer k's table
 *   (k < 96)  [256 + k] kernel-switch slot + 1 to load before entry k  [352 ..] kernel-switch setup (host.cc uc_init)
 * DDR table: words [0, 64) byte offset of re-arm j's transaction (from the table), [64, 128) its
 * bytes, [128 + 8 j, 136 + 8 j) window offsets to read back after it (0 ends the list); the
 * transactions follow the header. Slot 63 (if its size is non-zero) is the layer's prologue, run
 * first: the next layer's weight load into the other memtile bank. Slot 62 (non-zero) is image 0's arm,
 * run after slot 61 and followed by the GO. Slot 61 (non-zero) starts the layer: poll the memtile
 * S2MM status registers at words [640, 644) until (value & word 648) == 0 (the weights landed),
 * then route + push the weight stream. Word 649 (non-zero): after each re-arm, poll that register until
 * (value & word 650) == 0 -- the re-arm only started a control-packet batch (YE_UC_CP), this is its ack. Every window
 * offset is relative to the uC's ARRAY_AXI_MM (absolute column << 25 | row << 20 | register). */
#include <stdint.h>

#include "xaie_txn_buffer.h"
#include "xaie_uc_dma.h"

#define SH ((volatile uint32_t *)0x20000)
/* Shared data memory behind the mailbox (0x20800 .. 0x27F00). Two areas, used alternately by consecutive
 * layers: a layer's table head (its first 2816 B are the header words) and, when the table address carries a
 * blob size (low 6 bits, 512 B units; host -DYE_UC_BLOB), the layer-start transactions and re-arm 0 behind
 * it -- fetched by ONE copy, for a chained layer already while the layer before runs its last image. Two
 * small buffers take the following re-arms (prefetched one ahead). */
#define UCT_AREA0 ((uint32_t *)0x20800)
#define UCT_AREA1 ((uint32_t *)0x23800)
#define UCT_AREA_BYTES 0x3000u
#define UCT_BUF0 ((uint32_t *)0x26800) /* 2816 B */
#define UCT_BUF1 ((uint32_t *)0x27300) /* to 0x27F00 */
#define UCT_REARM_MAX 2816u
#define UCT_HDR_BYTES 2816u
#define UCT_HEAD_BYTES 4096u /* the table's head in DDR: the slots follow it */
#define UCT_MAGIC 0xC0FFEE20u
static uint32_t *UCT_HDR;                  /* the running layer's area */
static uint32_t *pre_area, pre_lo, pre_hi; /* a prefetched area and the table it holds (pre_area: 0 = none) */

static inline void mbar(void) { __asm__ volatile("mbar 1" ::: "memory"); }

int usleep(unsigned us) { /* uc_mask_poll's back-off (unused by this firmware's own polls) */
    for (volatile unsigned d = us * 100u; d; d--)
        ;
    return 0;
}

static void wait_drained(uint32_t busy) {
    for (int r = 0; r < 4; r++) {
        uint32_t v;
        if (!SH[8 + r])
            continue;
        do
            uc_read32(SH[8 + r], &v);
        while (v & busy);
    }
}

static void fetch(uint32_t *dst, uint32_t lo, uint32_t hi, uint32_t j, int async) {
    const uint32_t bytes = UCT_HDR[64 + j], a = lo + UCT_HDR[j];
    if (!bytes)
        return;
    if (async)
        copy_mm2dm_async(dst, hi + (a < lo), a, bytes);
    else
        copy_mm2dm(dst, hi + (a < lo), a, bytes);
}

/* -DYE_UC_PROF on the host sets SH[31] = the window offset of this shim tile's Timer_Low (1 GHz): the
 * uC then adds ns spent per category into SH[40 + k]: 0 output drain, 1 DMA fetch waits, 2 transaction
 * execution, 3 GO, 4 layer start (slots 61 .. 63), 5 kernel switches (their count in SH[48]), 6 the wait for the
 * previous chained layer's last image, 7 the early start of the next layer (slot 60) */
static inline uint32_t now(void) {
    uint32_t v = 0;
    if (SH[31])
        uc_read32(SH[31], &v);
    return v;
}
#define PROF(k, t0) (SH[31] ? (void)(SH[40 + (k)] += now() - (t0)) : (void)0)

static void release_cores(uint32_t mode) {
    if (!(mode & 2)) /* the host sends GO */
        return;
    if (SH[34]) { /* the GO as one armed control packet: start its BD */
        uc_write32(SH[34], SH[35]);
        mbar();
        return;
    }
    for (int t = 0; t < 16; t++)
        if (SH[12 + t])
            uc_write32(SH[12 + t], 1u);
    mbar();
}

static uint32_t pre_layer; /* layer + 1 whose layer start (slot 61) already ran, as the layer before's slot 60 */

/* Slot j's transaction: inside the area (a table with a blob), else fetched into tmp. */
static uint32_t *slot_txn(uint32_t units, uint32_t *tmp, uint32_t lo, uint32_t hi, uint32_t j) {
    if (units)
        return (uint32_t *)((uint8_t *)UCT_HDR + UCT_HDR[j]);
    fetch(tmp, lo, hi, j, 0);
    return tmp;
}

static void run_layer(uint32_t lo, uint32_t hi, uint32_t n, uint32_t busy, uint32_t mode, uint32_t nlo, uint32_t nhi) {
    const uint32_t units = lo & 63u;
    lo &= ~63u;
    if (pre_area && pre_lo == lo && pre_hi == hi) { /* fetched while the layer before ran its last image */
        copy_mm2dm_wait_done();
        UCT_HDR = pre_area;
    } else {
        if (pre_area) /* (a prefetch nobody uses: let it finish) */
            copy_mm2dm_wait_done();
        UCT_HDR = UCT_HDR == UCT_AREA0 ? UCT_AREA1 : UCT_AREA0;
        copy_mm2dm(UCT_HDR, hi, lo, units ? UCT_HEAD_BYTES + 512u * units : UCT_HDR_BYTES);
    }
    pre_area = 0;
    uint32_t *const other = UCT_HDR == UCT_AREA0 ? UCT_AREA1 : UCT_AREA0; /* free until the next prefetch */
    for (uint32_t j = 0; j < 64; j++)
        if (UCT_HDR[64 + j] > (j < 60 ? UCT_REARM_MAX : UCT_AREA_BYTES) ||
            (units && (j >= 60 || j == 0) && UCT_HDR[64 + j] &&
             UCT_HDR[j] + UCT_HDR[64 + j] > UCT_HEAD_BYTES + 512u * units)) {
            SH[6] = 0xE0000000u | j;
            return;
        }
    uint32_t t0 = now();
    SH[36] = 1;
    const int started = pre_layer && UCT_HDR[655] == pre_layer;
    pre_layer = 0;
    if (UCT_HDR[64 + 61] && !started) { /* slot 61: the layer's weights have landed in the memtiles -> route + push */
        for (int c = 0; c < 4; c++)
            if (UCT_HDR[640 + c]) {
                uint32_t v;
                do
                    uc_read32(UCT_HDR[640 + c], &v);
                while (v & UCT_HDR[648]);
            }
        uint32_t *p = slot_txn(units, other, lo, hi, 61);
        mbar();
        uc_load_txn_buffer(p);
        mbar();
    }
    SH[36] = 2;
    if (UCT_HDR[64 + 62]) { /* slot 62: image 0's arm, then its GO (the host only kicked the layer) */
        uint32_t *p = slot_txn(units, other, lo, hi, 62);
        mbar();
        uc_load_txn_buffer(p);
        mbar();
        if (!(UCT_HDR[651] & 1u)) /* (bit 0: the layer-start transaction released the cores itself) */
            release_cores(mode);
    }
    SH[36] = 3;
    if (UCT_HDR[64 + 63]) { /* the prologue: the next layer's weight load, while image 0 computes */
        uint32_t *p = slot_txn(units, other, lo, hi, 63);
        mbar();
        uc_load_txn_buffer(p);
        mbar();
    }
    SH[36] = 4;
    if (UCT_HDR[652]) /* the table's own re-arm count + 1 (an on-chip layer has none) */
        n = UCT_HDR[652] - 1u;
    uint32_t *first = UCT_BUF0; /* re-arm 0: in the blob, else fetched now */
    if (n)
        first = slot_txn(units, UCT_BUF0, lo, hi, 0);
    PROF(4, t0);
    int pending = 0; /* an async prefetch is in flight */
    SH[36] = 5;
    for (uint32_t j = 0; j < n; j++) {
        uint32_t *buf = !j ? first : (j & 1) ? UCT_BUF1 : UCT_BUF0;
        t0 = now();
        wait_drained(busy);
        PROF(0, t0);
        t0 = now();
        if (pending) {
            copy_mm2dm_wait_done();
            pending = 0;
        }
        PROF(1, t0);
        t0 = now();
        mbar();
        if (UCT_HDR[64 + j])
            uc_load_txn_buffer(buf);
        mbar();
        if (UCT_HDR[649]) { /* the re-arm started a control-packet batch: every segment's ack is back */
            uint32_t v;
            do
                uc_read32(UCT_HDR[649], &v);
            while (v & UCT_HDR[650]);
        }
        PROF(2, t0);
        for (int t = 0; !(mode & 4) && t < 8 && UCT_HDR[128 + 8 * j + t]; t++) { /* every tile's writes landed
            (mode bit 2 skips it: the uC's array stores are non-posted, register_write_cost.md) */
            uint32_t v;
            uc_read32(UCT_HDR[128 + 8 * j + t], &v);
        }
        if (j + 1 < n && UCT_HDR[64 + j + 1]) { /* the next re-arm streams in while this image runs */
            fetch((j & 1) ? UCT_BUF0 : UCT_BUF1, lo, hi, j + 1, 1);
            pending = 1;
        }
        t0 = now();
        release_cores(mode);
        PROF(3, t0);
        SH[7] = j + 1;
        if (!(mode & 2)) /* the host sends GO (its cached control packet), then acknowledges */
            while (SH[30] != j + 1)
                ;
    }
    if (pending)
        copy_mm2dm_wait_done();
    t0 = now();
    if (UCT_HDR[653] && UCT_HDR[64 + 60]) { /* slot 60: the next layer's start, while the last image computes */
        uint32_t v;
        for (int c = 0; c < 8; c++) /* this layer's weight stream has left the memtiles (660 ..), the next */
            if (UCT_HDR[656 + c])   /* layer's weights have landed (656 ..) */
                do
                    uc_read32(UCT_HDR[656 + c], &v);
                while (v & UCT_HDR[648]);
        uint32_t *p = slot_txn(units, other, lo, hi, 60);
        mbar();
        uc_load_txn_buffer(p);
        mbar();
        pre_layer = UCT_HDR[653];
    }
    if (nlo & 63u) { /* the next chained layer's head + blob streams in while this layer's last image computes */
        copy_mm2dm_async(other, nhi, nlo & ~63u, UCT_HEAD_BYTES + 512u * (nlo & 63u));
        pre_area = other, pre_lo = nlo & ~63u, pre_hi = nhi;
    }
    PROF(7, t0);
    SH[36] = 6;
    for (int c = 4; c < 8; c++) /* words 644 .. 647: registers to poll at the END of the layer (an on-chip */
        if (UCT_HDR[640 + c]) { /* layer's MemTile capture channels: every image has landed) */
            uint32_t v;
            do
                uc_read32(UCT_HDR[640 + c], &v);
            while (v & UCT_HDR[648]);
        }
}

/* Load kernel variant kv into the 16 cores (a chain entry whose layer needs another kernel than the one
 * before it): cores off, so that their status shows the new kernel's enable; send the staged control-packet
 * stream (reset, segments, accumulator control, core enable) by the host's recorded register writes; wait
 * until the spine shim has sent it and every core reports enabled. Mailbox words: see host.cc uc_init. */
static void kernel_switch(uint32_t kv) {
    uint32_t v;
    for (int t = 0; t < 16; t++)
        if (SH[352 + t])
            uc_write32(SH[352 + t], 0u);
    for (int i = 0; i < 10 && SH[388 + 20 * kv + 2 * i]; i++)
        uc_write32(SH[388 + 20 * kv + 2 * i], SH[389 + 20 * kv + 2 * i]);
    do
        uc_read32(SH[385], &v);
    while (v & SH[386]);
    for (int t = 0; t < 16; t++)
        if (SH[368 + t])
            do
                uc_read32(SH[368 + t], &v);
            while (!(v & SH[384]));
    if (SH[387]) /* (debug: settle time after the cores report enabled, us) */
        usleep(SH[387]);
}

void uc_main(void) {
    uc_dma_init();
    UCT_HDR = UCT_AREA0;
    pre_area = 0;
    SH[0] = UCT_MAGIC;
    for (;;) {
        uint32_t go;
        while ((go = SH[1]) == SH[2])
            ;
        SH[6] = 0;
        const uint32_t chain = SH[32];
        if (chain < 2)
            run_layer(SH[3], SH[4], SH[5], SH[28], SH[29], 0, 0);
        else /* a run of layers on one kernel: the host kicks once, tables at SH[64 + 2 k] (lo, hi) */
            for (uint32_t k = 0; k < chain && !SH[6]; k++) {
                uint32_t tc = now();
                if (k)
                    wait_drained(SH[28]); /* the previous layer's last image has left the output shims */
                PROF(6, tc);
                if (SH[256 + k]) { /* this layer runs on another kernel variant */
                    tc = now();
                    kernel_switch(SH[256 + k] - 1u);
                    PROF(5, tc);
                    if (SH[31])
                        SH[48]++;
                }
                run_layer(SH[64 + 2 * k], SH[65 + 2 * k], SH[5], SH[28], SH[29],
                          k + 1 < chain ? SH[64 + 2 * (k + 1)] : 0, k + 1 < chain ? SH[65 + 2 * (k + 1)] : 0);
                SH[33] = k + 1;
            }
        SH[2] = go;
    }
}
