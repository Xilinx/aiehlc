// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// gemm_plan_fp.h -- the floating point microkernel of gemm_plan_body.cc (GP_DTYPE 2 bf16, 3 fp16, 4 bf32, 5
// fp32): one K chunk of a 64 x 64 output tile. Pure compute, like gemm_plan_tile.h: the blocks come from
// aie::load_buffer in the kernel, which the compiler serves from the dataflow plan on the core and from the
// trace harness on x86.
//   bf16 / fp16 / bf32: mmul<8, 8, 8, T, T, accfloat> (two mac_4x8_8x8 = 256 MAC / cycle), 2 x 2 blocks;
//   fp32: mmul<4, 8, 4, float, float, accfloat> (mac_4x8_8x4_fp32, the core's emulated fp32 path), 1 x 1.
// fp32 partial sums: in F (core memory, or the fp32 C tile itself), the output type at the last K chunk.
#ifndef GEMM_PLAN_FP_H
#define GEMM_PLAN_FP_H
// AIE code only: the core compile (chess) and the x86 trace (aie_api_x86emu.h); the host / front-end parses
// skip it, as they skip the kernel body that calls it
#if GP_DTYPE != 1 && (defined(__chess__) || defined(AIE_API_X86EMU_H))
#if GP_DTYPE == 3
typedef float16 GpIn;
#elif GP_DTYPE == 5
typedef float GpIn;
#else
typedef bfloat16 GpIn;
#endif
#if GP_DTYPE == 5
#define FP_BR 4 /* A rows / B columns of one mmul block */
#else
#define FP_BR 8
#endif
#define FP_BLK (FP_BR * 8) /* elements of one operand block (BR x 8 k), and of one C block / 2 (BR x BR) */
typedef aie::mmul<FP_BR, 8, FP_BR, GpIn, GpIn, accfloat> FpMM;
// operand block (row block r of the chunk, k block kb): the first half of the row blocks in part 0
#define BF_OP(p0, p1, r, kb, nrb)                                                                                      \
    (((r) / ((nrb) / 2) ? (p1) : (p0)) + (((r) % ((nrb) / 2)) * (GP_KCE / 8) + (kb)) * FP_BLK)

// K chunk k of the tile: a0p / a1p, b0p / b1p the two row parts of the A / B chunk; F the fp32 partial sums,
// yb the output tile (written at the last chunk when C is 16-bit)
static inline void gp_fp_chunk(float *F, int8_t *yb, const GpIn *a0p, const GpIn *a1p, const GpIn *b0p, const GpIn *b1p,
                               int k) {
#if GP_DTYPE == 5
    // fp32: one accumulator per block. The emulated fp32 mmul (8 element-wise MACs + shuffles per call) is the
    // cost either way: 2 x 2 and 1 x 1 measured the same 977 ms (skill gemmplandtypes)
    for (int mi = 0; mi < KA_TM / FP_BR; mi++)
        for (int ni = 0; ni < KA_TN / FP_BR; ni++) {
            float *f00 = F + (mi * (KA_TN / FP_BR) + ni) * (FP_BR * FP_BR);
            FpMM c00;
            if (k == 0) {
                c00 = FpMM(aie::zeros<accfloat, FP_BR * FP_BR>());
            } else {
                aie::accum<accfloat, FP_BR * FP_BR> q0;
                q0.from_vector(aie::load_v<FP_BR * FP_BR>(f00));
                c00 = FpMM(q0);
            }
            for (int kb = 0; kb < GP_KCE / 8; kb++)
                c00.mac(aie::load_v<FP_BLK>(BF_OP(a0p, a1p, mi, kb, KA_TM / FP_BR)),
                        aie::load_v<FP_BLK>(BF_OP(b0p, b1p, ni, kb, KA_TN / FP_BR)));
            aie::store_v(f00, c00.to_vector<float>());
        }
#else
    // 2 x 2 blocks of explicit accumulators (an array of mmul indexed in loops measured 8x slower:
    // 2 x 4 as cc[2][4] took bf16 from 7.0 to 58 ms)
    for (int mi = 0; mi < KA_TM / FP_BR; mi += 2)
        for (int ni = 0; ni < KA_TN / FP_BR; ni += 2) {
            // C tile [mi][ni][BR m][BR n]
            float *f00 = F + (mi * (KA_TN / FP_BR) + ni) * (FP_BR * FP_BR), *f01 = f00 + FP_BR * FP_BR;
            float *f10 = f00 + (KA_TN / FP_BR) * (FP_BR * FP_BR), *f11 = f10 + FP_BR * FP_BR;
            FpMM c00, c01, c10, c11;
            if (k == 0) {
                const aie::accum<accfloat, FP_BR * FP_BR> z = aie::zeros<accfloat, FP_BR * FP_BR>();
                c00 = FpMM(z);
                c01 = FpMM(z);
                c10 = FpMM(z);
                c11 = FpMM(z);
            } else {
                aie::accum<accfloat, FP_BR * FP_BR> q0, q1, q2, q3;
                q0.from_vector(aie::load_v<FP_BR * FP_BR>(f00));
                q1.from_vector(aie::load_v<FP_BR * FP_BR>(f01));
                q2.from_vector(aie::load_v<FP_BR * FP_BR>(f10));
                q3.from_vector(aie::load_v<FP_BR * FP_BR>(f11));
                c00 = FpMM(q0);
                c01 = FpMM(q1);
                c10 = FpMM(q2);
                c11 = FpMM(q3);
            }
            for (int kb = 0; kb < GP_KCE / 8; kb++) {
                const aie::vector<GpIn, FP_BLK> va0 = aie::load_v<FP_BLK>(BF_OP(a0p, a1p, mi, kb, KA_TM / FP_BR));
                const aie::vector<GpIn, FP_BLK> va1 = aie::load_v<FP_BLK>(BF_OP(a0p, a1p, mi + 1, kb, KA_TM / FP_BR));
                const aie::vector<GpIn, FP_BLK> vb0 = aie::load_v<FP_BLK>(BF_OP(b0p, b1p, ni, kb, KA_TN / FP_BR));
                const aie::vector<GpIn, FP_BLK> vb1 = aie::load_v<FP_BLK>(BF_OP(b0p, b1p, ni + 1, kb, KA_TN / FP_BR));
                c00.mac(va0, vb0);
                c01.mac(va0, vb1);
                c10.mac(va1, vb0);
                c11.mac(va1, vb1);
            }
#if GP_OES == 2
            if (k == SH_NK - 1) { // last chunk: the 16-bit output (RNE) straight into the tile
#if GP_DTYPE == 3
                typedef float16 GpOut;
#else
                typedef bfloat16 GpOut;
#endif
                GpOut *o = (GpOut *)yb + (mi * (KA_TN / FP_BR) + ni) * (FP_BR * FP_BR);
                aie::store_v(o, c00.to_vector<GpOut>());
                aie::store_v(o + FP_BR * FP_BR, c01.to_vector<GpOut>());
                aie::store_v(o + (KA_TN / FP_BR) * (FP_BR * FP_BR), c10.to_vector<GpOut>());
                aie::store_v(o + (KA_TN / FP_BR) * (FP_BR * FP_BR) + FP_BR * FP_BR, c11.to_vector<GpOut>());
                continue;
            }
#endif
            aie::store_v(f00, c00.to_vector<float>());
            aie::store_v(f01, c01.to_vector<float>());
            aie::store_v(f10, c10.to_vector<float>());
            aie::store_v(f11, c11.to_vector<float>());
        }
#endif
}
#endif
#endif
