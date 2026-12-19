/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * p8w s5: YOLO engine layer 43 (model.9.cv1, 1x1 conv 512 -> 256, 20 x 20 px, requant only) on the engine's own P8
 * buffers, in place: the dataflow of wf_kernel.cc (input row as two 6,144 B halves, weights one 4,096 B block per
 * (row, output plane) kept in the MemTile) with both tensors declared with their memory layout (#pragma aie_layout).
 *   x: engine buffer 33, one image = [64 planes][22 rows][24 px][8 ch], zero-point borders (-121).
 *      logical [20 rows][64 planes x 192 B] = interior rows 1..20, px 1..20 (+ px 21..23 read as the 4 px pad of the
 *      8-px mmul tile; their results are never stored). Element (R, cb, b) at 200 + 192 R + 4224 cb + b.
 *   z: engine buffer 34, one image = [128 planes][22][24][8], zero-point borders (-2). Planes 0..31 = this layer's
 *      output, planes 32..127 are concat partners (not touched). Element (R, q, b) at 200 + 192 R + 4224 q + b,
 *      b < 160 (px 1..20 x 8 ch).
 * Core (pm, pn): output planes 8 pm .. 8 pm + 7, rows 5 pn .. 5 pn + 4 -- ONE store block per core per launch
 * (6,400 B: 5 rows x 8 planes x 160 B, a 3-dim walk {4,40} {4224,8} {192,5} in place).
 * s5 over s4 (27.7 us): the K loop's loads are aie::load_v (the plan's x / w slots are 64 B aligned; {.align = 64} lets
 * the kernel analysis accept it): 1.0 bundle per VMAC instead of 1.67 (load_unaligned_v = VLD pairs + VSHIFT), 25.2 us;
 * the bias / multiplier patterns are built by vector concat instead of a 4k-cycle scalar loop per launch: 22.0 us.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "p8w_params.h" // p8w_b[256] int32, p8w_m[256] int16 (layer constants, static const)
#ifndef WS_MACFN
#define WS_MACFN 0 /* 1: the whole plane in a noinline helper (s4: 32.3 us, slower); 0: inline MAC (default) */
#endif
/* the MAC helper: only in the chess build and the x86 emulation (the host front end's parse does not know aie::mmul
   at this point; the kernel body keeps the inline loops there) */
#if defined(__chess__) || defined(AIE_API_X86EMU_H)
typedef aie::mmul<8, 8, 8, int8_t, int8_t> P8W_MMG;
/* WS_ALIGNPROBE (timing probe only, WRONG data): the x loads moved 8 B back so every load is 64 B aligned */
#if defined(WS_ALIGNPROBE) && defined(__chess__)
#define PX_LD(p, o) aie::load_v<64>((p) + (o) - 8)
#else
#define PX_LD(p, o) aie::load_unaligned_v<64>((p) + (o), 32)
#endif
#if WS_MACFN
/* one output plane of one row (the accumulators are local, as in the s3 engine helper: passing them by reference
   made every mac go through memory): 64 K steps x 3 px blocks, bias from bp, requant with mp, 3 x 64 B stored at dst.
   xa / xb = the two input halves of the row, wp = the plane's packed weights. */
