/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* A built tape (README.md; part of ../aie_runtime.c, "launch tapes"): the words the build recorded with the same
 * launch path on the board model (tapebuild.sh), printed as a tir_blob (../aie_tape_ir.h) by `aiehlc tape --emit
 * header`.
 *
 *   __Runtime_tape_load(dev, ctrl_col, blob)   the tape of the next id from the blob instead of a recording: its
 *                                              packets copied into the arena, every relocation resolved on this
 *                                              board, the DDR image laid out as __Runtime_tape_end lays it out.
 *                                              Call it where __Runtime_tape_begin .. _end would be (after the A78
 *                                              passes that bring the partition to the state of the recording).
 *   __Runtime_tape_check(id, blob)             recorded = built: tape @id (recorded) against the blob word for
 *                                              word, relocations resolved on this board; each difference is
 *                                              printed with its segment, word and register. Returns the number of
 *                                              differences (0: equal), < 0 when @id is no tape.
 *
 * The value a relocation resolves to: k / kh the address of the packet's copy in the tape's arena, s / sh the
 * answer scratch, nc / buf (n, offset) block n of __Runtime_alloc_uncached / __Runtime_alloc_buffer of this run
 * (in call order, __Runtime_alloc_log) + offset. */

/* the value relocation @r (4 words) gives word @k (1 or 2) of its operation in tape @t; 1 when it applies.
 * @op: the operation's first word, when loading: a buffer the recording's own pass allocated (the staging buffer
 * of a kernel load, that the end of a segment points the control spine's BD back at) does not exist on a host that
 * loads instead of recording; such a word of the spine's BD keeps what the register holds at the load (the run
 * time's last address for it). */
static int rt_tape_rel_value(const struct rt_tape *t, const uint32_t *r, uint32_t k, uint32_t built, uint32_t *v,
                             const uint32_t *op = NULL) {
    const uint32_t kind = r[1], arg = r[2], off = r[3];
    uint64_t a = 0, bytes = 0;
    if (op && kind >= TIR_REL_NC && kind <= TIR_REL_BUF &&
        (int)arg >= __Runtime_alloc_log((int)(kind - TIR_REL_NC), -1, &a, &bytes)) {
        const uint32_t reg = (*op & ~3U) - t->win;
        if (t->ctrl_col < 0 || (int)(reg >> 25) != t->ctrl_col || ((reg >> 20) & 31U) != 0U)
            return 0;
        u32 now = 0;
        (void)s_tape_real->Ops.Read32(t->io, reg, &now);
        *v = now;
        return 1;
    }
    if (kind <= TIR_REL_KH) {
        if ((int)arg >= t->nsnap)
            return 0;
        a = (uint64_t)(uintptr_t)t->snap[arg].p;
    } else if (kind <= TIR_REL_SH) {
        if (!t->resp)
            return 0;
        a = (uint64_t)(uintptr_t)t->resp;
    } else if (kind <= TIR_REL_BUF) {
        if (!__Runtime_alloc_log((int)(kind - TIR_REL_NC), (int)arg, &a, &bytes))
            return 0;
        a += off;
    } else
        return 0;
    const int high = kind == TIR_REL_KH || kind == TIR_REL_SH;
    if (k != (high ? 2U : 1U))
        return 0;
    *v = high ? (uint32_t)(a >> 32) & 0xFFFFU : kind >= TIR_REL_NC ? (uint32_t)a : ((uint32_t)a & ~3U) | (built & 3U);
    return 1;
}

/* the tables of a further pass (patches) and the passes of @b into @t */
static int rt_tape_load_passes(struct rt_tape *t, const tir_blob *b) {
    t->nkey = b->nkey;
    for (int k = 0; k < b->nkey; k++)
        t->keys[k] = b->keys[2 * k], t->kseg[k] = b->keys[2 * k + 1];
    t->nbase = b->nbase;
    if (b->nkey > 1 || b->npatch) {
        t->base_n = t->seg[b->nbase];
        t->pidx = (int32_t *)malloc((size_t)t->base_n * sizeof(int32_t) + 4U);
        if (!t->pidx)
            return 0;
        memset(t->pidx, 0xFF, (size_t)t->base_n * sizeof(int32_t));
    }
    if (b->npatch) {
        const uint32_t n = (uint32_t)b->npatch, st = 2U + (uint32_t)b->nkey;
        t->pp = (uint32_t *)malloc(n * sizeof(uint32_t)), t->pseg = (uint16_t *)malloc(n * sizeof(uint16_t));
        t->ppimg = (uint32_t *)malloc(n * sizeof(uint32_t));
        if (!t->pp || !t->pseg || !t->ppimg)
            return 0;
        for (int k = 0; k < b->nkey; k++)
            if (!(t->kv[k] = (uint32_t *)malloc(n * sizeof(uint32_t))))
                return 0;
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t *x = b->patch + i * st;
            if (x[0] >= t->base_n)
                return 0;
            t->pp[i] = x[0], t->pseg[i] = (uint16_t)x[1], t->pidx[x[0]] = (int32_t)i;
            for (int k = 0; k < b->nkey; k++)
                t->kv[k][i] = x[2 + k];
        }
        t->npp = t->pcap = n;
    }
    if (b->nalt > t->cap_alt)
        return 0;
    for (int i = 0; i < b->nalt; i++)
        t->alt[i].ki = (uint16_t)b->alt[3 * i], t->alt[i].seg = (uint16_t)b->alt[3 * i + 1],
        t->alt[i].alt = (uint16_t)b->alt[3 * i + 2];
    t->nalt = b->nalt;
    return 1;
}

