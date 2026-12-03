/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// qwen_gemv_kernel.cc -- included by qwen_gemv.cc (self test ELF) and qwen_gemv_lib.cc (library for the engine).
// qwen small-M int4 GEMM on the 4 x 4 mesh: one launch is y[4096 rows][M] = W[4096 x 4096] . x[M x 4096]
// with W in the qwen blob's Q4G64 layout (src/APP/qwen/engine/qwen_blob.h): per row block of 16 rows,
// 4 chunks of 16 K-groups (64 K each), a chunk = 16 x 512 B int4 tiles then 16 x 32 B bf16 row scales.
// Core c (mesh row-major) owns row blocks c * QG_U .. c * QG_U + QG_U - 1: its weights are one contiguous
// range, streamed once. x (M tokens, int8 per 64 with a float scale) is held by every core, in two halves of
// 32 K groups each: int8 tiles [32 groups][4][M][16] (8192 B), then the scales [32 groups][M] fp32 (512 B).
// y per row block: [M][16] fp32. The math is qw_matmul_cpu's: per group int32 sum, times w_scale x x_scale.
// Written as the data is laid out -- w = the launch's chunks [row block][k chunk][8704 B], x whole, y = row
// blocks -- and the compiler derives the DMA: w's dim 0 follows the linear core index 4 pm + pn (routed as a
// 2-D view), w is fed one stream per core through a MemTile ring, rings and BD dims are picked by the plan
// (skill naturalkernelplan). The DDR order of w is the plan's: qwen_convert.py applies the generated
// aiehlc_plan_arrange to every launch; y lands row-block order as declared (no output_tile_major).
#include "qwen_gemv_host.h"
#pragma aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)
#pragma control_plan_op_control_packet
#pragma control_packet_mode(aot)
#pragma KERNELCONFIGOFFLOAD
#ifdef QG_PERSISTENT
#pragma persistent_kernel
#endif

#ifndef QG_K /* K of one launch = the model's hidden size (4096: 9B, 2048: 2B); a multiple of 2048 */
#define QG_K 4096
#endif
#define QG_M 4
#ifndef QG_MR /* the mesh: QG_MR rows x QG_MC columns of cores, QG_MR x QG_MC x QG_U = 256 row blocks */
#define QG_MR 4
#endif
#ifndef QG_MC
#define QG_MC 4
#endif
#ifndef QG_U /* row blocks per core: a launch is QG_MR x QG_MC x QG_U row blocks of 16 rows (256 = 4096 rows) */
#define QG_U (256 / (QG_MR * QG_MC))
#endif
#ifndef QG_PCOL /* the partition's first column: the control-packet column, the mesh in the QG_MC columns after it */
#define QG_PCOL 2
#endif
#ifndef QG_PCOL_END /* the partition's last column: wider than the mesh when w is read from other columns' shims */
#define QG_PCOL_END (QG_PCOL + QG_MC)
#endif
#define QG_CH (QG_K / 1024) /* K chunks (16 groups of 64 K) per row block */
#define QG_CB 8704
#define QG_XH 8704 /* x: halves of 32 K groups -- tiles (8192 B), then scales (512 B) */
#define QG_XB (QG_K / 2048 * QG_XH)
#define QG_YB 256
#define QG_NRB (QG_MR * QG_MC * QG_U) /* row blocks per launch */
#define QG_NCH (QG_NRB * QG_CH)       /* chunks per launch */

// w: one stream per core through a MemTile FIFO; x: the same block for every core, multicast, held once
#define QG_OPTS_W {.depth = 2, .stage = aie::stage::memtile_ring, .align = 64}
#define QG_OPTS_X {.depth = 1, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .align = 64}