__attribute__((noinline)) static void p8w_plane(const int8_t *xa, const int8_t *xb, const int8_t *wp, const int32_t *bp,
                                                const int16_t *mp, int8_t *dst) {
    const int S = 22, S1 = 7;
    aie::accum<acc32, 64> s;
    s.from_vector(aie::load_v<64>(bp), 0);
    P8W_MMG m0(s), m1(s), m2(s);
#ifndef WS_NOMAC
#pragma chess_prepare_for_pipelining
    for (int cb = 0; cb < 32; cb++) {
        const aie::vector<int8_t, 64> b = PX_LD(wp + cb * 64, 0);
        const int8_t *p = xa + cb * 192;
        m0.mac(PX_LD(p, 0), b);
        m1.mac(PX_LD(p, 64), b);
        m2.mac(PX_LD(p, 128), b);
    }
#pragma chess_prepare_for_pipelining
    for (int cb = 32; cb < 64; cb++) {
        const aie::vector<int8_t, 64> b = PX_LD(wp + cb * 64, 0);
        const int8_t *p = xb + (cb - 32) * 192;
        m0.mac(PX_LD(p, 0), b);
        m1.mac(PX_LD(p, 64), b);
        m2.mac(PX_LD(p, 128), b);
    }
#endif
    const aie::accum<acc32, 64> qs[3] = {m0.to_accum(), m1.to_accum(), m2.to_accum()};
    const aie::vector<int16_t, 64> mv = aie::load_v<64>(mp);
    for (int t = 0; t < 3; t++) {
        const aie::vector<int16_t, 64> t1 = qs[t].to_vector<int16_t>(S1);
        const aie::accum<acc32, 64> pr = aie::mul(t1, mv);
        const aie::vector<int8_t, 64> v = pr.to_vector<int8_t>(S - S1);
        if (t < 2)
            aie::store_unaligned_v(dst + 64 * t, v, 32);
        else
            aie::store_unaligned_v(dst + 64 * t, v.extract<32>(0), 32);
    }
}
#endif
#endif
// AIEHLC_KERNEL_PROLOGUE_END

/* element offset 200 = interior px 1 of row 1 of plane 0; x: 20 rows x 64 planes x 192 B; z: 20 rows x 32 planes x 160 B */
#if !defined(P8W_NO_XLAYOUT)
#pragma aie_layout(x, 200, 20:192, 64:4224, 192:1)
#endif
#if !defined(P8W_NO_ZLAYOUT)
#pragma aie_layout(z, 200, 20:192, 32:4224, 160:1)
#endif

#ifndef S3_STAMP
#define S3_STAMP 0 /* 1: klog cycle stamps (one core, first image): xGot/xRel x blocks, wGot/wRel weight blocks, mSta/mEnd compute */
#endif
#ifndef S3_K
#define S3_K 10 /* stamps are taken on launch S3_K (1 = the plain launch, 2 .. = the group's images) */
#endif
#if S3_STAMP
#define S3K(tag, v) do { if (s3_on) klog(tag, (int)(v)); } while (0)
#define S3C() ((int)aie::tile::current().cycles())
#else
#define S3K(tag, v) do {} while (0)
#define S3C() 0
#endif
/* WS_PFILL 1 (default): bias / multiplier patterns built with vector concat; 0: the scalar fill of s4 (~4k cycles per launch) */
#ifndef WS_PFILL
#define WS_PFILL 1
#endif
/* WS_PAIR 1: two output planes per weight pass (needs WS_OUTDIRECT=1, WS_WCHUNK=1, WS_RESP=0, WS_WDEPTH >= 2) */
#ifndef WS_PAIR
#define WS_PAIR 0
#endif
/* WS_ALOAD 1: the K loop's x / w loads use the aligned 64 B form (the plan's core slots are 64 B aligned and every
   in-block offset is a multiple of 64; checked by a static_assert in the chess build). 0: load_unaligned_v (s4). */
