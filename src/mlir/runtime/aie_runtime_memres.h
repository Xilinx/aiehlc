/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* MemTile-resident tensors of a kernel program (header only; nothing here runs unless a host calls it).
 *
 * A tensor that one member of a program produces and later members consume can stay in the MemTiles under the
 * mesh instead of going to DDR and back. The tensor is cut the way the members' shim streams cut it: mesh column c
 * owns `rows` rows (its strip), and the MemTile of that column (tile column col0 + c, row `row`) holds them:
 *
 *     local address of (image i, plane p, strip row r) = base + i * img + p * rows * pitch + r * pitch
 *     img = planes * rows * pitch
 *
 * This is the P8 layout of the DDR buffer restricted to the strip (plane stride rows * pitch instead of the buffer's),
 * so a shim BD of the member (<= 3 address dimensions, the iteration over the images of a launch group) becomes a
 * MemTile BD of the same form. Two layouts:
 *   interior  pitch == ipx, lpad == 0: only the interior bytes (consumers that read interior rows: 1x1, addends)
 *   padded    pitch == the DDR row pitch, lpad == the left pad: rows as in DDR; a 3x3 consumer reads 3 padded rows
 *             per output row and plane. __Runtime_memres_init writes the pad bytes once (the producer writes the
 *             interior only) and one row of the zero point at `zrow` (the map's top / bottom pad row).
 *
 * Producer  (__Runtime_memres_capture): the packet stream of a column's cores ends in an S2MM channel of the MemTile
 *           in out-of-order mode; BD ids = the ids the cores' packet headers name (the ids of the shim BDs they
 *           replace), each writes one core's planes of every strip row; the iteration walks the images.
 * Consumer  (__Runtime_memres_feed): planes [plane0, plane0 + nplanes) of every strip row, row by row -- one BD.
 *           (__Runtime_memres_feed3): a 3x3 member -- per output row and plane the 3 padded rows around it. The row
 *           above strip row 0 is the WEST neighbour's last strip row and the row below the last is the EAST
 *           neighbour's first (a MemTile BD addresses its neighbours' memory: west at 0, own at 0x80000, east at
 *           0x100000); the edge columns read the zero-point row. One BD chain per column: 4 * planes + 1 BDs.
 * Both are started once per launch group of n images (n <= 64, the iteration field); no host work per image.
 * The stream switch of the MemTile (cores -> DMA for the producer, DMA -> cores for the consumer) is the caller's.
 *
 * Board-checked on the VEK385 with YOLO26n-pose layers 12 -> 13 (interior layout) and 13 -> 14 (padded layout, 3x3). */
#ifndef AIE_RUNTIME_MEMRES_H
#define AIE_RUNTIME_MEMRES_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <xaiengine.h>

#define RT_MEMRES_WEST 0x0U
#define RT_MEMRES_OWN 0x80000U
#define RT_MEMRES_EAST 0x100000U

typedef struct {
    uint8_t cols;   /* mesh columns */
    uint8_t col0;   /* tile column of mesh column 0 (partition relative) */
    uint8_t row;    /* MemTile row */
    uint8_t planes; /* P8 planes of the tensor */
    uint16_t rows;  /* rows of a column's strip */
    uint16_t pitch; /* bytes of a row in the MemTile */
    uint16_t ipx;   /* interior bytes of a row */
    uint16_t lpad;  /* bytes before the interior in a row (0 in the interior layout) */
    uint32_t base;  /* MemTile-local address of image 0 */
    uint32_t zrow;  /* MemTile-local address of the zero-point row (padded layout) */
    int8_t z;       /* the zero point */
    uint8_t nmax;   /* images the region holds */
} __Runtime_MemRes;

static inline uint32_t __Runtime_memres_image_bytes(const __Runtime_MemRes *t) {
    return (uint32_t)t->planes * t->rows * t->pitch;
}

/* One MemTile BD: nd address dimensions (steps in bytes, d0 innermost; nd 0 = contiguous), the iteration over the
 * images (iter_n > 1), an optional next BD. Returns the number of failed driver calls. */
static inline int __Runtime_memres_bd(XAie_DevInst *dev, XAie_LocType mt, int bd, uint32_t addr, uint32_t len, int nd,
                                      const uint32_t *step, const uint32_t *wrap, uint32_t iter_step, int iter_n,
                                      int next) {
    XAie_DmaDesc d;
    XAie_DmaDimDesc dd[3];
    int bad = XAie_DmaDescInit(dev, &d, mt) != XAIE_OK;
    if (nd > 0) {
        for (int i = 0; i < nd && i < 3; i++) {
            dd[i].AieMlDimDesc.StepSize = step[i] / 4U;
            dd[i].AieMlDimDesc.Wrap = (u16)wrap[i];
        }
        XAie_DmaTensor ts = {(u8)(nd < 3 ? nd : 3), dd};
        bad += XAie_DmaSetMultiDimAddr(&d, &ts, (u64)addr, len) != XAIE_OK;
    } else {
        bad += XAie_DmaSetAddrLen(&d, (u64)addr, len) != XAIE_OK;
    }
    if (iter_n > 1)
        bad += XAie_DmaSetBdIteration(&d, iter_step / 4U, (u16)iter_n, 0) != XAIE_OK;
    if (next >= 0)
        bad += XAie_DmaSetNextBd(&d, (u16)next, XAIE_ENABLE) != XAIE_OK;
    bad += XAie_DmaEnableBd(&d) != XAIE_OK;
    bad += XAie_DmaWriteBd(dev, &d, mt, (u8)bd) != XAIE_OK;
    return bad;
}