#if defined(__chess__)
// one 64-K group: 4 x mmul<4,16,16> int8 x int4, then acc += float(c) * (x_scale[m] * w_scale[n])
#define QG_GROUP(acc, wt, ws, xt, xs)                                                                                  \
    do {                                                                                                               \
        aie::mmul<4, 16, 16, int8_t, int4> mm_;                                                                        \
        mm_.mul(aie::load_v<64>(xt), aie::load_v<128>(wt).cast_to<int4>());                                            \
        mm_.mac(aie::load_v<64>((xt) + 64), aie::load_v<128>((wt) + 128).cast_to<int4>());                             \
        mm_.mac(aie::load_v<64>((xt) + 128), aie::load_v<128>((wt) + 256).cast_to<int4>());                            \
        mm_.mac(aie::load_v<64>((xt) + 192), aie::load_v<128>((wt) + 384).cast_to<int4>());                            \
        const aie::vector<float, 64> cf_ = aie::to_float(mm_.to_vector<int32_t>(), 0);                                 \
        const aie::accum<accfloat, 16> wsa_(aie::load_v<16>((const bfloat16 *)(ws)));                                  \
        const aie::vector<float, 16> wsf_ = wsa_.to_vector<float>();                                                   \
        const aie::vector<float, 64> sv_ =                                                                             \
            aie::concat(aie::mul(wsf_, (xs)[0]).to_vector<float>(), aie::mul(wsf_, (xs)[1]).to_vector<float>(),        \
                        aie::mul(wsf_, (xs)[2]).to_vector<float>(), aie::mul(wsf_, (xs)[3]).to_vector<float>());       \
        acc = aie::mac(acc, cf_, sv_);                                                                                 \
    } while (0)
#ifdef QG_NOCOMPUTE /* diagnostic: the same data movement, no math (measures the DMA path; results are wrong) */
#undef QG_GROUP
#define QG_GROUP(acc, wt, ws, xt, xs) (void)(wt)
#endif
// QG_EPI2: the scales as 64-lane vectors, (sum x x scale) x w scale. Cheaper per group, but the rounding order
// differs from the default: results agree only to within the fp32 rounding (the engine's tokens can differ).
#ifdef QG_EPI2
#undef QG_GROUP
#define QG_SV_(ws, xs, wsr_, xsr_)                                                                                     \
    const aie::vector<float, 16> wsf_ =                                                                                \
        aie::accum<accfloat, 16>(aie::load_v<16>((const bfloat16 *)(ws))).to_vector<float>();                          \
    const aie::vector<float, 64> wsr_ = aie::concat(wsf_, wsf_, wsf_, wsf_);                                           \
    const aie::vector<float, 64> xsr_ =                                                                                \
        aie::concat(aie::broadcast<float, 16>((xs)[0]), aie::broadcast<float, 16>((xs)[1]),                            \
                    aie::broadcast<float, 16>((xs)[2]), aie::broadcast<float, 16>((xs)[3]))
#define QG_MM_(mm_, wt, xt)                                                                                            \
    aie::mmul<4, 16, 16, int8_t, int4> mm_;                                                                            \
    mm_.mul(aie::load_v<64>(xt), aie::load_v<128>(wt).cast_to<int4>());                                                \
    mm_.mac(aie::load_v<64>((xt) + 64), aie::load_v<128>((wt) + 128).cast_to<int4>());                                 \
    mm_.mac(aie::load_v<64>((xt) + 128), aie::load_v<128>((wt) + 256).cast_to<int4>());                                \
    mm_.mac(aie::load_v<64>((xt) + 192), aie::load_v<128>((wt) + 384).cast_to<int4>())
#define QG_GROUP(acc, wt, ws, xt, xs)                                                                                  \
    do {                                                                                                               \
        QG_MM_(mm_, wt, xt);                                                                                           \
        QG_SV_(ws, xs, wsr_, xsr_);                                                                                    \
        const aie::vector<float, 64> cf_ = aie::to_float(mm_.to_vector<int32_t>(), 0);                                 \
        acc = aie::mac(acc, aie::mul(cf_, xsr_).to_vector<float>(), wsr_);                                             \
    } while (0)
