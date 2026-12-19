/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// decode_engine: a persistent LLM-decode kernel with two modes, picked per launch by the launch header
// (aiehlc launch header, {.header = true, .modes = 2} on x):
//   GEMV       y[rows][M] = W . x, W int4 (Q4G64: per row block of 16 rows, chunks of 16 K-groups of 64, a chunk
//              = 16 x 512 B int4 tiles then 16 x 32 B bf16 row scales), x int8 per 64 with an fp32 scale, M = 4
//              tokens, y fp32;
//   attention  softmax(q . K) V of a head over an int8 K / V cache streamed in place of W (comment above the
//              kernel's attention macros).
// One C++ template, instantiated by aiehlc per launch:
//   decode_engine<MODES, KDIM, MROWS, MCOLS, UB, CMAJ><<<mesh>>>(w, x, y)
//     MODES  1 GEMV only, 2 attention only, 3 both (the header picks); the modes left out are not compiled
//            (GEMV only: 4.5 KB less program memory)
//     KDIM   K of one launch (a multiple of 2048); MROWS x MCOLS the mesh; UB row blocks of 16 rows per core
//            (MROWS x MCOLS x UB row blocks per launch); CMAJ 1: cores numbered down each mesh column
// Optional macros: DE_WN_TAB (uneven columns: row blocks each mesh column loads), DE_W_RING (w's MemTile ring
// depth), DE_EPI2 (another rounding order of the scales), DE_NOCOMPUTE (data movement only, for measuring).
// Written as the data is laid out -- w = the launch's chunks [row block][k chunk][8704 B], x whole, y = row
// blocks -- and the compiler derives the DMA (dataflow plan: w one stream per core through a MemTile ring, x
// multicast once per launch). The w layout in DDR is the plan's (aiehlc_plan_arrange).
#define DE_M 4       /* tokens per launch (the A rows of mmul<4,16,16>) */
#define DE_CB 8704   /* one w chunk: 16 K groups of int4 tiles (8192 B), then their row scales (512 B) */
#define DE_XH 8704   /* x: halves of 32 K groups -- int8 tiles (8192 B), then fp32 scales (512 B) */
#define DE_XHDR AIE_LAUNCH_HEADER_REGION /* x's block: the launch header's region, then the data */
#define DE_MODE_GEMV 0 /* launch header modes */
#define DE_MODE_ATTN 1
#define DE_YB 256 /* y per row block: [M][16] fp32 */

// w: one stream per core through a MemTile FIFO; x: the same block for every core, multicast, held once, starting
// with the launch header (doc/design/launch_header.md): its mode picks GEMV or attention, its valid length how many
// of the launch's cache slots hold data -- the DMA moves the same bytes in every mode, which the kernel analysis
// proves by tracing both modes and several lengths
#ifdef DE_W_RING /* the MemTile ring's depth in chunks (default: the plan's choice) */
#define DE_OPTS_W {.depth = 2, .stage = aie::stage::memtile_ring, .ring = DE_W_RING, .align = 64}
#else
#define DE_OPTS_W {.depth = 2, .stage = aie::stage::memtile_ring, .align = 64}
#endif
#define DE_OPTS_X                                                                                                      \
    {.depth = 1,                                                                                                       \
     .share = aie::share::broadcast,                                                                                   \
     .stage = aie::stage::memtile_ring,                                                                                \
     .align = 64,                                                                                                      \
     .header = true,                                                                                                   \
     .modes = 2}

#if defined(__chess__)
// one 64-K group: 4 x mmul<4,16,16> int8 x int4, then acc += float(c) * (x_scale[m] * w_scale[n])
#define DE_GROUP(acc, wt, ws, xt, xs)                                                                                  \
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
#ifdef DE_NOCOMPUTE /* diagnostic: the same data movement, no math (measures the DMA path; results are wrong) */
#undef DE_GROUP
#define DE_GROUP(acc, wt, ws, xt, xs) (void)(wt)
#endif
// DE_EPI2: the scales as 64-lane vectors, (sum x x scale) x w scale. Cheaper per group, but the rounding order
// differs from the default: results agree only to within the fp32 rounding (the engine's tokens can differ).
#ifdef DE_EPI2
#undef DE_GROUP
#define DE_SV_(ws, xs, wsr_, xsr_)                                                                                     \
    const aie::vector<float, 16> wsf_ =                                                                                \
        aie::accum<accfloat, 16>(aie::load_v<16>((const bfloat16 *)(ws))).to_vector<float>();                          \
    const aie::vector<float, 64> wsr_ = aie::concat(wsf_, wsf_, wsf_, wsf_);                                           \
    const aie::vector<float, 64> xsr_ =                                                                                \
        aie::concat(aie::broadcast<float, 16>((xs)[0]), aie::broadcast<float, 16>((xs)[1]),                            \
                    aie::broadcast<float, 16>((xs)[2]), aie::broadcast<float, 16>((xs)[3]))
