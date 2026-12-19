/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* The operations of a launch tape as an IR: register names and classes, a text form, a verifier of the DDR image,
 * the passes (dead / redundant BD-word writes, ordering of BD-word writes behind waits, the entry state a pass may
 * assume) and a cost model. Pure C on the tape's word form, no device access: included by aie_runtime.c (the
 * passes run at __Runtime_tape_end, the export prints the text) and by the host tool / unit test
 * (uc/tape_tool.cpp, unitest/test_tape_ir.cpp). src/mlir/runtime/uc/README.md, "The tape as IR".
 *
 * Word form (as aie_runtime.c records it): the low 2 bits of an operation's first word are its kind,
 *   0 W    [register] [value]            1 MW   [register] [mask] [value]
 *   2 POLL [register] [mask] [value]     3 X    one word: the end of a segment
 * a register is win + (column << 25 | row << 20 | offset), column relative to the partition. Segment s is the words
 * [seg[s], seg[s + 1]). The first `nbase` segments are the first pass; a further pass is that pass with other values
 * in some words (`pidx[word] >= 0`: a later pass patches it) or segments kept whole behind it. */
#ifndef AIE_TAPE_IR_H
#define AIE_TAPE_IR_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { TIR_W = 0, TIR_MW = 1, TIR_POLL = 2, TIR_X = 3 };
/* classes of a register for the passes */
enum {
    TIR_BD = 0,     /* a BD word nothing in the array changes: the same value again is redundant; free against waits */
    TIR_BDITER = 1, /* the BD word the hardware counts in (Iteration_Current): never redundant; free against waits */
    TIR_DM = 2,     /* core data memory (the mode word of a fused program): a barrier */
    TIR_ACTION = 3  /* start queues, channel control, locks, core control, stream switches, the control spine's
                       packet BDs, anything unknown: a barrier */
};
/* passes (bits of __Runtime_tape_opt / of tape_tool --opt) */
enum { TIR_OPT_DEAD = 1, TIR_OPT_ORDER = 2, TIR_OPT_HOIST = 4 };

static inline uint32_t tir_len(uint32_t h) { return (h & 3U) == TIR_W ? 2U : (h & 3U) == TIR_X ? 1U : 3U; }

/* ---- AIE2PS register map: row 0 the shim, rows 1 and 2 MemTiles, rows from 3 on cores ---- */
enum {
    TIR_SHIM_BD = 0x9000,
    TIR_SHIM_BD_STEP = 0x30,
    TIR_SHIM_BDS = 16,
    TIR_SHIM_CH = 0x9300,
    TIR_SHIM_ST = 0x9320,
    TIR_MEM_BD = 0xA0000,
    TIR_MEM_BD_STEP = 0x20,
    TIR_MEM_BDS = 48,
    TIR_MEM_CH = 0xA0600,
    TIR_MEM_ST = 0xA0660,
    TIR_MEM_SS = 0xB0000,
    TIR_MEM_LOCK = 0xC0000,
    TIR_CORE_BD = 0x1D000,
    TIR_CORE_BD_STEP = 0x20,
    TIR_CORE_BDS = 16,
    TIR_CORE_CH = 0x1DE00,
    TIR_CORE_ST = 0x1DF00,
    TIR_CORE_LOCK = 0x1F000,
    TIR_CORE_CTRL = 0x38000,
    TIR_CORE_SS = 0x3F000
};

/* the class of register @reg (partition relative); @ctrl_col: the control spine's shim column (its BDs carry the
 * packets' addresses: the recorder points them at its own copies), -1: none */
