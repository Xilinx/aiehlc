#ifndef RING_X
#define RING_X 4
#endif
#ifndef RING_W
#define RING_W 1
#endif
/* s1 knobs (variant of p8_cv_r_kernel.cc): S1_DEPTH = core slots of the input block (2..4);
 * S1_PROBE=1 = compute off (loads, MACs, requantize, LUT skipped; the golden check fails by design) */
#ifndef S1_DEPTH
#define S1_DEPTH 2
#endif
#ifndef S1_OUT_RB
#define S1_OUT_RB 10
#endif
/* s1p probe knobs (the golden check fails by design when either is on):
 * S1_XHALF=1: the input is planes 0..15 only (half the input stream), one load per row used for both channel halves
 * S1_ZHALF=1: each core stores 2 of its 4 output planes (half the output stream; z = physical planes 0, 2, .., 14) */
#ifndef S1_XHALF
#define S1_XHALF 0
#endif
#ifndef S1_ZHALF
#define S1_ZHALF 0
#endif
#ifndef S1_PROBE
#define S1_PROBE 0
#endif
/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * YOLO engine layer 59 (1x1 conv 256 -> 128, 40 x 40 px, SiLU) on the engine's own P8 buffers, in place:
 * the arithmetic of cv6_kernel.cc, but both tensors are declared with their memory layout (#pragma aie_layout)
 * instead of being staged by the host. A P8 buffer of one image is [plane][42 rows][48 px][8 ch] with zero-point
 * borders (row 0 / 41, px 0 / 41..47); the kernel reads and writes interior pixels only.
 *   x: logical [40 rows][32 planes x 40 px x 8 ch] = planes 0..31 of the input buffer, rows 1..40, px 1..40
 *   z: logical [40 rows][16 planes x 40 px x 8 ch] = planes 0..15 of the output buffer (which may hold more
 *      planes: a concat partner the host or another layer writes)
 * Core (pm, pn): output planes 4 pm .. 4 pm + 3, rows 10 pn .. 10 pn + 9 -- ONE block per launch (12,800 B), so
 * each core's output of one image is one packet and the shim BD's iteration is free for the image index.
 * The requantize writes straight into the output block (no row staging, no zero-point stores).
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "aiehlc_lut8.h"
#include "cv2_params.h" // cv2_p[4][512]: B, M, SiLU table per output group (layer constants)
// AIEHLC_KERNEL_PROLOGUE_END

// element address = 392 (row 1, px 1) + row * 384 + plane * 16128 + byte (pitch 48 px x 8 ch, 42 rows a plane)
/* s2 knobs (variant of p8_cv_r_s1p_kernel.cc, see doc/design/dmaphop_dataflow_plan.md and skill alignedwindowload):
 * CV_ALOAD 1 (default, 0: the s1p loads): x / w blocks {.align = 64} and aie::load_v<64> in the MAC loop (load_unaligned_v = VLD pairs + VSHIFT);
 * CV_PFILL 1 (default, 0: the s1p scalar fill): the bias / multiplier patterns built by aie::concat, not a scalar 128-iteration fill per launch */
#ifndef CV_ALOAD
#define CV_ALOAD 1
#endif
#ifndef CV_PFILL
#define CV_PFILL 1
#endif
#ifndef CV_LUTBANK
#define CV_LUTBANK 0
#endif
#ifndef CV_HOIST
#define CV_HOIST 0
#endif
#ifndef S3_STAMP
#define S3_STAMP 0
#endif
#ifndef S3_K
#define S3_K 90
#endif
#if S3_STAMP
#define S3K(tag, v) do { if (s3_on) klog(tag, (int)(v)); } while (0)
#define S3C() ((int)aie::tile::current().cycles())
#else
#define S3K(tag, v) do {} while (0)
#define S3C() 0
#endif
#if CV_ALOAD
#define P8_OPTS_X {.depth = S1_DEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X, .align = 64}
#define P8_OPTS_W {.resident = true, .stage = aie::stage::memtile_ring, .ring = RING_W, .keep = true, .align = 64}
#define P8_LD(p) aie::load_v<64>(p)
#else
#define P8_LD(p) aie::load_unaligned_v<64>((p), 32)
#endif
#if CV_LUTBANK && defined(__chess__)
/* the SiLU tables ab / cd as two arrays (the lookup reads both in one cycle; see skill aielutbankconflict);
   declared in the kernel body (file-scope names are not in the extracted kernel) */
#define P8_LUT_APPLY(d, n) aiehlc_lut8_apply_at(s2_lab, s2_lcd, (d), (n))
#else
#define P8_LUT_APPLY(d, n) aiehlc_lut8_apply(L, (d), (n))
#endif
#define P8_SLOT_AL(o, pm) ((AIEHLC_PLAN_VIEW(o, pm) + AIEHLC_PLAN_OP_SLOT_LO(o, pm)) % 64 == 0 && AIEHLC_PLAN_OP_SLOT_STRIDE(o, pm) % 64 == 0)
#if !defined(P8_NO_XLAYOUT) /* debug knobs: --define P8_NO_XLAYOUT=1 / P8_NO_ZLAYOUT=1 (the tensor row-major) */
#if S1_XHALF
#pragma aie_layout(x, 392, 40:384, 16:16128, 320:1)
#else
#pragma aie_layout(x, 392, 40:384, 32:16128, 320:1)
#endif
#endif
#if !defined(P8_NO_ZLAYOUT)
#if S1_ZHALF
#pragma aie_layout(z, 392, 40:384, 8:32256, 320:1)
#else
#pragma aie_layout(z, 392, 40:384, 16:16128, 320:1)
#endif
#endif

#define P8_S 22
#define P8_S1 7
#define P8_CB 32
#define P8_NR 40     /* rows of the layer */
#define P8_IPX 320   /* one plane row: the 40 interior px x 8 ch */
#define P8_NROW 10   /* rows per core */
#define P8_HALF 16
#define P8_WBLK 8192 /* packed weights of one output group */
#define P8_PBLK 512  /* per group: B (128 B), M (64 B), SiLU table (256 B), pad (cv2_params.h) */
/* shape macros are read as text by the kernel analysis: no #if around them, set them with --define
 * (S1_XHALF=1 needs P8_XP=16, S1_ZHALF=1 needs P8_ZP=2 P8_ZT=8) */
#ifndef P8_ZP
#define P8_ZP 4 /* output planes a core stores */
#endif
#ifndef P8_ZT
#define P8_ZT 16 /* output planes of the tensor */
#endif
#ifndef P8_XP
#define P8_XP 32 /* input planes loaded */
#endif
#define P8_ORB (P8_ZP * P8_IPX) /* one output row of a core: its stored planes x 320 B */
#if !CV_ALOAD
#define P8_OPTS_X {.depth = S1_DEPTH, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X}
#endif
#if !CV_ALOAD
#define P8_OPTS_W {.resident = true, .stage = aie::stage::memtile_ring, .ring = RING_W, .keep = true}
#endif

/* seed accumulator S of plane j, tile t: the bias (first channel half) or the stored partial sums */
#define P8_SEED(S, j)                                                                                        \
    if (h == 0) {                                                                                            \
        aie::accum<acc32, 32> hb;                                                                            \
        hb.from_vector(bvj[j], 0);                                                                           \
        S.insert(0, hb);                                                                                     \
        S.insert(1, hb);                                                                                     \
    } else                                                                                                   \
        S.from_vector(aie::load_v<64>(&acc[j][t][0]), 0);

/* finish plane j, tile t: store the partial sums (h = 0) or requantize into the output row (h = 1) */
#define P8_FIN(RR, j)                                                                                        \
    if (h == 0)                                                                                              \
        aie::store_v(&acc[j][t][0], RR.to_vector<int32_t>(0));                                               \
    else {                                                                                                   \
        const aie::vector<int16_t, 64> t1 = RR.to_vector<int16_t>(P8_S1);                                    \
        const aie::accum<acc32, 64> pr = aie::mul(t1, mvj64[j]);                                             \
        if ((j) < P8_ZP)                                                                                     \
            aie::store_v(orow + (j) * P8_IPX + 64 * t, pr.to_vector<int8_t>(P8_S - P8_S1));                  \
    }

__global__ void layer_p8(aie::port<input_window_int8 *, aie::shape<P8_NR, P8_XP * P8_IPX>> x,
                         aie::port<input_window_int8 *, aie::shape<4, P8_WBLK>> w,
                         aie::port<output_window_int8 *, aie::shape<P8_NR, P8_ZT * P8_IPX>> z) {
    typedef aie::mmul<8, 8, 8, int8_t, int8_t> P8_MM;
    const int pm = aie::program_id(0), pn = aie::program_id(1);
#if S3_STAMP
    /* klog stamps (S3_STAMP 1): only the launch with counter S3_K writes them (klog_init there), one core */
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
#if CV_ALOAD && defined(__chess__) && defined(AIEHLC_PLAN_OP_SLOT_LO)
    static_assert(P8_SLOT_AL(0, 0) && P8_SLOT_AL(0, 1) && P8_SLOT_AL(0, 2) && P8_SLOT_AL(0, 3) && P8_SLOT_AL(1, 0) && P8_SLOT_AL(1, 1) && P8_SLOT_AL(1, 2) && P8_SLOT_AL(1, 3), "p8 cv r: an x / w plan slot is not 64 B aligned (build with --define CV_ALOAD=0)");
#endif
    const int8_t *wp = aie::load_buffer(w, {pm, 0}, {1, P8_WBLK}, P8_OPTS_W);
    S3K("wG", S3C());
    const int8_t *pp = cv2_p + pm * P8_PBLK;
    const int32_t *Bv = (const int32_t *)(pp);
    const int16_t *Mv = (const int16_t *)(pp + 128);
    S3K("ptr", S3C());
    aie::set_rounding(aie::rounding_mode::positive_inf);
    S3K("rnd", S3C());
    aie::set_saturation(aie::saturation_mode::saturate);
    S3K("srd", S3C());
#if CV_LUTBANK && defined(__chess__)
    alignas(64) static int16_t s2_lab[512];
    alignas(64) static int16_t s2_lcd[512];
    S3K("lab", (int)(long)s2_lab);
    S3K("lcd", (int)(long)s2_lcd);
    aiehlc_lut8_set_at(s2_lab, s2_lcd, pp + 192);
#elif CV_HOIST
    /* the SiLU table of this core (one plane group, pm) is built once and kept in static storage: a persistent
       kernel keeps its .bss across launches; the key (pm) guards a core that sees another group */
    static int s2_key = -1;
    static aiehlc_lut8 s2_L;
    aiehlc_lut8 &L = s2_L;
    S3K("key", s2_key);
    if (s2_key != pm) {
        aiehlc_lut8_set(L, pp + 192);
        s2_key = pm;
    }
    S3K("tbl", S3C());
#else
    aiehlc_lut8 L;
    aiehlc_lut8_set(L, pp + 192);
#endif
#if CV_PFILL
    /* lane i of a 32-lane half is (pixel i / 8, channel i % 8): the 8 channels of plane j repeated 4 times, by concat */
    aie::vector<int32_t, 32> bvj[4];
    aie::vector<int16_t, 64> mvj64[4];
    for (int j = 0; j < 4; j++) {
        const aie::vector<int32_t, 8> b8 = aie::load_v<8>(Bv + 8 * j);
        const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8);
        bvj[j] = aie::concat(b16, b16);
        const aie::vector<int16_t, 8> m8 = aie::load_v<8>(Mv + 8 * j);
        const aie::vector<int16_t, 16> m16 = aie::concat(m8, m8);
        const aie::vector<int16_t, 32> m32 = aie::concat(m16, m16);
        mvj64[j] = aie::concat(m32, m32);
    }
    S3K("pfl", S3C());
#else
    alignas(64) int32_t bpat[4][32];
    alignas(64) int16_t mpat[4][32];
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 32; i++) { /* lane i of a 32-lane half is (pixel i / 8, channel i % 8) */
            bpat[j][i] = Bv[8 * j + (i & 7)];
            mpat[j][i] = Mv[8 * j + (i & 7)];
        }
    const aie::vector<int32_t, 32> bvj[4] = {aie::load_v<32>(bpat[0]), aie::load_v<32>(bpat[1]),
                                            aie::load_v<32>(bpat[2]), aie::load_v<32>(bpat[3])};
    aie::vector<int16_t, 64> mvj64[4];
    for (int j = 0; j < 4; j++)
        mvj64[j] = aie::concat(aie::load_v<32>(mpat[j]), aie::load_v<32>(mpat[j]));