#endif
#define QG_ACC_LOAD(acc, p) aie::accum<accfloat, 64> acc(aie::load_v<64>(p))
#define QG_ACC_SAVE(p, acc) aie::store_v((p), (acc).to_vector<float>())
#define QG_COPY_OUT(o, p) aie::store_v((float *)(o), aie::load_v<64>(p))
#else
// the same math, scalar (x86 trace / emulation)
#define QG_GROUP(acc, wt, ws, xt, xs)                                                                                  \
    do {                                                                                                               \
        for (int m_ = 0; m_ < QG_M; m_++)                                                                              \
            for (int n_ = 0; n_ < 16; n_++) {                                                                          \
                int32_t d_ = 0;                                                                                        \
                for (int k_ = 0; k_ < 64; k_++) {                                                                      \
                    const int e_ = (k_ % 16) * 16 + n_, b_ = (wt)[(k_ / 16) * 128 + e_ / 2];                           \
                    const int v_ = (e_ & 1) ? ((b_ >> 4) & 15) : (b_ & 15);                                            \
                    d_ += (v_ >= 8 ? v_ - 16 : v_) * (xt)[(k_ / 16) * 64 + m_ * 16 + k_ % 16];                         \
                }                                                                                                      \
                const uint32_t u_ = (uint32_t)((const uint8_t *)(ws))[2 * n_ + 1] << 24 |                              \
                                    (uint32_t)((const uint8_t *)(ws))[2 * n_] << 16;                                   \
                float w_;                                                                                              \
                memcpy(&w_, &u_, 4);                                                                                   \
                acc[m_ * 16 + n_] += (float)d_ * (w_ * (xs)[m_]);                                                      \
            }                                                                                                          \
    } while (0)
#define QG_ACC_LOAD(acc, p) float *acc = (p)
#define QG_ACC_SAVE(p, acc) (void)(acc)
#define QG_COPY_OUT(o, p) memcpy((o), (p), QG_YB)
#endif

// Attention mode (4 x 8 mesh only: QG_U x 64 = QT_NQ x QT_D outputs per core). The same launch, other contents:
//   x: word 0 of the first half's scale area (byte 8192) is QT_MAGIC (a NaN: never a scale). Then words: 1 flags
//      (1: first launch of this attention, 2: last), 2 the launch's first cache slot, 4..7 per query its limit
//      (slots below it are visible), 8..11 per query one more visible slot (or -1); at byte 8192 + 64 the query
//      exponents [16 heads][4] int32 (e << 23; the base-2 logit is the int8 dot product x 2^(K + query exponent):
//      the host folds log2(e) / sqrt(D) into the query's quantization step). The tile areas hold the queries, int8
//      [16 heads][16 blocks of 16 dims][4 queries][16] (the A operand of mmul<4,16,8>).
//   w: per core 32 chunks = 512 cache slots of its head's K / V head; a chunk is 16 slots: K as
//      [2 groups of 8 slots][16 blocks of 16 dims][dim][slot] int8, V as [32 blocks of 8 dims][slot][dim] int8
//      (the B operands), then int32 exponents (e << 23) K[16], V[16]: a vector is its int8 values x 2^e.
//   Core c: head c / 2, queries (c % 2) x 2 and + 1. y: [32 blocks of 8 dims][2 queries][8] fp32 =
//      softmax(q . K) V over the visible slots of all launches since the first; the sum runs online (running
//      maximum), p x V in int8 per chunk against a power of two; 1 / sum and the last multiply in bf16.
#define QT_MAGIC 0x7fc0a771u
#define QT_D 256
#define QT_TOK 16
#define QT_NQ 2
#define QT_KEY_NONE ((int32_t)0x8EB60D35) /* -1e30f as an ordered integer: an invisible slot, "no maximum yet" */
#define QT_KEY_LOW ((int32_t)0xBD37FFFF)  /* -100.0f: 2^t below it counts as 2^-100 */
#if defined(__chess__)
/* No fp32 multiply anywhere (the core emulates it with a lot of code): every scale is a power of two, applied by
 * adding to the exponent field of the float's bits; 2^r, |r| <= 1/2, is a bf16 polynomial (native multiplies). */