/* Once per region of the padded layout (pitch <= 1024): every byte of the nmax images and the zero-point row = z,
 * over MMIO. Nothing to do for the interior layout. */
static inline int __Runtime_memres_init(XAie_DevInst *dev, const __Runtime_MemRes *t) {
    int8_t zb[1024];
    int bad = 0;
    const uint32_t img = __Runtime_memres_image_bytes(t);
    memset(zb, t->z, sizeof(zb));
    for (int c = 0; c < t->cols && t->pitch != t->ipx; c++) {
        const XAie_LocType mt = XAie_TileLoc(t->col0 + c, t->row);
        for (uint32_t a = 0; a < (uint32_t)t->nmax * img; a += sizeof(zb)) {
            const uint32_t left = (uint32_t)t->nmax * img - a;
            bad +=
                XAie_DataMemBlockWrite(dev, mt, t->base + a, zb, left < sizeof(zb) ? left : (u32)sizeof(zb)) != XAIE_OK;
        }
        bad += XAie_DataMemBlockWrite(dev, mt, t->zrow, zb, t->pitch) != XAIE_OK;
    }
    return bad;
}

/* Producer, before its launch. Core j of a column (j < ncores) writes planes [j * core_planes, (j + 1) * core_planes)
 * of every strip row, row by row (the stream order of a P8 store block); its packets name BD bd0 + j. S2MM channel
 * `ch` of every column's MemTile (an even channel for BD ids below 24). write_bds 0: only the start (the BDs of the
 * same n are in place). */
static inline int __Runtime_memres_capture(XAie_DevInst *dev, const __Runtime_MemRes *t, int ch, int bd0, int ncores,
                                           int core_planes, int n, int write_bds) {
    int bad = 0;
    const uint32_t step[3] = {4U, (uint32_t)t->rows * t->pitch, t->pitch};
    const uint32_t wrap[3] = {t->ipx / 4U, (uint32_t)core_planes, t->rows};
    for (int c = 0; c < t->cols; c++) {
        const XAie_LocType mt = XAie_TileLoc(t->col0 + c, t->row);
        for (int j = 0; j < ncores && write_bds; j++)
            bad += __Runtime_memres_bd(
                dev, mt, bd0 + j, RT_MEMRES_OWN + t->base + (uint32_t)j * core_planes * t->rows * t->pitch + t->lpad,
                (uint32_t)core_planes * t->rows * t->ipx, 3, step, wrap, __Runtime_memres_image_bytes(t), n, -1);
        if (write_bds) {
            XAie_DmaChannelDesc cd;
            bad += XAie_DmaChannelDescInit(dev, &cd, mt) != XAIE_OK;
            bad += XAie_DmaChannelEnOutofOrder(&cd, XAIE_ENABLE) != XAIE_OK;
            bad += XAie_DmaWriteChannel(dev, &cd, mt, (u8)ch, DMA_S2MM) != XAIE_OK;
        }
        bad += XAie_DmaChannelSetStartQueue(dev, mt, (u8)ch, DMA_S2MM, (u8)bd0, (u32)(n * ncores), XAIE_DISABLE) !=
               XAIE_OK;
        bad += XAie_DmaChannelEnable(dev, mt, (u8)ch, DMA_S2MM) != XAIE_OK;
    }
    return bad;
}

/* Consumer of interior rows, after its kernel launch: planes [plane0, plane0 + nplanes) of every strip row, row by
 * row, on MM2S channel `ch`, BD `bd`. */
static inline int __Runtime_memres_feed(XAie_DevInst *dev, const __Runtime_MemRes *t, int ch, int bd, int plane0,
                                        int nplanes, int n, int write_bds) {
    int bad = 0;
    const uint32_t step[3] = {4U, (uint32_t)t->rows * t->pitch, t->pitch};
    const uint32_t wrap[3] = {t->ipx / 4U, (uint32_t)nplanes, t->rows};
    for (int c = 0; c < t->cols; c++) {
        const XAie_LocType mt = XAie_TileLoc(t->col0 + c, t->row);
        if (write_bds)
            bad += __Runtime_memres_bd(
                dev, mt, bd, RT_MEMRES_OWN + t->base + (uint32_t)plane0 * t->rows * t->pitch + t->lpad,
                (uint32_t)nplanes * t->rows * t->ipx, 3, step, wrap, __Runtime_memres_image_bytes(t), n, -1);
        bad += XAie_DmaChannelSetStartQueue(dev, mt, (u8)ch, DMA_MM2S, (u8)bd, (u32)n, XAIE_DISABLE) != XAIE_OK;
        bad += XAie_DmaChannelEnable(dev, mt, (u8)ch, DMA_MM2S) != XAIE_OK;
    }
    return bad;
}

