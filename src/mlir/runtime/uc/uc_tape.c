/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* Tape player for the AIE2PS shim microcontroller: replays a launch tape of the runtime (aie_runtime.c, "launch
 * tapes": register writes, masked writes, wait conditions) from DDR. On top of the DMA part of aie-rt's uC driver
 * (thirdparty/alib/aie-rt/driver/src/uc_driver, linked in by build_uc_tape.sh).
 * Tape: 32-bit words in blocks of 4096 B; an op never straddles two blocks. The low 2 bits of an op's first word:
 *   0  [register] [value]            write
 *   1  [register] [mask] [value]     register = (register & ~mask) | value
 *   2  [register] [mask] [value]     wait until (register & mask) == value
 *   3  the word 3: the tape goes on in the next block; the word 11 [address lo] [address hi]: end of a segment,
 *      the next one starts at that DDR address; a word with the low byte 0x13: a run -- the next (word >> 8)
 *      operations are writes ([register] [value] each), executed by a loop of their own; any other: end of a
 *      segment (the next one starts in the next block)
 * A register is an offset in the uC's array window (absolute column << 25 | row << 20 | register).
 * Mailbox, shared data memory (uC 0x20000 = host 0xD0000 of the partition's first shim tile):
 *   [0] magic  [1] go seq (host)  [2] done seq  [3] / [4] DDR address of the first block, lo / hi
 *   [5] segments to run  [6] error (1: a wait given up)  [7] segments done  [8] blocks fetched
 *   [9] the op being waited on  [10] reads of one wait before it is given up (host; 0: never)
 *   [11] ops executed in this kick (at an error: the index of the wait given up)  [12] the value it read last
 *   [13] reads of the longest wait of this kick  [14] what this firmware knows (bit 0: runs, bit 1: the wait
 *   log), set before [0]
 *   built with -DUCP_POLL_LOG=1 (build_uc_tape.sh: UC_DEFS; a measurement firmware, default off):
 *   [15] waits of this kick  [64 ..] the reads of each of its first 960 waits, in tape order
 * A wait given up ends the kick: done seq is set with error 1, the rest of the tape is not executed.
 * The next block streams in with the uC's DMA while the current one executes. */
#include <stdint.h>

#include "xaie_regdb_uc_module_core.h"
#include "xaie_uc_dma.h"

/* the mailbox (uC address; host offset = UCP_MAILBOX - 0x20000 + 0xD0000): `mailbox` of routing.resource kind = "uc",
 * default 0x20000; another one: UC_DEFS=-DUCP_MAILBOX=0x23000 (build_uc_tape.sh), clear of the two block buffers
 * (0x21000 - 0x23000) and of aie-rt's DMA work buffer (0x27F00) with its 4 KB (aie_tape_limits.h, check PP53) */
#ifndef UCP_MAILBOX
#define UCP_MAILBOX 0x20000u
#endif
#define SH ((volatile uint32_t *)UCP_MAILBOX)
#define UCP_BUF0 ((uint32_t *)0x21000)
#define UCP_BUF1 ((uint32_t *)0x22000)
#define UCP_BLK 4096u
#define UCP_MAGIC 0xC0FFEE31u
#define UCP_RUN 0x13u
#ifndef UCP_POLL_LOG
#define UCP_POLL_LOG 0
#endif
#define UCP_FEATURES (1u | (UCP_POLL_LOG ? 2u : 0u)) /* bit 0: runs of writes, bit 1: the wait log */
#define UCP_LOG0 64u
#define UCP_LOGN 960u
#define UCP_REG(h) ((volatile uint32_t *)(AIE2PS_UC_MODULE_CORE__ARRAY_AXI_MM + ((h) & ~3u)))

static inline void mbar(void) { __asm__ volatile("mbar 1" ::: "memory"); }

int usleep(unsigned us) { /* referenced by the driver's mask poll (not used here) */
    for (volatile unsigned d = us * 100u; d; d--)
        ;
    return 0;
}

static void run(uint32_t lo, uint32_t hi, uint32_t left) {
    uint32_t *cur = UCP_BUF0, *nxt = UCP_BUF1, blocks = 1;
    copy_mm2dm(cur, hi, lo, UCP_BLK);
    lo += UCP_BLK, hi += lo < UCP_BLK;
    copy_mm2dm_async(nxt, hi, lo, UCP_BLK);
    const uint32_t *p = cur, limit = SH[10];
    uint32_t ops = 0, longest = 0;
#if UCP_POLL_LOG
    uint32_t waits = 0;
#endif
    while (left) {
        ops++;
        const uint32_t h = *p;
        switch (h & 3u) {
        case 0:
            *UCP_REG(h) = p[1];
            p += 2;
            break;
        case 1: {
            volatile uint32_t *r = UCP_REG(h);
            *r = (*r & ~p[1]) | p[2];
            p += 3;
            break;
        }
        case 2: {
            volatile uint32_t *r = UCP_REG(h);
            const uint32_t m = p[1], v = p[2];
            uint32_t x, n = 0;
            SH[9] = h;
            while (((x = *r) & m) != v)
                if (++n == limit) { /* given up: the kick ends here */
                    SH[12] = x, SH[6] = 1, left = 0;
                    break;
                }
            if (n > longest)
                longest = n;
#if UCP_POLL_LOG
            if (waits < UCP_LOGN)
                SH[UCP_LOG0 + waits] = n;
            waits++;
#endif
            p += 3;
            break;
        }
        default:
            if ((h & 0xFFu) == UCP_RUN) { /* the low 2 bits of a write's first word are 0: the register as it is */
                uint32_t n = h >> 8;
                const uint32_t *q = p + 1;
                ops += n - 1u;
                do {
                    *(volatile uint32_t *)(AIE2PS_UC_MODULE_CORE__ARRAY_AXI_MM + q[0]) = q[1];
                    q += 2;
                } while (--n);
                p = q;
                break;
            }
            if (h != 3u) {
                left--;
                SH[7]++;
                if (!left)
                    break;
                if (h == 11u) { /* the next segment is elsewhere: the block fetched ahead is not used */
                    const uint32_t jl = p[1], jh = p[2];
                    copy_mm2dm_wait_done();
                    copy_mm2dm(cur, jh, jl, UCP_BLK);
                    lo = jl + UCP_BLK, hi = jh + (lo < UCP_BLK);
                    mbar();
                    copy_mm2dm_async(nxt, hi, lo, UCP_BLK);
                    p = cur;
                    SH[8] = ++blocks;
                    break;
                }
            }
            copy_mm2dm_wait_done();
            {
                uint32_t *t = cur;
                cur = nxt, nxt = t;
            }
            p = cur;
            lo += UCP_BLK, hi += lo < UCP_BLK;
            mbar();
            copy_mm2dm_async(nxt, hi, lo, UCP_BLK);
            SH[8] = ++blocks;
            break;
        }
    }
    copy_mm2dm_wait_done(); /* the block fetched ahead */
    SH[11] = ops, SH[13] = longest;
#if UCP_POLL_LOG
    SH[15] = waits;
#endif
}

void uc_main(void) {
    uc_dma_init();
    SH[14] = UCP_FEATURES;
    SH[0] = UCP_MAGIC;
    for (;;) {
        uint32_t go;
        while ((go = SH[1]) == SH[2])
            ;
        SH[6] = 0, SH[7] = 0, SH[8] = 0, SH[12] = 0;
        run(SH[3], SH[4], SH[5]);
        mbar();
        SH[2] = go;
    }
}
