/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * megak M1.3.2.1.2 Pm: resnet18 layer1.0.conv2 band 1 with X (+ the parameter chunk) read from the RESIDENT t8 through
 * a generic MemTile view -- no X tensor in DDR, no host im2col. Skeleton: t8_fill_probe.cc (M1.3.2.1.1 Pm).
 *
 *   t8 = __Runtime_AllocMemTile(T8_BYTES): int32 [64][1052] = 269312 B = the im2col_bd_probe --emit-view layout
 *        (conv2_view.h CONV2_VIEW_LAYOUT pairpix_c64x18x58): words [0, 66816) pairpix P[c][rr][u] of t8 rows 12..29
 *        (rows outside the image 0), words [66816, 67328) the parameter block [16 px][bias fp32 x4, valid, 0 x27].
 *   per run: t8_fill<64, 1056, 2, 4, 4>(S, Dummy, t8)        DDR S -> t8 (image + parameter block, one launch)
 *            gemm_kacc_ep<64,576,896,288,896,64,32,64,9,14,1,1>(XV, W, C)
 *                 XV = __Runtime_MemTileView(t8, ...): the a port (pretiled X [896][288 w] + parameter chunk,
 *                 window-major [56][10][16][32]) is a view of t8; aiehlc emits the MemTile MM2S BD(s) for it.
 *   The view's BD program (7 view BDs + loopback stage + aport_x / aport_param, conv2_view.h) is replayed on the same
 *   t8 image by conv_chain_ep_sim.sh --stage conv2 --x-from-view H (x86sim_native, bit-exact vs the bf16 model).
 *   Trap (dmaptodmaphop.cpp memCol, 9bceaf5): t8 lands on the MemTile of the consumer's core-group column -> fill and
 *   gemm run on the SAME mesh (one partition below; explicit column placement is M1.3.2.2).
 *   MTCHAIN_RUNS = 2 -> kernels=2, fill_launches=2, launches=2 (gemm). Kernel unchanged (gemm_kacc_kernel.cc);
 *   -DM2C_ACC_MMUL = the vector (mmul) accumulator build, default GEMM_KACC_EP_SCALAR_ACC (bit-exact to the model).
 *   No aie-rt (XAie) call in this source: shim bytes of X (must be 0), lock check and hangs come from the runtime.
 *
 * Data: conv2_mtim2col_data.h (checked in as an all-zero compile stub; the board run overwrites it with the real data): t8 image m2c_t8[67328] (u32, the layout above, = the image
 *   conv_chain_ep_data.py view replays), m2c_w[64 * 576] (bf16, W pre-tiled as the mmul's left operand, kacc_ep_ddr.cc
 *   kep_pretile), m2c_expect[64 * 896] (bf16 out[ch][px] of convchain_ref.conv2_bands band 1), m2c_band_crc.
 * Board output:
 *   run <r> band1 crc32=<out> expect=<model> bitexact=0|1 max_ulp=<n>
 *   [M2C] launches= fill_launches= kernels= x_shim_bytes= lock_end=init|dirty|none band_crc=<n>/<runs> hangs=
 ******************************************************************************/
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "conv2_mtim2col_data.h"

#pragma aie_debug_level(2 | AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)

#define GEMM_KACC_EP
#define GEMM_KACC_EP_STAGE 3
#define GEMM_KACC_EP_RELU 0
#ifndef M2C_ACC_MMUL
#define GEMM_KACC_EP_SCALAR_ACC
#endif
// KERNELS: the library kernels, verbatim.
#include "../../../../src/aiednn/gemm/gemm_kacc_kernel.cc"
#include "../../../../src/aiednn/gemm/t8_fill_kernel.cc"

#define T8_IMG_WORDS 67328              // CONV2_VIEW_STAGE_WORD: pairpix band + parameter block (= m2c_t8)
#define T8_IMG_BYTES (T8_IMG_WORDS * 4)  // 269312 = CONV2_VIEW_T8_BYTES
// t8 as the fill's int32 [64][1056]: 1052 = 4 x 263 gives an odd per-core column block (263 words) that aiehlc's
// core window rounds down (524 != 526 words x 8 rounds: BlueprintToSchedule rejects it -- GAP-aiehlc-blueprinttoschedu-6e6c3d);
// 1056 = 4 x 264. The flat
// word order is unchanged -- words [67328, 67584) are a zero tail no view reads.
#define T8_CW 1056
#define T8_WORDS (64 * T8_CW)
#define T8_BYTES (T8_WORDS * 4)          // 270336
#define W_BYTES (64 * 576 * 2)
#define OUT_BYTES (64 * 896 * 2)
#define MTCHAIN_RUNS 2

