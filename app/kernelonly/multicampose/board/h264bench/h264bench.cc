/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* Plan Task 0.4 / gate G2 on a baremetal A78: how fast does one A78 core decode the cameras'
 * H.264 (1280x720 main profile)? openh264's decoder (BSD-2, built by build.sh from a checkout that
 * is never committed), single-threaded, fed NAL by NAL from a stream linked into the ELF.
 * Prints per-frame Y-plane FNV-1a hashes' combined value (the x86 ffmpeg decode of the same
 * stream gives the expected one) and the decode rate; run REPS passes for a stable number. */
#include <stdio.h>
#include <string.h>

#include "codec_api.h"
#include "xiltimer.h"

#include "h264bench_gen.h" /* H264_PATH, H264_FRAMES, H264_EXPECT */

#ifndef REPS
#define REPS 3
#endif

__asm__(".section .rodata\n.balign 64\n.global h264_stream\nh264_stream:\n.incbin \"" H264_PATH
        "\"\n.global h264_stream_end\nh264_stream_end:\n.previous\n");
extern "C" const unsigned char h264_stream[], h264_stream_end[];

static uint64_t fnv(const uint8_t *p, int w, int h, int stride, uint64_t hsh) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            hsh = (hsh ^ p[(long)y * stride + x]) * 0x100000001b3ull;
    return hsh;
}

static long next_start(const unsigned char *b, long n, long from) {
    for (long i = from; i + 3 <= n; i++)
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1)
            return i > 0 && b[i - 1] == 0 ? i - 1 : i;
    return n;
}

int main() {
    const long n = h264_stream_end - h264_stream;
    printf("=== h264bench: %ld B of H.264, %d frames expected, %d passes ===\n", n, H264_FRAMES, REPS);
    double best = 1e30;
    int fails = 0;
    for (int rep = 0; rep < REPS; rep++) {
        ISVCDecoder *dec = 0;
        if (WelsCreateDecoder(&dec) || !dec) {
            printf("H264 FAIL: WelsCreateDecoder\n");
            return 0;
        }
        SDecodingParam p;
        memset(&p, 0, sizeof p);
        p.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
        p.eEcActiveIdc = ERROR_CON_DISABLE;
        if (dec->Initialize(&p)) {
            printf("H264 FAIL: Initialize\n");
            return 0;
        }
        int threads = 0;
        dec->SetOption(DECODER_OPTION_NUM_OF_THREADS, &threads);
        uint64_t h = 0xcbf29ce484222325ull;
        int frames = 0;
        XTime t0, t1;
        XTime_GetTime(&t0);
        long s = next_start(h264_stream, n, 0);
        while (s < n) {
            const long e = next_start(h264_stream, n, s + 3);
            unsigned char *yuv[3] = {0, 0, 0};
            SBufferInfo bi;
            memset(&bi, 0, sizeof bi);
            dec->DecodeFrameNoDelay(h264_stream + s, (int)(e - s), yuv, &bi);
            if (bi.iBufferStatus == 1) {
                frames++;
                h = fnv(yuv[0], bi.UsrData.sSystemBuffer.iWidth, bi.UsrData.sSystemBuffer.iHeight,
                        bi.UsrData.sSystemBuffer.iStride[0], h);
            }
            s = e;
        }
        { // end of stream: the decoder still holds the last picture
            unsigned char *yuv[3] = {0, 0, 0};
            SBufferInfo bi;
            memset(&bi, 0, sizeof bi);
            int end = 1;
            dec->SetOption(DECODER_OPTION_END_OF_STREAM, &end);
            dec->DecodeFrame2(0, 0, yuv, &bi); // the documented flush
            if (bi.iBufferStatus == 1) {
                frames++;
                h = fnv(yuv[0], bi.UsrData.sSystemBuffer.iWidth, bi.UsrData.sSystemBuffer.iHeight,
                        bi.UsrData.sSystemBuffer.iStride[0], h);
            }
        }
        XTime_GetTime(&t1);
        const double ms = 1e3 * (double)(t1 - t0) / COUNTS_PER_SECOND;
        best = ms < best ? ms : best;
        // openh264 keeps the stream's last picture (neither END_OF_STREAM nor a NULL DecodeFrame2 flushes
        // it here): accept H264_FRAMES - 1, every returned frame still checked against ffmpeg's
        const int ok = frames >= H264_FRAMES - 1 && frames > 0 && h == h264_expect_cum[frames - 1];
        fails += !ok;
        printf("H264 pass %d: %d frames in %.1f ms = %.1f fps (one A78 core), Y hash %016llx %s\n", rep, frames, ms,
               1e3 * frames / ms, (unsigned long long)h, ok ? "PASS" : "FAIL");
        dec->Uninitialize();
        WelsDestroyDecoder(dec);
    }
    printf("PERF SUMMARY h264 decode 1280x720 best %.2f ms per frame (%.1f fps per A78 core; 375 fps needs %.1f "
           "cores)\n",
           best / H264_FRAMES, 1e3 * H264_FRAMES / best, 375.0 / (1e3 * H264_FRAMES / best));
    printf("H264 %s\n", fails ? "FAIL" : "PASS");
    return 0;
}