static inline int tir_class(uint32_t reg, int ctrl_col) {
    const uint32_t col = reg >> 25, row = (reg >> 20) & 31U, off = reg & 0xFFFFFU;
    if (row == 0U) {
        if (off >= TIR_SHIM_BD && off < TIR_SHIM_BD + TIR_SHIM_BDS * TIR_SHIM_BD_STEP && (int)col != ctrl_col)
            return ((off - TIR_SHIM_BD) % TIR_SHIM_BD_STEP) / 4U == 6U ? TIR_BDITER : TIR_BD;
        return TIR_ACTION;
    }
    if (row <= 2U) {
        if (off >= TIR_MEM_BD && off < TIR_MEM_BD + TIR_MEM_BDS * TIR_MEM_BD_STEP)
            return ((off - TIR_MEM_BD) % TIR_MEM_BD_STEP) / 4U == 6U ? TIR_BDITER : TIR_BD;
        return TIR_ACTION;
    }
    if (off < 0x10000U)
        return TIR_DM;
    if (off >= TIR_CORE_BD && off < TIR_CORE_BD + TIR_CORE_BDS * TIR_CORE_BD_STEP)
        return ((off - TIR_CORE_BD) % TIR_CORE_BD_STEP) / 4U == 4U ? TIR_BDITER : TIR_BD;
    return TIR_ACTION;
}

/* the symbolic name of @reg: c<col>r<row>.<module>.<register>, `@<offset>` inside it where the table has no name */
static inline void tir_name(uint32_t reg, char *o, size_t n) {
    const unsigned col = reg >> 25, row = (reg >> 20) & 31U, off = reg & 0xFFFFFU;
    char r[40];
    snprintf(r, sizeof r, "@%05x", off);
    if (row == 0U) {
        if (off < 0x100U && off % 0x10U == 0U)
            snprintf(r, sizeof r, "shim.lock%u", off / 0x10U);
        else if (off >= TIR_SHIM_BD && off < TIR_SHIM_BD + TIR_SHIM_BDS * TIR_SHIM_BD_STEP)
            snprintf(r, sizeof r, "shim.bd%u.w%u", (off - TIR_SHIM_BD) / TIR_SHIM_BD_STEP,
                     ((off - TIR_SHIM_BD) % TIR_SHIM_BD_STEP) / 4U);
        else if (off >= TIR_SHIM_CH && off < TIR_SHIM_CH + 0x20U)
            snprintf(r, sizeof r, "shim.%s%u.%s", off < TIR_SHIM_CH + 0x10U ? "s2mm" : "mm2s",
                     ((off - TIR_SHIM_CH) % 0x10U) / 8U, off % 8U ? "start" : "ctrl");
        else if (off >= TIR_SHIM_ST && off < TIR_SHIM_ST + 0x10U)
            snprintf(r, sizeof r, "shim.%s%u.status", off < TIR_SHIM_ST + 8U ? "s2mm" : "mm2s",
                     ((off - TIR_SHIM_ST) % 8U) / 4U);
    } else if (row <= 2U) {
        if (off >= TIR_MEM_BD && off < TIR_MEM_BD + TIR_MEM_BDS * TIR_MEM_BD_STEP)
            snprintf(r, sizeof r, "mem.bd%u.w%u", (off - TIR_MEM_BD) / TIR_MEM_BD_STEP,
                     ((off - TIR_MEM_BD) % TIR_MEM_BD_STEP) / 4U);
        else if (off >= TIR_MEM_CH && off < TIR_MEM_CH + 0x60U)
            snprintf(r, sizeof r, "mem.%s%u.%s", off < TIR_MEM_CH + 0x30U ? "s2mm" : "mm2s",
                     ((off - TIR_MEM_CH) % 0x30U) / 8U, off % 8U ? "start" : "ctrl");
        else if (off >= TIR_MEM_ST && off < TIR_MEM_ST + 0x40U)
            snprintf(r, sizeof r, "mem.%s%u.status", off < TIR_MEM_ST + 0x20U ? "s2mm" : "mm2s",
                     ((off - TIR_MEM_ST) % 0x20U) / 4U);
        else if (off >= TIR_MEM_LOCK && off < TIR_MEM_LOCK + 0x400U && off % 0x10U == 0U)
            snprintf(r, sizeof r, "mem.lock%u", (off - TIR_MEM_LOCK) / 0x10U);
        else if (off >= TIR_MEM_SS && off < TIR_MEM_SS + 0x1000U)
            snprintf(r, sizeof r, "mem.ss@%05x", off);
    } else {
        if (off < 0x10000U)
            snprintf(r, sizeof r, "dm@%04x", off);
        else if (off >= TIR_CORE_BD && off < TIR_CORE_BD + TIR_CORE_BDS * TIR_CORE_BD_STEP)
            snprintf(r, sizeof r, "core.bd%u.w%u", (off - TIR_CORE_BD) / TIR_CORE_BD_STEP,
                     ((off - TIR_CORE_BD) % TIR_CORE_BD_STEP) / 4U);
        else if (off >= TIR_CORE_CH && off < TIR_CORE_CH + 0x20U)
            snprintf(r, sizeof r, "core.%s%u.%s", off < TIR_CORE_CH + 0x10U ? "s2mm" : "mm2s",
                     ((off - TIR_CORE_CH) % 0x10U) / 8U, off % 8U ? "start" : "ctrl");
        else if (off >= TIR_CORE_ST && off < TIR_CORE_ST + 0x20U)
            snprintf(r, sizeof r, "core.%s%u.status", off < TIR_CORE_ST + 0x10U ? "s2mm" : "mm2s",
                     ((off - TIR_CORE_ST) % 0x10U) / 4U);
        else if (off >= TIR_CORE_LOCK && off < TIR_CORE_LOCK + 0x100U && off % 0x10U == 0U)
            snprintf(r, sizeof r, "core.lock%u", (off - TIR_CORE_LOCK) / 0x10U);
        else if (off == TIR_CORE_CTRL)
            snprintf(r, sizeof r, "core.ctrl");
        else if (off >= TIR_CORE_SS && off < TIR_CORE_SS + 0x1000U)
            snprintf(r, sizeof r, "core.ss@%05x", off);
    }
    snprintf(o, n, "c%ur%u.%s", col, row, r);
}

