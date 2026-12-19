/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* One HRNet engine's glue + its task, included INSIDE that engine's namespace (pipe_multi.cc), after
 * ye_host.cc and `img_buf` / `nlayers`. HR_K: the engine index; it takes ROIs
 * [HR_K * PIPE_SHARE, (HR_K + 1) * PIPE_SHARE) of every tick. Unqualified engine names (Engine,
 * use_image, bp, ye_out, ...) are this namespace's; the shared state is pipe_multi.cc's. */

#ifndef PIPE_ENGINE_OP /* (an engine op of the program pipeline: engine_op.inc owns the engine, pipe_kp_ops.inc the stages) */
static Engine g_eng;
#endif

static void load_roi(Engine *e, int img, const int8_t *hwc) {
    use_image(e, img);
    for (int v = 0; v < HSZ; v++) {
        int8_t *row = bp(e, img_buf, 0, v + 1, 1);
        const int8_t *src = hwc + (size_t)v * HSZ * 3;
        for (int u = 0; u < HSZ; u++) {
            row[u * 8] = src[u * 3];
            row[u * 8 + 1] = src[u * 3 + 1];
            row[u * 8 + 2] = src[u * 3 + 2];
        }
    }
    __Runtime_sync_for_dev(e->dev, e->buf[img_buf], ye_bufs[img_buf].bytes);
    use_image(e, 0);
}

static void keypoints(Engine *e, int img, const box_t *b, float kp[17][3]) {
    use_image(e, img);
    const int *oh = ye_out[0];
    __Runtime_sync_for_cpu(e->dev, e->buf[oh[0]], ye_bufs[oh[0]].bytes);
    float cx, cy, side;
    roi_geometry(b, &cx, &cy, &side);
    const float u = side / (float)HM;
    for (int j = 0; j < 17; j++) {
        const int blk = oh[1] + j / 8, lane = j % 8;
        int bv = -129, bx = 0, by = 0;
        for (int y = 0; y < HM; y++) {
            const int8_t *row = bp(e, oh[0], blk, y + 1, 1);
            for (int x = 0; x < HM; x++)
                if (row[x * 8 + lane] > bv) {
                    bv = row[x * 8 + lane];
                    bx = x;
                    by = y;
                }
        }
        float px = (float)bx, py = (float)by;
        if (bx > 0 && bx < HM - 1) {
            const int dd = bp(e, oh[0], blk, by + 1, 1)[(bx + 1) * 8 + lane] - bp(e, oh[0], blk, by + 1, 1)[(bx - 1) * 8 + lane];
            px += 0.25f * (float)((dd > 0) - (dd < 0));
        }
        if (by > 0 && by < HM - 1) {
            const int dd = bp(e, oh[0], blk, by + 2, 1)[bx * 8 + lane] - bp(e, oh[0], blk, by, 1)[bx * 8 + lane];
            py += 0.25f * (float)((dd > 0) - (dd < 0));
        }
        kp[j][0] = px * u + cx - side * 0.5f;
        kp[j][1] = py * u + cy - side * 0.5f;
        kp[j][2] = (float)(bv - pipe_hm_zp) * pipe_hm_scale;
    }
    use_image(e, 0);
}

#if defined(PIPE_SMP) && !defined(PIPE_ENGINE_OP)
static void alt_init() { // a second image-buffer set per ROI (a copy: padding and guard bytes included)
    hr_alt_t *A = &g_hr_alt[HR_K];
    const long lead = GUARD + YE_BUF_BASE_OFF;
    use_image(&g_eng, 0);
    A->bytes = ye_bufs[img_buf].bytes;
    A->off = bp(&g_eng, img_buf, 0, 1, 1) - g_eng.buf[img_buf];
    A->stride = bp(&g_eng, img_buf, 0, 2, 1) - bp(&g_eng, img_buf, 0, 1, 1);
    for (int i = 0; i < PIPE_SHARE; i++) {
        int8_t *p = (int8_t *)__Runtime_Alloc(A->bytes + 2 * GUARD);
        memcpy(p, g_eng.bufs[i][img_buf] - lead, A->bytes + 2 * GUARD);
        A->buf[i] = p + lead;
    }
}
#endif
#ifdef PIPE_LAYER_MS /* where an engine's tick goes, per layer (or per uC kick, filed under its first layer) */
static double g_lt_ms[YE_NLAYERS];
static int g_lt_n;
static void print_layer_ms() {
#ifdef YE_KICK_MS
    kick_ms_print("hrnet engine in the pipeline");
#endif
#ifdef YE_UC_PROF
    {
        static const char *nm[8] = {"output drain (per image)", "fetch wait",   "re-arm transactions", "GO",
                                    "layer start",              "kernel switch", "chain drain",         "early start"};
        const double n = g_lt_n > 0 ? g_lt_n : 1;
        for (int k = 0; k < 8; k++)
            printf("PIPE hr%d uC %-26s %8.2f ms per tick\n", HR_K, nm[k], g_uc_prof[k] / 1e6 / n);
        printf("PIPE hr%d uC kernel switches %.1f per tick\n", HR_K, g_uc_prof[8] / n);
        for (int k = 0; k < 9; k++)
            g_uc_prof[k] = 0;
    }
#endif
    for (int l = 0; l < nlayers; l++)
        if (g_lt_ms[l] > 0)
            printf("PIPE hr%d layer %3d: %8.1f us per tick\n", HR_K, l, 1e3 * g_lt_ms[l] / (g_lt_n > 3 ? g_lt_n - 3 : 1));
}
#endif
static void run_net(Engine *e, int B) {
#ifdef PIPE_LAYER_MS
    g_lt_n++;
#endif
    for (int l = 0; l < nlayers; l++) {
#ifdef PIPE_LAYER_MS
        XTime t0;
        XTime_GetTime(&t0);
        const int l0 = l;
#endif
        if (on_aie(&ye_layers[l]))
            l += run_layers(e, l, B) - 1; // (-DYE_UC_CHAIN: a run of layers per uC kick)
        else
            (void)run_cpu(e, l, B);
#ifdef PIPE_LAYER_MS
        if (g_lt_n > 3) // (not the recording / warm-up ticks)
            g_lt_ms[l0] += ms_since(t0);
#endif
    }
}

