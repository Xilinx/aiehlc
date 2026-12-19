/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* The serving variant of a multi-instance ELF: part of ../multi_launcher.c (build define MI_SERVE=1), which it
 * needs the instance table, the clock, the lock and the watchdog of.
 *
 * After its three own passes (warm-up, two checked passes: the self-test) an instance does not run the compiled-in
 * images any more: it takes images from the slots of `nb_mailbox` (yolom_mailbox.h), which a host fills through
 * the netboot supervisor, runs one pass on what it took and gives the head tensors back in the slots. The
 * instance's program calls three hooks for it (multi_serve_hooks.py puts them into the host code of a column):
 *
 *   multi_serve_zero(bytes)       one read-only zero block for all instances instead of one per instance: the
 *                                 memory the mailbox takes (the image must stay below IMAGE_LIMIT)
 *   multi_serve_io(in, out, n, m) the image buffer of the program, its n head buffers, and the first member of a
 *                                 pass that writes into a head buffer
 *   multi_serve_pass()            before a serving pass: the number of images the pass runs (they are in the image
 *                                 buffer), 0 = the host asked for the end
 *   multi_serve_member(i)         member i of the pass starts
 *
 * The copies beside the passes. The image buffer is read by the first member only, and the head buffers are
 * written late in a pass, so both copies of a pass run beside the NEXT / the PREVIOUS pass: a few hundred bytes at
 * every DMA poll of the instance's core, which only waits there (sv_slice). The images of the next pass are
 * claimed and converted (uint8 RGB -> the engine's P8 layout) once the first member is done; the heads of the
 * previous pass go to their slots before the first head member starts. Only an instance without a running pass
 * does the copies at once. The instructions cost nothing measurable there; the DDR traffic of the copies (6 MB
 * per image) costs all instances together 2.7 % (README.md, "What serving costs"; yolom_hdr.debug switches the
 * copies off one by one to measure it).
 *
 * Claims. An instance looks for READY slots from its last claim on, round the table, and takes slots without
 * YOLOM_F_LOOP first: a request beside a board-side loop is not kept waiting by slots that are always READY.
 *
 * Memory. The mailbox is ordinary cacheable memory of the ELF: the supervisor's core and the instance cores see
 * each other's stores (one coherent cache hierarchy; the launcher's own shared state relies on it too), so the
 * slots need barriers, no cache maintenance. The image and head buffers are in the instance's uncached DDR zone.
 *
 * Build defines (multi.sh link serve): MI_SERVE_SLOTS, MI_SERVE_IN_BYTES / MI_SERVE_OUT_BYTES (bytes of an image
 * and of the heads of an image, checked against what the program registers), MI_SERVE_FILL_US (how long an
 * instance with fewer images than its batch waits for more, default 2000). */
#include "serve_copy.h"
#include "yolom_mailbox.h"

#if !defined(MI_SERVE_SLOTS) || !defined(MI_SERVE_IN_BYTES) || !defined(MI_SERVE_OUT_BYTES)
#error "MI_SERVE_SLOTS, MI_SERVE_IN_BYTES, MI_SERVE_OUT_BYTES: the slots of the serving mailbox (multi.sh link serve)"
#endif
#ifndef MI_SERVE_FILL_US
#define MI_SERVE_FILL_US 2000
#endif
#define SV_OUT_UNIT 640 /* bytes of head rows per DMA poll (uncached reads) */
#ifdef __aarch64__
#define SV_DSB() __asm__ volatile("dsb sy" ::: "memory")
#else /* the logic on the build machine (test/serve_sim.c) */
#define SV_DSB() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#endif
#define SV_MBOX_BYTES YOLOM_BYTES(MI_SERVE_SLOTS, MI_SERVE_IN_BYTES, MI_SERVE_OUT_BYTES)
_Static_assert(MI_SERVE_SLOTS >= 1 && SV_MBOX_BYTES <= YOLOM_MBOX_MAX, "the mailbox: at most 256 MiB");
uint8_t nb_mailbox[SV_MBOX_BYTES] __attribute__((aligned(4096)));

typedef struct {       /* a batch buffer of the program (as multi_serve_hooks.py writes it) */
    signed char *base; /* plane 0 of image 0 */
    long stride, planes, plane, pitch, h, w, c;
    double scale;
    long zp;
} multi_serve_buf;