/* a name of tir_name -> the register; 0 when the text is not one */
static inline int tir_parse_reg(const char *s, uint32_t *reg) {
    unsigned col = 0, row = 0, a = 0, b = 0;
    int used = 0;
    char dir[8] = "", what[8] = "";
    if (sscanf(s, "c%ur%u.%n", &col, &row, &used) != 2 || !used)
        return 0;
    const char *r = s + used;
    uint32_t off = 0;
    if (sscanf(r, "@%x", &a) == 1 || sscanf(r, "mem.ss@%x", &a) == 1 || sscanf(r, "core.ss@%x", &a) == 1 ||
        sscanf(r, "dm@%x", &a) == 1)
        off = a;
    else if (sscanf(r, "shim.lock%u", &a) == 1)
        off = a * 0x10U;
    else if (sscanf(r, "shim.bd%u.w%u", &a, &b) == 2)
        off = TIR_SHIM_BD + a * TIR_SHIM_BD_STEP + 4U * b;
    else if (sscanf(r, "mem.bd%u.w%u", &a, &b) == 2)
        off = TIR_MEM_BD + a * TIR_MEM_BD_STEP + 4U * b;
    else if (sscanf(r, "core.bd%u.w%u", &a, &b) == 2)
        off = TIR_CORE_BD + a * TIR_CORE_BD_STEP + 4U * b;
    else if (sscanf(r, "mem.lock%u", &a) == 1)
        off = TIR_MEM_LOCK + a * 0x10U;
    else if (sscanf(r, "core.lock%u", &a) == 1)
        off = TIR_CORE_LOCK + a * 0x10U;
    else if (!strcmp(r, "core.ctrl"))
        off = TIR_CORE_CTRL;
    else if (sscanf(r, "%*[a-z].%5[a-z0-9].%7s", dir, what) == 2 && strlen(dir) == 5) {
        const int mm2s = !strncmp(dir, "mm2s", 4), st = !strcmp(what, "status"), ch = dir[4] - '0';
        const uint32_t part = !strncmp(r, "shim.", 5) ? 0U : !strncmp(r, "mem.", 4) ? 1U : 2U;
        static const uint32_t chb[3] = {TIR_SHIM_CH, TIR_MEM_CH, TIR_CORE_CH},
                              stb[3] = {TIR_SHIM_ST, TIR_MEM_ST, TIR_CORE_ST};
        static const uint32_t half[3] = {0x10U, 0x30U, 0x10U}, sthalf[3] = {8U, 0x20U, 0x10U};
        if (ch < 0 || ch > 9 || (strcmp(what, "ctrl") && strcmp(what, "start") && !st))
            return 0;
        off = st ? stb[part] + (mm2s ? sthalf[part] : 0U) + 4U * (uint32_t)ch
                 : chb[part] + (mm2s ? half[part] : 0U) + 8U * (uint32_t)ch + (strcmp(what, "start") ? 0U : 4U);
    } else
        return 0;
    *reg = (uint32_t)col << 25 | (uint32_t)row << 20 | (off & 0xFFFFFU);
    return 1;
}