#define QT_I16(x) aie::broadcast<int32, 16>(x)
/* float bits <-> an integer with the floats' order (its own inverse) */
#define QT_ORD(v) aie::bit_xor((v), aie::bit_and(aie::downshift((v), 31), QT_I16(0x7fffffff)))
#define QT_AF16(...) qt_af16(__VA_ARGS__) /* a float vector as an accumulator (a lambda in the kernel body) */
#define QT_AF32(...) qt_af32(__VA_ARGS__)
/* round to the nearest integer (|x| < 2^22): adding 1.5 x 2^23 leaves the integer in the mantissa */
#define QT_RND(x)                                                                                                      \
    aie::sub(aie::add(QT_AF16(x), QT_AF16(QT_I16(0x4B400000).cast_to<float>())).to_vector<float>().cast_to<int32>(),   \
             QT_I16(0x4B400000))
#define QT_MAX16(v)                                                                                                    \
    do {                                                                                                               \
        v = aie::max(v, aie::shuffle_down(v, 8));                                                                      \
        v = aie::max(v, aie::shuffle_down(v, 4));                                                                      \
        v = aie::max(v, aie::shuffle_down(v, 2));                                                                      \
        v = aie::max(v, aie::shuffle_down(v, 1));                                                                      \
    } while (0)