typedef struct {
    int n, img; /* slots; images whose copy is complete */
    uint32_t slot[MI_BATCH];
} sv_set;
typedef struct {
    multi_serve_buf in, out[YOLOM_MAX_HEADS];
    int nout, first_out, registered;
    long out_off[YOLOM_MAX_HEADS],
        out_rows[YOLOM_MAX_HEADS]; /* of a head: offset in a slot's output, rows of all planes */
    volatile int serving;
    int in_free;          /* the image buffer may be written: no pass, or its first member is done */
    sv_set cur, nxt, old; /* the running pass; the next one (claimed, being converted); the previous one (heads) */
    long nxt_row, old_head, old_row;
    uint32_t old_pass_us, scan;
    XTime t_pass0, t_first_claim;
    unsigned long passes, images, partial, late_out, late_in;
    uint64_t busy_us;
    uint8_t dry[16384]; /* YOLOM_D_DRY: where the copies go instead */
} MI_ALIGN sv_inst;
static sv_inst g_sv[MI_N];
static volatile int g_sv_ready;
static volatile XTime g_sv_hb;
static void *g_sv_zero;
static unsigned long g_sv_zero_bytes;

static inline yolom_hdr *sv_hdr(void) { return (yolom_hdr *)(void *)nb_mailbox; }
static inline yolom_slot *sv_slot(uint32_t i) {
    return (yolom_slot *)(void *)(nb_mailbox + YOLOM_SLOT_TABLE_OFF + (size_t)i * YOLOM_SLOT_BYTES);
}
static inline uint64_t sv_us(XTime t) { return (uint64_t)us_since(t, g_start); }
static inline int sv_quit(void) { return __atomic_load_n(&sv_hdr()->quit, __ATOMIC_RELAXED) == YOLOM_QUIT; }
/* the host's measurement switches as they apply to instance k (yolom_mailbox.h YOLOM_D_*) */
static inline uint32_t sv_debug(int k) {
    const uint32_t d = __atomic_load_n(&sv_hdr()->debug, __ATOMIC_RELAXED);
    return (d >> 16) && !((d >> 16) >> k & 1U) ? 0 : d & 0xFFFFU;
}