/* 3x3 consumer (padded layout, rows >= 3), after its kernel launch: per output row and plane the 3 padded rows around
 * it. bds: 4 * planes + 1 free BD ids of MM2S channel `ch`, in chain order. */
static inline int __Runtime_memres_feed3(XAie_DevInst *dev, const __Runtime_MemRes *t, int ch, const uint8_t *bds,
                                         int n, int write_bds) {
    int bad = 0;
    const uint32_t plane = (uint32_t)t->rows * t->pitch, img = __Runtime_memres_image_bytes(t);
    const uint32_t step[3] = {4U, plane, t->pitch};
    const uint32_t wrap[3] = {3U * t->pitch / 4U, t->planes, (uint32_t)t->rows - 2U};
    for (int c = 0; c < t->cols; c++) {
        const XAie_LocType mt = XAie_TileLoc(t->col0 + c, t->row);
        const uint32_t own = RT_MEMRES_OWN + t->base;
        int k = 0;
        for (int p = 0; p < t->planes && write_bds; p++) { /* output row 0: the row above, own rows 0 and 1 */
            if (c > 0)
                bad += __Runtime_memres_bd(dev, mt, bds[k],
                                           RT_MEMRES_WEST + t->base + p * plane + (t->rows - 1U) * t->pitch, t->pitch,
                                           0, step, wrap, img, n, bds[k + 1]);
            else
                bad += __Runtime_memres_bd(dev, mt, bds[k], RT_MEMRES_OWN + t->zrow, t->pitch, 0, step, wrap, 0, 1,
                                           bds[k + 1]);
            k++;
            bad +=
                __Runtime_memres_bd(dev, mt, bds[k], own + p * plane, 2U * t->pitch, 0, step, wrap, img, n, bds[k + 1]);
            k++;
        }
        if (write_bds) { /* output rows 1 .. rows - 2: every plane's 3 rows from the row above it */
            bad += __Runtime_memres_bd(dev, mt, bds[k], own, (t->rows - 2U) * t->planes * 3U * t->pitch, 3, step, wrap,
                                       img, n, bds[k + 1]);
            k++;
        }
        for (int p = 0; p < t->planes && write_bds; p++) { /* the last output row: own last 2 rows, the row below */
            const int last = p == t->planes - 1;
            bad += __Runtime_memres_bd(dev, mt, bds[k], own + p * plane + (t->rows - 2U) * t->pitch, 2U * t->pitch, 0,
                                       step, wrap, img, n, bds[k + 1]);
            k++;
            if (c < t->cols - 1)
                bad += __Runtime_memres_bd(dev, mt, bds[k], RT_MEMRES_EAST + t->base + p * plane, t->pitch, 0, step,
                                           wrap, img, n, last ? -1 : bds[k + 1]);
            else
                bad += __Runtime_memres_bd(dev, mt, bds[k], RT_MEMRES_OWN + t->zrow, t->pitch, 0, step, wrap, 0, 1,
                                           last ? -1 : bds[k + 1]);
            k++;
        }
        bad += XAie_DmaChannelSetStartQueue(dev, mt, (u8)ch, DMA_MM2S, bds[0], (u32)n, XAIE_DISABLE) != XAIE_OK;
        bad += XAie_DmaChannelEnable(dev, mt, (u8)ch, DMA_MM2S) != XAIE_OK;
    }
    return bad;
}

/* The channel of every column's MemTile has moved the group (mm2s 0: the producer's S2MM, 1: a consumer's MM2S).
 * Returns the number of columns that were not done after timeout_ms. */
static inline int __Runtime_memres_wait(XAie_DevInst *dev, const __Runtime_MemRes *t, int ch, int mm2s,
                                        int timeout_ms) {
    int late = 0;
    const XAie_DmaDirection dir = mm2s ? DMA_MM2S : DMA_S2MM;
    for (int c = 0; c < t->cols; c++) {
        const XAie_LocType mt = XAie_TileLoc(t->col0 + c, t->row);
        int ok = 0;
        for (int k = 0; k < timeout_ms && !ok; k++)
            ok = XAie_DmaWaitForDone(dev, mt, (u8)ch, dir, 1000) == XAIE_OK;
        late += !ok;
    }
    return late;
}

/* Debug: image i of column c as the MemTile holds it (img bytes into dst), over MMIO. */
static inline int __Runtime_memres_read(XAie_DevInst *dev, const __Runtime_MemRes *t, int c, int i, void *dst) {
    const uint32_t img = __Runtime_memres_image_bytes(t);
    return XAie_DataMemBlockRead(dev, XAie_TileLoc(t->col0 + c, t->row), t->base + (uint32_t)i * img, dst, img) !=
           XAIE_OK;
}