#define QT_BF(c) aie::broadcast<bfloat16, 16>(bfloat16(c))
/* one chunk at wb whose first cache slot is slot0 */
#define QT_CHUNK(wb, slot0)                                                                                            \
    do {                                                                                                               \
        aie::mmul<4, 16, 8, int8_t, int8_t> m0_, m1_;                                                                  \
        /* (vector loads are aligned: this core's two query rows come to rows 0, 1 by a shift, not by the pointer) */  \
        m0_.mul(aie::shuffle_down(aie::load_v<64>(qt_xq), qt_q0 * 16), aie::load_v<128>(wb));                          \
        m1_.mul(aie::shuffle_down(aie::load_v<64>(qt_xq), qt_q0 * 16), aie::load_v<128>((wb) + 2048));                 \
        for (int db_ = 1; db_ < 16; db_++) {                                                                           \
            const aie::vector<int8, 64> qa_ = aie::shuffle_down(aie::load_v<64>(qt_xq + db_ * 64), qt_q0 * 16);        \
            m0_.mac(qa_, aie::load_v<128>((wb) + db_ * 128));                                                          \
            m1_.mac(qa_, aie::load_v<128>((wb) + 2048 + db_ * 128));                                                   \
        }                                                                                                              \
        const aie::vector<int32, 32> c0_ = m0_.to_vector<int32_t>(), c1_ = m1_.to_vector<int32_t>();                   \
        const aie::vector<int32, 16> ke_ = aie::load_v<16>((const int32_t *)((wb) + 8192));                            \
        const aie::vector<int32, 16> ve_ = aie::load_v<16>((const int32_t *)((wb) + 8192 + 64));                       \
        const aie::vector<int32, 16> sl_ = aie::add(aie::load_v<16>(qt_iota), QT_I16((int32_t)(slot0)));               \
        _Pragma("clang loop unroll(disable)") for (int qi_ = 0; qi_ < QT_NQ; qi_++) {                                  \
            /* base-2 logits: the int32 dot products times 2^(K exponent + query exponent) */                          \
            const aie::vector<int32, 16> si_ = aie::concat(c0_.extract<8>(qi_), c1_.extract<8>(qi_));                  \
            const aie::vector<int32, 16> yb_ =                                                                         \
                aie::select(aie::zeros<int32, 16>(),                                                                   \
                            aie::add(aie::to_float(si_, 0).cast_to<int32>(),                                           \
                                     aie::add(ke_, QT_I16((int32_t)qt_hd[16 + qt_head * 4 + qt_q0 + qi_]))),           \
                            aie::neq(si_, aie::zeros<int32, 16>()));                                                   \
            const aie::mask<16> vis_ = aie::lt(sl_, QT_I16((int32_t)qt_hd[4 + qt_q0 + qi_])) |                         \
                                       aie::eq(sl_, QT_I16((int32_t)qt_hd[8 + qt_q0 + qi_]));                          \
            const aie::vector<int32, 16> ky_ = aie::select(QT_I16(QT_KEY_NONE), QT_ORD(yb_), vis_);                    \
            aie::vector<int32, 16> mx_ = ky_;                                                                          \
            QT_MAX16(mx_);                                                                                             \
            int32_t km_ = mx_.get(0);                                                                                  \
            km_ = km_ > qt_key[qi_] ? km_ : qt_key[qi_];                                                               \
            qt_key[qi_] = km_;                                                                                         \
            /* the reference: the running maximum rounded to an integer, so a new one rescales by a power of two */    \
            const aie::vector<int32, 16> rn_ = QT_RND(QT_I16(km_ ^ ((km_ >> 31) & 0x7fffffff)).cast_to<float>());      \
            int32_t dl_ = rn_.get(0) - qt_ref[qi_];                                                                    \
            dl_ = dl_ > 200 ? 200 : dl_;                                                                               \
            qt_ref[qi_] = rn_.get(0);                                                                                  \
            qt_tmp[qi_ * 8] = dl_ << 23;                                                                               \
            const aie::vector<float, 16> t0_ =                                                                         \
                aie::sub(QT_AF16(QT_ORD(ky_).cast_to<float>()), QT_AF16(aie::to_float(rn_, 0))).to_vector<float>();    \
            const aie::vector<int32, 16> tb_ = t0_.cast_to<int32>();                                                   \
            const aie::vector<int32, 16> tk_ = aie::max(QT_ORD(tb_), QT_I16(QT_KEY_LOW));                              \
            const aie::vector<float, 16> t_ = QT_ORD(tk_).cast_to<float>();                                            \
            /* 2^t = 2^n x 2^r: r in bf16, 2^r = 1 + r (c1 + r (c2 + r (c3 + r c4))) */                                \
            const aie::vector<int32, 16> n_ = QT_RND(t_);                                                              \
            const aie::vector<bfloat16, 16> r_ =                                                                       \
                aie::sub(QT_AF16(t_), QT_AF16(aie::to_float(n_, 0))).to_vector<bfloat16>();                            \
            aie::vector<bfloat16, 16> pl_ = QT_BF(0.00961813f);                                                        \
            pl_ = aie::mac(QT_AF16(aie::broadcast<float, 16>(0.0555041f)), pl_, r_).to_vector<bfloat16>();             \
            pl_ = aie::mac(QT_AF16(aie::broadcast<float, 16>(0.240227f)), pl_, r_).to_vector<bfloat16>();              \
            pl_ = aie::mac(QT_AF16(aie::broadcast<float, 16>(0.693147f)), pl_, r_).to_vector<bfloat16>();              \
            const aie::vector<int32, 16> pb_ = aie::add(                                                               \
                aie::mac(QT_AF16(aie::broadcast<float, 16>(1.0f)), pl_, r_).to_vector<float>().cast_to<int32>(),       \
                aie::upshift(n_, 23));                                                                                 \
            /* the sum: rescaled when the reference moved, plus this chunk's p */                                      \
            const aie::vector<int32, 16> so_ = aie::max(                                                               \
                aie::sub(aie::load_v<16>((const int32_t *)qt_sum[qi_]), QT_I16(dl_ << 23)), aie::zeros<int32, 16>());  \
            aie::store_v(qt_sum[qi_],                                                                                  \
                         aie::add(QT_AF16(so_.cast_to<float>()), QT_AF16(pb_.cast_to<float>())).to_vector<float>());   \
            /* p x 2^(V exponent) against the power of two of its largest: 7-bit weights, no division */               \
            const aie::vector<int32, 16> wb_ = aie::add(pb_, ve_);                                                     \
            aie::vector<int32, 16> wm_ = wb_;                                                                          \
            QT_MAX16(wm_);                                                                                             \
            const int32_t eb_ = wm_.get(0) & 0x7f800000;                                                               \
            qt_tmp[16 + qi_ * 8] = eb_ - (133 << 23);                                                                  \
            const aie::vector<int32, 16> wq_ =                                                                         \
                aie::max(aie::add(wb_, QT_I16((133 << 23) - eb_)), aie::zeros<int32, 16>());                           \
            aie::store_v(qt_wa + qi_ * 16, aie::min(QT_RND(wq_.cast_to<float>()), QT_I16(127)).pack().pack());         \
        }                                                                                                              \
        /* rows 0, 1 of every block: the two queries (rescale exponent, weight exponent); rows 2, 3 are zero */        \
        _Pragma("clang loop unroll(disable)") for (int i_ = 1; i_ < 8; i_++)                                           \
            qt_tmp[i_] = qt_tmp[0],                                                                                    \
            qt_tmp[8 + i_] = qt_tmp[8], qt_tmp[16 + i_] = qt_tmp[16], qt_tmp[24 + i_] = qt_tmp[24];                    \
        const aie::vector<int32, 32> dv_ = aie::concat(aie::load_v<16>(qt_tmp), aie::zeros<int32, 16>());              \
        const aie::vector<int32, 32> bv_ = aie::concat(aie::load_v<16>(qt_tmp + 16), aie::zeros<int32, 16>());         \
        const aie::vector<int8, 64> wa_ = aie::load_v<64>(qt_wa);                                                      \
        const int mv_ = qt_tmp[0] | qt_tmp[8];                                                                         \
        for (int db_ = 0; db_ < 32; db_++) {                                                                           \
            aie::mmul<4, 16, 8, int8_t, int8_t> mm_;                                                                   \
            mm_.mul(wa_, aie::load_v<128>((wb) + 4096 + db_ * 128));                                                   \
            const aie::vector<int32, 32> cv_ = mm_.to_vector<int32_t>();                                               \
            const aie::vector<int32, 32> cb_ =                                                                         \
                aie::select(aie::zeros<int32, 32>(), aie::add(aie::to_float(cv_, 0).cast_to<int32>(), bv_),            \
                            aie::neq(cv_, aie::zeros<int32, 32>()));                                                   \
            aie::vector<int32, 32> ab_ = aie::load_v<32>((const int32_t *)qt_acc + db_ * 32);                          \
            if (mv_) /* the reference moved: the sums so far times 2^-delta (sign kept, underflow to 0) */             \
                ab_ = aie::bit_or(aie::max(aie::sub(aie::bit_and(ab_, aie::broadcast<int32, 32>(0x7fffffff)), dv_),    \
                                           aie::zeros<int32, 32>()),                                                   \
                                  aie::bit_and(ab_, aie::broadcast<int32, 32>((int32_t)0x80000000)));                  \
            aie::store_v(qt_acc + db_ * 32,                                                                            \
                         aie::add(QT_AF32(ab_.cast_to<float>()), QT_AF32(cb_.cast_to<float>())).to_vector<float>());   \
        }                                                                                                              \
    } while (0)
