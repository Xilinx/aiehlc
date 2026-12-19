/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * x86 (or A78) check of r18_tail.h: the logits of every image of r18_tail_data.h against TVM's, bit for bit, and of
 * r18_quant.h: the float image of every deploy tree against TVM's quantized, padded input, byte for byte.
 *   r18_tail_gen_data.py <out_dir> <deploy> ... --check     builds and runs this file
 ******************************************************************************/
#include <stdio.h>
#include <string.h>

#include "r18_tail_params.h"
#include "r18_tail_data.h"
#include "r18_tail.h"
#include "r18_quant.h"

/* bytes of the staged image of one float image that differ from TVM's [3][230][230] (channel 3 must be 0) */
static long quant_bad(int i) {
    static int8_t img[232 * R18Q_PITCH * 4];
    memset(img, 0x5A, sizeof img);
    r18_quant_border(img);
    r18_quantize((const r18q_f32 *)(r18q_image_bits + (long)i * 3 * 224 * 224), img);
    long bad = 0;
    for (int h = 0; h < R18Q_FRAME; h++)
        for (int w = 0; w < R18Q_FRAME; w++) {
            const int8_t *p = img + (h * R18Q_PITCH + R18Q_X0 + w) * 4;
            for (int c = 0; c < 3; c++)
                bad += p[c] != r18q_want[((long)i * 3 + c) * R18Q_FRAME * R18Q_FRAME + h * R18Q_FRAME + w];
            bad += p[3] != 0;
        }
    return bad;
}

int main(void) {
    long bad = 0;
    for (int i = 0; i < R18T_IMAGES; i++) {
        float lg[R18T_NCLASS];
        r18_tail_logits(r18t_x + (long)i * (R18T_FEAT / 8) * R18T_PLANE, lg);
        long b = 0;
        int top = 0;
        for (int o = 0; o < R18T_NCLASS; o++) {
            uint32_t u;
            memcpy(&u, &lg[o], 4);
            b += u != r18t_logit_bits[i * R18T_NCLASS + o];
            if (lg[o] > lg[top])
                top = o;
        }
        printf("r18_tail image %d: %ld of %d logits differ from TVM (float bits); top1 class %d logit %.6f\n", i, b,
               R18T_NCLASS, top, (double)lg[top]);
        bad += b;
        const long q = quant_bad(i);
        printf("r18_quant image %d: %ld of %d staged bytes differ from TVM's quantized input\n", i, q,
               4 * R18Q_FRAME * R18Q_FRAME);
        bad += q;
    }
    printf("TAIL %s: %d image(s), quantized input and logits bit-identical to TVM\n", bad ? "FAIL" : "PASS", R18T_IMAGES);
    return bad ? 1 : 0;
}