#define DE_MM_(mm_, wt, xt)                                                                                            \
    aie::mmul<4, 16, 16, int8_t, int4> mm_;                                                                            \
    mm_.mul(aie::load_v<64>(xt), aie::load_v<128>(wt).cast_to<int4>());                                                \
    mm_.mac(aie::load_v<64>((xt) + 64), aie::load_v<128>((wt) + 128).cast_to<int4>());                                 \
    mm_.mac(aie::load_v<64>((xt) + 128), aie::load_v<128>((wt) + 256).cast_to<int4>());                                \
    mm_.mac(aie::load_v<64>((xt) + 192), aie::load_v<128>((wt) + 384).cast_to<int4>())
#define DE_GROUP(acc, wt, ws, xt, xs)                                                                                  \
    do {                                                                                                               \
        DE_MM_(mm_, wt, xt);                                                                                           \
        DE_SV_(ws, xs, wsr_, xsr_);                                                                                    \
        const aie::vector<float, 64> cf_ = aie::to_float(mm_.to_vector<int32_t>(), 0);                                 \
        acc = aie::mac(acc, aie::mul(cf_, xsr_).to_vector<float>(), wsr_);                                             \
    } while (0)
#endif
#define DE_ACC_LOAD(acc, p) aie::accum<accfloat, 64> acc(aie::load_v<64>(p))
#define DE_ACC_SAVE(p, acc) aie::store_v((p), (acc).to_vector<float>())
#define DE_COPY_OUT(o, p) aie::store_v((float *)(o), aie::load_v<64>(p))
#else
// the same math, scalar (x86 trace / emulation)
#define DE_GROUP(acc, wt, ws, xt, xs)                                                                                  \
    do {                                                                                                               \
        for (int m_ = 0; m_ < DE_M; m_++)                                                                              \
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
#define DE_ACC_LOAD(acc, p) float *acc = (p)
#define DE_ACC_SAVE(p, acc) (void)(acc)
#define DE_COPY_OUT(o, p) memcpy((o), (p), DE_YB)
#endif

// Attention mode (launch header mode DE_MODE_ATTN; DE_U x 64 >= DA_NQ x DA_D outputs per core). Any mesh: core c
// works on head c / 2, queries (c % 2) x 2 .. of what the host put there -- with fewer than 32 cores the host runs
// the 32 (head, query pair) units in rounds of launches, each round's queries and K / V placed for its cores
// (the host side of the attention mode); the kernel itself is the same for every mesh.
// The same launch, other contents:
//   header: valid = cache slots of this launch that any query sees (chunks past them are skipped), arg[0] flags
//      (1: first launch of this attention, 2: last), arg[1] the launch's first cache slot, arg[2..5] per query its
//      limit (slots below it are visible), arg[6..9] per query one more visible slot (or -1).
//   x: at byte 8192 the query exponents [16 heads][4] int32 (e << 23; the base-2 logit is the int8 dot product x
//      2^(K + query exponent): the host folds log2(e) / sqrt(D) into the query's quantization step). The tile areas
//      hold the queries, int8 [16 heads][16 blocks of 16 dims][4 queries][16] (the A operand of mmul<4,16,8>).
//   w: per core 32 chunks = 512 cache slots of its head's K / V head; a chunk is 16 slots: K as
//      [2 groups of 8 slots][16 blocks of 16 dims][dim][slot] int8, V as [32 blocks of 8 dims][slot][dim] int8
//      (the B operands), then int32 exponents (e << 23) K[16], V[16]: a vector is its int8 values x 2^e.
//   Core c: head c / 2, queries (c % 2) x 2 and + 1. y: [32 blocks of 8 dims][2 queries][8] fp32 =
//      softmax(q . K) V over the visible slots of all launches since the first; the sum runs online (running
//      maximum), p x V in int8 per chunk against a power of two; 1 / sum and the last multiply in bf16.
#define DA_D 256
#define DA_TOK 16
#define DA_NQ 2
#define DA_KEY_NONE ((int32_t)0x8EB60D35) /* -1e30f as an ordered integer: an invisible slot, "no maximum yet" */
#define DA_KEY_LOW ((int32_t)0xBD37FFFF)  /* -100.0f: 2^t below it counts as 2^-100 */
#if defined(__chess__)
/* No fp32 multiply anywhere (the core emulates it with a lot of code): every scale is a power of two, applied by
 * adding to the exponent field of the float's bits; 2^r, |r| <= 1/2, is a bf16 polynomial (native multiplies). */
#define DA_I16(x) aie::broadcast<int32, 16>(x)
/* float bits <-> an integer with the floats' order (its own inverse) */
#define DA_ORD(v) aie::bit_xor((v), aie::bit_and(aie::downshift((v), 31), DA_I16(0x7fffffff)))
#define DA_AF16(...) qt_af16(__VA_ARGS__) /* a float vector as an accumulator (a lambda in the kernel body) */
#define DA_AF32(...) qt_af32(__VA_ARGS__)
/* round to the nearest integer (|x| < 2^22): adding 1.5 x 2^23 leaves the integer in the mantissa */
#define DA_RND(x)                                                                                                      \
    aie::sub(aie::add(DA_AF16(x), DA_AF16(DA_I16(0x4B400000).cast_to<float>())).to_vector<float>().cast_to<int32>(),   \
             DA_I16(0x4B400000))
#define DA_MAX16(v)                                                                                                    \
    do {                                                                                                               \
        v = aie::max(v, aie::shuffle_down(v, 8));                                                                      \
        v = aie::max(v, aie::shuffle_down(v, 4));                                                                      \
        v = aie::max(v, aie::shuffle_down(v, 2));                                                                      \
        v = aie::max(v, aie::shuffle_down(v, 1));                                                                      \
    } while (0)
#define DA_BF(c) aie::broadcast<bfloat16, 16>(bfloat16(c))
/* one chunk at wb whose first cache slot is slot0 */
#define DA_CHUNK(wb, slot0)                                                                                            \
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
        const aie::vector<int32, 16> sl_ = aie::add(aie::load_v<16>(qt_iota), DA_I16((int32_t)(slot0)));               \
        _Pragma("clang loop unroll(disable)") for (int qi_ = 0; qi_ < DA_NQ; qi_++) {                                  \
            /* base-2 logits: the int32 dot products times 2^(K exponent + query exponent) */                          \
            const aie::vector<int32, 16> si_ = aie::concat(c0_.extract<8>(qi_), c1_.extract<8>(qi_));                  \
            const aie::vector<int32, 16> yb_ =                                                                         \
                aie::select(aie::zeros<int32, 16>(),                                                                   \
                            aie::add(aie::to_float(si_, 0).cast_to<int32>(),                                           \
                                     aie::add(ke_, DA_I16(qt_qe[qt_head * 4 + qt_q0 + qi_]))),                         \
                            aie::neq(si_, aie::zeros<int32, 16>()));                                                   \
            const aie::mask<16> vis_ = aie::lt(sl_, DA_I16((int32_t)qt_hd.arg[2 + qt_q0 + qi_])) |                     \
                                       aie::eq(sl_, DA_I16((int32_t)qt_hd.arg[6 + qt_q0 + qi_]));                      \
            const aie::vector<int32, 16> ky_ = aie::select(DA_I16(DA_KEY_NONE), DA_ORD(yb_), vis_);                    \
            aie::vector<int32, 16> mx_ = ky_;                                                                          \
            DA_MAX16(mx_);                                                                                             \
            int32_t km_ = mx_.get(0);                                                                                  \
            km_ = km_ > qt_key[qi_] ? km_ : qt_key[qi_];                                                               \
            qt_key[qi_] = km_;                                                                                         \
            /* the reference: the running maximum rounded to an integer, so a new one rescales by a power of two */    \
            const aie::vector<int32, 16> rn_ = DA_RND(DA_I16(km_ ^ ((km_ >> 31) & 0x7fffffff)).cast_to<float>());      \
            int32_t dl_ = rn_.get(0) - qt_ref[qi_];                                                                    \
            dl_ = dl_ > 200 ? 200 : dl_;                                                                               \
            qt_ref[qi_] = rn_.get(0);                                                                                  \
            qt_tmp[qi_ * 8] = dl_ << 23;                                                                               \
            const aie::vector<float, 16> t0_ =                                                                         \
                aie::sub(DA_AF16(DA_ORD(ky_).cast_to<float>()), DA_AF16(aie::to_float(rn_, 0))).to_vector<float>();    \
            const aie::vector<int32, 16> tb_ = t0_.cast_to<int32>();                                                   \
            const aie::vector<int32, 16> tk_ = aie::max(DA_ORD(tb_), DA_I16(DA_KEY_LOW));                              \
            const aie::vector<float, 16> t_ = DA_ORD(tk_).cast_to<float>();                                            \
            /* 2^t = 2^n x 2^r: r in bf16, 2^r = 1 + r (c1 + r (c2 + r (c3 + r c4))) */                                \
            const aie::vector<int32, 16> n_ = DA_RND(t_);                                                              \
            const aie::vector<bfloat16, 16> r_ =                                                                       \
                aie::sub(DA_AF16(t_), DA_AF16(aie::to_float(n_, 0))).to_vector<bfloat16>();                            \
            aie::vector<bfloat16, 16> pl_ = DA_BF(0.00961813f);                                                        \
            pl_ = aie::mac(DA_AF16(aie::broadcast<float, 16>(0.0555041f)), pl_, r_).to_vector<bfloat16>();             \
            pl_ = aie::mac(DA_AF16(aie::broadcast<float, 16>(0.240227f)), pl_, r_).to_vector<bfloat16>();              \
            pl_ = aie::mac(DA_AF16(aie::broadcast<float, 16>(0.693147f)), pl_, r_).to_vector<bfloat16>();              \
            const aie::vector<int32, 16> pb_ = aie::add(                                                               \
                aie::mac(DA_AF16(aie::broadcast<float, 16>(1.0f)), pl_, r_).to_vector<float>().cast_to<int32>(),       \
                aie::upshift(n_, 23));                                                                                 \
            /* the sum: rescaled when the reference moved, plus this chunk's p */                                      \
            const aie::vector<int32, 16> so_ = aie::max(                                                               \
                aie::sub(aie::load_v<16>((const int32_t *)qt_sum[qi_]), DA_I16(dl_ << 23)), aie::zeros<int32, 16>());  \
            aie::store_v(qt_sum[qi_],                                                                                  \
                         aie::add(DA_AF16(so_.cast_to<float>()), DA_AF16(pb_.cast_to<float>())).to_vector<float>());   \
            /* p x 2^(V exponent) against the power of two of its largest: 7-bit weights, no division */               \
            const aie::vector<int32, 16> wb_ = aie::add(pb_, ve_);                                                     \
            aie::vector<int32, 16> wm_ = wb_;                                                                          \
            DA_MAX16(wm_);                                                                                             \
            const int32_t eb_ = wm_.get(0) & 0x7f800000;                                                               \
            qt_tmp[16 + qi_ * 8] = eb_ - (133 << 23);                                                                  \
            const aie::vector<int32, 16> wq_ =                                                                         \
                aie::max(aie::add(wb_, DA_I16((133 << 23) - eb_)), aie::zeros<int32, 16>());                           \
            aie::store_v(qt_wa + qi_ * 16, aie::min(DA_RND(wq_.cast_to<float>()), DA_I16(127)).pack().pack());         \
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
                         aie::add(DA_AF32(ab_.cast_to<float>()), DA_AF32(cb_.cast_to<float>())).to_vector<float>());   \
        }                                                                                                              \
    } while (0)