/* ---- a small register -> value map (the shadow of the passes) ---- */
typedef struct {
    uint32_t *key, *val;
    uint8_t *used; /* 0 free, 1 holds a value, 2 erased */
    uint32_t cap, n;
} tir_map;
static inline int tir_map_init(tir_map *m, uint32_t cap) {
    uint32_t c = 64;
    while (c < 2U * cap)
        c *= 2U;
    m->key = (uint32_t *)calloc(c, sizeof(uint32_t)), m->val = (uint32_t *)calloc(c, sizeof(uint32_t));
    m->used = (uint8_t *)calloc(c, 1);
    m->cap = c, m->n = 0;
    return m->key && m->val && m->used;
}
static inline void tir_map_free(tir_map *m) { free(m->key), free(m->val), free(m->used); }
static inline void tir_map_clear(tir_map *m) { memset(m->used, 0, m->cap), m->n = 0; }
static inline uint32_t tir_map_slot(const tir_map *m, uint32_t k, int *found) {
    uint32_t i = (k * 2654435761U) & (m->cap - 1U), first = m->cap;
    for (uint32_t probe = 0; probe < m->cap; probe++, i = (i + 1U) & (m->cap - 1U)) {
        if (m->used[i] == 1 && m->key[i] == k) {
            *found = 1;
            return i;
        }
        if (m->used[i] == 2 && first == m->cap)
            first = i;
        if (m->used[i] == 0) {
            *found = 0;
            return first != m->cap ? first : i;
        }
    }
    *found = 0;
    return first != m->cap ? first : 0U;
}
static inline int tir_map_get(const tir_map *m, uint32_t k, uint32_t *v) {
    int f = 0;
    const uint32_t i = tir_map_slot(m, k, &f);
    if (f)
        *v = m->val[i];
    return f;
}
static inline void tir_map_put(tir_map *m, uint32_t k, uint32_t v) {
    int f = 0;
    const uint32_t i = tir_map_slot(m, k, &f);
    m->key[i] = k, m->val[i] = v, m->used[i] = 1;
}
static inline void tir_map_del(tir_map *m, uint32_t k) {
    int f = 0;
    const uint32_t i = tir_map_slot(m, k, &f);
    if (f)
        m->used[i] = 2;
}

/* ---- a built tape (tapebuild/README.md): the words of a tape the build recorded, for __Runtime_tape_load (the host
 * replays it instead of recording) and __Runtime_tape_check (the recording must equal it). `aiehlc tape <tape>
 * --emit header` prints one; the same type is printed into the header (guard TIR_BLOB_T). The operands that hold an
 * address are relocations (`rel`, 4 words each: word of the operation, kind, argument, offset): kind 0 / 1 the low /
 * high address word of packet <argument>'s copy (`k` / `kh`), 2 / 3 the answer scratch (`s` / `sh`), 4 / 5 the
 * address of block <argument> of __Runtime_alloc_uncached / __Runtime_alloc_buffer (in call order) + offset. */
#ifndef TIR_BLOB_T
#define TIR_BLOB_T
typedef struct tir_blob {
    uint32_t version; /* 1 */
    uint32_t win;
    int32_t ctrl, runs, nbase, opt;
    uint32_t nw;
    const uint32_t *w;
    int32_t nseg;
    const uint32_t *seg;     /* nseg + 1 */
    const uint64_t *segstat; /* 3 per segment: DDR bytes read, written, control-packet bytes */
    int32_t nkey;
    const int32_t *keys; /* 2 per pass: key, segments that replay */
    int32_t npkt;
    const uint32_t *pkt_bytes;
    const uint64_t *pkt_hash;
    const uint32_t *const *pkt_words;
    int32_t nrel;
    const uint32_t *rel;
    int32_t npatch;
    const uint32_t *patch; /* 2 + nkey per word a further pass changes: word, segment, its value per pass */
    int32_t nalt;
    const uint32_t *alt; /* 3 per segment kept whole: pass, segment, the segment that replaces it */
    uint32_t resp_bytes; /* the answer scratch */
} tir_blob;
#endif
enum { TIR_REL_K = 0, TIR_REL_KH = 1, TIR_REL_S = 2, TIR_REL_SH = 3, TIR_REL_NC = 4, TIR_REL_BUF = 5 };

