/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// The GEMM of tutorial/perfoptmize steps 0-2 on the compiler's GENERIC path (no dataflow plan): every
// core (pm, pn) of the 4 x 4 mesh computes KA_R output tiles of 64 x 64, K accumulated in core memory
// over KA_K / KA_KC chunks; A and B arrive per chunk through the DMA the compiler derives from the
// load_buffer / store_buffer calls. Included by step0_baseline.cc / step1_vector.cc / step2_launch.cc,
// which set
//   GEN_VECTOR  0: scalar MACs   1: aie::mmul<8, 8, 8> with a 2 x 2 register block
//   GEN_LAUNCH  0: plain launch  1: the launch knobs (pragmas in step2_launch.cc, uncached operands,
//                                   tile-major output, control-plane fabric enabled)
//   C[7680 x 256] = A[7680 x 2560] . B[256 x 2560]^T (5.03 G MAC) -- one 64-wide n tile per core, the
//   shape the generic path derives (its kernel analysis fits two loop levels: tiles x K chunks).
#ifndef GP_HW_ROWS
#define GP_HW_ROWS 4
#endif
#ifndef GP_HW_COLS
#define GP_HW_COLS 4
#endif
#include "../common/simplegemm_peak.h"

#if GEN_VECTOR
#define GEN_ALIGN 64
#else
#define GEN_ALIGN 32
#endif
#define KA_TM 64
#define KA_TN 64
#define KA_KC 64
#define KA_K 2560
#define KA_R 30
#define KA_M (GP_HW_ROWS * KA_TM * KA_R)
#define KA_N (GP_HW_COLS * KA_TN)