#ifndef WS_ALOAD
#define WS_ALOAD 1
#endif
#if WS_ALOAD
#define P8W_LD(p) aie::load_v<64>(p)
#else
#define P8W_LD(p) aie::load_unaligned_v<64>((p), 32)
#endif
/* the aligned loads need every x / w slot of every core 64 B aligned (load_v drops the low address bits) */
#define P8W_SLOT_AL(o, pm) ((AIEHLC_PLAN_VIEW(o, pm) + AIEHLC_PLAN_OP_SLOT_LO(o, pm)) % 64 == 0 && AIEHLC_PLAN_OP_SLOT_STRIDE(o, pm) % 64 == 0)
#define P8W_S 22
#define P8W_S1 7
#define P8W_ROWS 5
#define P8W_HALF 6144 /* 32 planes x 192 B: one half of an input row */
#define P8W_WBLK 4096 /* packed weights of one output plane */
#define P8W_WN 40     /* weight blocks per group: 5 rows x 8 planes */
#ifndef WS_XDEPTH
#define WS_XDEPTH 3
#endif
#ifndef WS_WDEPTH
#define WS_WDEPTH 4
#endif
#ifndef WS_WKEEP
#define WS_WKEEP 1
#endif
#ifndef WS_XRING
#define WS_XRING 1
#endif
#ifndef WS_WCHUNK
#define WS_WCHUNK 1 /* output planes per weight block: 1 = 4 KB blocks, 2 = 8 KB, ... */
#endif
#define P8W_WB (WS_WCHUNK * P8W_WBLK)
#ifndef WS_RESP
#define WS_RESP 0 /* output planes 0 .. WS_RESP-1 resident in the core for the launch (block 0 .. WS_RESP-1) */
#endif
/* WS_ALIGN 64 (default): {.align = 64} on x / w, so the kernel analysis traces 64 B aligned blocks and accepts load_v
   (the plan slots are 64 B aligned anyway; WS_ALOAD needs it). 0: no .align (then build with WS_ALOAD=0). */
#ifndef WS_ALIGN
#define WS_ALIGN 64
#endif
#if WS_ALIGN
#define OPTS_AL , .align = WS_ALIGN
#else
#define OPTS_AL
#endif
#define OPTS_X {.depth = WS_XDEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = WS_XRING OPTS_AL}
#ifndef WS_WSHARE_OFF
#define WS_WSHARE_OFF 0
#endif
#if WS_WSHARE_OFF
#define OPTS_WS
#else
#define OPTS_WS .share = aie::share::broadcast,
#endif
#if WS_WKEEP
#define OPTS_W {.depth = WS_WDEPTH, OPTS_WS .stage = aie::stage::memtile, .keep = true OPTS_AL}
#else
#define OPTS_W {.depth = WS_WDEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = 1 OPTS_AL}
#endif

__global__ void layer_p8w(aie::port<input_window_int8 *, aie::shape<20, 64 * 192>> x,
                          aie::port<input_window_int8 *, aie::shape<4, P8W_WN * P8W_WBLK>> w,
                          aie::port<output_window_int8 *, aie::shape<20, 32 * 160>> z) {
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> P8W_MM;
    const int pm = aie::program_id(0), pn = aie::program_id(1);
#if S3_STAMP
    /* the launch counter: only launch S3_K writes stamps (klog is reset there and then kept, so the readout after
       the group shows that one steady-state launch; a per-launch reset is read before the group has run) */
    static int s3_img = 0;
    s3_img++;
    const int s3_on = (s3_img == S3_K);
#ifdef __AIENGINE__
    if (s3_on)
        klog_init();
#endif
#else
    const int s3_on = 0;
#endif
    S3K("kEnt", S3C());
#if WS_RESP > 0
    /* the resident planes: blocks 0 .. WS_RESP-1 of this column's weights, each acquired once and copied into a static
       buffer (the window is handed back at once: no port is held across the image; one window size per port) */
    alignas(64) static int8_t wcp[WS_RESP * P8W_WBLK];
    for (int jj = 0; jj < WS_RESP; jj++) {
        const int8_t *wb = aie::load_buffer(w, {pm, jj * P8W_WBLK}, {1, P8W_WBLK}, OPTS_W);
        for (int i = 0; i < P8W_WBLK / 64; i++)
            aie::store_unaligned_v(wcp + jj * P8W_WBLK + 64 * i, aie::load_unaligned_v<64>(wb + 64 * i, 32), 32);
        aie::release(w);
    }
#endif
#if WS_ALOAD && defined(__chess__) && defined(AIEHLC_PLAN_OP_SLOT_LO)
    static_assert(P8W_SLOT_AL(0, 0) && P8W_SLOT_AL(0, 1) && P8W_SLOT_AL(0, 2) && P8W_SLOT_AL(0, 3) && P8W_SLOT_AL(1, 0) && P8W_SLOT_AL(1, 1) && P8W_SLOT_AL(1, 2) && P8W_SLOT_AL(1, 3), "p8w: an x / w plan slot is not 64 B aligned (build with -D WS_ALOAD=0)");
#endif
    aie::set_rounding(aie::rounding_mode::positive_inf);
    aie::set_saturation(aie::saturation_mode::saturate);
    alignas(64) int32_t bpat[8][64];
    alignas(64) int16_t mpat[8][64];
#if WS_PFILL
    /* the 8-channel bias / multiplier of each plane repeated 8 times, by vector concat (the scalar fill below runs
       512 iterations x 8 bundles = ~4k cycles per launch) */
    for (int j = 0; j < 8; j++) {
        const aie::vector<int32_t, 8> b8 = aie::load_v<8>(p8w_b + 64 * pm + 8 * j);
        const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8);
        const aie::vector<int32_t, 32> b32 = aie::concat(b16, b16);
        aie::store_v(bpat[j], aie::concat(b32, b32));
        const aie::vector<int16_t, 8> m8 = aie::load_v<8>(p8w_m + 64 * pm + 8 * j);
        const aie::vector<int16_t, 16> m16 = aie::concat(m8, m8);
        const aie::vector<int16_t, 32> m32 = aie::concat(m16, m16);
        aie::store_v(mpat[j], aie::concat(m32, m32));
    }