/* the end of an attention: 1 / sum in bf16 (two Newton steps), y = the two queries' rows of every block */
#define DA_FINISH()                                                                                                    \
    do {                                                                                                               \
        alignas(64) bfloat16 iv_[32];                                                                                  \
        _Pragma("clang loop unroll(disable)") for (int qi_ = 0; qi_ < DA_NQ; qi_++) {                                  \
            aie::vector<float, 16> s_ = aie::load_v<16>(qt_sum[qi_]);                                                  \
            s_ = aie::add(DA_AF16(s_), DA_AF16(aie::shuffle_down(s_, 8))).to_vector<float>();                          \
            s_ = aie::add(DA_AF16(s_), DA_AF16(aie::shuffle_down(s_, 4))).to_vector<float>();                          \
            s_ = aie::add(DA_AF16(s_), DA_AF16(aie::shuffle_down(s_, 2))).to_vector<float>();                          \
            s_ = aie::add(DA_AF16(s_), DA_AF16(aie::shuffle_down(s_, 1))).to_vector<float>();                          \
            const int32_t sb_ = s_.cast_to<int32>().get(0);                                                            \
            const aie::vector<bfloat16, 16> sv_ = DA_AF16(DA_I16(sb_).cast_to<float>()).to_vector<bfloat16>();         \
            aie::vector<bfloat16, 16> x_ = DA_AF16(DA_I16(0x7EEEEBB3 - sb_).cast_to<float>()).to_vector<bfloat16>();   \
            _Pragma("clang loop unroll(disable)") for (int it_ = 0; it_ < 3; it_++) x_ =                               \
                aie::mul(x_, aie::msc(DA_AF16(aie::broadcast<float, 16>(2.0f)), sv_, x_).to_vector<bfloat16>())        \
                    .to_vector<bfloat16>();                                                                            \
            aie::store_v(iv_ + qi_ * 16, x_);                                                                          \
        }                                                                                                              \
        /* rows of 8 lanes: query 0, query 1, then the two unused rows */                                              \
        const aie::vector<bfloat16, 32> ivv_ = aie::concat(                                                            \
            aie::select(aie::load_v<16>(iv_), aie::load_v<16>(iv_ + 16), aie::mask<16>::from_uint32(0xff00u)),         \
            aie::zeros<bfloat16, 16>());                                                                               \
        for (int db_ = 0; db_ < 32; db_++)                                                                             \
            aie::store_v(accs + db_ * 16,                                                                              \
                         aie::mul(DA_AF32(aie::load_v<32>(qt_acc + db_ * 32)).to_vector<bfloat16>(), ivv_)             \
                             .to_vector<float>()                                                                       \
                             .extract<16>(0));                                                                         \
    } while (0)