/* ---- Compiler-emitted residency (aiehlc, AIEHLC_PLAN_RESIDENT: pass/dataflowplan/planresident.cpp) ----
 * The host function of a member with a resident port calls these instead of the shim BD / start / wait of that
 * port. The BDs are the member's shim BDs translated to MemTile-local addresses (any walk of at most 3 address
 * dimensions, a chain of them for a walk that is not one nest); the compiler picks BD ids and channels. The BD
 * writes go through __Runtime_tile_bd_config, so the BD write-once state of a kernel program, the register shadow
 * and the launch tapes see them like the BDs of a plan's MemTile ring; channel starts and waits are aie-rt calls. */
/* (declared in aie_runtime.h, which a host program includes first; repeated for a source that includes only this) */
int __Runtime_plan_first(void);
XAie_DevInst *__Runtime_get_partition_dev(int meshId);
void __Runtime_plan_image_group(int n);
void __Runtime_dma_channel_enable(XAie_DevInst *dev, XAie_LocType t, int ch, int mm2s);
int __Runtime_tile_group_start(XAie_DevInst *dev, XAie_LocType t, int ch, int mm2s, int bd, int per_image);
int __Runtime_hw_channel_wait_busy(XAie_DevInst *dev, XAie_LocType t, int ch, int mm2s, uint32_t timeout_us);
void __Runtime_tile_bd_config(XAie_DevInst *dev, XAie_LocType t, int bd, int addr, int len, int nd, int s0, int w0,
                              int s1, int w1, int s2, int w2, int iter_step, int iter_wrap, int acq, int acqv, int rel,
                              int relv, int next);
void __Runtime_tile_lock_set(XAie_DevInst *dev, XAie_LocType t, int id, int value, int later);

static int rt_memres_n = 1;         /* images of the next launch (the launch group) */
static unsigned long rt_memres_bad; /* failed driver calls, late channels */

/* A program of several partitions (net_parts.py): tile locations are partition-relative, so what this header
 * remembers per tile is kept per partition. The index of a partition's device (0 for a program of one). */
#define RT_MEMRES_PARTS 8
static inline int rt_memres_part(const XAie_DevInst *dev) {
    static const XAie_DevInst *seen[RT_MEMRES_PARTS];
    for (int i = 0; i < RT_MEMRES_PARTS; i++) {
        if (seen[i] == dev)
            return i;
        if (!seen[i]) {
            seen[i] = dev;
            return i;
        }
    }
    return RT_MEMRES_PARTS; /* more partitions than the runtime holds tapes for: nothing is remembered */
}

/* The group size reaches the MemTile BDs through this wrapper: a host program compiled with resident ports sees
 * __Runtime_plan_image_group as a macro of it (AIEHLC_MEMRES_GROUP_HOOK, defined by the compiler's host prelude). */
static inline void __Runtime_memres_image_group(int n) {
    rt_memres_n = n > 1 ? n : 1;
    (__Runtime_plan_image_group)(n);
}
#ifdef AIEHLC_MEMRES_GROUP_HOOK
#define __Runtime_plan_image_group(n) __Runtime_memres_image_group(n)
#endif
static inline int __Runtime_memres_group(void) { return rt_memres_n; }
static inline unsigned long __Runtime_memres_errors(void) { return rt_memres_bad; }

/* One translated BD. iter_step != 0: the BD walks the images of the launch group (step = a tile's bytes per image).
 * chain: the first BD id of the group the compiler emits together (a capture's BDs, a feed's chain); last: the
 * group's last BD (unused here: the calls of a group come in a row).
 * The call is skipped when the register must still hold exactly this BD: the same arguments and group size as its
 * last write, no tile BD written by the kernel program since (__Runtime_plan_prog_stats) and no partition reset
 * (__Runtime_route_stats) -- the steady state of a program's passes. (The two counters are read once per group.)
 * A launch of another group size without a member switch in between: __Runtime_tile_bd_config rewrites a BD whose
 * iteration count is not the one of its last write.
 * The starts and waits are the runtime's (__Runtime_tile_group_start, __Runtime_hw_channel_wait_busy), so launch
 * tapes and the register shadow see them. */