int __Runtime_IsMemTileHandle(const void *p);
int __Runtime_mtchain_check_locks(decltype(__Runtime_get_partition_dev(0)) dev);
#ifndef AIE_RUNTIME_H
typedef struct {
    unsigned launches, runs, hangs;
    unsigned long long shim_bytes_t8, shim_bytes_io;
    unsigned shim_sites_t8, shim_sites_io;
    unsigned mt_tensors, locks_checked, locks_bad;
} __Runtime_MtchainStats;
#endif
void __Runtime_mtchain_get(__Runtime_MtchainStats *out);
// memtile_view.h / aie_runtime.h: resident handle + affine view (<= 4 dims + iteration) -> ONE MemTile MM2S BD
void *__Runtime_MemTileView(void *handle, uint32_t elem_bytes, uint32_t offset, uint32_t iter_wrap,
                            uint32_t iter_step, uint32_t ndims, ...);

// HOST
int main() {
    printf("=== conv2_mtim2col: r18 layer1.0.conv2 band 1, X from resident t8 via MemTile view, runs=%d ===\n",
           MTCHAIN_RUNS);
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({0, 3, 0, 6}, 4, 4); // fill and gemm on the same mesh (t8 MemTile column)
    int32_t *S = (int32_t *)__Runtime_Alloc(T8_BYTES); // DDR fill source: t8 image + parameter block
    int32_t *W = (int32_t *)__Runtime_Alloc(W_BYTES);
    int32_t *C = (int32_t *)__Runtime_Alloc(OUT_BYTES);
    int32_t *Dummy = (int32_t *)__Runtime_Alloc(64);
    memset(Dummy, 0, 64);
    memcpy(W, m2c_w, W_BYTES);
    uint8_t *t8 = (uint8_t *)__Runtime_AllocMemTile(T8_BYTES);
    // the a port of gemm_kacc_ep = a view of t8 (memtile_view.h): 4-byte elements, conv2_view.h view0 dims
    // (wraps 4 / 3 / 3 / 64, steps 2 / 1 / 58 / 1044 words, iteration 16 x 58 = one image row per execution)
    int32_t *XV = (int32_t *)__Runtime_MemTileView(t8, 4, 0, 16, 58, 4, 4, 2, 3, 1, 3, 58, 64, 1044);
    unsigned kmask = 0, fill_launches = 0, gemm_launches = 0;
    int band_crc = 0;
    long max_ulp = 0;
    static uint16_t o[64 * 896];
    for (int r = 0; r < MTCHAIN_RUNS; r++) {
        memcpy(S, m2c_t8, T8_IMG_BYTES);
        memset((uint8_t *)S + T8_IMG_BYTES, 0, T8_BYTES - T8_IMG_BYTES);
        memset(C, 0xa5, OUT_BYTES); // poison: an element the kernel did not write fails the crc
        t8_fill<64, T8_CW, 2, 4, 4><<<mesh>>>(S, Dummy, t8);
        kmask |= 1u, fill_launches++;
        gemm_kacc_ep<64, 576, 896, 288, 896, 64, 32, 64, 9, 14, 1, 1><<<mesh>>>(XV, W, C);
        kmask |= 2u, gemm_launches++;
        device.synchronizecpu(C, OUT_BYTES);
        memcpy(o, C, OUT_BYTES);
        long mu = 0;
        for (int i = 0; i < 64 * 896; i++) {
            const long d = labs((long)o[i] - (long)m2c_expect[i]);
            mu = d > mu ? d : mu;
        }
        max_ulp = mu > max_ulp ? mu : max_ulp;
        const uint32_t c = __Runtime_crc32(o, OUT_BYTES);
        band_crc += c == m2c_band_crc;
        printf("run %d band1 crc32=%08x expect=%08x bitexact=%d max_ulp=%ld\n", r, (unsigned)c, (unsigned)m2c_band_crc,
               (int)(c == m2c_band_crc && mu == 0), mu);
        __Runtime_mtchain_note_run();
    }
    __Runtime_MtchainStats st;
    __Runtime_mtchain_get(&st);
    const int lk = __Runtime_mtchain_check_locks(__Runtime_get_partition_dev(0));
    const int is_mt = __Runtime_IsMemTileHandle(t8);
    printf("[M2C] launches=%u fill_launches=%u kernels=%d x_shim_bytes=%llu lock_end=%s band_crc=%d/%d max_ulp=%ld "
           "t8_resident=%d hangs=%u\n",
           gemm_launches, fill_launches, (int)((kmask & 1u) + ((kmask >> 1) & 1u)), st.shim_bytes_t8,
           lk == 1 ? "init" : (lk == 0 ? "dirty" : "none"), band_crc, MTCHAIN_RUNS, max_ulp, is_mt, st.hangs);
    int rc = __Runtime_mtchain_report(__Runtime_get_partition_dev(0), __Runtime_crc32(C, OUT_BYTES));
    __Runtime_FreeMemTile(t8);
    return rc;
}