#endif

// Core c = MCOLS pm + pn computes row blocks c * UB + u, u < UB, each over its (KDIM / 1024) K chunks; the UB
// accumulators stay in core memory. x holds the K groups g = 0..63 in two halves of 32 (tiles, then scales).
template <int MODES, int KDIM, int MROWS, int MCOLS, int UB, int CMAJ>
__global__ void decode_engine(aie::port<input_window_int8 *, aie::shape<MROWS * MCOLS * UB * (KDIM / 1024), DE_CB>> w,
                          aie::port<input_window_int8 *, aie::shape<1, (DE_XHDR + KDIM / 2048 * DE_XH)>> x,
                          aie::port<output_window_int8 *, aie::shape<MROWS * MCOLS * UB, DE_YB>> y) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    // CMAJ: cores numbered down each mesh column -- a column's cores own consecutive row blocks (its weights
    // stay one slice) and the y gather runs down a column (MROWS cores) instead of along a row, so a 16-column mesh
    // does not need 16 consecutive packet ids
    const int c = CMAJ ? pn * MROWS + pm : pm * MCOLS + pn;
#if defined(DE_WN_TAB) && defined(__chess__)
    /* uneven columns (DE_WN_TAB, one entry per mesh column): the cores of mesh column pn load only their first DE_WN_TAB[pn] row
     * blocks (the plan built with AIEHLC_PLAN_COL_CHUNKS = 4 x DE_WN_TAB, a slow DDR path gets fewer bytes); they
     * still store all UB y blocks, the rest stay 0. The trace (x86) sees UB everywhere: one DMA program. */
    static const int qg_wn[MCOLS] = {DE_WN_TAB};
    const int un = qg_wn[pn]; /* (attention mode: the host keeps every unit below the fewest chunks of a column) */
