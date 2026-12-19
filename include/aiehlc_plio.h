/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// aiehlc_plio.h -- register a PLIO PDI's PL data movers with the aiehlc runtime (doc/plan/qwen_plio.md).
//
// A PDI with PL data movers ships allplio_table.h (generated from its xsa: per AIE column the DDR -> AIE mover, its
// register offsets, the PL channel of each stream and the DDR controller each stream reaches). A dataflow plan built
// with the routing IR's routing.pl_channels = {"<shim col>" = [ch, ...]} and io = "plio" on the argument (or
// aie::load_buffer {.via = aie::io::plio}; the older AIEHLC_PLAN_PL_COLS="<shim col>:<PL channel>,..." /
// AIEHLC_PLAN_PL_ARG still work) routes those streams from the shim's PL ports, and the generated host registers each
// PL-fed shim BD (extern_call @aiehlc_plan_pl_at) so the runtime starts the movers instead of the shim DMAs; the
// application tells the runtime where the movers are:
//
//     #include "allplio_table.h"   // the PDI's table, beside the application source
//     #include "aiehlc_plio.h"
//     aiehlc_plio_register();      // once, before the first launch
//
// A stream's buffer must lie in its controller's ranges (the runtime warns once per stream when it does not).
//
// A plan built from a routing IR that holds the board's movers as routing.resource ops (script/plio_board.py ir, the
// board description made from this table) prints the same registration itself: aiehlc_plan_plio_register() and the
// per-column copy + remap aiehlc_plan_plio_place() in aiehlc_plan.h (dataflowplan/planboard.cpp); this header is then
// not needed.
#ifndef AIEHLC_PLIO_H
#define AIEHLC_PLIO_H

#ifndef ALLPLIO_TABLE_H
#error "include the PDI's allplio_table.h before aiehlc_plio.h"
#endif

#ifdef __cplusplus
extern "C++" void __Runtime_plio_mover(int col, int ch, uint64_t base, int mem, int addr, int words, int word_bytes,
                                       uint64_t lo0, uint64_t size0, uint64_t lo1, uint64_t size1);
#endif

/* every DDR -> AIE stream of every mover column; returns the number registered */
static inline int aiehlc_plio_register(void) {
    int n = 0;
    for (unsigned c = 0; c < ALLPLIO_NUM_COLUMNS; c++) {
        const allplio_mover *m = &allplio_columns[c].mm2s;
        for (unsigned k = 0; k < m->n; k++) {
            const allplio_ddr *d = &allplio_ddrs[m->ddr[k]];
            __Runtime_plio_mover((int)allplio_columns[c].col, (int)m->ch[k], m->base, m->mem[k], m->addr[k],
                                 m->words[k], ALLPLIO_IN_WORD_BYTES, d->base[0], d->size[0], d->base[1], d->size[1]);
            n++;
        }
    }
    return n;
}

#ifdef ALLPLIO_PLAY_MODE
/* URAM playback (a PDI built with ALLPLIO_PLAY: plio_mm2s128x2p movers). aiehlc_plio_uram_load(col, src, words, n)
 * loads stream k = 0..n-1 of the DDR -> AIE mover of absolute column `col` with words[k] 16-byte words from src[k]
 * (mode 1: DDR -> URAM, nothing is sent; src[k] must lie in the stream's DDR controller ranges -- see
 * aiehlc_plio_stage), waits for it, and switches the streams to playback: from then on every plan transfer through
 * them (AIEHLC_PLAN_PL_COLS) plays the waveform transfer / waveform times (mode 2, passes) with no DDR traffic.
 * The URAM keeps the waveform across launches. Returns 0, -1 (no such column / too many words), -2 (timeout). */