void __Runtime_plan_prog_stats(unsigned *bd_writes, unsigned *bd_skips);
void __Runtime_route_stats(unsigned *full, unsigned *delta, unsigned *forgets);
/* (the BD with its locks: acq / rel are lock ids as a MemTile BD names them, 64 + the tile's own lock, -1: none) */
static inline void rt_memres_tile_bd_w(XAie_DevInst *dev, XAie_LocType t, int bd, int addr, int len, int nd, int s0,
                                       int w0, int s1, int w1, int s2, int w2, int iter_step, int iter_wrap, int next,
                                       int chain, int acq, int acqv, int rel, int relv) {
    static struct rt_memres_sig {
        uint32_t writes, hash; /* the program's BD write count after this BD's last write; its arguments */
        uint16_t forgets;
        uint8_t n, valid;
    } sigs[RT_MEMRES_PARTS][64][4][48]; /* [partition][column][row][BD] */
    struct rt_memres_sig(*const sig)[4][48] = sigs[rt_memres_part(dev) % RT_MEMRES_PARTS];
    static unsigned w, fo;
    const int tracked = rt_memres_part(dev) < RT_MEMRES_PARTS && t.Col < 64 && t.Row < 4 && bd >= 0 && bd < 48;
    if (bd == chain || !tracked) {
        __Runtime_plan_prog_stats(&w, NULL);
        __Runtime_route_stats(NULL, NULL, &fo);
    }
    const int v[17] = {addr, len, nd, s0, w0, s1, w1, s2, w2, iter_step, next, iter_wrap, bd, acq, acqv, rel, relv};
    uint32_t h = 2166136261u;
    for (int i = 0; i < 17; i++)
        h = (h ^ (uint32_t)v[i]) * 16777619u;
    if (tracked && sig[t.Col][t.Row][bd].valid && w != 0 && sig[t.Col][t.Row][bd].writes == w &&
        sig[t.Col][t.Row][bd].hash == h && sig[t.Col][t.Row][bd].forgets == (uint16_t)fo)
        return;
    __Runtime_tile_bd_config(dev, t, bd, addr, len, nd, s0, w0, s1, w1, s2, w2, iter_step, iter_wrap, acq, acqv, rel,
                             relv, next);
    __Runtime_plan_prog_stats(&w, NULL); /* (after this write: the next BDs of the group compare with it) */
    if (tracked) {
        sig[t.Col][t.Row][bd].writes = w, sig[t.Col][t.Row][bd].hash = h;
        sig[t.Col][t.Row][bd].forgets = (uint16_t)fo, sig[t.Col][t.Row][bd].n = (uint8_t)rt_memres_n;
        sig[t.Col][t.Row][bd].valid = 1;
    }
}
/* (the iteration of a translated BD walks the images of the launch group) */
static inline void rt_memres_tile_bd_x(XAie_DevInst *dev, XAie_LocType t, int bd, int addr, int len, int nd, int s0,
                                       int w0, int s1, int w1, int s2, int w2, int iter_step, int next, int chain,
                                       int acq, int acqv, int rel, int relv) {
    rt_memres_tile_bd_w(dev, t, bd, addr, len, nd, s0, w0, s1, w1, s2, w2, iter_step, iter_step ? rt_memres_n : 0, next,
                        chain, acq, acqv, rel, relv);
}
static inline void __Runtime_memres_tile_bd(XAie_DevInst *dev, XAie_LocType t, int bd, int addr, int len, int nd,
                                            int s0, int w0, int s1, int w1, int s2, int w2, int iter_step, int next,
                                            int chain, int last) {
    (void)last;
    rt_memres_tile_bd_x(dev, t, bd, addr, len, nd, s0, w0, s1, w1, s2, w2, iter_step, next, chain, -1, 0, -1, 0);
}
/* A capture BD of a producer that stores several blocks per core and image (fact key blk): the BD of the first
 * block; the iteration walks the blk_wrap blocks of an image, blk_step bytes apart. images 1 (key po: the next
 * image of a plane starts where the last block ends): it goes on over the images of the launch group; images 0:
 * the region holds one image, so a launch group of more than one is refused here. */
static inline void __Runtime_memres_tile_bd_blk(XAie_DevInst *dev, XAie_LocType t, int bd, int addr, int len, int nd,
                                                int s0, int w0, int s1, int w1, int s2, int w2, int blk_step,
                                                int blk_wrap, int images, int chain, int last) {
    (void)last;
    if (!images && rt_memres_n > 1) {
        printf("[memres] tile(%u,%u) BD %d: a launch group of %d images into a region of one image of several "
               "blocks -- FAIL ahead\n",
               (unsigned)t.Col, (unsigned)t.Row, bd, rt_memres_n);
        rt_memres_bad++;
    }
    rt_memres_tile_bd_w(dev, t, bd, addr, len, nd, s0, w0, s1, w1, s2, w2, blk_step,
                        blk_wrap * (images ? rt_memres_n : 1), -1, chain, -1, 0, -1, 0);
}
/* A BD of a transit region (below): no image step (the region holds one image), with the locks that pace the
 * images -- acq / rel: the tile's own lock (0 .. 63) the BD acquires (value -1: one image) / releases (+1); -1: none.
 */
static inline void __Runtime_memres_tile_bd_lk(XAie_DevInst *dev, XAie_LocType t, int bd, int addr, int len, int nd,
                                               int s0, int w0, int s1, int w1, int s2, int w2, int next, int chain,
                                               int acq, int rel) {
    rt_memres_tile_bd_x(dev, t, bd, addr, len, nd, s0, w0, s1, w1, s2, w2, 0, next, chain, acq >= 0 ? 64 + acq : -1, -1,
                        rel >= 0 ? 64 + rel : -1, 1);
}

/* Producer: S2MM channel `ch` in out-of-order mode takes `per_image` packets per image (the cores' packet headers
 * name the BDs). Before the kernel launch. */
/* [partition][column][row]: bit ch = the S2MM channel is in out-of-order mode (it stays so until a transit capture
 * takes the channel: __Runtime_memres_transit_begin) */
