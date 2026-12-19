/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The board's end-to-end phase (yolo_e2e_net.h) on x86, with the network replaced by the integer model's head
 * tensors: the same pre-processing, checks, post-processing and console lines as the generated program, so the
 * harness and the reference data are proven before a whole-network build.
 *   gcc -O2 -I <dir of e2e_data.h> -o e2e_emu e2e_emu.c && ./e2e_emu <dir>/e2e_heads.bin
 * With -DYE2E_NEON_EMU the NEON forms run (their statements, lane by lane: ye2e_neon_x86.h); without it the fast
 * entry points fall back to the reference, so both builds have to pass. -DE2E_PRE_MODE= / -DE2E_POST_MODE= pick
 * the mode of the pass as on the board.
 * -DE2E_EMU_B=<n> runs a batch of n images that repeats the photo set, as a program generated with a larger batch.
 * e2e_heads.bin (e2e_ref.py ref): per image the six head tensors, compact [planes][H][W][8], one after another.
 * The buffers here have the program's shape: P8 planes with a border and a row pitch larger than the tensor.
 ******************************************************************************/
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "e2e_data.h"
#ifdef E2E_EMU_B /* a batch larger than the photo set: image i is photo i % E2E_NIMG */
#define NET_B E2E_EMU_B
#else
#define NET_B E2E_NIMG
#endif
#define EMU_PITCH(w) ((((long)(w) + 2 + 7) / 8) * 64) /* row bytes: W + 2 px rounded up to 8 px */
static int8_t *emu_img, *emu_head[6];
static long emu_img_stride, emu_head_plane[6], emu_head_stride[6];
#define E2E_IMG(i) (emu_img + (long)(i) * emu_img_stride)
#define E2E_IMG_PITCH EMU_PITCH(ye2e_model.in_w)
#define E2E_HAVE_HEADS 1
#define E2E_HEAD(k, i) ((const int8_t *)(emu_head[k] + (long)(i) * emu_head_stride[k]))
#define E2E_HEAD_PLANE(k) emu_head_plane[k]
#define E2E_HEAD_PITCH(k) EMU_PITCH(ye2e_model.gw[(k) / 2])
static double emu_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}
#define E2E_NOW() emu_now()
#include "yolo_e2e_net.h"

int main(int argc, char **argv) {
    const ye2e_model_t *m = &ye2e_model;
    FILE *f = argc > 1 ? fopen(argv[1], "rb") : NULL;
    if (!f) {
        printf("usage: e2e_emu <e2e_heads.bin>\n");
        return 2;
    }
    emu_img_stride = (long)(m->in_h + 2) * E2E_IMG_PITCH + 4096;
    emu_img = (int8_t *)malloc((size_t)NET_B * emu_img_stride);
    memset(emu_img, 0x80, (size_t)NET_B * emu_img_stride);
    for (int k = 0; k < 6; k++) {
        const int H = m->gh[k / 2], W = m->gw[k / 2], planes = e2e_head_planes(k);
        emu_head_plane[k] = (long)(H + 2) * EMU_PITCH(W);
        emu_head_stride[k] = (planes + 2) * emu_head_plane[k] + 4096; /* two pad planes, as the 1x1 head members */
        emu_head[k] = (int8_t *)malloc((size_t)NET_B * emu_head_stride[k]);
        memset(emu_head[k], 0x33, (size_t)NET_B * emu_head_stride[k]);
    }
    long per = 0; /* bytes of one photo's six heads in the file */
    for (int k = 0; k < 6; k++)
        per += (long)e2e_head_planes(k) * m->gh[k / 2] * m->gw[k / 2] * 8;
    for (int i = 0; i < NET_B; i++) { /* "the network": run_int's heads of the image's photo into the interiors */
        fseek(f, (long)(i % E2E_NIMG) * per, SEEK_SET);
        for (int k = 0; k < 6; k++) {
            const int H = m->gh[k / 2], W = m->gw[k / 2];
            for (int q = 0; q < e2e_head_planes(k); q++)
                for (int y = 0; y < H; y++)
                    if (fread(emu_head[k] + i * emu_head_stride[k] + q * emu_head_plane[k] + (1 + y) * EMU_PITCH(W) + 8, 1,
                              (size_t)W * 8, f) != (size_t)W * 8) {
                        printf("e2e_emu: %s is too short\n", argv[1]);
                        return 2;
                    }
        }
    }
    fclose(f);
    if (e2e_init())
        return 2;
    long bad = e2e_fill(1);
#ifdef E2E_REF_HEADS_IMG
    bad += e2e_post_selftest();
#endif
    bad += e2e_host_bench();
    bad += e2e_pre_all();
    e2e_pipe_begin(); /* no worker cores here: the line says so */
    bad += e2e_pipe_end(0.0, 0.0);
    { /* the worker job's code on this core: pre-processing into the second buffer + post-processing */
        static e2e_job_t j;
        static e2e_hsrc_t hs[NET_B];
        double up, uq;
        for (int i = 0; i < NET_B; i++) {
            hs[i].photo = i % E2E_NIMG;
            for (int k = 0; k < 6; k++)
                hs[i].p[k] = E2E_HEAD(k, i), hs[i].plane[k] = E2E_HEAD_PLANE(k), hs[i].pitch[k] = E2E_HEAD_PITCH(k);
        }
        e2e_img_poison(e2e_alt, e2e_alt_stride);
        e2e_job_setup(&j, e2e_alt, e2e_alt_stride, hs);
        e2e_job_run(&j, 0);
        const long jb = e2e_job_finish(&j, &up, &uq);
        printf("E2E EMU job %s: the batch job (pre + post) on this core, %ld bad\n", jb ? "FAIL" : "PASS", jb);
        bad += jb;
    }
    bad += e2e_post_all(0.0);
    printf("E2E EMU %s (x86: pre-processing, the integer model's heads, post-processing)\n", bad ? "FAIL" : "PASS");
    return bad ? 1 : 0;
}
