/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* The pipeline's A78 helpers that touch no engine (pipe.cc, pipe_multi.cc): frames, hashes, colour,
 * ROI geometry and the fixed-point crop -- bit for bit pipe_ref.py. Include after pipe_gen.h. */
#pragma once
#ifndef PIPE_CPU_YIELD /* the multi-engine app lets the engine tasks kick their next layers during CPU stages */
#define PIPE_CPU_YIELD() ((void)0)
#endif
#define FH 720
#define FW 1280
#define YH 384
#define YW 640
#define PAD_TOP 12
#define HM 32
#define HSZ 128

#ifdef PIPE_FRAMES_BASE /* the pictures are already in DDR at this address (a loader put frames.nv12 there): a long    \
                           video */
static const uint8_t *const pipe_frames = (const uint8_t *)(uintptr_t)(PIPE_FRAMES_BASE);
#else
__asm__(".section .rodata\n.balign 64\n.global pipe_frames\npipe_frames:\n.incbin \"" PIPE_FRAMES_PATH
        "\"\n.previous\n");
extern "C" const uint8_t pipe_frames[];
#endif

static const uint8_t *frame_y(int c) { return pipe_frames + (size_t)c * (FW * FH * 3 / 2); }
static const uint8_t *frame_uv(int c) { return frame_y(c) + FW * FH; }

static uint64_t fnv(const void *p, size_t n, uint64_t h = 0xcbf29ce484222325ull) {
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

static inline int clamp255(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

/* BT.601 limited range, integer (pipe_ref.nv12_to_rgb_px) */
static inline void rgb_at(const uint8_t *Y, const uint8_t *UV, int x, int y, int *rgb) {
    const int c = Y[y * FW + x] - 16;
    const int d = UV[(y >> 1) * FW + (x & ~1)] - 128, e = UV[(y >> 1) * FW + (x & ~1) + 1] - 128;
    rgb[0] = clamp255((298 * c + 409 * e + 128) >> 8);
    rgb[1] = clamp255((298 * c - 100 * d - 208 * e + 128) >> 8);
    rgb[2] = clamp255((298 * c + 516 * d + 128) >> 8);
}

/* NV12 -> 2x2 average -> letterbox 384x640 -> int8 straight into the engine's P8 image buffer
 * (3 channels in lanes 0..2 of block 0); also the [3][384][640] hash of pipe_ref.preprocess.
 * The four pixels of a 2x2 block share one chroma pair, so d / e terms are computed once per block
 * (same integers as rgb_at: the result is unchanged). */
typedef struct {
    float x1, y1, x2, y2;
} box_t;

/* top-4 anchors by class logit (int8; ties: level, row, column), boxes in frame pixels */
static void roi_geometry(const box_t *b, float *cx, float *cy, float *side) {
    const float w = b->x2 - b->x1, h = b->y2 - b->y1;
    *cx = b->x1 + w * 0.5f;
    *cy = b->y1 + h * 0.5f;
    *side = (w > h ? w : h) * 1.25f;
}

/* fixed-point bilinear crop from NV12 (or the blank input) into an int8 ROI: pixel (v, u) channel c at
 * dst[v * row_stride + u * px_stride + c] (an HWC staging ROI: HSZ * 3, 3; the engine's P8 image buffer:
 * its row pitch, 8); chw (optional) receives pipe_ref.crop's [3][128][128] for the stage hash */
static uint64_t crop_into(int8_t *dst, long row_stride, int px_stride, const uint8_t *Y, const uint8_t *UV,
                          const box_t *b, int8_t *chw) {
    if (!b) {
        for (int v = 0; v < HSZ; v++)
            for (int u = 0; u < HSZ; u++)
                dst[v * row_stride + u * px_stride] = dst[v * row_stride + u * px_stride + 1] =
                    dst[v * row_stride + u * px_stride + 2] = pipe_hm_blank;
        if (chw)
            memset(chw, pipe_hm_blank, (size_t)3 * HSZ * HSZ);
        return chw ? fnv(chw, (size_t)3 * HSZ * HSZ) : 0;
    }
    float cx, cy, side;
    roi_geometry(b, &cx, &cy, &side);
    const float k = side / (float)HSZ, x0 = cx - side * 0.5f, y0 = cy - side * 0.5f;
    long sx[HSZ], sy[HSZ];
    for (int u = 0; u < HSZ; u++) {
        sx[u] = lrintf((x0 + (float)u * k) * 256.0f);
        sy[u] = lrintf((y0 + (float)u * k) * 256.0f);
    }
    for (int v = 0; v < HSZ; v++) {
        if (!(v & 31))
            PIPE_CPU_YIELD();
        const long iy = sy[v] >> 8, fy = sy[v] & 255;
        int8_t *row = dst + (long)v * row_stride;
        for (int u = 0; u < HSZ; u++) {
            const long ix = sx[u] >> 8, fx = sx[u] & 255;
            int p[2][2][3];
            for (int dy = 0; dy < 2; dy++)
                for (int dx = 0; dx < 2; dx++) {
                    const long yy = iy + dy, xx = ix + dx;
                    if (yy >= 0 && yy < FH && xx >= 0 && xx < FW)
                        rgb_at(Y, UV, (int)xx, (int)yy, p[dy][dx]);
                    else
                        p[dy][dx][0] = p[dy][dx][1] = p[dy][dx][2] = 0;
                }
            for (int c = 0; c < 3; c++) {
                const long val = ((p[0][0][c] * (256 - fx) + p[0][1][c] * fx) * (256 - fy) +
                                  (p[1][0][c] * (256 - fx) + p[1][1][c] * fx) * fy + 32768) >>
                                 16;
                const int8_t q = pipe_hlut[c][val];
                row[u * px_stride + c] = q;
                if (chw)
                    chw[((size_t)c * HSZ + v) * HSZ + u] = q;
            }
        }
    }
    return chw ? fnv(chw, (size_t)3 * HSZ * HSZ) : 0;
}
static uint64_t crop_stage(int8_t *hwc, const uint8_t *Y, const uint8_t *UV, const box_t *b, int8_t *chw) {
    return crop_into(hwc, (long)HSZ * 3, 3, Y, UV, b, chw);
}

static double ms_since(XTime t0) {
    XTime t1;
    XTime_GetTime(&t1);
    return 1e3 * (double)(t1 - t0) / COUNTS_PER_SECOND;
}