int __Runtime_tape_load(XAie_DevInst *dev, int ctrl_col, const void *blob) {
    const tir_blob *b = (const tir_blob *)blob;
    if (!b || b->version != 1U || b->nseg < 1 || b->seg[b->nseg] != b->nw) {
        printf("[aie_runtime] tape load: not a built tape (version %u) -- FAIL\n", b ? (unsigned)b->version : 0U);
        return -1;
    }
    const int id = __Runtime_tape_begin(dev, ctrl_col);
    if (id < 0)
        return id;
    struct rt_tape *t = &s_tape[id];
    s_tape_rec = NULL; /* (nothing is recorded: the words are the build's) */
    const char *why = NULL;
    if (b->nseg > t->cap_segs || b->nkey > RT_TAPE_KEYS)
        why = "more segments or passes than the tape's room";
    else if ((uint32_t)b->win != t->win)
        why = "another partition window than the build's";
    else if (!(t->w = (uint32_t *)malloc(((size_t)b->nw + 3U) * sizeof(uint32_t))))
        why = "no memory";
    if (!why) {
        memcpy(t->w, b->w, (size_t)b->nw * sizeof(uint32_t));
        t->n = t->cap = b->nw, t->nseg = b->nseg;
        memcpy(t->seg, b->seg, ((size_t)b->nseg + 1U) * sizeof(uint32_t));
        for (int s = 0; s < b->nseg; s++)
            t->data[s][0] = b->segstat[3 * s], t->data[s][1] = b->segstat[3 * s + 1],
            t->pkt[s] = (uint32_t)b->segstat[3 * s + 2];
        t->ctrl_col = b->ctrl, t->runs = b->runs, t->opt = (unsigned)b->opt;
    }
    for (int p = 0; !why && p < b->npkt; p++) { /* the packets: copies in the arena, as the recorder makes them */
        uint8_t *c = (uint8_t *)rt_tape_arena(t, b->pkt_bytes[p]);
        struct rt_tape::rt_tape_snap *n =
            (struct rt_tape::rt_tape_snap *)realloc(t->snap, (size_t)(t->nsnap + 1) * sizeof(*n));
        if (!c || !n) {
            why = "no arena for a packet";
            break;
        }
        memcpy(c, b->pkt_words[p], b->pkt_bytes[p]);
        t->snap = n, t->snapcap = t->nsnap + 1;
        t->snap[t->nsnap].h = b->pkt_hash[p], t->snap[t->nsnap].bytes = b->pkt_bytes[p], t->snap[t->nsnap++].p = c;
        t->st[RT_TS_SNAP]++, t->st[RT_TS_SNAP_BYTES] += b->pkt_bytes[p];
    }
    if (!why && b->resp_bytes && !(t->resp = (uint8_t *)rt_tape_arena(t, b->resp_bytes)))
        why = "no arena for the answer scratch";
    if (!why)
        t->resp_bytes = b->resp_bytes;
    for (int i = 0; !why && i < b->nrel; i++) { /* the relocations, resolved on this board */
        const uint32_t *r = b->rel + 4 * i, k = r[1] == TIR_REL_KH || r[1] == TIR_REL_SH ? 2U : 1U;
        uint32_t v = 0;
        if (r[0] + k >= b->nw || !rt_tape_rel_value(t, r, k, b->w[r[0] + k], &v, b->w + r[0])) {
            printf("[aie_runtime] tape load: relocation %d (word %u, kind %u, %u + %u) has no value here\n", i,
                   (unsigned)r[0], (unsigned)r[1], (unsigned)r[2], (unsigned)r[3]);
            why = "a relocation without a value on this board";
            break;
        }
        t->w[r[0] + k] = v;
    }
    if (!why && !rt_tape_load_passes(t, b))
        why = "the passes of the tape";
    const int ns = why ? -2 : rt_tape_image(t);
    if (ns < 0) {
        printf("[aie_runtime] tape load: %s -- FAIL\n", why ? why : "no memory for the image");
        __Runtime_tape_free(id);
        return -2;
    }
    printf("[aie_runtime] tape load: tape %d from the build: %d segments, %u words, %d packets, %d relocations\n", id,
           b->nseg, (unsigned)b->nw, b->npkt, b->nrel);
    return id;
}

