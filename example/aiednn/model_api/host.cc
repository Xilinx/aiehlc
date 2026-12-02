/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Hand-written host against an exported model's session API (emit="model").
 * gen.py places tiny_model.h / .cc + input next to this file, then:
 *
 *   PYTHONPATH=src python -m aiegraph dnn-build host.cc --target x86 --run
 *
 * dnn_build picks kernels from create calls inside the included model .cc:
 * aiednn_convolution_forward_create( aiednn_matmul_forward_create(
 ******************************************************************************/
#include "tiny_model.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* Session implementation (weights + create/run/destroy). */
#include "tiny_model.cc"

#define INCBIN(sym, path)                                                                                              \
    __asm__(".section .rodata\n.balign 64\n.global " #sym "\n" #sym ":\n.incbin \"" path "\"\n.previous\n")
INCBIN(host_in_data, "tiny_host_in.bin");
extern "C" const unsigned char host_in_data[];

static unsigned char g_out[TINY_OUT_BYTES] __attribute__((aligned(64)));

int main() {
    printf("=== model_api host (session) ===\n");
    tiny_t *m = tiny_create();
    if (!m) {
        printf("FAIL: tiny_create\n");
        return 1;
    }
    const aiednn_memory_desc_t *in = tiny_input_desc(m);
    const aiednn_memory_desc_t *out = tiny_output_desc(m);
    printf("input ndims=%d dt=%d  output ndims=%d dt=%d\n", in->ndims, (int)in->data_type, out->ndims,
           (int)out->data_type);

    aiednn_status_t st = tiny_run(m, host_in_data, g_out);
    if (st != aiednn_success) {
        printf("FAIL: tiny_run: %s\n", aiednn_status_str(st));
        tiny_destroy(m);
        return 1;
    }

    const float *y = (const float *)g_out;
    int top = 0;
    const int n = TINY_OUT_BYTES / (int)sizeof(float);
    for (int i = 1; i < n; i++)
        if (y[i] > y[top])
            top = i;
    printf("top-1 %d  logits[0]=%.4f\n", top, y[0]);
    tiny_destroy(m);
    printf("PASS: model_api host\n");
    return 0;
}