/* ---- the tape the passes see ---- */
typedef struct {
    uint32_t *w, n;      /* the words; n == seg[nseg] */
    uint32_t *seg;       /* nseg + 1 entries */
    int nseg, nbase;     /* all segments; the segments of the first pass (the others are kept whole: untouched) */
    uint32_t win;        /* added to every register */
    int ctrl_col;        /* the control spine's shim column, -1: none */
    const int32_t *pidx; /* per word below seg[nbase]: >= 0 when a further pass holds another value there; or NULL */
    const uint8_t *alt;  /* per segment below nbase: 1 when some pass keeps a segment whole in its place; or NULL */
} tir_tape;
typedef struct {
    unsigned long redundant, dead, moved, hoisted; /* writes dropped as the value the register holds / as overwritten
                                                      before use / moved behind a wait / dropped against the entry
                                                      state of the pass */
} tir_stats;

static inline int tir_patched(const tir_tape *t, uint32_t i, uint32_t len) {
    for (uint32_t k = 0; t->pidx && k < len; k++)
        if (t->pidx[i + k] >= 0)
            return 1;
    return 0;
}

/* The `bd` words every replay of the tape leaves as they are at the end of a pass: the last write of the register
 * in the first pass is a plain write no further pass patches and no masked write follows. Empty when a segment is
 * kept whole for some pass (the passes then differ in more than values). Returns the entries. */
static inline uint32_t tir_end_state(const tir_tape *t, tir_map *m) {
    tir_map_clear(m);
    for (int s = 0; t->alt && s < t->nbase; s++)
        if (t->alt[s])
            return 0;
    for (uint32_t i = 0; i < t->seg[t->nbase]; i += tir_len(t->w[i])) {
        const uint32_t h = t->w[i], k = h & 3U, reg = (h & ~3U) - t->win;
        if (k == TIR_X || k == TIR_POLL || tir_class(reg, t->ctrl_col) != TIR_BD)
            continue;
        if (k == TIR_W && !tir_patched(t, i, 2U))
            tir_map_put(m, reg, t->w[i + 1U]);
        else
            tir_map_del(m, reg);
    }
    uint32_t n = 0;
    for (uint32_t i = 0; i < m->cap; i++)
        n += m->used[i] == 1;
    return n;
}

/* The passes on the segments of the first pass. @opt: TIR_OPT_*. `keep[i]` (per word, only the first word of an
 * operation is read) comes back 0 for a dropped operation; `order` (the operations' first words in their new
 * order, per segment in place: segment s is order[oseg[s] .. oseg[s + 1])) describes the result; tir_rebuild
 * writes it. Returns 0 when memory is short (nothing changed).
 *   dead   a `bd` write of the value the shadow holds is dropped; a `bd` write that the next write of its register
 *          follows without an action or a wait in between is dropped. The shadow: the unpatched `bd` writes since
 *          the pass began (at its first segment: empty, or with `hoist` the tape's end state); a masked or
 *          patched write of a register removes it; behind a segment that some pass keeps whole in another form
 *          the shadow is empty.
 *   order  inside a window without barriers the `bd` / `bditer` writes sink behind the window's waits. */