#else
    for (int j = 0; j < 8; j++)
        for (int i = 0; i < 64; i++) {
            bpat[j][i] = p8w_b[64 * pm + 8 * j + (i & 7)];
            mpat[j][i] = p8w_m[64 * pm + 8 * j + (i & 7)];
        }
#endif
    const aie::vector<int16_t, 64> mvj[8] = {aie::load_v<64>(mpat[0]), aie::load_v<64>(mpat[1]),
                                            aie::load_v<64>(mpat[2]), aie::load_v<64>(mpat[3]),
                                            aie::load_v<64>(mpat[4]), aie::load_v<64>(mpat[5]),
                                            aie::load_v<64>(mpat[6]), aie::load_v<64>(mpat[7])};
#ifdef WS_NOX
    alignas(64) static int8_t xdum[6400];
#endif
#ifdef WS_NOW
    alignas(64) static int8_t wdum[4096];
#endif
#ifndef WS_OUTDIRECT
#define WS_OUTDIRECT 1 /* 1 (best, 27.7 us): write the output straight into the store window (no 6.4 KB staging copy) */
#endif
#if WS_OUTDIRECT
    /* the core's whole output: one block, 5 rows x (8 planes x 160 B), written in place */
    int8_t *od = aie::store_buffer(z, {P8W_ROWS * pn, 8 * pm * 160}, {P8W_ROWS, 8 * 160}, {.depth = 2, .align = 64});
#else
    alignas(64) int8_t lrow[P8W_ROWS][8][160]; /* the core's output: 5 rows x 8 planes x 160 B */
#endif
#ifdef WS_NOX
    { const int8_t *x0 = aie::load_buffer(x, {0, 0}, {1, P8W_HALF}, OPTS_X); (void)x0; aie::release(x); }
#endif
#ifdef WS_NOW
    { const int8_t *w0 = aie::load_buffer(w, {pm, 0}, {1, P8W_WB}, OPTS_W); (void)w0; aie::release(w); }