/* the end of an attention: 1 / sum in bf16 (two Newton steps), y = the two queries' rows of every block */
#define QT_FINISH()                                                                                                    \
    do {                                                                                                               \
        alignas(64) bfloat16 iv_[32];                                                                                  \
        _Pragma("clang loop unroll(disable)") for (int qi_ = 0; qi_ < QT_NQ; qi_++) {                                  \
            aie::vector<float, 16> s_ = aie::load_v<16>(qt_sum[qi_]);                                                  \
            s_ = aie::add(QT_AF16(s_), QT_AF16(aie::shuffle_down(s_, 8))).to_vector<float>();                          \
            s_ = aie::add(QT_AF16(s_), QT_AF16(aie::shuffle_down(s_, 4))).to_vector<float>();                          \
            s_ = aie::add(QT_AF16(s_), QT_AF16(aie::shuffle_down(s_, 2))).to_vector<float>();                          \
            s_ = aie::add(QT_AF16(s_), QT_AF16(aie::shuffle_down(s_, 1))).to_vector<float>();                          \
            const int32_t sb_ = s_.cast_to<int32>().get(0);                                                            \
            const aie::vector<bfloat16, 16> sv_ = QT_AF16(QT_I16(sb_).cast_to<float>()).to_vector<bfloat16>();         \
            aie::vector<bfloat16, 16> x_ = QT_AF16(QT_I16(0x7EEEEBB3 - sb_).cast_to<float>()).to_vector<bfloat16>();   \
            _Pragma("clang loop unroll(disable)") for (int it_ = 0; it_ < 3; it_++) x_ =                               \
                aie::mul(x_, aie::msc(QT_AF16(aie::broadcast<float, 16>(2.0f)), sv_, x_).to_vector<bfloat16>())        \
                    .to_vector<bfloat16>();                                                                            \
            aie::store_v(iv_ + qi_ * 16, x_);                                                                          \
        }                                                                                                              \
        /* rows of 8 lanes: query 0, query 1, then the two unused rows */                                              \
        const aie::vector<bfloat16, 32> ivv_ = aie::concat(                                                            \
            aie::select(aie::load_v<16>(iv_), aie::load_v<16>(iv_ + 16), aie::mask<16>::from_uint32(0xff00u)),         \
            aie::zeros<bfloat16, 16>());                                                                               \
        for (int db_ = 0; db_ < 32; db_++)                                                                             \
            aie::store_v(accs + db_ * 16,                                                                              \
                         aie::mul(QT_AF32(aie::load_v<32>(qt_acc + db_ * 32)).to_vector<bfloat16>(), ivv_)             \
                             .to_vector<float>()                                                                       \
                             .extract<16>(0));                                                                         \
    } while (0)