#endif
    alignas(64) int32_t acc[4][5][64]; /* partial sums of the first channel half, per plane and tile */
    /* the core's whole output of this image: rows 10 pn .. 10 pn + 9 of planes 4 pm .. 4 pm + 3 */
    /* s1o knob: S1_OUT_RB output rows per committed block (10 = the single block of p8_cv_r_s1_kernel.cc) */
    int8_t *o = nullptr;
    S3K("lSta", S3C());
    for (int r = 0; r < P8_NROW; r++) {
        const int R = P8_NROW * pn + r;
        const int rb = r % S1_OUT_RB;
        if (rb == 0)
            o = aie::store_buffer(z, {P8_NROW * pn + r, P8_ZP * pm * P8_IPX}, {S1_OUT_RB, P8_ORB}, {.depth = 2, .align = 64});
        int8_t *orow = o + rb * P8_ORB;
#if S1_XHALF
        const int8_t *xr = nullptr;
#endif
        for (int h = 0; h < 2; h++) { /* channel half: planes 16 h .. 16 h + 15 */
#if S1_XHALF
            if (h == 0)
                xr = aie::load_buffer(x, {R, 0}, {1, P8_HALF * P8_IPX}, P8_OPTS_X);
#else
            const int8_t *xr = aie::load_buffer(x, {R, P8_HALF * h * P8_IPX}, {1, P8_HALF * P8_IPX}, P8_OPTS_X);
#endif
            S3K("xG", S3C());
            for (int t = 0; t < 5; t++) { /* pixels 8 t + 1 .. 8 t + 8 of the row */
                aie::accum<acc32, 64> s0, s1, s2, s3;
                P8_SEED(s0, 0)
                P8_SEED(s1, 1)
                P8_SEED(s2, 2)
                P8_SEED(s3, 3)
                P8_MM m0(s0), m1(s1), m2(s2), m3(s3);
#if S1_PROBE != 1
#pragma chess_prepare_for_pipelining
                for (int cb = 0; cb < P8_HALF; cb++) {
                    const aie::vector<int8_t, 64> a = P8_LD(xr + cb * P8_IPX + 64 * t);
                    m0.mac(a, P8_LD(wp + (0 * P8_CB + P8_HALF * h + cb) * 64));
                    m1.mac(a, P8_LD(wp + (1 * P8_CB + P8_HALF * h + cb) * 64));
                    m2.mac(a, P8_LD(wp + (2 * P8_CB + P8_HALF * h + cb) * 64));
                    m3.mac(a, P8_LD(wp + (3 * P8_CB + P8_HALF * h + cb) * 64));
                }
#endif
                const aie::accum<acc32, 64> r0 = m0.to_accum(), r1 = m1.to_accum(), r2 = m2.to_accum(),
                                           r3 = m3.to_accum();
#if S1_PROBE != 1
                P8_FIN(r0, 0)
                P8_FIN(r1, 1)
                P8_FIN(r2, 2)
                P8_FIN(r3, 3)
#endif
            }
            S3K("mE", S3C());
#if S1_PROBE != 1
            if (h == 1)
                P8_LUT_APPLY(orow, 10 * P8_ZP);
#endif /* 4 planes x 320 B = 40 pieces of 32, in place */
            S3K("hE", S3C());
#if S1_XHALF
            if (h == 1)
#endif
                aie::release(x);
        }
        if (rb == S1_OUT_RB - 1)
            aie::commit(z);
    }
    S3K("oEnd", S3C());
    aie::release(w);
}
