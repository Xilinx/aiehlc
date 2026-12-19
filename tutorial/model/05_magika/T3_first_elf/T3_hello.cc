// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
// T3: the smallest whole program. One __global__ kernel on a 4x4 mesh and a main() that checks it.
//   C[64][64] = A[64][256] x B[64][256]^T, int8 in, the low byte of the int32 sum out.
// Core (pm, pn) of the mesh computes the 16x16 block of C at row 16 pm, column 16 pn.
#include "unistd.h"
#include "xil_cache.h"
#include "xiltimer.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

__global__ void hello_gemm(aie::port<input_window_int8 *, aie::IFM, aie::shape<64, 256>> a,
                           aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<64, 256>> b,
                           aie::port<output_window_int8 *, aie::OFM, aie::shape<64, 64>> c) {
    const int tm = 16, tn = 16, tk = 64; // block of C per core; columns of A and B per round
    const int pm = aie::program_id(0);   // this core's mesh row
    const int pn = aie::program_id(1);   // this core's mesh column
    int8_t *y = aie::store_buffer(c, {pm * tm, pn * tn}, {tm, tn}); // where this core's result goes
    int acc[tm * tn];
    for (int i = 0; i < tm * tn; i++)
        acc[i] = 0;
    for (int j = 0; j < 256 / tk; j++) {
        const int8_t *x = aie::load_buffer(a, {pm * tm, j * tk}, {tm, tk}); // 16 rows of A, 64 columns
        const int8_t *w = aie::load_buffer(b, {pn * tn, j * tk}, {tn, tk}); // 16 rows of B, 64 columns
        for (int m = 0; m < tm; m++)
            for (int n = 0; n < tn; n++) {
                int s = 0;
                for (int k = 0; k < tk; k++)
                    s += x[m * tk + k] * w[n * tk + k];
                acc[m * tn + n] += s;
            }
        aie::release(a);
        aie::release(b);
    }
    for (int i = 0; i < tm * tn; i++)
        y[i] = (int8_t)acc[i];
    aie::commit(c);
}

// Launch the kernel on a 4x4 mesh and compare every element with the same sum on the A78.
static int hello_run(void) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({3, 6, 0, 6}, 4, 4); // columns 3..6, rows 0..6 of the array: a 4x4 mesh of cores
    int8_t *A = (int8_t *)__Runtime_Alloc(64 * 256);
    int8_t *B = (int8_t *)__Runtime_Alloc(64 * 256);
    int8_t *C = (int8_t *)__Runtime_Alloc(64 * 64);
    for (int i = 0; i < 64 * 256; i++) {
        A[i] = (int8_t)(i * 7 % 9 - 4);  // -4 .. 4
        B[i] = (int8_t)(i * 5 % 3 - 1);  // -1 .. 1
    }
    memset(C, 0, 64 * 64);
    XTime t0, t1;
    XTime_GetTime(&t0);
    hello_gemm<<<mesh>>>(A, B, C); // load the kernel on the 16 cores, feed A and B, wait for C
    XTime_GetTime(&t1);
    int bad = 0;
    for (int m = 0; m < 64; m++)
        for (int n = 0; n < 64; n++) {
            int s = 0;
            for (int k = 0; k < 256; k++)
                s += A[m * 256 + k] * B[n * 256 + k];
            bad += C[m * 64 + n] != (int8_t)s;
        }
    printf("[mk] RESULT stage 3: hello kernel on the 4x4 mesh: %d/4096 values match the A78, launch %.1f ms\n",
           4096 - bad, 1000.0 * (t1 - t0) / COUNTS_PER_SECOND);
    free(A);
    free(B);
    free(C);
    return bad;
}

#ifndef MK_NO_MAIN
int main() {
    const int bad = hello_run();
    printf("[mk] END stage 3\n\n\n");
    return bad ? 1 : 0;
}
#endif