#endif

// Core c = QG_MC pm + pn computes row blocks c * QG_U + u, u < QG_U, each over its QG_CH K chunks; the QG_U
// accumulators stay in core memory. x holds the K groups g = 0..63 in two halves of 32 (tiles, then scales).
__global__ void qwen_gemv(aie::port<input_window_int8 *, aie::shape<QG_NCH, QG_CB>> w,
                          aie::port<input_window_int8 *, aie::shape<1, QG_XB>> x,
                          aie::port<output_window_int8 *, aie::shape<QG_NRB, QG_YB>> y) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    const int c = pm * QG_MC + pn;
    alignas(64) static float accs[QG_U * 64];
    for (int i = 0; i < QG_U * 64; i++)
        accs[i] = 0;
    const int8_t *xb = aie::load_buffer(x, {0, 0}, {1, QG_XB}, QG_OPTS_X);
#if defined(__chess__)
    /* ---- attention mode (QT_*, see the comment above the kernel): the x block carries a header instead of the
     * first half's scales, the w stream the K / V cache of this core's head. Vector float only: scalar float
     * would pull the soft-float library into the 16 KB program memory. ---- */
    const uint32_t *qt_hd = (const uint32_t *)(xb + 8192);
    const int qt_on = qt_hd[0] == QT_MAGIC;
    const int qt_head = c >> 1, qt_q0 = (c & 1) * QT_NQ;
    /* the head's queries [16 blocks of 16 dims][4 queries][16]; this core's two are rows qt_q0 and qt_q0 + 1 */
    const int8_t *qt_xq = xb + (qt_head < 8 ? qt_head * 1024 : QG_XH + (qt_head - 8) * 1024);
    const auto qt_af32 = [](aie::vector<float, 32> v) {
        aie::accum<accfloat, 32> t;
        t.from_vector(v);
        return t;
    };
    const auto qt_af16 = [](aie::vector<float, 16> v) {
        aie::accum<accfloat, 16> t;
        t.from_vector(v);
        return t;
    };
    alignas(64) static float qt_acc[32 * 32]; /* [block of 8 dims][4 rows][8]: rows 0, 1 the two queries */
    alignas(64) static float qt_sum[QT_NQ][16];
    static int32_t qt_key[QT_NQ], qt_ref[QT_NQ]; /* the running maximum (an ordered integer), the reference */
    alignas(64) static int32_t qt_tmp[32];       /* per query x 8: the rescale exponent, the weight exponent */
    alignas(64) static int8_t qt_wa[64];         /* p x 2^(V exponent) as int8 [4 rows][16 slots]: rows 2, 3 stay 0 */
    alignas(64) static const int32_t qt_iota[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    if (qt_on && (qt_hd[1] & 1)) {
        for (int i = 0; i < 32 * 32; i++)
            ((int32_t *)qt_acc)[i] = 0;
        for (int i = 0; i < QT_NQ * 16; i++)
            ((int32_t *)qt_sum)[i] = 0;
        for (int i = 0; i < QT_NQ; i++)
            qt_key[i] = QT_KEY_NONE, qt_ref[i] = -(1 << 20);
    }
#else
    const int qt_on = 0;
#endif
    for (int u = 0; u < QG_U; u++) {
        QG_ACC_LOAD(acc, accs + u * 64);
        for (int kc = 0; kc < QG_CH; kc++) {
            const int8_t *wb = aie::load_buffer(w, {(c * QG_U + u) * QG_CH + kc, 0}, {1, QG_CB}, QG_OPTS_W);
            if (qt_on) { /* one chunk: QT_TOK cache slots of this head -- scores, online softmax, sum of p x V */
#if defined(__chess__)
                QT_CHUNK(wb, (int)qt_hd[2] + (u * QG_CH + kc) * QT_TOK);
#endif
            } else
                for (int gg = 0; gg < 16; gg++) { /* group g = 16 kc + gg of the row block */
                    const int g = kc * 16 + gg;
                    const int8_t *xh = xb + (g / 32) * QG_XH;
                    QG_GROUP(acc, wb + gg * 512, wb + 8192 + gg * 32, xh + (g % 32) * 256,
                             (const float *)(xh + 8192) + (g % 32) * QG_M);
                }
            aie::release(w);
        }
        QG_ACC_SAVE(accs + u * 64, acc);
    }
#if defined(__chess__)
    if (qt_on && (qt_hd[1] & 2)) { /* the last launch of an attention: y = [32 blocks of 8 dims][2 queries][8] fp32 */
        QT_FINISH();
    }
#endif
    aie::release(x);
    for (int u = 0; u < QG_U; u++) {
        int8_t *o = aie::store_buffer(y, {c * QG_U + u, 0}, {1, QG_YB}, {.depth = 2});
        QG_COPY_OUT(o, accs + u * 64);
        aie::commit(y);
    }
}

/* one launch; the qwen engine calls it through qa_ctx.launch (src/APP/qwen/engine/qwen_aie.h) */
extern "C" void qwen_gemv_launch(int8_t *w, int8_t *x, int8_t *y) {
    __Runtime_ctrl_high_throughput_enable(1);
    __Runtime_ctrl_pmap_enable(0);
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({QG_PCOL, QG_PCOL_END, 0, 6}, QG_MR, QG_MC); // + the control-packet column
    qwen_gemv<<<mesh>>>(w, x, y);
}