__global__ void gemm_gen(aie::port<input_window_int8 *, aie::IFM, aie::shape<KA_M, KA_K>> a,
                         aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<KA_N, KA_K>> b,
                         aie::port<output_window_int8 *, aie::OFM, aie::shape<KA_M, KA_N>> c) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    const int kb = KA_KC / 8, nk = KA_K / KA_KC, nti = KA_TN / 8;
    alignas(64) static int32_t acc[KA_TM * KA_TN];
    for (int s = 0; s < KA_R; s++) {
        // GEN_ALIGN: a vector kernel's 64-byte aie::load_v / store_v need 64-byte aligned buffers ({.align})
        int8_t *y = aie::store_buffer(c, {(pm * KA_R + s) * KA_TM, pn * KA_TN}, {KA_TM, KA_TN}, {.align = GEN_ALIGN});
        for (int j = 0; j < nk; j++) {
            const int8_t *x = aie::load_buffer(a, {(pm * KA_R + s) * KA_TM, j * KA_KC}, {KA_TM, KA_KC},
                                               {.depth = 2, .align = GEN_ALIGN});
            const int8_t *w =
                aie::load_buffer(b, {pn * KA_TN, j * KA_KC}, {KA_TN, KA_KC}, {.depth = 2, .align = GEN_ALIGN});
#if GEN_VECTOR
            // 2 x 2 register block of mmul<8,8,8> (one mac_8x8_8x8 = 512 MAC per cycle), the int32
            // accumulators reloaded from / stored to core memory once per K chunk
            typedef aie::mmul<8, 8, 8, int8_t, int8_t> MM;
            for (int mh = 0; mh < KA_TM / 16; mh++)
                for (int nh = 0; nh < KA_TN / 16; nh++) {
                    const int8_t *__restrict pa0 = x + (2 * mh) * kb * 64, *__restrict pa1 = pa0 + kb * 64;
                    const int8_t *__restrict pb0 = w + (2 * nh) * kb * 64, *__restrict pb1 = pb0 + kb * 64;
                    int32_t *__restrict ac = acc + (mh * (KA_TN / 16) + nh) * 256;
                    MM c00, c01, c10, c11;
                    if (j == 0) {
                        c00.mul(aie::load_v<64>(pa0), aie::load_v<64>(pb0));
                        c01.mul(aie::load_v<64>(pa0), aie::load_v<64>(pb1));
                        c10.mul(aie::load_v<64>(pa1), aie::load_v<64>(pb0));
                        c11.mul(aie::load_v<64>(pa1), aie::load_v<64>(pb1));
                    } else {
                        aie::accum<acc32, 64> q00, q01, q10, q11;
                        q00.from_vector(aie::load_v<64>(ac));
                        q01.from_vector(aie::load_v<64>(ac + 64));
                        q10.from_vector(aie::load_v<64>(ac + 128));
                        q11.from_vector(aie::load_v<64>(ac + 192));
                        c00 = MM(q00), c01 = MM(q01), c10 = MM(q10), c11 = MM(q11);
                        c00.mac(aie::load_v<64>(pa0), aie::load_v<64>(pb0));
                        c01.mac(aie::load_v<64>(pa0), aie::load_v<64>(pb1));
                        c10.mac(aie::load_v<64>(pa1), aie::load_v<64>(pb0));
                        c11.mac(aie::load_v<64>(pa1), aie::load_v<64>(pb1));
                    }
                    for (int ki = 1; ki < kb; ki++) {
                        const aie::vector<int8_t, 64> a0 = aie::load_v<64>(pa0 + ki * 64);
                        const aie::vector<int8_t, 64> a1 = aie::load_v<64>(pa1 + ki * 64);
                        const aie::vector<int8_t, 64> b0 = aie::load_v<64>(pb0 + ki * 64);
                        const aie::vector<int8_t, 64> b1 = aie::load_v<64>(pb1 + ki * 64);
                        c00.mac(a0, b0);
                        c01.mac(a0, b1);
                        c10.mac(a1, b0);
                        c11.mac(a1, b1);
                    }
                    if (j == nk - 1) {
                        int8_t *t = y + ((2 * mh) * nti + 2 * nh) * 64;
                        aie::store_v(t, c00.to_vector<int8_t>(0));
                        aie::store_v(t + 64, c01.to_vector<int8_t>(0));
                        aie::store_v(t + nti * 64, c10.to_vector<int8_t>(0));
                        aie::store_v(t + nti * 64 + 64, c11.to_vector<int8_t>(0));
                    } else {
                        aie::store_v(ac, c00.to_vector<int32_t>());
                        aie::store_v(ac + 64, c01.to_vector<int32_t>());
                        aie::store_v(ac + 128, c10.to_vector<int32_t>());
                        aie::store_v(ac + 192, c11.to_vector<int32_t>());
                    }
                }
#else
            // scalar MACs, same operand / accumulator layouts: x [mi][kb][8 m][8 k], w [ni][kb][8 k][8 n],
            // acc [mh][nh][2 x 2 blocks][8 m][8 n], y [mi][ni][8 m][8 n]
            for (int mi = 0; mi < KA_TM / 8; mi++)
                for (int ni = 0; ni < nti; ni++)
                    for (int r = 0; r < 8; r++)
                        for (int q = 0; q < 8; q++) {
                            const int bi =
                                ((mi / 2) * (KA_TN / 16) + ni / 2) * 256 + ((mi % 2) * 2 + ni % 2) * 64 + r * 8 + q;
                            int sum = j ? acc[bi] : 0;
                            for (int k = 0; k < KA_KC; k++)
                                sum += x[(mi * kb + k / 8) * 64 + r * 8 + k % 8] *
                                       w[(ni * kb + k / 8) * 64 + (k % 8) * 8 + q];
                            acc[bi] = sum;
                            if (j == nk - 1)
                                y[(mi * nti + ni) * 64 + r * 8 + q] = (int8_t)sum;
                        }
#endif
            aie::release(a);
            aie::release(b);
        }
        aie::commit(c);
    }
}

void __Runtime_ctrl_high_throughput_enable(int on);
void __Runtime_ctrl_pmap_enable(int on);
void __Runtime_buffer_device_written(void *ptr, size_t size);
void *__Runtime_alloc_uncached(size_t bytes);

static void gemm_gen_run(int8_t *A, int8_t *B, int8_t *C) {
#if GEN_LAUNCH
    __Runtime_ctrl_high_throughput_enable(1); // required by the control-packet ELF load (step2 pragmas)
    __Runtime_ctrl_pmap_enable(0);
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({2, 6, 0, 6}, GP_HW_ROWS, GP_HW_COLS); // + the control-packet column
#else
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({3, 6, 0, 6}, GP_HW_ROWS, GP_HW_COLS);
#endif
    gemm_gen<<<mesh>>>(A, B, C);
}

// The host side: packing, timed launches, golden check (main()).
#include "../common/gemm_generic_host.h"

int main() { return gemm_generic_main(); }