#ifdef __cplusplus
extern "C++" int __Runtime_plio_play(int col, int ch, int play_words, int mode_off, int passes_off);
#endif
#include "xil_cache.h"
static inline int aiehlc_plio_uram_load(unsigned col, const void *const src[], const unsigned words[], unsigned n) {
    const allplio_mover *m = 0;
    for (unsigned c = 0; c < ALLPLIO_NUM_COLUMNS; c++)
        if (allplio_columns[c].col == col)
            m = &allplio_columns[c].mm2s;
    if (!m || n > m->n)
        return -1;
    volatile uint32_t *const ctl = (volatile uint32_t *)(uintptr_t)m->base;
#define AIEHLC_PLIO_W32(off, v) (*(volatile uint32_t *)(uintptr_t)(m->base + (off)) = (uint32_t)(v))
    *ctl = 0x10u; /* continue: clear a done of an earlier run */
    for (unsigned k = 0; k < m->n; k++) {
        const uint64_t a = k < n ? (uint64_t)(uintptr_t)src[k] : 0;
        const unsigned w = k < n ? words[k] : 0;
        if (w > ALLPLIO_PLAY_WORDS)
            return -1;
        if (w)
            Xil_DCacheFlushRange((UINTPTR)src[k], (INTPTR)w * ALLPLIO_IN_WORD_BYTES);
        AIEHLC_PLIO_W32(m->mem[k], 0), AIEHLC_PLIO_W32(m->mem[k] + 4, 0);
        AIEHLC_PLIO_W32(m->addr[k], (uint32_t)a), AIEHLC_PLIO_W32(m->addr[k] + 4, (uint32_t)(a >> 32));
        AIEHLC_PLIO_W32(m->words[k], w);
    }
    AIEHLC_PLIO_W32(ALLPLIO_PLAY_MODE, ALLPLIO_PLAY_LOAD);
    AIEHLC_PLIO_W32(ALLPLIO_PLAY_PASSES, 1);
    __asm__ volatile("dsb sy" ::: "memory");
    *ctl = 0x1u; /* start */
    uint32_t i = 0;
    while (!(*ctl & 0x2u) && ++i < 2000000u) { /* a load of 64 KB takes ~15 us; a register read ~0.3 us */
    }
    const int late = !(*ctl & 0x2u);
    *ctl = 0x10u; /* continue */
#undef AIEHLC_PLIO_W32
    if (late)
        return -2;
    for (unsigned k = 0; k < n; k++)
        __Runtime_plio_play((int)col, (int)m->ch[k], (int)words[k], ALLPLIO_PLAY_MODE, ALLPLIO_PLAY_PASSES);
    return 0;
}
/* The DDR groups of a VEK385 above the BSP's 4 TB (42-bit) address space (C2C3 at 0x500_0000_0000, C4 at
 * 0x600_0000_0000) are not mapped by the A78 BSP: writing a waveform there faults. aiehlc_plio_map_high() switches to
 * a 44-bit translation regime (from src/APP/qwen/board/qwen_main.c qw_map_high): the BSP's eight level-0 entries plus
 * one level-1 table of 1 GB normal write-back blocks per 512 GB region a mover DDR group starts in. Once, before the
 * first access; EL3 bare metal. Returns the number of regions mapped. */
static inline int aiehlc_plio_map_high(void) {
    static uint64_t l0[16] __attribute__((aligned(4096)));
    static uint64_t l1[4][512] __attribute__((aligned(4096)));
    uint64_t ttbr, tcr;
    int nt = 0;
    __asm__ volatile("mrs %0, ttbr0_el3" : "=r"(ttbr));
    __asm__ volatile("mrs %0, tcr_el3" : "=r"(tcr));
    const uint64_t *old = (const uint64_t *)(uintptr_t)(ttbr & 0x0000FFFFFFFFF000ULL);
    for (int i = 0; i < 8; i++)
        l0[i] = old[i];
    for (unsigned d = 0; d < ALLPLIO_NUM_DDRS; d++) {
        const uint64_t b = allplio_ddrs[d].base[0], e = b >> 39;
        if (!(b >> 42) || e >= 16 || l0[e] || nt >= 4)
            continue;
        for (uint64_t k = 0; k < 512; k++)
            l1[nt][k] = ((e << 39) + (k << 30)) | 0x605ULL; /* 1 GB block, normal write-back (the BSP's DDR attrs) */
        l0[e] = (uint64_t)(uintptr_t)l1[nt++] | 3ULL;
    }
    if (!nt)
        return 0;
    Xil_DCacheFlushRange((INTPTR)l0, sizeof l0);
    Xil_DCacheFlushRange((INTPTR)l1, sizeof l1);
    tcr = (tcr & ~0x3FULL & ~(7ULL << 16)) | 20ULL | (4ULL << 16); /* T0SZ 20 (44-bit VA), PS 44 bits */
    __asm__ volatile("msr tcr_el3, %0\n msr ttbr0_el3, %1\n isb\n tlbi alle3\n dsb sy\n isb"
                     :
                     : "r"(tcr), "r"((uint64_t)(uintptr_t)l0));
    return nt;
}
/* a place for stream k of column `col`'s waveform in that stream's DDR controller (slot: a free 64 KB slot index per
 * controller); 0 when the controller's first range starts at 0 (low DDR: use any buffer of the application) */
static inline void *aiehlc_plio_stage(unsigned col, unsigned k, unsigned slot) {
    for (unsigned c = 0; c < ALLPLIO_NUM_COLUMNS; c++)
        if (allplio_columns[c].col == col && k < allplio_columns[c].mm2s.n) {
            const allplio_ddr *d = &allplio_ddrs[allplio_columns[c].mm2s.ddr[k]];
            return d->base[0] ? (void *)(uintptr_t)(d->base[0] + (uint64_t)slot * 0x10000ull) : 0;
        }
    return 0;
}
#endif // ALLPLIO_PLAY_MODE

#endif // AIEHLC_PLIO_H