static uint8_t rt_memres_ooos[RT_MEMRES_PARTS + 1][64][4];
static unsigned rt_memres_ooo_forgets;
static inline uint8_t (*rt_memres_ooo(XAie_DevInst *dev))[4] {
    unsigned fo = 0;
    __Runtime_route_stats(NULL, NULL, &fo);
    if (fo != rt_memres_ooo_forgets) /* a partition was reset */
        memset(rt_memres_ooos, 0, sizeof(rt_memres_ooos)), rt_memres_ooo_forgets = fo;
    return rt_memres_ooos[rt_memres_part(dev)];
}
static inline void __Runtime_memres_capture_start(XAie_DevInst *dev, XAie_LocType t, int ch, int bd0, int per_image) {
    uint8_t(*const ooo)[4] = rt_memres_ooo(dev);
    if (rt_memres_part(dev) >= RT_MEMRES_PARTS || t.Col >= 64 || t.Row >= 4 || !(ooo[t.Col][t.Row] & (1u << ch))) {
        XAie_DmaChannelDesc cd;
        rt_memres_bad += XAie_DmaChannelDescInit(dev, &cd, t) != XAIE_OK;
        rt_memres_bad += XAie_DmaChannelEnOutofOrder(&cd, XAIE_ENABLE) != XAIE_OK;
        rt_memres_bad += XAie_DmaWriteChannel(dev, &cd, t, (u8)ch, DMA_S2MM) != XAIE_OK;
        if (t.Col < 64 && t.Row < 4)
            ooo[t.Col][t.Row] |=
                (uint8_t)(1u << ch); /* (the spare table of a device beyond RT_MEMRES_PARTS is not read) */
    }
    rt_memres_bad += __Runtime_tile_group_start(dev, t, ch, 0, bd0, per_image) != 0;
}

/* ---- Transit region (AIEHLC_PLAN_RESIDENT, key transit=1; pass/dataflowplan/planresident.h) ----
 * An input that stays in DDR and whose shim walk reads rows more than once (a 3x3 member: 3 padded rows per output
 * row): the shim sends every row of the column's strip once, S2MM channel `ch` of the column's MemTile writes them
 * into a region of ONE image (the halo layout: the strip's rows with a row above and below per plane), and an MM2S
 * channel walks the member's rows from there. Two locks of the tile pace the images: `lk` = the region is free
 * (1 at the start of a group), `lk + 1` = it holds an image. The capture BD acquires lk and releases lk + 1, the
 * first BD of the feed chain acquires lk + 1, the last releases lk (__Runtime_memres_tile_bd_lk).
 * Before the kernel launch, per column: the lock values and one start of the capture for the launch group; the
 * feed is started after the launch (__Runtime_memres_feed_start). */
static inline void __Runtime_memres_transit_begin(XAie_DevInst *dev, XAie_LocType t, int ch, int bd, int lk) {
    uint8_t(*const ooo)[4] = rt_memres_ooo(dev);
    if (rt_memres_part(dev) >= RT_MEMRES_PARTS || t.Col >= 64 || t.Row >= 4 || (ooo[t.Col][t.Row] & (1u << ch))) {
        XAie_DmaChannelDesc cd; /* (a resident capture left the channel in out-of-order mode) */
        rt_memres_bad += XAie_DmaChannelDescInit(dev, &cd, t) != XAIE_OK;
        rt_memres_bad += XAie_DmaChannelEnOutofOrder(&cd, XAIE_DISABLE) != XAIE_OK;
        rt_memres_bad += XAie_DmaWriteChannel(dev, &cd, t, (u8)ch, DMA_S2MM) != XAIE_OK;
        if (t.Col < 64 && t.Row < 4)
            ooo[t.Col][t.Row] &= (uint8_t) ~(1u << ch);
    }
    __Runtime_tile_lock_set(dev, t, lk, 1, -1);
    __Runtime_tile_lock_set(dev, t, lk + 1, 0, -1);
    rt_memres_bad += __Runtime_tile_group_start(dev, t, ch, 0, bd, 1) != 0;
}

/* Consumer: MM2S channel `ch` runs the BD chain at bd0 once per image. After the kernel launch. The launch does not
 * wait for the channel: the member's outputs end only after the kernel has taken the whole input (a status read is
 * ~1 us; -DAIEHLC_MEMRES_FEED_CHECK reports a channel that is still busy when it is started again). */
static inline void __Runtime_memres_feed_start(XAie_DevInst *dev, XAie_LocType t, int ch, int bd0) {
#ifdef AIEHLC_MEMRES_FEED_CHECK
    u8 pending = 0;
    if (XAie_DmaGetPendingBdCount(dev, t, (u8)ch, DMA_MM2S, &pending) != XAIE_OK || pending) {
        printf("[memres] tile(%u,%u) MM2S channel %d still busy (%u) at its next start -- FAIL ahead\n",
               (unsigned)t.Col, (unsigned)t.Row, ch, (unsigned)pending);
        rt_memres_bad++;
    }
#endif
    rt_memres_bad += __Runtime_tile_group_start(dev, t, ch, 1, bd0, 1) != 0;
}