int __Runtime_tape_check(int id, const void *blob) {
    const tir_blob *b = (const tir_blob *)blob;
    if (id < 0 || id >= RT_TAPE_MAX || !s_tape[id].used || !b || b->version != 1U)
        return -1;
    const struct rt_tape *t = &s_tape[id];
    int nd = 0;
    char nm[64];
    auto bad = [&](int seg, uint32_t word, uint32_t op, uint32_t rv, uint32_t bv, const char *what) {
        if (nd++ < 8) {
            tir_name((t->w[op] & ~3U) - t->win, nm, sizeof nm);
            printf("[aie_runtime] TAPE CHECK tape %d segment %d word %u (operation at word %u, %s): recorded %08x, "
                   "built %08x%s\n",
                   id, seg, (unsigned)(word - t->seg[seg]), (unsigned)(op - t->seg[seg]), nm, (unsigned)rv,
                   (unsigned)bv, what);
        }
    };
    if (t->nseg != b->nseg || t->n != b->nw || t->nkey != b->nkey || t->nsnap != b->npkt) {
        printf("[aie_runtime] TAPE CHECK tape %d: recorded %d segments / %u words / %d passes / %d packets, built %d / "
               "%u / %d / %d -- FAIL\n",
               id, t->nseg, (unsigned)t->n, t->nkey, t->nsnap, b->nseg, (unsigned)b->nw, b->nkey, b->npkt);
        return 1 + (t->nseg != b->nseg) + (t->n != b->nw);
    }
    for (int p = 0; p < t->nsnap; p++)
        if (t->snap[p].bytes != b->pkt_bytes[p] || t->snap[p].h != b->pkt_hash[p]) {
            if (nd++ < 8)
                printf("[aie_runtime] TAPE CHECK tape %d packet %d: recorded %u B %016llx, built %u B %016llx\n", id, p,
                       (unsigned)t->snap[p].bytes, (unsigned long long)t->snap[p].h, (unsigned)b->pkt_bytes[p],
                       (unsigned long long)b->pkt_hash[p]);
        }
    int ri = 0, nrel = 0;
    for (int s = 0; s < t->nseg; s++) {
        if (t->seg[s] != b->seg[s] || t->seg[s + 1] != b->seg[s + 1]) {
            bad(s, t->seg[s], t->seg[s], t->seg[s + 1] - t->seg[s], b->seg[s + 1] - b->seg[s], " (segment length)");
            continue;
        }
        for (uint32_t i = t->seg[s]; i < t->seg[s + 1]; i += tir_len(t->w[i])) {
            if (t->w[i] != b->w[i]) {
                bad(s, i, i, t->w[i], b->w[i], " (the operation)");
                continue;
            }
            while (ri < b->nrel && b->rel[4 * ri] < i)
                ri++;
            for (uint32_t k = 1; k < tir_len(t->w[i]); k++) {
                uint32_t want = b->w[i + k];
                if (ri < b->nrel && b->rel[4 * ri] == i && rt_tape_rel_value(t, b->rel + 4 * ri, k, b->w[i + k], &want))
                    nrel++;
                if (t->w[i + k] != want)
                    bad(s, i + k, i, t->w[i + k], want, want != b->w[i + k] ? " (relocated on this board)" : "");
            }
        }
    }
    const uint32_t st = 2U + (uint32_t)b->nkey;
    if (t->npp != (uint32_t)b->npatch) {
        printf("[aie_runtime] TAPE CHECK tape %d: recorded %u per-pass words, built %d\n", id, (unsigned)t->npp,
               b->npatch);
        nd++;
    } else
        for (uint32_t i = 0; i < t->npp; i++) {
            int same = t->pp[i] == b->patch[i * st] && t->pseg[i] == b->patch[i * st + 1];
            for (int k = 0; same && k < t->nkey; k++)
                same = t->kv[k][i] == b->patch[i * st + 2 + k];
            if (!same && nd++ < 8)
                printf("[aie_runtime] TAPE CHECK tape %d: per-pass word %u (word %u) differs\n", id, (unsigned)i,
                       (unsigned)t->pp[i]);
        }
    if (t->nalt != b->nalt) {
        printf("[aie_runtime] TAPE CHECK tape %d: recorded %d segments kept whole, built %d\n", id, t->nalt, b->nalt);
        nd++;
    }
    if (nd)
        printf("[aie_runtime] TAPE CHECK tape %d: recorded != built, %d difference(s) -- FAIL\n", id, nd);
    else
        printf("[aie_runtime] TAPE CHECK tape %d: recorded = built: %d segments, %u words, %d packets, %d word(s) "
               "relocated on this board\n",
               id, t->nseg, (unsigned)t->n, t->nsnap, nrel);
    return nd;
}