/* the header's heartbeat: every 10 ms, by whichever instance comes first */
static void sv_heartbeat(void) {
    XTime last = g_sv_hb;
    const XTime t = now();
    if ((int64_t)(t - last) < (int64_t)(COUNTS_PER_SECOND / 100))
        return;
    if (__atomic_compare_exchange_n((XTime *)&g_sv_hb, &last, t, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        __atomic_add_fetch(&sv_hdr()->heartbeat, 1, __ATOMIC_RELAXED);
}

/* the header, once, when every running instance has reached its serving loop; the magic last */
static void sv_publish(void) {
    static volatile uint32_t once;
    for (int k = 0; k < MI_N; k++)
        if (g_i[k].alive && !g_sv[k].serving)
            return;
    if (__atomic_exchange_n(&once, 1U, __ATOMIC_ACQ_REL))
        return;
    const sv_inst *s = &g_sv[me_inst()];
    yolom_hdr *h = sv_hdr();
    h->version = YOLOM_VERSION, h->nslots = MI_SERVE_SLOTS, h->slot_table_off = YOLOM_SLOT_TABLE_OFF;
    h->in_off = YOLOM_IN_OFF(MI_SERVE_SLOTS), h->in_stride = MI_SERVE_IN_BYTES, h->in_format = YOLOM_IN_RGB8;
    h->in_h = (uint32_t)s->in.h, h->in_w = (uint32_t)s->in.w;
    h->out_off = YOLOM_OUT_OFF(MI_SERVE_SLOTS, MI_SERVE_IN_BYTES), h->out_stride = MI_SERVE_OUT_BYTES;
    h->out_format = YOLOM_OUT_P8;
    h->ninstances = 0, h->batch = MI_BATCH;
    for (int k = 0; k < MI_N; k++)
        h->ninstances += g_i[k].alive != 0;
    h->nheads = (uint32_t)s->nout;
    for (int j = 0; j < s->nout; j++) {
        const multi_serve_buf *b = &s->out[j];
        h->heads[j] = (yolom_head){(uint32_t)b->c,  (uint32_t)b->h, (uint32_t)b->w,
                                   (float)b->scale, (int32_t)b->zp, (uint32_t)(b->planes * b->h * b->w * 8)};
    }
    publish();
    __atomic_store_n(&h->magic, YOLOM_MAGIC, __ATOMIC_RELEASE);
    g_sv_ready = 1;
    publish();
    lk();
    printf("MULTI SERVE READY at %.1f ms: %u instance(s), batch %d, mailbox 0x%llx + %llu bytes, %d slots, image %u "
           "bytes at +%u, heads %u bytes at +%u\n",
           us_since(now(), g_start) / 1e3, (unsigned)h->ninstances, MI_BATCH, (unsigned long long)(uintptr_t)nb_mailbox,
           (unsigned long long)sizeof nb_mailbox, MI_SERVE_SLOTS, (unsigned)h->in_stride, (unsigned)h->in_off,
           (unsigned)h->out_stride, (unsigned)h->out_off);
    unlk();
}

/* READY slots -> the next pass of instance k, up to the batch; claims are atomic between the instance cores.
 * The scan goes round the table from the instance's last claim, and takes requests before the slots a host keeps
 * in a loop on the board: those are always READY and would keep a request waiting. */
static void sv_claim(sv_inst *s, int k) {
    const uint32_t loop = YOLOM_F_KEEP | YOLOM_F_LOOP;
    for (uint32_t looped = 0; looped < 2 && s->nxt.n < MI_BATCH; looped++)
        for (uint32_t i = 0, i0 = s->scan; i < MI_SERVE_SLOTS && s->nxt.n < MI_BATCH; i++) {
            const uint32_t idx = (i0 + i) % MI_SERVE_SLOTS;
            yolom_slot *sl = sv_slot(idx);
            uint32_t expect = YOLOM_READY;
            if (__atomic_load_n(&sl->state, __ATOMIC_RELAXED) != YOLOM_READY ||
                ((__atomic_load_n(&sl->flags, __ATOMIC_RELAXED) & loop) == loop) != looped ||
                !__atomic_compare_exchange_n(&sl->state, &expect, (uint32_t)YOLOM_RUNNING, 0, __ATOMIC_ACQ_REL,
                                             __ATOMIC_RELAXED))
                continue;
            const XTime t = now();
            sl->instance = (uint32_t)k, sl->error = 0, sl->t_claim_us = sv_us(t);
            if (!s->nxt.n)
                s->t_first_claim = t;
            s->nxt.slot[s->nxt.n++] = idx;
            s->scan = idx + 1;
        }
}

/* one image row of the next pass: the slot's RGB bytes -> the program's image buffer. 0: nothing left */
static int sv_pack_step(sv_inst *s, int k) {
    if (s->nxt.img >= s->nxt.n)
        return 0;
    if (sv_debug(k) & YOLOM_D_NO_IMAGE) { /* a measurement: the pass runs the images of an earlier one */
        s->nxt.img = s->nxt.n, s->nxt_row = 0;
        return 0;
    }
    const multi_serve_buf *b = &s->in;
    const uint8_t *src =
        nb_mailbox + YOLOM_IN_OFF(MI_SERVE_SLOTS) + (size_t)s->nxt.slot[s->nxt.img] * MI_SERVE_IN_BYTES;
    if (sv_debug(k) & YOLOM_D_DRY && b->w * 8 <= 8192)
        sv_pack_row(src, s->dry, (int)b->w);
    else
        sv_pack_row(src + s->nxt_row * b->w * 3,
                    (uint8_t *)b->base + (long)s->nxt.img * b->stride + (1 + s->nxt_row) * b->pitch + 8, (int)b->w);
    if (++s->nxt_row == b->h)
        s->nxt_row = 0, s->nxt.img++;
    return 1;
}

/* a slot's answer is complete: DONE, or READY again for a slot the host keeps in a loop */
static void sv_done(sv_inst *s, int k, uint32_t idx) {
    yolom_slot *sl = sv_slot(idx);
    const uint32_t loop = YOLOM_F_KEEP | YOLOM_F_LOOP;
    sl->instance = (uint32_t)k, sl->pass_us = s->old_pass_us, sl->pass_images = (uint32_t)s->old.n;
    sl->t_done_us = sv_us(now());
    __atomic_add_fetch(&sv_hdr()->images_done, 1, __ATOMIC_RELAXED);
    s->images++;
    publish();
    __atomic_store_n(&sl->state,
                     (__atomic_load_n(&sl->flags, __ATOMIC_RELAXED) & loop) == loop && !sv_quit() ? YOLOM_READY
                                                                                                  : YOLOM_DONE,
                     __ATOMIC_RELEASE);
}

/* up to SV_OUT_UNIT bytes of head rows of the previous pass: the program's head buffers -> the slot. 0: nothing left */
static int sv_out_step(sv_inst *s, int k) {
    if (s->old.img >= s->old.n)
        return 0;
    const multi_serve_buf *b = &s->out[s->old_head];
    const uint32_t idx = s->old.slot[s->old.img];
    long n = SV_OUT_UNIT / (b->w * 8);
    n = n < 1 ? 1 : n;
    if (n > s->out_rows[s->old_head] - s->old_row)
        n = s->out_rows[s->old_head] - s->old_row;
    const uint32_t dbg = sv_debug(k);
    if (dbg & YOLOM_D_NO_HEADS) { /* a measurement: the slots of the pass are done without their heads */
        s->old_head = s->nout - 1, s->old_row = s->out_rows[s->old_head];
    } else if (dbg & YOLOM_D_DRY && n * b->w * 8 <= 8192) {
        memcpy(s->dry + 8192, s->dry, (size_t)(n * b->w * 8));
        s->old_row += n;
    } else {
        sv_head_rows((const int8_t *)b->base + (long)s->old.img * b->stride, b->plane, b->pitch, b->h, b->w, s->old_row,
                     n,
                     nb_mailbox + YOLOM_OUT_OFF(MI_SERVE_SLOTS, MI_SERVE_IN_BYTES) + (size_t)idx * MI_SERVE_OUT_BYTES +
                         s->out_off[s->old_head],
                     !(dbg & YOLOM_D_PLAIN));
        s->old_row += n;
    }
    if (s->old_row < s->out_rows[s->old_head])
        return 1;
    s->old_row = 0;
    if (++s->old_head < s->nout)
        return 1;
    s->old_head = 0;
    sv_done(s, k, idx);
    s->old.img++;
    return 1;
}

/* at a DMA poll of instance k inside a serving pass: a little of the copies, and a look at the slots */
static inline void sv_slice(int k) {
    sv_inst *s = &g_sv[k];
    if (!s->cur.n)
        return;
    if ((g_hot[k].polls & 0xFFU) == 0)
        sv_heartbeat();
    if (sv_debug(k) & YOLOM_D_SYNC) /* a measurement: nothing beside the pass */
        return;
    if (sv_out_step(s, k) || !s->in_free || sv_pack_step(s, k))
        return;
    if ((g_hot[k].polls & 0x3FU) == 0 && s->nxt.n < MI_BATCH && !sv_quit())
        sv_claim(s, k);
}

/* the timed window of a serving pass of instance k is over: its slots wait for their heads */
static void sv_pass_end(int k) {
    sv_inst *s = &g_sv[k];
    if (!s->cur.n)
        return;
    const XTime t = now();
    for (; sv_out_step(s, k); s->late_out++)
        ;
    s->old = s->cur, s->old.img = 0, s->old_head = 0, s->old_row = 0;
    s->old_pass_us = (uint32_t)us_since(t, s->t_pass0);
    s->cur.n = 0;
    s->passes++, s->busy_us += s->old_pass_us, s->partial += s->old.n < MI_BATCH;
    __atomic_add_fetch(&sv_hdr()->passes_done, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&sv_hdr()->busy_us, s->old_pass_us, __ATOMIC_RELAXED);
}

/* instance k ends (the host's QUIT: nothing left; a failure: its slots must not stay RUNNING) */
static void sv_inst_end(int k) {
    sv_inst *s = &g_sv[k];
    const sv_set *set[3] = {&s->cur, &s->old, &s->nxt};
    for (int j = 0; j < 3; j++)
        for (int i = j == 1 ? set[j]->img : 0; i < set[j]->n; i++) {
            yolom_slot *sl = sv_slot(set[j]->slot[i]);
            sl->error = j == 0 ? YOLOM_E_PASS : YOLOM_E_INTERNAL;
            publish();
            /* an image that was only claimed goes back to the other instances */
            __atomic_store_n(&sl->state, j == 2 ? YOLOM_READY : YOLOM_ERROR, __ATOMIC_RELEASE);
        }
    s->cur.n = s->old.n = s->nxt.n = 0;
    s->serving = 0;
    publish();
}

/* ---- the hooks of the instances' program ---- */

void *multi_serve_zero(unsigned long bytes) {
    lk();
    if (!g_sv_zero) {
        g_sv_zero = malloc(bytes);
        if (g_sv_zero)
            memset(g_sv_zero, 0, bytes), g_sv_zero_bytes = bytes;
    }
    void *p = bytes <= g_sv_zero_bytes ? g_sv_zero : NULL;
    unlk();
    return p;
}

void multi_serve_io(const multi_serve_buf *in, const multi_serve_buf *out, int nout, int first_out) {
    const int k = me_inst();
    if (k < 0)
        return;
    sv_inst *s = &g_sv[k];
    long off = 0;
    int ok = nout >= 1 && nout <= YOLOM_MAX_HEADS && in->planes == 1 && in->h * in->w * 3 == MI_SERVE_IN_BYTES &&
             in->zp == -128 && in->scale > 0.99 / 255 && in->scale < 1.01 / 255;
    s->in = *in, s->nout = nout, s->first_out = first_out;
    for (int j = 0; ok && j < nout; j++) {
        s->out[j] = out[j], s->out_off[j] = off, s->out_rows[j] = out[j].planes * out[j].h;
        off += out[j].planes * out[j].h * out[j].w * 8;
    }
    if (!ok || off != MI_SERVE_OUT_BYTES) {
        lk();
        printf("MULTI SERVE FAIL inst %d: the program's image (%ld x %ld) / %d heads of %ld bytes are not what the "
               "mailbox was built for (%d / %d bytes)\n",
               k, in->h, in->w, nout, off, MI_SERVE_IN_BYTES, MI_SERVE_OUT_BYTES);
        unlk();
        inst_done(k, -5000);
    }
    s->registered = 1;
}

void multi_serve_member(int member) {
    const int k = me_inst();
    if (k < 0 || !g_sv[k].cur.n)
        return;
    sv_inst *s = &g_sv[k];
    if (member == 1) /* the image buffer has been read */
        s->in_free = 1;
    if (member == s->first_out) /* the heads of the previous pass are overwritten from here on */
        for (; sv_out_step(s, k); s->late_out++)
            ;
}

int multi_serve_pass(void) {
    const int k = me_inst();
    if (k < 0 || !g_sv[k].registered)
        return 0;
    sv_inst *s = &g_sv[k];
    s->serving = 1, s->in_free = 1;
    publish();
    for (unsigned spin = 0;; spin++) {
        if ((spin & 0xFFU) == 0) {
            waiting(k); /* does not return when the run is aborted (inst_done) */
            if (!g_sv_ready)
                sv_publish();
            sv_heartbeat();
        }
        const int quit = sv_quit();
        if (g_sv_ready && !quit && s->nxt.n < MI_BATCH)
            sv_claim(s, k);
        if (s->nxt.n) {
            if (s->nxt.n >= MI_BATCH || quit || us_since(now(), s->t_first_claim) >= MI_SERVE_FILL_US)
                break;
            if (!sv_pack_step(s, k)) /* waiting for more images: the copies meanwhile */
                sv_out_step(s, k);
        } else if (!sv_out_step(s, k)) {
            if (quit)
                return 0;
            for (volatile int d = 0; d < 64; d++)
                ;
        }
    }
    for (; sv_pack_step(s, k); s->late_in++)
        ;
    if (sv_debug(k) & YOLOM_D_SYNC) /* a measurement: the heads of the last pass before the next one starts */
        while (sv_out_step(s, k))
            ;
    SV_DSB(); /* the images are in DDR before the first member's DMA reads them */
    s->cur = s->nxt, s->nxt.n = s->nxt.img = 0, s->nxt_row = 0, s->in_free = 0;
    g_hot[k].progress = s->t_pass0 = now();
    return s->cur.n;
}

static void sv_report(void) {
    const yolom_hdr *h = sv_hdr();
    for (int k = 0; k < MI_N; k++) {
        const sv_inst *s = &g_sv[k];
        if (!((MI_RUN >> k) & 1))
            continue;
        printf("MULTI SERVE inst %d: %lu passes (%lu with fewer than %d images), %lu images, %.1f us per image inside "
               "the passes, copy rows done outside the polls: %lu head, %lu image\n",
               k, s->passes, s->partial, MI_BATCH, s->images, s->images ? (double)s->busy_us / (double)s->images : 0.0,
               s->late_out, s->late_in);
    }
    printf("MULTI SERVE total: %llu images, %llu passes, %llu us inside passes\n", (unsigned long long)h->images_done,
           (unsigned long long)h->passes_done, (unsigned long long)h->busy_us);
}