static inline int tir_passes(const tir_tape *t, unsigned opt, uint32_t *order, uint32_t *oseg, tir_stats *st) {
    tir_map shadow, last; /* last: register -> index (in order[]) of its pending write of this window */
    uint32_t *hold = (uint32_t *)malloc((size_t)(t->n / 2U + 2U) * sizeof(uint32_t)), nhold = 0, no = 0;
    if (!hold || !tir_map_init(&shadow, t->n / 2U + 16U))
        return 0;
    if (!tir_map_init(&last, t->n / 2U + 16U)) {
        tir_map_free(&shadow);
        return 0;
    }
    memset(st, 0, sizeof(*st));
    if (opt & TIR_OPT_HOIST)
        (void)tir_end_state(t, &shadow);
    for (int s = 0; s < t->nseg; s++) {
        oseg[s] = no;
        const int whole = s >= t->nbase, alt = t->alt && s < t->nbase && t->alt[s];
        tir_map_clear(&last), nhold = 0;
        for (uint32_t i = t->seg[s]; i < t->seg[s + 1]; i += tir_len(t->w[i])) {
            const uint32_t h = t->w[i], k = h & 3U, reg = (h & ~3U) - t->win;
            const int cls = k == TIR_X ? TIR_ACTION : tir_class(reg, t->ctrl_col);
            const int free_w = k == TIR_W && (cls == TIR_BD || cls == TIR_BDITER) && !whole;
            if (k == TIR_POLL) { /* (time passes: a pending write is no dead store any more) */
                tir_map_clear(&last);
                order[no++] = i;
                continue;
            }
            if (!free_w) { /* a barrier: the held writes go in front of it */
                for (uint32_t x = 0; x < nhold; x++)
                    order[no++] = hold[x];
                nhold = 0, tir_map_clear(&last);
                if (k != TIR_X && cls == TIR_BD)
                    tir_map_del(&shadow, reg); /* a masked write of a bd word */
                order[no++] = i;
                continue;
            }
            const int patched = tir_patched(t, i, 2U);
            uint32_t v = 0, at = 0;
            if ((opt & TIR_OPT_DEAD) && cls == TIR_BD && !patched) {
                if (tir_map_get(&shadow, reg, &v) && v == t->w[i + 1U]) {
                    st->redundant++; /* (with hoist: also what the pass before left there) */
                    continue;
                }
                if (tir_map_get(&last, reg, &at)) { /* the write before it of this window: overwritten unread */
                    st->dead++;
                    if (opt & TIR_OPT_ORDER)
                        hold[at] = UINT32_MAX;
                    else
                        order[at] = UINT32_MAX;
                }
            }
            if (cls == TIR_BD) {
                if (patched)
                    tir_map_del(&shadow, reg);
                else
                    tir_map_put(&shadow, reg, t->w[i + 1U]);
            }
            if (opt & TIR_OPT_ORDER) {
                if (cls == TIR_BD && !patched)
                    tir_map_put(&last, reg, nhold);
                hold[nhold++] = i;
            } else {
                if (cls == TIR_BD && !patched)
                    tir_map_put(&last, reg, no);
                order[no++] = i;
            }
        }
        if (alt || whole || s + 1 == t->nbase)
            tir_map_clear(&shadow); /* the passes differ here (some pass runs another segment in its place): nothing
                                       is known behind it; and the segments kept whole stand each on its own */
    }
    oseg[t->nseg] = no;
    /* the writes that moved behind a wait (order only): count, and squeeze the dropped ones out */
    uint32_t o = 0;
    for (int s = 0; s < t->nseg; s++) {
        const uint32_t a = oseg[s], b = oseg[s + 1];
        uint32_t prev = 0;
        oseg[s] = o;
        for (uint32_t x = a; x < b; x++) {
            if (order[x] == UINT32_MAX)
                continue;
            if (order[x] < prev)
                st->moved++;
            else
                prev = order[x];
            order[o++] = order[x];
        }
    }
    oseg[t->nseg] = o;
    free(hold), tir_map_free(&shadow), tir_map_free(&last);
    return 1;
}

/* The tape rewritten in the order of tir_passes: @nw (room for t->n words) gets the words, @nseg_out (nseg + 1) the
 * segments, @map (t->n entries) for every old word its new index or -1. Returns the new word count. */
static inline uint32_t tir_rebuild(const tir_tape *t, const uint32_t *order, const uint32_t *oseg, uint32_t *nw,
                                   uint32_t *nseg_out, int32_t *map) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < t->n; i++)
        map[i] = -1;
    for (int s = 0; s < t->nseg; s++) {
        const uint32_t a = oseg[s], b = oseg[s + 1]; /* (@nseg_out may be @oseg itself) */
        nseg_out[s] = n;
        for (uint32_t x = a; x < b; x++) {
            const uint32_t i = order[x], len = tir_len(t->w[i]);
            for (uint32_t k = 0; k < len; k++)
                map[i + k] = (int32_t)(n + k), nw[n + k] = t->w[i + k];
            n += len;
        }
    }
    nseg_out[t->nseg] = n;
    return n;
}