/* The channel has moved the group (at the end of the host function): its task queue is empty and it is idle. A
 * busy poll of the status register -- XAie_DmaWaitForDone sleeps 200 us between polls, which a member without a
 * shim output pays in full (pose 13: 19.0 instead of 12 us per image). */
static inline void __Runtime_memres_wait_ch(XAie_DevInst *dev, XAie_LocType t, int ch, int mm2s) {
    const int ok = __Runtime_hw_channel_wait_busy(dev, t, ch, mm2s, 6000000U) == 0;
    if (!ok) {
        printf("[memres] tile(%u,%u) %s channel %d not done -- FAIL ahead\n", (unsigned)t.Col, (unsigned)t.Row,
               mm2s ? "MM2S" : "S2MM", ch);
        rt_memres_bad++;
    }
}

/* A copy inside a MemTile: MM2S channel `ch` (BD chain at bd_mm2s) into S2MM channel `ch` (chain at bd_s2mm) of the
 * same tile, which the tile's switch joins; once per image of the group. The halo rows of a region (the BDs read
 * the neighbours' memory). Not waited for here: the readers do (__Runtime_memres_wait_ch on the S2MM channel). */
/* [partition][column][row]: bit ch = a copy on channel ch was started and not waited for (a device beyond
 * RT_MEMRES_PARTS shares the last table: a wait too many, never one too few) */
static uint8_t rt_memres_copyings[RT_MEMRES_PARTS + 1][64][4];
#define rt_memres_copying rt_memres_copyings[rt_memres_part(dev)]
static inline void __Runtime_memres_loop_start(XAie_DevInst *dev, XAie_LocType t, int ch, int bd_mm2s, int bd_s2mm) {
    if (t.Col < 64 && t.Row < 4)
        rt_memres_copying[t.Col][t.Row] |= (uint8_t)(1u << ch);
    rt_memres_bad += __Runtime_tile_group_start(dev, t, ch, 0, bd_s2mm, 1) != 0;
    rt_memres_bad += __Runtime_tile_group_start(dev, t, ch, 1, bd_mm2s, 1) != 0;
}

static inline void __Runtime_memres_wait_ch(XAie_DevInst *dev, XAie_LocType t, int ch, int mm2s);
/* The copy on channel `ch` of the tile, if one is under way, has ended (its S2MM side: the data is in place). */
static inline void __Runtime_memres_copy_wait(XAie_DevInst *dev, XAie_LocType t, int ch) {
    if (t.Col < 64 && t.Row < 4 && !(rt_memres_copying[t.Col][t.Row] & (1u << ch)))
        return;
    __Runtime_memres_wait_ch(dev, t, ch, 0);
    if (t.Col < 64 && t.Row < 4)
        rt_memres_copying[t.Col][t.Row] &= (uint8_t) ~(1u << ch);
}

/* Padded / halo layout, once per region and tile: every byte of the region := z (the producer writes the interiors
 * only; the pad bytes and the edge halo rows never change). Image 0 (`img` bytes at tile-local `base`) and the
 * zero row (zbytes at zaddr, padded layout) go over MMIO; images 1 .. nmax - 1 are copies of image 0 through the
 * copy channel `ch` (BDs bd_mm2s / bd_s2mm; 16 images of 9 KB: 2.8 ms instead of 44 ms of MMIO). */
#define RT_MEMRES_FILL_MAX 1024 /* regions x columns x partitions */
static inline void __Runtime_memres_seed(XAie_DevInst *dev, XAie_LocType t, int ch, int bd_mm2s, int bd_s2mm, int base,
                                         int img, int nmax, int zaddr, int zbytes, int z) {
    static struct {
        uint8_t col, row, part;
        int32_t base, bytes;
    } done[RT_MEMRES_FILL_MAX];
    static int ndone;
    const uint8_t part = (uint8_t)rt_memres_part(dev);
    for (int i = 0; i < ndone; i++)
        if (done[i].col == t.Col && done[i].row == t.Row && done[i].part == part && done[i].base == base &&
            done[i].bytes >= img * nmax)
            return;
    int8_t zb[1024];
    memset(zb, z, sizeof(zb));
    for (int a = 0; a < img; a += (int)sizeof(zb))
        rt_memres_bad +=
            XAie_DataMemBlockWrite(dev, t, (u32)(base + a), zb,
                                   img - a < (int)sizeof(zb) ? (u32)(img - a) : (u32)sizeof(zb)) != XAIE_OK;
    if (zbytes > 0)
        rt_memres_bad += XAie_DataMemBlockWrite(dev, t, (u32)zaddr, zb, (u32)zbytes) != XAIE_OK;
    if (nmax > 1) {
        __Runtime_memres_copy_wait(dev, t, ch);
        __Runtime_tile_bd_config(dev, t, bd_s2mm, (int)RT_MEMRES_OWN + base + img, img, 0, 0, 0, 0, 0, 0, 0, img,
                                 nmax - 1, -1, 0, -1, 0, -1);
        __Runtime_tile_bd_config(dev, t, bd_mm2s, (int)RT_MEMRES_OWN + base, img, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, 0, -1,
                                 0, -1);
        rt_memres_bad += XAie_DmaChannelSetStartQueue(dev, t, (u8)ch, DMA_S2MM, (u8)bd_s2mm, (u32)(nmax - 1),
                                                      XAIE_DISABLE) != XAIE_OK;
        __Runtime_dma_channel_enable(dev, t, ch, 0); /* (once per kernel program: the runtime knows) */
        rt_memres_bad += XAie_DmaChannelSetStartQueue(dev, t, (u8)ch, DMA_MM2S, (u8)bd_mm2s, (u32)(nmax - 1),
                                                      XAIE_DISABLE) != XAIE_OK;
        __Runtime_dma_channel_enable(dev, t, ch, 1);
        __Runtime_memres_wait_ch(dev, t, ch, 1);
        __Runtime_memres_wait_ch(dev, t, ch, 0);
    }
    if (ndone < RT_MEMRES_FILL_MAX)
        done[ndone].col = t.Col, done[ndone].row = t.Row, done[ndone].part = part, done[ndone].base = base,
        done[ndone++].bytes = img * nmax;
}