#else
    const int un = UB;
#endif
    alignas(64) static float accs[UB * 64];
    for (int i = 0; i < UB * 64; i++)
        accs[i] = 0;
    const int8_t *xb = aie::load_buffer(x, {0, 0}, {1, (DE_XHDR + KDIM / 2048 * DE_XH)}, DE_OPTS_X);
    /* the launch header: GEMV (mode 0) or attention; the same blocks either way */
    const auto &qt_hd = aie::launch_header(xb);
    const int8_t *xd = xb + DE_XHDR; /* the data */
#if MODES == 3
    const int qt_on = qt_hd.mode == DE_MODE_ATTN;
#else
    const int qt_on = MODES == 2; /* one mode compiled in: every launch runs it, the header's mode is not read */
#endif
    const int qt_end = (int)qt_hd.arg[1] + (int)qt_hd.valid; /* attention: slots from here on are not seen */
#if defined(__chess__) && (MODES & 2)
    /* ---- attention mode (DA_*, see the comment above the kernel): x carries the queries, the w stream the K / V
     * cache of this core's head. Vector float only: scalar float would pull the soft-float library into the 16 KB
     * program memory. ---- */
    const int32_t *qt_qe = (const int32_t *)(xd + 8192); /* the query exponents [16 heads][4] */
    const int qt_head = c >> 1, qt_q0 = (c & 1) * DA_NQ;
    /* the head's queries [16 blocks of 16 dims][4 queries][16]; this core's two are rows qt_q0 and qt_q0 + 1 */
    const int8_t *qt_xq = xd + (qt_head < 8 ? qt_head * 1024 : DE_XH + (qt_head - 8) * 1024);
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
    alignas(64) static float qt_sum[DA_NQ][16];
    static int32_t qt_key[DA_NQ], qt_ref[DA_NQ]; /* the running maximum (an ordered integer), the reference */
    alignas(64) static int32_t qt_tmp[32];       /* per query x 8: the rescale exponent, the weight exponent */
    alignas(64) static int8_t qt_wa[64];         /* p x 2^(V exponent) as int8 [4 rows][16 slots]: rows 2, 3 stay 0 */
    alignas(64) static const int32_t qt_iota[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    if (qt_on && (qt_hd.arg[0] & 1)) {
        for (int i = 0; i < 32 * 32; i++)
            ((int32_t *)qt_acc)[i] = 0;
        for (int i = 0; i < DA_NQ * 16; i++)
            ((int32_t *)qt_sum)[i] = 0;
        for (int i = 0; i < DA_NQ; i++)
            qt_key[i] = DA_KEY_NONE, qt_ref[i] = -(1 << 20);
    }
#endif
    for (int u = 0; u < un; u++) {
        DE_ACC_LOAD(acc, accs + u * 64);
        for (int kc = 0; kc < (KDIM / 1024); kc++) {
            const int8_t *wb = aie::load_buffer(w, {(c * UB + u) * (KDIM / 1024) + kc, 0}, {1, DE_CB}, DE_OPTS_W);
            if (qt_on) { /* one chunk: DA_TOK cache slots of this head -- scores, online softmax, sum of p x V */
                const int slot0 = (int)qt_hd.arg[1] + (u * (KDIM / 1024) + kc) * DA_TOK;
                if (slot0 < qt_end) { /* (a chunk past the launch's valid slots: delivered, not computed) */
#if defined(__chess__) && (MODES & 2)
                    DA_CHUNK(wb, slot0);
#endif
                }
            }
#if MODES & 1
            else
                for (int gg = 0; gg < 16; gg++) { /* group g = 16 kc + gg of the row block */
                    const int g = kc * 16 + gg;
                    const int8_t *xh = xd + (g / 32) * DE_XH;
                    DE_GROUP(acc, wb + gg * 512, wb + 8192 + gg * 32, xh + (g % 32) * 256,
                             (const float *)(xh + 8192) + (g % 32) * DE_M);
                }
#endif
            aie::release(w);
        }
        DE_ACC_SAVE(accs + u * 64, acc);
    }
#if defined(__chess__) && (MODES & 2)
    if (qt_on &&
        (qt_hd.arg[0] & 2)) { /* the last launch of an attention: y = [32 blocks of 8 dims][2 queries][8] fp32 */
        DA_FINISH();
    }
#endif
    aie::release(x);
    for (int u = 0; u < UB; u++) {
        int8_t *o = aie::store_buffer(y, {c * UB + u, 0}, {1, DE_YB}, {.depth = 2});
        DE_COPY_OUT(o, accs + u * 64);
        aie::commit(y);
    }
}