#ifndef PIPE_ENGINE_OP /* the hand-written tick of pipe_multi.cc (to the end of this file) */
#ifndef HR_BASE /* first ROI of this engine and its count (a guest engine on a YOLO partition: other values) */
#define HR_BASE (HR_K * PIPE_SHARE)
#define HR_N PIPE_SHARE
#endif
/* One tick of this engine: its HR_N ROIs of tick t -> keypoints. A guest engine (HR_GUEST, on a YOLO partition)
 * runs it inside the YOLO task, after that task has the tick's boxes, and crops its ROIs itself. */
static void hr_tick(int t) {
    {
        const int slot = t % PIPE_SLOTS;
#ifdef PIPE_ENGINE_MS
        XTime ti;
        XTime_GetTime(&ti);
#endif
#if defined(PIPE_TIMELINE) && !defined(HR_GUEST)
        g_ptl[t][HR_K][0] = ms_since(g_t0);
#endif
        wait_until(&g_ready, t);
#if defined(PIPE_TIMELINE) && !defined(HR_GUEST)
        g_ptl[t][HR_K][1] = ms_since(g_t0);
#endif
#ifndef HR_GUEST
        /* The engines run the same layers at the same time, so their DDR-heavy first stage coincides in all
         * of them. Engine k starts its tick-PIPE_STAGGER_TICK pass k x PIPE_STAGGER_US late, once: the passes
         * follow each other back to back, so the offset stays (YOLO is ahead, the crops are there). */
        if (t == PIPE_STAGGER_TICK && g_phase_cfg[2]) {
            XTime tg;
            XTime_GetTime(&tg);
            while (ms_since(tg) * 1000.0 < (double)HR_K * (double)g_phase_cfg[2])
                pipe_yield();
        }
#endif
        XTime ts;
        XTime_GetTime(&ts);
#ifdef PIPE_ENGINE_MS
        g_ms_idle[t][HR_K] = ms_since(ti);
#endif
#if defined(PIPE_SMP) && !defined(HR_GUEST) /* the crop core filled the other image-buffer set: swap the sets */
        wait_until(&g_crop_done[HR_K], t);
#ifdef PIPE_ENGINE_MS
        g_ms_cwait[t][HR_K] = ms_since(ts);
#endif
#ifdef PIPE_TIMELINE
        g_ptl[t][HR_K][2] = ms_since(g_t0);
#endif
        for (int i = 0; i < HR_N; i++) {
            int8_t *b = g_eng.bufs[i][img_buf];
            g_eng.bufs[i][img_buf] = g_hr_alt[HR_K].buf[i];
            g_hr_alt[HR_K].buf[i] = b;
        }
        use_image(&g_eng, 0);
        __asm__ volatile("dmb ish" ::: "memory");
        g_crop_free[HR_K] = t + 1;
#endif
        for (int i = 0; i < HR_N; i++) {
#if defined(PIPE_SMP) && !defined(HR_GUEST)
            break;
#endif
            const int k = HR_BASE + i;
#ifndef PIPE_NO_HR_CROP /* this engine crops its own ROIs straight into its image buffers (no staging) */
            static int8_t hchw[3 * HSZ * HSZ];
            const int c = k / PIPE_NROI, r = k % PIPE_NROI, chk = t == 0;
            use_image(&g_eng, i);
            int8_t *base = bp(&g_eng, img_buf, 0, 1, 1);
            g_bad[t] += crop_into(base, (long)(bp(&g_eng, img_buf, 0, 2, 1) - base), 8, tick_y(t, c), tick_uv(t, c),
                                  r < g_nbox[slot][c] ? &g_boxes[slot][c][r] : 0,
                                  chk ? hchw : 0) != (chk ? pipe_expect_hin[k] : 0);
            __Runtime_sync_for_dev(g_eng.dev, g_eng.buf[img_buf], ye_bufs[img_buf].bytes);
            use_image(&g_eng, 0);
#else
            load_roi(&g_eng, i, g_stage[slot][k]);
#endif
        }
#ifdef PIPE_ENGINE_MS
        XTime tn;
        XTime_GetTime(&tn);
#endif
        run_net(&g_eng, HR_N);
#ifdef PIPE_ENGINE_MS
        g_ms_net[t][HR_K] = ms_since(tn);
#endif
#ifdef PIPE_DIAG_OUT /* per ROI: hashes of the engine's input image and output heat maps (a wrong tick's report) */
        for (int i = 0; i < HR_N; i++) {
            use_image(&g_eng, i);
            __Runtime_sync_for_cpu(g_eng.dev, g_eng.buf[ye_out[0][0]], ye_bufs[ye_out[0][0]].bytes);
            g_diag_out[t][HR_BASE + i] = fnv(g_eng.buf[ye_out[0][0]], ye_bufs[ye_out[0][0]].bytes);
            g_diag_in[t][HR_BASE + i] = fnv(g_eng.buf[img_buf], ye_bufs[img_buf].bytes);
            /* a wrong output: which DDR buffers of this image differ from tick 1's (bit per buffer id) */
            static uint64_t ref_buf[HR_N][YE_NBUF];
            if (t == 1 || (t > 1 && g_diag_out[t][HR_BASE + i] != g_diag_out[1][HR_BASE + i])) {
                uint64_t m = 0;
                for (int b = 0; b < YE_NBUF && b < 64; b++) {
                    __Runtime_sync_for_cpu(g_eng.dev, g_eng.buf[b], ye_bufs[b].bytes);
                    const uint64_t hb = fnv(g_eng.buf[b], ye_bufs[b].bytes);
                    if (t == 1)
                        ref_buf[i][b] = hb;
                    else if (hb != ref_buf[i][b])
                        m |= 1ULL << b;
                }
                g_diag_buf[t][HR_BASE + i] = m;
            }
#ifdef PIPE_DIAG_BUF /* one buffer in detail: which 64 B lines of a wrong image differ, and whose data they hold */
            {
                static int8_t *ref;
                static char msg[PIPE_TICKS][1024];
                const long nb = ye_bufs[PIPE_DIAG_BUF].bytes, nl = nb / 64;
                const int8_t *cur = g_eng.buf[PIPE_DIAG_BUF];
                if (!ref)
                    ref = (int8_t *)malloc((size_t)HR_N * nb);
                if (t == 1)
                    memcpy(ref + (long)i * nb, cur, nb);
                else if (t > 1 && (g_diag_buf[t][HR_BASE + i] >> PIPE_DIAG_BUF & 1)) {
                    int n = (int)strlen(msg[t]);
                    n += snprintf(msg[t] + n, sizeof msg[0] - n, " | img %d (%ld lines):", i, nl);
                    long first = -1, cnt = 0, eqn = 0, eqp = 0, eqs = 0;
                    for (long q = 0; q <= nl; q++) {
                        const int d = q < nl && memcmp(cur + q * 64, ref + (long)i * nb + q * 64, 64);
                        if (d) {
                            cnt++;
                            eqn += i + 1 < HR_N && !memcmp(cur + q * 64, ref + (long)(i + 1) * nb + q * 64, 64);
                            eqp += i > 0 && !memcmp(cur + q * 64, ref + (long)(i - 1) * nb + q * 64, 64);
                            for (long z = 0; z < nl; z++)
                                if (!memcmp(cur + q * 64, ref + (long)i * nb + z * 64, 64)) {
                                    eqs++;
                                    break;
                                }
                            if (first < 0)
                                first = q;
                        } else if (first >= 0) {
                            if (n < (int)sizeof msg[0] - 40)
                                n += snprintf(msg[t] + n, sizeof msg[0] - n, " %ld-%ld", first, q - 1);
                            first = -1;
                        }
                    }
                    snprintf(msg[t] + n, sizeof msg[0] - n, " ; %ld differ, = next img %ld, = prev img %ld, = own other line %ld",
                             cnt, eqn, eqp, eqs);
                    g_diag_msg[t][HR_K] = msg[t];
                }
            }
#endif
        }
        use_image(&g_eng, 0);
#endif
        for (int i = 0; i < HR_N; i++) {
            const int k = HR_BASE + i, c = k / PIPE_NROI, r = k % PIPE_NROI;
            if (r < g_nbox[slot][c])
                keypoints(&g_eng, i, &g_boxes[slot][c][r], g_kp[slot][k]);
            else
                memset(g_kp[slot][k], 0, sizeof g_kp[slot][k]);
        }
        finish_tick(HR_K, t, ms_since(ts));
    }
}
#ifndef HR_GUEST
static void task() {
    for (int t = 0; t < PIPE_TICKS; t++)
        hr_tick(t);
}
#endif
#undef HR_BASE
#undef HR_N
#endif /* PIPE_ENGINE_OP */
