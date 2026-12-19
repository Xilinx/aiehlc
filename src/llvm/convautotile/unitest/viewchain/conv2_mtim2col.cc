/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * megak M1.3.2.2 Pm: resnet18 layer1.0.conv2, ALL 4 bands of t8, route A (gemm_kacc_ep_aff). X of band b is read
 * from the RESIDENT t8 band b in MemTile column b through ONE affine MemTile view -- no X tensor in DDR, no host
 * im2col, no parameter chunk on the a port. Previous form (M1.3.2.1.2 Pm, 1 band): gemm_kacc_ep + parameter chunk,
 * t8 = __Runtime_AllocMemTile(T8_BYTES) placed by the consumer's core-group column.
 * This form (M1.3.2.2.1.1 Pl): ONE resident handle t8 = __Runtime_AllocMemTile(M2C_MEMTILES * T8_BYTES) = one
 * time-shared band slot in EACH of the 4 MemTiles: copy g (bytes [g * T8_BYTES, (g + 1) * T8_BYTES)) is written by
 * core row group g and lives in MemTile (g,1) at local 0 (aiehlc places a partition that would end past 512 KB at
 * local 0). Per launch all 4 core rows read the SAME band, so every MemTile must hold the whole band (the channel-
 * split fill of 88269ab put 73728 B = 16 channels in each MemTile while the view reads all 64: rejected by aiehlc,
 * MemTilePlace). Older forms: SetBands 4 x slot (b549fdb, slot b >= 1 past 512 KB), one 295168 B slot (88269ab).
 *
 *   band b in the slot (time-shared; copy g of t8 in MemTile (g,1)), b = 0..3: the band's pairpix image at pitch 64 (im2col_bd_probe.py
 *          --target kacc_ep_aff --bands 4 --band b --emit-view, CONV2_AFF_LAYOUT pairpix_c64x18x64):
 *          int32 [64 c][18 rows][64 s], P[c][rr][s] = (xpad[c][14b-2+rr][s] | xpad[c][14b-2+rr][s+1] << 16),
 *          s = image col + 1 (s = 0 and s >= 57 zero), rows outside the image 0 -> 73728 words = 294912 B per band.
 *   XV_b = __Runtime_MemTileView(t8_b, 4, 0, 64, 16, 4,  8, 2,  64, 1152,  3, 1,  3, 64): the ONE view BD of the
 *          header (aport_aff: len 4608, wraps [8, 64, 3], steps [2, 1152, 1, 64], iteration 64 x 16 = one 16-px tile
 *          per execution) = gemm_kacc_ep_aff's a-port stream [64 tiles][9 taps][64 c][8 pair words], K in tap order.
 *   WB_b = DDR b port [64][32 + 288]: cols 0..31 of each 16-row block = the parameter block (bias fp32[64] + the
 *          band's row mask u32[16]) = window 0 of the kernel's b walk, cols 32.. = W (tap order) pre-tiled as the
 *          mmul's left operand (kacc_ep_ddr.cc -DKEP_AFF build_w_aff).
 *   per run r, per band b (one fill per band per run):
 *          t8_fill<256, 1152, 4, 4, 4>(S_b, Dummy, t8)   S_b = 4 copies of band b's image: core row group g writes
 *                                                        copy g -> MemTile (g,1) holds the whole band (16 windows of
 *                                                        {4, 288} per core = 32 FULL tokens per MemTile per launch)
 *          gemm_kacc_ep_aff<64, 576, 1024, 288, 1024, 64, 32, 64, 9, 16, 1, 1>(XV_b, WB_b, C_b)
 *   aiehlc lowers XV_b per MemTile: MemTile (g,1) feeds core row 3+g and streams ONLY that row's slice = view
 *   iterations (tiles) 16g .. 16g+15 (offset 16g x 64 B, iter_wrap 16, start repeat 16) = 294912 B, reading the band
 *   its own MemTile holds; locks back at init after each fill + gemm pair.
 *   MTCHAIN_RUNS = 2 -> launches = 8 (gemm), fill_launches = 8, kernels = 2, bands = 4, memtiles = 4.
 *   Kernel unchanged (gemm_kacc_kernel.cc, 700209f): default GEMM_KACC_EP_SCALAR_ACC = gemm_kacc_ep_aff_sacc arithmetic
 *   (bit-exact to the bf16 model); -DM2C_ACC_MMUL = the mmul accumulator build.
 *   x86 twin of every band's view (x86sim_native, bit-exact vs convchain_ref aff_bands band b):
 *     im2col_bd_probe.py --target kacc_ep_aff --bands 4 --band b --emit-view H_b
 *     ai_kernels/conv_chain_ep_sim.sh --sim x86sim_native --stage conv2_aff --x-from-view H_b
 *   Output: the c port still lands in DDR in tile order (GAP 34a07d / 9562d8): host un-permute per {16 ch, 16 px}
 *   window as kacc_ep_ddr.cc to_ch_px (-DKEP_AFF, 1c0169f).
 *   No aie-rt (XAie) call in this source: shim bytes of X (must be 0), lock check and hangs come from the runtime.
 *
 * Data: conv2_mtim2col_data.h (checked in as an all-zero compile stub; the board run overwrites it with the real data
 *   from convchain_ref.py --korder tap --pitch 64 --bands 4): m2c_t8[4][73728] (u32, the per-band layout above),
 *   m2c_w[64 * 576] (bf16 W, K in tap order, raw), m2c_bias_bits[64] (fp32 bits), m2c_rowmask[4][16] (1 = band row in
 *   the image), m2c_expect[4][64 * 1024] (bf16 out[ch][px] of convchain_ref aff_bands band b), m2c_band_crc[4].
 * Board output:
 *   run <r> band<b> crc32=<out> expect=<model> bitexact=0|1 max_ulp=<n>
 *   [M2C] bands=4 memtiles=4 launches= fill_launches= kernels= x_shim_bytes= lock_end=init|dirty|none
 *         band_crc=<n>/<runs*bands> max_ulp= t8_resident= hangs=
 ******************************************************************************/
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "conv2_mtim2col_data.h"

#pragma aie_debug_level(2 | AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)

#define GEMM_KACC_EP_AFF
#define GEMM_KACC_EP_RELU 0
#ifndef M2C_ACC_MMUL
#define GEMM_KACC_EP_SCALAR_ACC
#endif
// KERNELS: the library kernels, verbatim.
#include "../../../../src/aiednn/gemm/gemm_kacc_kernel.cc"
#include "../../../../src/aiednn/gemm/t8_fill_kernel.cc"

#define M2C_BANDS 4
#define M2C_CH 64
#define M2C_KW 288                        // int32 per X / W row (576 bf16)
#define M2C_PX 1024                       // 16 band rows x pitch 64
#define T8_CW 1152                        // t8 band as the fill's int32 [64 c][18 rows x 64] (1152 = 4 x 288)
#define T8_WORDS (64 * T8_CW)             // 73728 = CONV2_AFF_END_WORD
#define T8_BYTES (T8_WORDS * 4)           // 294912 = CONV2_AFF_T8_BYTES
#define WB_BYTES (M2C_CH * (32 + M2C_KW) * 4) // 81920
#define OUT_BYTES (M2C_CH * M2C_PX * 2)   // bf16 out[64][1024]
#define MTCHAIN_RUNS 2
#define M2C_MEMTILES 4                    // = mesh rows: core row group g -> MemTile (g,1)
#define S_BYTES (M2C_MEMTILES * T8_BYTES) // fill source: one copy of the band image per MemTile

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
// aie_runtime.h: resident MemTile tensor + banding (band b of the handle -> MemTile b)
void *__Runtime_AllocMemTile(__SIZE_TYPE__ bytes);
int __Runtime_MemTileSetBands(void *handle, unsigned int band_bytes, unsigned int local_base);
// memtile_view.h / aie_runtime.h: resident handle + affine view (<= 4 dims + iteration) -> ONE MemTile MM2S BD
void *__Runtime_MemTileView(void *handle, uint32_t elem_bytes, uint32_t offset, uint32_t iter_wrap,
                            uint32_t iter_step, uint32_t ndims, ...);

// W [64][576] bf16 -> 8x8 mmul left-operand tiles per 16-row x 64-k chunk (kacc_ep_ddr.cc kep_pretile, TR = 1)
static void m2c_pretile_w(const uint16_t *src, uint16_t *dst, int dst_ld) {
    const int k = 576, tk = 64;
    for (int r0 = 0; r0 < M2C_CH; r0 += 16)
        for (int k0 = 0; k0 < k; k0 += tk)
            for (int p = 0; p < 16 * tk; p++) {
                const int tile = p / 64, in = p % 64, half = tile / (tk / 8), kb = tile % (tk / 8);
                const int r = half * 8 + in / 8, kk = kb * 8 + in % 8;
                dst[(size_t)(r0 + p / tk) * dst_ld + k0 + p % tk] = src[(size_t)(r0 + r) * k + k0 + kk];
            }
}
// b port of band b (kacc_ep_ddr.cc build_w_aff): parameter block per 16-row block + pre-tiled W
static void m2c_build_wb(int32_t *wb, int b) {
    memset(wb, 0, WB_BYTES);
    uint32_t pw[512];
    memset(pw, 0, sizeof(pw));
    for (int q = 0; q < M2C_CH; q++)
        pw[q] = m2c_bias_bits[q];
    for (int r = 0; r < M2C_PX / 64; r++)
        pw[M2C_CH + r] = m2c_rowmask[b][r] ? 1u : 0u;
    for (int blk = 0; blk < M2C_CH / 16; blk++)
        for (int i = 0; i < 512; i++)
            ((uint32_t *)wb)[(size_t)(16 * blk + i / 32) * (32 + M2C_KW) + i % 32] = pw[i];
    m2c_pretile_w(m2c_w, (uint16_t *)(wb + 32), 2 * (32 + M2C_KW));
}
// c port -> out[ch][px]: core (A, B) lands in DDR block rows 16*A.., cols 256*B.., windows {16 ch, 16 px} in tile
// order (kacc_ep_ddr.cc to_ch_px -DKEP_AFF, palmyra213 KEP_SEGMAP)
static void m2c_unpermute(const uint16_t *w, uint16_t *o) {
    for (int A = 0; A < 4; A++)
        for (int B = 0; B < 4; B++)
            for (int t = 0; t < 16; t++)
                for (int m = 0; m < 16; m++)
                    memcpy(o + (size_t)(16 * B + m) * M2C_PX + 256 * A + 16 * t,
                           w + (size_t)(16 * A + t) * M2C_PX + 256 * B + 16 * m, 16 * sizeof(uint16_t));
}

// HOST
int main() {
    printf("=== conv2_mtim2col: r18 layer1.0.conv2 route A, bands=%d, X of band b from the band slot resident in all 4 MemTiles "
           "via ONE MemTile view, runs=%d ===\n",
           M2C_BANDS, MTCHAIN_RUNS);
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({0, 3, 0, 6}, 4, 4);
    int32_t *Dummy = (int32_t *)__Runtime_Alloc(64);
    memset(Dummy, 0, 64);
    // band b: DDR fill source S_b (4 copies), b port WB_b, output C_b, a-port view XV_b of the band slot
    int32_t *S0 = (int32_t *)__Runtime_Alloc(S_BYTES);
    int32_t *S1 = (int32_t *)__Runtime_Alloc(S_BYTES);
    int32_t *S2 = (int32_t *)__Runtime_Alloc(S_BYTES);
    int32_t *S3 = (int32_t *)__Runtime_Alloc(S_BYTES);
    int32_t *WB0 = (int32_t *)__Runtime_Alloc(WB_BYTES);
    int32_t *WB1 = (int32_t *)__Runtime_Alloc(WB_BYTES);
    int32_t *WB2 = (int32_t *)__Runtime_Alloc(WB_BYTES);
    int32_t *WB3 = (int32_t *)__Runtime_Alloc(WB_BYTES);
    int32_t *C0 = (int32_t *)__Runtime_Alloc(OUT_BYTES);
    int32_t *C1 = (int32_t *)__Runtime_Alloc(OUT_BYTES);
    int32_t *C2 = (int32_t *)__Runtime_Alloc(OUT_BYTES);
    int32_t *C3 = (int32_t *)__Runtime_Alloc(OUT_BYTES);
    // ONE resident handle t8 = M2C_MEMTILES copies of the band image: copy g is the time-shared band slot of MemTile
    // (g,1), at local 0 (the view's last 16-px tile reads one junk word past the image (c 63, kh 2, col 64): local
    // 294912, inside the MemTile and inside the handle). The 4 bands time-share the slots: per band fill t8 from S_b
    // (every MemTile gets the whole band), then gemm_kacc_ep_aff reads X of that band through the MemTile view, each
    // MemTile streaming its core row's slice (X never crosses the shim).
    uint8_t *t8 = (uint8_t *)__Runtime_AllocMemTile(M2C_MEMTILES * T8_BYTES);
    // a port of gemm_kacc_ep_aff = a view of t8_b: 4-byte elements, offset 0, iteration 64 x 16 words (one 16-px
    // tile per execution), dims (wrap, step): u (8, 2), c (64, 1152), kw (3, 1), kh (3, 64) = conv2_aff_view_b<b>.h
    int32_t *XV0 = (int32_t *)__Runtime_MemTileView(t8, 4, 0, 64, 16, 4, 8, 2, 64, 1152, 3, 1, 3, 64);
    int32_t *XV1 = (int32_t *)__Runtime_MemTileView(t8, 4, 0, 64, 16, 4, 8, 2, 64, 1152, 3, 1, 3, 64);
    int32_t *XV2 = (int32_t *)__Runtime_MemTileView(t8, 4, 0, 64, 16, 4, 8, 2, 64, 1152, 3, 1, 3, 64);
    int32_t *XV3 = (int32_t *)__Runtime_MemTileView(t8, 4, 0, 64, 16, 4, 8, 2, 64, 1152, 3, 1, 3, 64);
    int32_t *S[M2C_BANDS] = {S0, S1, S2, S3};
    int32_t *WB[M2C_BANDS] = {WB0, WB1, WB2, WB3};
    int32_t *C[M2C_BANDS] = {C0, C1, C2, C3};
    for (int b = 0; b < M2C_BANDS; b++)
        m2c_build_wb(WB[b], b);
    unsigned kmask = 0, fill_launches = 0, gemm_launches = 0;
    int band_crc = 0, is_mt = 1;
    long max_ulp = 0;
    static uint16_t o[M2C_CH * M2C_PX];
    for (int r = 0; r < MTCHAIN_RUNS; r++) {
        for (int b = 0; b < M2C_BANDS; b++) {
            for (int g = 0; g < M2C_MEMTILES; g++) // fill source: the band image once per MemTile
                memcpy(S[b] + (size_t)g * T8_WORDS, m2c_t8[b], T8_BYTES);
            memset(C[b], 0xa5, OUT_BYTES); // poison: an element the kernel did not write fails the crc
        }
        t8_fill<256, 1152, 4, 4, 4><<<mesh>>>(S0, Dummy, t8);
        gemm_kacc_ep_aff<64, 576, 1024, 288, 1024, 64, 32, 64, 9, 16, 1, 1><<<mesh>>>(XV0, WB0, C0);
        t8_fill<256, 1152, 4, 4, 4><<<mesh>>>(S1, Dummy, t8);
        gemm_kacc_ep_aff<64, 576, 1024, 288, 1024, 64, 32, 64, 9, 16, 1, 1><<<mesh>>>(XV1, WB1, C1);
        t8_fill<256, 1152, 4, 4, 4><<<mesh>>>(S2, Dummy, t8);
        gemm_kacc_ep_aff<64, 576, 1024, 288, 1024, 64, 32, 64, 9, 16, 1, 1><<<mesh>>>(XV2, WB2, C2);
        t8_fill<256, 1152, 4, 4, 4><<<mesh>>>(S3, Dummy, t8);
        gemm_kacc_ep_aff<64, 576, 1024, 288, 1024, 64, 32, 64, 9, 16, 1, 1><<<mesh>>>(XV3, WB3, C3);
        kmask |= 3u, fill_launches += M2C_BANDS, gemm_launches += M2C_BANDS;
        for (int b = 0; b < M2C_BANDS; b++)
            device.synchronizecpu(C[b], OUT_BYTES);
        for (int b = 0; b < M2C_BANDS; b++) {
            m2c_unpermute((const uint16_t *)C[b], o);
            long mu = 0;
            for (int i = 0; i < M2C_CH * M2C_PX; i++) {
                const long d = labs((long)o[i] - (long)m2c_expect[b][i]);
                mu = d > mu ? d : mu;
            }
            max_ulp = mu > max_ulp ? mu : max_ulp;
            const uint32_t c = __Runtime_crc32(o, OUT_BYTES);
            band_crc += c == m2c_band_crc[b];
            printf("run %d band%d crc32=%08x expect=%08x bitexact=%d max_ulp=%ld\n", r, b, (unsigned)c,
                   (unsigned)m2c_band_crc[b], (int)(c == m2c_band_crc[b] && mu == 0), mu);
        }
        __Runtime_mtchain_note_run();
    }
    __Runtime_MtchainStats st;
    __Runtime_mtchain_get(&st);
    const int lk = __Runtime_mtchain_check_locks(__Runtime_get_partition_dev(0));
    is_mt = __Runtime_IsMemTileHandle(t8) ? 1 : 0;
    printf("[M2C] bands=%d memtiles=%d launches=%u fill_launches=%u kernels=%d x_shim_bytes=%llu lock_end=%s "
           "band_crc=%d/%d max_ulp=%ld t8_resident=%d hangs=%u\n",
           M2C_BANDS, M2C_BANDS, gemm_launches, fill_launches, (int)((kmask & 1u) + ((kmask >> 1) & 1u)),
           st.shim_bytes_t8, lk == 1 ? "init" : (lk == 0 ? "dirty" : "none"), band_crc, MTCHAIN_RUNS * M2C_BANDS,
           max_ulp, is_mt, st.hangs);
    int rc = __Runtime_mtchain_report(__Runtime_get_partition_dev(0), __Runtime_crc32(C3, OUT_BYTES));
    __Runtime_FreeMemTile(t8);
    return rc;
}
