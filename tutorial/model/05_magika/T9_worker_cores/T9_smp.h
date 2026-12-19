// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
// T9: the host side on every A78 core, overlapped with the launches.
//   batch k runs on the AIE while the A78 cores prefix and pack batch k + 1 and run the tail of batch k - 1
// The work of a batch is two lists; every core takes the next item of a list until none is left:
//   pack items  prefix + pack of one file of the next batch, straight into its launch buffer   (about 0.2 ms each)
//   tail items  the tail of one file of the previous batch                                      (about 0.05 ms each)
// The 6 worker cores take pack items first, then tail items. The launching core does none of this work while a
// launch runs: measured on the 4x4 mesh, a launch took 1.75 ms when it helped and 1.64 ms when it only waited,
// and the launches are what limits the files per second. It helps between launches (mk_work_end).
#ifndef MK_S10_SMP_H
#define MK_S10_SMP_H
#include "T9_worker_cores.h" // worker cores: qw_smp_init, mk_smp_start, mk_smp_wait
#ifndef MK_HOST_CORES
#define MK_HOST_CORES 7 // the launching core + 6 workers
#endif

static int8_t *mk_Xb[2], *mk_Yb[2][MK_NL]; // two sets of launch buffers: one being filled, one on the AIE
static struct mk_core {
    struct mk_scratch sc;
    int8_t xq[MK_XQ];
    int32_t mm[MK_MM];
} mk_core[MK_HOST_CORES];
// the prefix and the pack every core runs; a later section replaces them
#ifndef MK_PREFIX_MT
#define MK_PREFIX_MT(feat, xq, core) mk_prefix_sc(feat, xq, &mk_core[core].sc)
#define MK_PACK(xq, dst) mk_pack_x(xq, dst)
#endif
static struct {
    volatile int next_pack __attribute__((aligned(64)));
    volatile int next_tail __attribute__((aligned(64)));
    int npack, pack_buf, pack_base, ntail, tail_buf, tail_base, ncores;
    signed char ok[MK_NB];
} mk_w;

static int mk_grab_pack(int core) { // one pack item; 0 when none is left
    const int i = __atomic_fetch_add(&mk_w.next_pack, 1, __ATOMIC_RELAXED);
    if (i >= mk_w.npack)
        return 0;
    struct mk_core *c = &mk_core[core];
    MK_PREFIX_MT(mkd_feat + (mk_w.pack_base + i) % MKD_NFILES * 2048, c->xq, core);
    MK_PACK(c->xq, mk_Xb[mk_w.pack_buf] + (size_t)i * 32 * MK_RB);
    return 1;
}
static int mk_grab_tail(int core) { // one tail item; 0 when none is left
    const int j = __atomic_fetch_add(&mk_w.next_tail, 1, __ATOMIC_RELAXED);
    if (j >= mk_w.ntail)
        return 0;
    struct mk_core *c = &mk_core[core];
    for (int L = 0; L < MK_NL; L++) // the max / min of file j: one record per launch and mesh column
        for (int pn = 0; pn < MK_MC && L * MK_MC + pn < MK_NS; pn++) {
            const int32_t *o = (const int32_t *)(mk_Yb[mk_w.tail_buf][L] + MK_YOFF(j / MK_FR, j % MK_FR, pn));
            memcpy(c->mm + (L * MK_MC + pn) * MK_SC, o, MK_SC * 4);
            memcpy(c->mm + MK_NOUT + (L * MK_MC + pn) * MK_SC, o + MK_SC, MK_SC * 4);
        }
    float score;
    mk_w.ok[j] = mk_tail(c->mm, &score) == mkd_ref_label[(mk_w.tail_base + j) % MKD_NFILES];
    return 1;
}
static void mk_all_items(int core) {
    while (mk_grab_pack(core)) {
    }
    while (mk_grab_tail(core)) {
    }
}
static void mk_worker(void *ctx, int part, int nparts) { // what each worker core runs
    (void)ctx, (void)nparts;
    if (part < mk_w.ncores)
        mk_all_items(part);
}
static void mk_work_begin(int npack, int pack_buf, int pack_base, int ntail, int tail_buf, int tail_base) {
    mk_w.npack = npack, mk_w.pack_buf = pack_buf, mk_w.pack_base = pack_base;
    mk_w.ntail = ntail, mk_w.tail_buf = tail_buf, mk_w.tail_base = tail_base;
    __atomic_store_n(&mk_w.next_pack, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&mk_w.next_tail, 0, __ATOMIC_RELEASE);
    mk_smp_start(mk_worker, 0);
}
static void mk_work_end(void) { // the launching core helps with what is left, then waits for the workers
    mk_all_items(0);
    mk_smp_wait();
}
static double mk_ms(XTime a, XTime b) { return b > a ? 1000.0 * (b - a) / COUNTS_PER_SECOND : 0.0; }

// `batches` batches end to end; returns files per second. *labels_ok / *labels_n: tail labels equal to fp32.
static double mk_e2e(int batches, int ncores, long *labels_ok, long *labels_n, double *aie_ms_file, double *launch_ms_file) {
    if (!mk_X)
        mk_conv_init();
    if (!mk_Xb[0])
        for (int b = 0; b < 2; b++) {
            mk_Xb[b] = (int8_t *)MK_ALLOC((size_t)MK_NB * 32 * MK_RB);
            for (int L = 0; L < MK_NL; L++)
                mk_Yb[b][L] = (int8_t *)MK_ALLOC((size_t)MK_NB * MK_MC * MK_OB);
        }
    mk_w.ncores = ncores;
    double aie = 0, launch = 0;
    *labels_ok = *labels_n = 0;
    XTime T0, T1;
    XTime_GetTime(&T0);
    mk_work_begin(MK_NB, 0, 0, 0, 0, 0); // batch 0: prefix + pack only
    mk_work_end();
    for (int k = 0; k < batches; k++) {
        mk_work_begin(k + 1 < batches ? MK_NB : 0, (k + 1) & 1, (k + 1) * MK_NB, k > 0 ? MK_NB : 0, (k - 1) & 1,
                      (k - 1) * MK_NB);
        for (int L = 0; L < MK_NL; L++) {
            XTime a, b;
            XTime_GetTime(&a);
            mk_launch(mk_Xb[k & 1], mk_W + (size_t)L * MK_MC * MK_WS, mk_Yb[k & 1][L]);
            XTime_GetTime(&b);
            launch += mk_ms(a, b);
            aie += mk_aie_cycles(mk_Yb[k & 1][L]) / 1.0e6;
        }
        mk_work_end();
        for (int j = 0; j < mk_w.ntail; j++)
            *labels_ok += mk_w.ok[j], (*labels_n)++;
    }
    mk_work_begin(0, 0, 0, MK_NB, (batches - 1) & 1, (batches - 1) * MK_NB); // the tail of the last batch
    mk_work_end();
    for (int j = 0; j < MK_NB; j++)
        *labels_ok += mk_w.ok[j], (*labels_n)++;
    XTime_GetTime(&T1);
    const double files = (double)batches * MK_NB;
    *aie_ms_file = aie / files, *launch_ms_file = launch / files;
    return files / (mk_ms(T0, T1) * 1e-3);
}
#endif