/* A scoped halo region (fact key zsrc), before every launch group of its first producer: the pad bytes of the
 * group's images again (members outside the region's lifetime may have used its bytes). The copy channel `ch` moves
 * the zero-point source at tile-local `zsrc` (written once: __Runtime_memres_seed) into
 *   the pad runs of a plane: `runs` runs of run_bytes from run_addr, pitch bytes apart (the right pad of a row and
 *   the left pad of the next one), and
 *   the map's pad rows this column holds (edges 1 or 2 rows of `pitch` bytes from edge_addr, edge_step apart;
 *   edges 0: none),
 * once per plane and image (the BD iteration: plane_bytes apart, planes x group images). BDs bd_mm2s, bd_mm2s + 1
 * and bd_s2mm, bd_s2mm + 1. Not waited for here: the capture writes the interiors only; the halo copy and the
 * readers wait (__Runtime_memres_copy_wait). */
static inline void __Runtime_memres_pad_seed(XAie_DevInst *dev, XAie_LocType t, int ch, int bd_mm2s, int bd_s2mm,
                                             int zsrc, int run_addr, int run_bytes, int pitch, int runs, int edge_addr,
                                             int edges, int edge_step, int plane_bytes, int planes) {
    const int wrap = planes * rt_memres_n, own = (int)RT_MEMRES_OWN, e = edges > 0;
    __Runtime_memres_copy_wait(dev, t, ch);
    __Runtime_tile_bd_config(dev, t, bd_s2mm, own + run_addr, runs * run_bytes, 2, 4, run_bytes / 4, pitch, runs, 0, 0,
                             plane_bytes, wrap, -1, 0, -1, 0, e ? bd_s2mm + 1 : -1);
    __Runtime_tile_bd_config(dev, t, bd_mm2s, own + zsrc, runs * run_bytes, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, 0, -1, 0,
                             e ? bd_mm2s + 1 : -1);
    if (e) {
        __Runtime_tile_bd_config(dev, t, bd_s2mm + 1, own + edge_addr, edges * pitch, edges > 1 ? 2 : 0,
                                 edges > 1 ? 4 : 0, edges > 1 ? pitch / 4 : 0, edges > 1 ? edge_step : 0,
                                 edges > 1 ? edges : 0, 0, 0, plane_bytes, wrap, -1, 0, -1, 0, -1);
        __Runtime_tile_bd_config(dev, t, bd_mm2s + 1, own + zsrc, edges * pitch, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, 0, -1,
                                 0, -1);
    }
    if (t.Col < 64 && t.Row < 4)
        rt_memres_copying[t.Col][t.Row] |= (uint8_t)(1u << ch);
    rt_memres_bad += __Runtime_tile_group_start(dev, t, ch, 0, bd_s2mm, planes) != 0;
    rt_memres_bad += __Runtime_tile_group_start(dev, t, ch, 1, bd_mm2s, planes) != 0;
}
/* Debug: `bytes` from tile-local `addr` over MMIO. */
static inline int __Runtime_memres_peek(XAie_DevInst *dev, XAie_LocType t, int addr, void *dst, int bytes) {
    return XAie_DataMemBlockRead(dev, t, (u32)addr, dst, (u32)bytes) != XAIE_OK;
}
/* The same for a test source that names no aie-rt type: partition `mesh_id`, partition-relative tile (col, row). */
static inline int __Runtime_memres_peek_at(int mesh_id, int col, int row, int addr, void *dst, int bytes) {
    return __Runtime_memres_peek(__Runtime_get_partition_dev(mesh_id), XAie_TileLoc((u8)col, (u8)row), addr, dst,
                                 bytes);
}

#endif /* AIE_RUNTIME_MEMRES_H */