#endif
    S3K("lSta", S3C());
    for (int r = 0; r < P8W_ROWS; r++) {
        const int R = P8W_ROWS * pn + r;
#ifdef WS_NOX /* probe: the input is not streamed per row (weight-only floor), one block per launch */
        const int8_t *xa = xdum, *xb = xdum;
#else
        const int8_t *xa = aie::load_buffer(x, {R, 0}, {1, P8W_HALF}, OPTS_X);
        const int8_t *xb = aie::load_buffer(x, {R, P8W_HALF}, {1, P8W_HALF}, OPTS_X);
        S3K("xGot", S3C());
#endif
#if WS_PAIR
        /* two output planes per pass (the engine's k1_tri form): both 4 KB weight blocks held (w depth 4), 6
           accumulators, per K step 2 w + 3 x loads for 6 VMAC */
        for (int jj = 0; jj < 8; jj += 2) {
            const int8_t *w0 = aie::load_buffer(w, {pm, (r * 8 + jj) * P8W_WBLK}, {1, P8W_WBLK}, OPTS_W);
            const int8_t *w1 = aie::load_buffer(w, {pm, (r * 8 + jj + 1) * P8W_WBLK}, {1, P8W_WBLK}, OPTS_W);
            S3K("wGot", S3C());
            aie::accum<acc32, 64> s0, s1;
            s0.from_vector(aie::load_v<64>(bpat[jj]), 0);
            s1.from_vector(aie::load_v<64>(bpat[jj + 1]), 0);
            P8W_MM a0(s0), a1(s0), a2(s0), b0(s1), b1(s1), b2(s1);
            S3K("mSta", S3C());
#pragma chess_prepare_for_pipelining
            for (int cb = 0; cb < 32; cb++) {
                const aie::vector<int8_t, 64> u0 = P8W_LD(w0 + cb * 64), u1 = P8W_LD(w1 + cb * 64);
                const int8_t *p = xa + cb * 192;
                const aie::vector<int8_t, 64> v0 = P8W_LD(p), v1 = P8W_LD(p + 64), v2 = P8W_LD(p + 128);
                a0.mac(v0, u0);
                b0.mac(v0, u1);
                a1.mac(v1, u0);
                b1.mac(v1, u1);
                a2.mac(v2, u0);
                b2.mac(v2, u1);
            }
#pragma chess_prepare_for_pipelining
            for (int cb = 32; cb < 64; cb++) {
                const aie::vector<int8_t, 64> u0 = P8W_LD(w0 + cb * 64), u1 = P8W_LD(w1 + cb * 64);
                const int8_t *p = xb + (cb - 32) * 192;
                const aie::vector<int8_t, 64> v0 = P8W_LD(p), v1 = P8W_LD(p + 64), v2 = P8W_LD(p + 128);
                a0.mac(v0, u0);
                b0.mac(v0, u1);
                a1.mac(v1, u0);
                b1.mac(v1, u1);
                a2.mac(v2, u0);
                b2.mac(v2, u1);
            }
            S3K("mEnd", S3C());
            const aie::accum<acc32, 64> qs[6] = {a0.to_accum(), a1.to_accum(), a2.to_accum(),
                                                 b0.to_accum(), b1.to_accum(), b2.to_accum()};
            for (int k = 0; k < 6; k++) {
                const int j = jj + k / 3, t = k % 3;
                const aie::vector<int16_t, 64> t1 = qs[k].to_vector<int16_t>(P8W_S1);
                const aie::accum<acc32, 64> pr = aie::mul(t1, aie::load_v<64>(mpat[j]));
                const aie::vector<int8_t, 64> v = pr.to_vector<int8_t>(P8W_S - P8W_S1);
                int8_t *dst = od + r * 1280 + j * 160 + 64 * t;
                if (t < 2)
                    aie::store_unaligned_v(dst, v, 32);
                else
                    aie::store_unaligned_v(dst, v.extract<32>(0), 32);
            }
            aie::release(w);
            aie::release(w);
            S3K("wRel", S3C());
        }
#else
        for (int jj = 0; jj < 8; jj += WS_WCHUNK) {
#ifdef WS_NOW /* probe: one weight block per launch only (input-only floor) */
            const int8_t *wk = wdum;
#else
#if WS_RESP > 0
            const int8_t *wk = (jj < WS_RESP) ? wcp + jj * P8W_WBLK
                : aie::load_buffer(w, {pm, (WS_RESP + r * (8 - WS_RESP) + jj - WS_RESP) * P8W_WBLK}, {1, P8W_WB}, OPTS_W);
#else
            const int8_t *wk = aie::load_buffer(w, {pm, (r * 8 + jj) * P8W_WBLK}, {1, P8W_WB}, OPTS_W);
#endif
#endif
            S3K("wGot", S3C());
            for (int u = 0; u < WS_WCHUNK; u++) {
            const int j = jj + u;
            const int8_t *wp = wk + u * P8W_WBLK;
            S3K("mSta", S3C());
#if WS_MACFN && (defined(__chess__) || defined(AIE_API_X86EMU_H))
#if WS_OUTDIRECT
            p8w_plane(xa, xb, wp, bpat[j], mpat[j], od + r * 1280 + j * 160);
#else
            p8w_plane(xa, xb, wp, bpat[j], mpat[j], lrow[r][j]);
#endif
#else
            const aie::vector<int32_t, 64> bv = aie::load_v<64>(bpat[j]);
            aie::accum<acc32, 64> s;
            s.from_vector(bv, 0);
            P8W_MM m0(s), m1(s), m2(s);
#ifndef WS_NOMAC
#pragma chess_prepare_for_pipelining
            for (int cb = 0; cb < 32; cb++) {
                const aie::vector<int8_t, 64> b = P8W_LD(wp + cb * 64);
                const int8_t *p = xa + cb * 192;
                m0.mac(P8W_LD(p), b);
                m1.mac(P8W_LD(p + 64), b);
                m2.mac(P8W_LD(p + 128), b);
            }
#pragma chess_prepare_for_pipelining
            for (int cb = 32; cb < 64; cb++) {
                const aie::vector<int8_t, 64> b = P8W_LD(wp + cb * 64);
                const int8_t *p = xb + (cb - 32) * 192;
                m0.mac(P8W_LD(p), b);
                m1.mac(P8W_LD(p + 64), b);
                m2.mac(P8W_LD(p + 128), b);
            }
#endif
            S3K("mEnd", S3C());
            const aie::accum<acc32, 64> qs[3] = {m0.to_accum(), m1.to_accum(), m2.to_accum()};
            for (int t = 0; t < 3; t++) {
                const aie::vector<int16_t, 64> t1 = qs[t].to_vector<int16_t>(P8W_S1);
                const aie::accum<acc32, 64> pr = aie::mul(t1, aie::load_v<64>(mpat[j]));
                const aie::vector<int8_t, 64> v = pr.to_vector<int8_t>(P8W_S - P8W_S1);
#if WS_OUTDIRECT
                int8_t *dst = od + r * 1280 + j * 160 + 64 * t;
#else
                int8_t *dst = lrow[r][j] + 64 * t;
#endif
                if (t < 2)
                    aie::store_unaligned_v(dst, v, 32);
                else
                    aie::store_unaligned_v(dst, v.extract<32>(0), 32);
            }
#endif
            }
#ifndef WS_NOW
            if (jj >= WS_RESP)
                aie::release(w);
#endif
            S3K("wRel", S3C());
        }
#endif
#ifndef WS_NOX
        aie::release(x);
        aie::release(x);
#endif
        S3K("xRel", S3C());
    }
#if !WS_OUTDIRECT
    /* the core's whole output: one block, 5 rows x (8 planes x 160 B), written in place */
    int8_t *o = aie::store_buffer(z, {P8W_ROWS * pn, 8 * pm * 160}, {P8W_ROWS, 8 * 160}, {.depth = 2, .align = 64});
    for (int r = 0; r < P8W_ROWS; r++)
        for (int j = 0; j < 8; j++)
            for (int k = 0; k < 5; k++)
                aie::store_unaligned_v(o + r * 1280 + j * 160 + 32 * k,
                                       aie::load_unaligned_v<32>(lrow[r][j] + 32 * k, 32), 32);
#endif
    S3K("oEnd", S3C());
    aie::commit(z);
}