/* ---- cost model (VEK385, measured: uc/README.md) ---- */
typedef struct {
    unsigned long w_run, w_single, mw, poll, starts, words; /* writes in runs / alone, masked writes, waits, core
                                                               starts (segments with a core-control write), words */
    double us;                                              /* the model, without the kick and the waits' waiting */
} tir_cost_t;
#define TIR_US_W_RUN 0.0307
#define TIR_US_W 0.0362
#define TIR_US_MW 0.0579
#define TIR_US_POLL 0.067
#define TIR_US_PKT_BYTE 0.0005
#define TIR_US_CORE_START 1.3
#define TIR_US_KICK 3.5
#define TIR_US_READ 0.0224
/* words [a, b) of one segment; @runs: the image holds runs of writes; @pkt_bytes: the control packets it sends */
static inline void tir_cost(const uint32_t *w, uint32_t a, uint32_t b, uint32_t win, int runs, unsigned long pkt_bytes,
                            tir_cost_t *c) {
    memset(c, 0, sizeof(*c));
    int start = 0;
    for (uint32_t i = a; i < b;) {
        const uint32_t k = w[i] & 3U;
        if (k == TIR_W) {
            uint32_t n = 0;
            for (uint32_t j = i; j < b && (w[j] & 3U) == TIR_W; j += 2U, n++)
                start |= (((w[j] & ~3U) - win) & 0xFFFFFU) == TIR_CORE_CTRL && (((w[j] & ~3U) - win) >> 20 & 31U) >= 3U;
            if (runs && n >= 2U)
                c->w_run += n;
            else
                c->w_single += n;
            i += 2U * n;
            continue;
        }
        c->mw += k == TIR_MW, c->poll += k == TIR_POLL;
        i += tir_len(w[i]);
    }
    c->starts = (unsigned long)start, c->words = b - a;
    c->us = TIR_US_W_RUN * (double)c->w_run + TIR_US_W * (double)c->w_single + TIR_US_MW * (double)c->mw +
            TIR_US_POLL * (double)c->poll + TIR_US_PKT_BYTE * (double)pkt_bytes + TIR_US_CORE_START * (double)start;
}

/* ---- verifier of a DDR image (blocks of @bw words; segment s starts in block segblk[s]) ----
 * Rules: an operation never straddles a block; a block ends with the word 3 (the tape goes on) or holds a
 * segment's end; a run (low byte 0x13) holds only plain writes and stays in its block; an end has room for a
 * jump. Returns 0, or a negative code with *where = the image word. */
static inline int tir_verify_image(const uint32_t *img, const uint32_t *segblk, int nseg, uint32_t bw,
                                   uint32_t *where) {
    for (int s = 0; s < nseg; s++) {
        uint32_t p = segblk[s] * bw;
        for (int done = 0; !done;) {
            const uint32_t h = img[p], pos = p % bw;
            *where = p;
            if ((h & 0xFFU) == 0x13U) {
                const uint32_t n = h >> 8;
                if (n < 2U || pos + 1U + 2U * n > bw - 1U)
                    return -1; /* a run leaves its block */
                for (uint32_t k = 0; k < n; k++)
                    if ((img[p + 1U + 2U * k] & 3U) != TIR_W)
                        return -2; /* not a plain write inside a run */
                p += 1U + 2U * n;
            } else if (h == 3U) {
                if (pos > bw - 1U)
                    return -3;
                p += bw - pos; /* the next block */
            } else if ((h & 3U) == TIR_X) {
                if (pos + 3U > bw - 1U)
                    return -4; /* no room for a jump at the end */
                done = 1;
            } else {
                if (pos + tir_len(h) > bw - 1U)
                    return -5; /* an operation straddles two blocks */
                p += tir_len(h);
            }
            if (!done && p >= segblk[nseg] * bw)
                return -6; /* a segment without an end */
        }
        if (s + 1 < nseg && segblk[s + 1] <= p / bw)
            return -7; /* the next segment does not start in a new block */
    }
    return 0;
}

#endif
