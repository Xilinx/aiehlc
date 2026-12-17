// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
//
// magika file-scan demo: the board main() for a per-scan list of files.
//
// build_scan.sh appends this file to a copy of ../magika_conv_hp.cc whose own main() is renamed (the AIE kernel, the
// NEON prefix / pack, the tail, the 7-A78 pipeline helpers are reused unchanged). The scan's files are NOT in this
// build: they come from a small per-scan object (magika_scan.py writes scan.cc and links it with the prebuilt
// objects), which defines
//   mks_n           number of files (each needs the model; tiny / empty files are labelled on the host)
//   mks_reps        steady-state mode: batches of the same files to time after the scan pass (0 = none)
//   mks_feat[n*2048] the 2048 byte ids of each file (magika's features: first / last 1024 bytes, pad 256)
// Console lines (parsed by magika_scan.py):
//   MKS FILE <i> <label index> <score>    one per scanned file (top-1 of the 214 labels, softmax score)
//   MKS SCAN / MKS STEADY / MKS CHECK / MKS INIT ...   timing and the ARM bit-exact check
#include <stdarg.h>
extern "C" {
extern const int mks_n __attribute__((weak));
extern const int mks_reps __attribute__((weak));
extern const uint16_t mks_feat[] __attribute__((weak));
}
#ifndef MKS_CHECK
#define MKS_CHECK 64 // check the first file of each batch (up to this many batches) against the ARM int8 reference
#endif
static int mks_N, mks_rec;  // files; record results of global file indices < mks_rec
static const uint16_t *mks_F; // the files' 2048 byte ids each: mks_feat (one-shot ELF) or the decoded mailbox inbox
static int16_t *mks_lab;    // [mks_N]
static float *mks_sco;      // [mks_N]
static int16_t *mks_lab2;   // steady pass: label of the first time each file was seen
static long mks_same, mks_diff; // steady pass: labels equal / different from the scan pass
static int32_t mks_chk[MKS_CHECK][2 * MKH_NOUT];
static struct {
    volatile int next __attribute__((aligned(64)));
    int npack, ntail, ncores;
    int pack_buf, pack_base, tail_buf, tail_base;
} g_s;
static struct {
    unsigned long long t __attribute__((aligned(64))); // XTime ticks this core spent in host items
} mks_busy[MK_HOST_CORES];
static void mks_item_(int i, int core);
static void mks_item(int i, int core) {
    XTime a, b;
    XTime_GetTime(&a);
    mks_item_(i, core);
    XTime_GetTime(&b);
    mks_busy[core].t += b - a;
}
static void mks_item_(int i, int core) {
    struct mk_scratch *sc = &g_sc[core];
    if (i < g_s.npack) {
        const int g = g_s.pack_base + i;
        mk_hp_prefix(mks_F + (size_t)(g % mks_N) * 2048, sc->xq, sc);
        mk_hp_pack(sc->xq, g_X[g_s.pack_buf] + (size_t)i * 32 * MH_RB);
    } else {
        const int j = i - g_s.npack, g = g_s.tail_base + j;
        mh_combine(g_Yh[g_s.tail_buf], j, sc->mm);
        float score;
        const int lab = mk_tail_fast_sc(sc->mm, &score, sc->th, sc->lg);
        if (g < mks_rec) {
            mks_lab[g] = (int16_t)lab;
            mks_sco[g] = score;
            if (g % MH_NB == 0 && g / MH_NB < MKS_CHECK) // the first file of each batch
                memcpy(mks_chk[g / MH_NB], sc->mm, sizeof(mks_chk[g / MH_NB]));
        } else if (mks_rec == 0) { // steady pass: compare with the scan pass
            if (mks_lab[g % mks_N] == lab)
                __atomic_fetch_add(&mks_same, 1, __ATOMIC_RELAXED);
            else
                __atomic_fetch_add(&mks_diff, 1, __ATOMIC_RELAXED);
        }
    }
}
static int mks_grab(int core) {
    const int i = __atomic_fetch_add(&g_s.next, 1, __ATOMIC_RELAXED);
    if (i >= g_s.npack + g_s.ntail)
        return 0;
    mks_item(i, core);
    return 1;
}
static void mks_worker(void *ctx, int part, int nparts) {
    (void)ctx, (void)nparts;
    if (part >= g_s.ncores)
        return;
    while (mks_grab(part)) {
    }
}
static void mks_begin(int npack, int pack_buf, int pack_base, int ntail, int tail_buf, int tail_base) {
    g_s.npack = npack, g_s.pack_buf = pack_buf, g_s.pack_base = pack_base;
    g_s.ntail = ntail, g_s.tail_buf = tail_buf, g_s.tail_base = tail_base;
    __atomic_store_n(&g_s.next, 0, __ATOMIC_RELEASE);
    mk_smp_start(mks_worker, 0);
}
static void mks_end(void) {
    while (mks_grab(0)) {
    }
    mk_smp_wait();
}
// The launching core takes host items while its launch runs. With a hook set, the runtime's wait_event polls the
// Core_Done of every core of the mesh between hook calls (~16 us a poll on 4 x 8, ~64 us on 4 x 32): one item per
// call left the launching core mostly polling, and the last poll found the cores done late. So: take items until
// the launch is about to end (the previous launch's length minus one item), then return 1 -- the hook is off and
// the rest of the wait is wait_io's one-register output poll.
#ifndef MKS_ITEM_MS
#define MKS_ITEM_MS 0.12 // one item (a file's prefix or tail) on an A78, with margin
#endif
static double g_launch_last_ms; // the previous launch's length (0: none yet)
static int mks_wait_hook(void *) {
    XTime now;
    XTime_GetTime(&now);
    if (mk_ms(g_launch_t0, now) < 0.2)
        return 0;
    do {
        if (!mks_grab(0))
            return 1; // nothing left: the wait polls alone
        XTime_GetTime(&now);
    } while (g_launch_last_ms > 0 && mk_ms(g_launch_t0, now) + MKS_ITEM_MS < g_launch_last_ms);
    return g_launch_last_ms > 0; // (first launch: one item per call, its length is not known yet)
}
struct mks_times {
    double wall_ms, aie_ms, launch_ms, sync_ms;
    long files;
    double a78_ms; // host item time summed over the A78 cores
};
// B batches of MH_NB files (global file g = k * MH_NB + slot, features of file g % mks_N): batch k's launches run
// while all host cores prefix + pack batch k+1 and run batch k-1's tail (the pipeline of magika_conv_hp.cc's E2E)
static struct mks_times mks_pipeline(int B) {
    struct mks_times t = {0, 0, 0, 0, (long)B * MH_NB, 0};
    for (int c = 0; c < MK_HOST_CORES; c++)
        mks_busy[c].t = 0;
    XTime T0, T1;
    XTime_GetTime(&T0);
    mks_begin(MH_NB, 0, 0, 0, 0, 0);
    mks_end();
    for (int k = 0; k < B; k++) {
        mks_begin(k + 1 < B ? MH_NB : 0, (k + 1) & 1, (k + 1) * MH_NB, k > 0 ? MH_NB : 0, (k - 1) & 1,
                  (k - 1) * MH_NB);
        for (int L = 0; L < MH_NL; L++) {
            __Runtime_set_wait_hook(mks_wait_hook, 0);
            XTime a, b;
            XTime_GetTime(&a);
            g_launch_t0 = a;
            magika_launch(g_X[k & 1], g_W + (size_t)L * MK_MC * MH_WS, g_Yh[k & 1][L]);
            XTime_GetTime(&b);
            __Runtime_set_wait_hook(0, 0);
            g_launch_last_ms = mk_ms(a, b);
            t.launch_ms += mk_ms(a, b);
            t.aie_ms += mh_aie_cycles(g_Yh[k & 1][L]) / 1.0e6;
        }
        XTime a, b;
        XTime_GetTime(&a);
        mks_end();
        XTime_GetTime(&b);
        t.sync_ms += mk_ms(a, b);
    }
    mks_begin(0, 0, 0, MH_NB, (B - 1) & 1, (B - 1) * MH_NB);
    mks_end();
    XTime_GetTime(&T1);
    t.wall_ms = mk_ms(T0, T1);
    for (int c = 0; c < MK_HOST_CORES; c++)
        t.a78_ms += 1000.0 * mks_busy[c].t / COUNTS_PER_SECOND;
    return t;
}
// console + (resident) the mailbox text area: every MKS summary line goes through here
static char *mks_txt;
static size_t mks_txt_cap, mks_txt_len;
static int mks_quiet; // resident: summary lines only into the mailbox (the UART is slow), one short console line
static void mks_emit(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void mks_emit(const char *fmt, ...) {
    char line[640];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (!mks_quiet)
        fputs(line, stdout);
    if (mks_txt) {
        const size_t n = strlen(line);
        if (mks_txt_len + n + 1 < mks_txt_cap) {
            memcpy(mks_txt + mks_txt_len, line, n + 1);
            mks_txt_len += n;
        }
    }
}
static void mks_print(const char *tag, const struct mks_times *t, int nreal) {
    const double mac_file = 508.0 * 512.0 * 1280.0, peak = MK_MR * MK_MC * 512.0 * 1.0e9;
    const double n = (double)t->files;
    const double wr_b = 32.0 * MH_RB, rd_b = (double)MH_NL * 32.0 * MH_RB, y_b = (double)MH_NL * MK_MC * MH_OB,
                 w_b = (double)MH_NL * MK_MC * MH_WS / MH_NB;
    mks_emit("MKS %s mesh=%dx%d files=%d slots=%ld batches=%ld launches=%ld wall_ms=%.3f files_per_s=%.1f "
           "aie_ms_per_file=%.5f launch_ms_per_file=%.5f launch_overhead_ms_per_file=%.5f host_not_hidden_ms_per_file="
           "%.5f a78_core_ms_per_file=%.5f aie_pct_mesh_peak=%.2f ddr_bytes_per_file=%.0f ddr_gbs=%.2f host_cores=%d\n",
           tag, MK_MR, MK_MC, nreal, t->files, t->files / MH_NB, t->files / MH_NB * MH_NL, t->wall_ms,
           nreal / (t->wall_ms * 1e-3), t->aie_ms / n, t->launch_ms / n, (t->launch_ms - t->aie_ms) / n,
           t->sync_ms / n, t->a78_ms / n, 100.0 * mac_file / (t->aie_ms / n * 1e-3) / peak, wr_b + rd_b + y_b + w_b,
           (wr_b + rd_b + y_b + w_b) * (n / (t->wall_ms * 1e-3)) * 1e-9, g_s.ncores);
}

// ---- bit-exact check: the first file of each batch, AIE max/min vs the ARM int8 reference conv on the same
// host-prefix activations; the files are spread over the host cores (~50 ms each on one A78) ----
static struct {
    volatile int next __attribute__((aligned(64)));
    int n, ok;
    long bad;
} g_c;
static void mks_check_one(int core) {
    static int32_t ref[MK_HOST_CORES][2 * MKH_NOUT];
    for (;;) {
        const int k = __atomic_fetch_add(&g_c.next, 1, __ATOMIC_RELAXED);
        if (k >= g_c.n)
            return;
        mk_hp_prefix(mks_F + (size_t)k * MH_NB * 2048, g_sc[core].xq, &g_sc[core]);
        mk_ref_maxmin(g_sc[core].xq, mkd_wq, ref[core]);
        int b = 0;
        for (int v = 0; v < 2 * MKH_NOUT; v++)
            b += mks_chk[k][v] != ref[core][v];
        __atomic_fetch_add(&g_c.ok, b == 0, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_c.bad, (long)b, __ATOMIC_RELAXED);
    }
}
static void mks_check_worker(void *ctx, int part, int nparts) {
    (void)ctx, (void)nparts;
    if (part < g_s.ncores)
        mks_check_one(part);
}
static void mks_check(void) {
    const int K = (mks_N + MH_NB - 1) / MH_NB;
    g_c.n = K < MKS_CHECK ? K : MKS_CHECK, g_c.ok = 0, g_c.bad = 0;
    __atomic_store_n(&g_c.next, 0, __ATOMIC_RELEASE);
    XTime a, b;
    XTime_GetTime(&a);
    mk_smp_start(mks_check_worker, 0);
    mks_check_one(0);
    mk_smp_wait();
    XTime_GetTime(&b);
    mks_emit("MKS CHECK bit-exact files %d/%d (%ld differing max/min values) AIE vs ARM int8 reference (first file of "
             "each batch, %.1f ms on %d cores)\n",
             g_c.ok, g_c.n, g_c.bad, mk_ms(a, b), g_s.ncores);
}

// one request: the scan pass over mks_N files of mks_F, the check, optionally reps steady batches
static void mks_request(int reps, int print_files) {
    XTime T0, T1;
    XTime_GetTime(&T0);
    const int K = (mks_N + MH_NB - 1) / MH_NB;
    mks_rec = mks_N;
    const struct mks_times ts = mks_pipeline(K);
    if (print_files)
        for (int i = 0; i < mks_N; i++)
            printf("MKS FILE %d %d %.6f\n", i, mks_lab[i], mks_sco[i]);
    mks_print("SCAN", &ts, mks_N);
    mks_check();
    if (reps > 0) {
        mks_rec = 0, mks_same = 0, mks_diff = 0;
        const struct mks_times tt = mks_pipeline(reps);
        mks_print("STEADY", &tt, (int)tt.files);
        mks_emit("MKS STEADYLABELS same=%ld diff=%ld (labels of the repeated files vs the scan pass)\n", mks_same,
                 mks_diff);
    }
    XTime_GetTime(&T1);
    mks_emit("MKS BOARD total_ms=%.3f\n", mk_ms(T0, T1));
}

// ---- resident service: the host writes files into nb_mailbox through the netboot supervisor (MEM_WRITE), bumps
// req_seq; this loop runs the request and answers through the same mailbox (MEM_READ). Layout: magika_scan.py ----
#ifndef MKS_NMAX
#define MKS_NMAX 8192 // files per request
#endif
#ifndef MKS_IDLE_S
#define MKS_IDLE_S 900 // no request for this long (the host client releases at 600 s): return from main (the app core parks, the board is free)
#endif
#define MKS_MBOX_MAGIC 0x31584f424d534b4dULL // "MKSMBOX1"
struct mks_mbox {
    // host -> app: one cache line, written last (req_seq is the doorbell)
    volatile uint32_t req_seq, req_cmd, req_n, req_reps; // cmd 1 scan, 2 exit, 3 ping
    uint32_t req_pad[12];
    // app -> host
    volatile uint64_t magic;
    volatile uint32_t ack_seq, status, n_done, mesh_r, mesh_c, nmax, idle_s, served;
    uint32_t out_pad[6];
    char text[4096 - 128];
    struct {
        int16_t lab, pad;
        float score;
    } res[MKS_NMAX];
    uint8_t in[MKS_NMAX][2052]; // 2048 bytes (first / last 1024 after stripping) + uint16 nbeg, nend (real bytes)
};
extern "C" {
struct mks_mbox nb_mailbox __attribute__((aligned(4096)));
extern const int mks_resident __attribute__((weak));
}
static uint16_t mks_dec[MKS_NMAX][2048] __attribute__((aligned(64)));
static void mks_flush_out(void) { Xil_DCacheFlushRange((INTPTR)&nb_mailbox.magic, 4096 - 64); }
static int mks_serve(void) {
    struct mks_mbox *m = &nb_mailbox;
    mks_lab = (int16_t *)malloc(sizeof(int16_t) * MKS_NMAX);
    mks_sco = (float *)malloc(sizeof(float) * MKS_NMAX);
    mks_txt = m->text, mks_txt_cap = sizeof(m->text);
    m->mesh_r = MK_MR, m->mesh_c = MK_MC, m->nmax = MKS_NMAX, m->idle_s = MKS_IDLE_S, m->ack_seq = 0, m->served = 0;
    m->magic = MKS_MBOX_MAGIC;
    mks_flush_out();
    printf("MKS RESIDENT READY mesh=%dx%d mailbox=0x%llx bytes=%llu nmax=%d idle_s=%d\n", MK_MR, MK_MC,
           (unsigned long long)(uintptr_t)m, (unsigned long long)sizeof(*m), MKS_NMAX, MKS_IDLE_S);
    uint32_t last = 0;
    XTime idle0;
    XTime_GetTime(&idle0);
    for (;;) {
        Xil_DCacheInvalidateRange((INTPTR)m, 64);
        const uint32_t seq = m->req_seq;
        if (seq == last) {
            XTime now;
            XTime_GetTime(&now);
            if (mk_ms(idle0, now) > MKS_IDLE_S * 1000.0) {
                printf("MKS RESIDENT EXIT idle %d s, %u requests served\n", MKS_IDLE_S, m->served);
                break;
            }
            for (volatile int d = 0; d < 2000; d++) {
            }
            continue;
        }
        last = seq;
        const uint32_t cmd = m->req_cmd;
        mks_txt_len = 0;
        m->text[0] = 0;
        if (cmd == 2) {
            m->status = 0;
            m->ack_seq = seq;
            mks_flush_out();
            printf("MKS RESIDENT EXIT on request, %u requests served\n", m->served);
            break;
        }
        if (cmd == 1) {
            const int n = (int)m->req_n;
            if (n <= 0 || n > MKS_NMAX) {
                mks_emit("MKS ERROR request of %d files (1 .. %d)\n", n, MKS_NMAX);
                m->status = 1;
            } else {
                XTime a, b;
                XTime_GetTime(&a);
                Xil_DCacheInvalidateRange((INTPTR)m->in, (INTPTR)((size_t)n * 2052));
                for (int i = 0; i < n; i++) { // bytes + real-byte counts -> magika's 2048 ids (pad 256)
                    const uint8_t *src = m->in[i];
                    const int nbeg = src[2048] | src[2049] << 8, nend = src[2050] | src[2051] << 8;
                    uint16_t *d = mks_dec[i];
                    for (int j = 0; j < 1024; j++)
                        d[j] = j < nbeg ? src[j] : 256;
                    for (int j = 0; j < 1024; j++)
                        d[1024 + j] = j < 1024 - nend ? 256 : src[1024 + j];
                }
                XTime_GetTime(&b);
                mks_N = n, mks_F = &mks_dec[0][0];
                mks_emit("MKS DECODE files=%d ms=%.3f\n", n, mk_ms(a, b));
                mks_request((int)m->req_reps, 0);
                for (int i = 0; i < n; i++)
                    m->res[i].lab = mks_lab[i], m->res[i].pad = 0, m->res[i].score = mks_sco[i];
                Xil_DCacheFlushRange((INTPTR)m->res, (INTPTR)((size_t)n * sizeof(m->res[0])));
                m->n_done = n;
                m->status = 0;
            }
        } else if (cmd == 3) {
            mks_emit("MKS PONG\n");
            m->status = 0;
        }
        m->served++;
        mks_flush_out(); // text, results, status before the ack becomes visible
        __asm__ volatile("dsb sy" ::: "memory");
        m->ack_seq = seq;
        mks_flush_out();
        printf("MKS R seq=%u cmd=%u n=%u\n", seq, cmd, m->req_n);
        XTime_GetTime(&idle0);
    }
    return 0;
}

int main() {
    XTime T0, T1;
    XTime_GetTime(&T0);
    const int resident = &mks_resident && mks_resident;
    mks_N = &mks_n ? mks_n : 0;
    const int reps = &mks_reps ? mks_reps : 0;
    if (resident)
        printf("=== magika file scan, RESIDENT: mesh %dx%d (%d files per batch, %d launches each) ===\n", MK_MR,
               MK_MC, MH_NB, MH_NL);
    else
        printf("=== magika file scan: %d files, mesh %dx%d (%d files per batch, %d launches each), steady batches %d "
               "===\n",
               mks_N, MK_MR, MK_MC, MH_NB, MH_NL, reps);
    if (!resident && (mks_N <= 0 || !&mks_feat[0])) {
        printf("MKS ERROR no files in this ELF (link a scan object)\n");
        printf("MKS DONE\n");
        return 0;
    }
    const int workers = qw_smp_init(MK_HOST_CORES - 1);
    g_s.ncores = workers + 1;
    // MH_NL launches x MK_MC columns of slabs: when MK_MC does not divide the slabs (2x12) the last launch's spare
    // columns get zero slabs (skipped by mh_combine), as in magika_conv_hp.cc's main
    g_W = (int8_t *)__Runtime_alloc_uncached((size_t)MH_NL * MK_MC * MH_WS);
    memset(g_W, 0, (size_t)MH_NL * MK_MC * MH_WS);
    for (int b = 0; b < 2; b++) {
        g_X[b] = (int8_t *)__Runtime_alloc_uncached(MH_XBYTES);
        for (int L = 0; L < MH_NL; L++)
            g_Yh[b][L] = (int8_t *)__Runtime_alloc_uncached(MH_YBYTES);
    }
    static int8_t slab[MH_WS];
    for (int S = 0; S < MH_NS; S++) {
        mk_pack_slab(mkd_wq, S, MH_SC, slab);
        memcpy(g_W + (size_t)S * MH_WS, slab, MH_WS);
    }
    mk_tail_init(MKD_SX);
    mk_hp_init();
    XTime_GetTime(&T1);
    printf("MKS INIT host_cores=%d init_ms=%.3f (weights packed, tail tables)\n", workers + 1, mk_ms(T0, T1));
#ifdef MK_DEBUGLOG // bring-up of a new board: the runtime's full DMA / lock snapshot on a wait_io timeout
    {
        extern int g_runtime_debug_level;
        g_runtime_debug_level |= 1 << 9; // AIE_DEBUG_LOG
    }
#endif
    if (resident) {
        mks_quiet = 1;
        return mks_serve();
    }
    mks_lab = (int16_t *)malloc(sizeof(int16_t) * mks_N);
    mks_sco = (float *)malloc(sizeof(float) * mks_N);
    mks_F = mks_feat;
    mks_request(reps, 1);
    printf("MKS DONE\n");
    return 0;
}
