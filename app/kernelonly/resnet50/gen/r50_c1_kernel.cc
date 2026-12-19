/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * r50_c1: a 1x1 conv, stride 1 or 2, of an int8 network quantized by TVM (ResNet-50's bottleneck convs: conv1, conv3
 * with the fused residual add, the downsamples), one output-channel part per launch, on the P8 images in place. The
 * epilogue is the exact TVM requantize (src/aiednn/micro/requant_q31.h); the data movement is the pass form of
 * r18_c3p_kernel.cc with one tap and with the core's rows in groups, so one kernel text serves 56 px to 7 px:
 *
 *   x    [CB planes][NR rows][XPITCH]: the tensor in memory order, from px 1 of row 1 (a row's XPITCH bytes end in
 *        px 0 of the next row: read, not used). Stride 1: XPITCH = PITCH, rows XROW = PITCH apart. Stride 2
 *        (R50C_S 2, the downsample convs of layers 2 - 4, no add): the port's rows are the EVEN input rows (XROW =
 *        2 XPITCH apart, XPITCH the input tensor's pitch) and the kernel keeps the even px of each block (xdec); a
 *        pass's planes may arrive in R50C_XH blocks of CBX = CBS / XH planes (the MAC passes then follow the core's
 *        memory, not the x block: layer 14 runs ONE pass over 32 planes from four loads). Row group g, pass h loads {CBS, RPP, PITCH} at {h CBS, NROW pn +
 *        g RPP, 0}: CBS input planes x RPP contiguous rows; the cores of a mesh row share it (broadcast). A tile
 *        is ONE aligned 64-byte load (8 px x 8 channels). The walk is rows outside, planes inside: with NG > 1
 *        and NH > 1 the build needs AIEHLC_INPLACE_LOOP_SWAP=1 (skill inplaceloopswap); the shim BD then reads it
 *        in three dims. (The row-major declaration [NR][CB][IPX] re-bases the BD per pass, which an image group
 *        with one output block per image cannot pace: `re-based input without an output channel`, board.)
 *   w    [MESH][WCF]: per mesh column the packed weights [cb][64] of its output planes, in blocks of CBS planes.
 *        R50C_WHOLD 1: ONE block of the column's OPC x CB x 64 bytes per image, held while the image is computed
 *        (small weight sets: the stream carries them once per image). 0: block (g, h, p) of BLKB bytes at
 *        ((g NH + h) OPC + p) BLKB, loaded once each: the column's stream holds NG copies (kept in the MemTile).
 *        R50C_WSTAT 1 (held weights only): NO w port -- the four columns' weights are a table of the kernel
 *        (inst_wk [MESH][WCOL] in inst_params.h, beside the parameter records). The core then has two inputs and
 *        the addend gets the second S2MM channel as a per-core stream instead of riding x (see res).
 *   res  the addend of the fused add, in the core's NG x NH rounds: segment (g, h) = RSEG = RPP PITCH / NH bytes
 *        per plane of the group's rows (contiguous in the plane), gathered into arow. With a w port it RIDES the
 *        x stream (three inputs on two S2MM channels, skill planriderstream): every core receives the union of
 *        its mesh column's four blocks. With R50C_WSTAT it is a per-core stream of its own channel: a core
 *        receives its own block only.
 *   z    [NR][CO planes x IPX]: store blocks of ROWB rows of the core's OPC planes (ROWB a multiple of RPP).
 *
 * The tensor may be smaller than the run (14 px runs as 16 x 16, 7 px as 8 x 8, 28 px as 28 x 32): cells with
 * row >= VR or px >= VW are border cells of the image and get the border value (as r18_c3p). Partial sums of a
 * row group wait in sacc between the passes (NH > 1 only). Geometry and knobs are literal --define's of the build
 * (r50_c1_gen_data.py writes them; net_r50_c1.plan chooses RPP / NH / ROWB / WHOLD / the parts).
 *
 * R50C_K 3 (default 1): the same walk for a 3x3 stride-1 conv without the add (ResNet-50's conv2 of a bottleneck; the
 * pass form of r18_c3p_kernel.cc with row groups and the 2 x 2 MAC block). What changes:
 *   x    the port is the PADDED image from row 0, px 0: [CB][XR = NR + 2][PITCH]; row group g, pass h loads
 *        {CBS, RPP + 2, PITCH} at {h CBS, NROW pn + g RPP, 0} (two rows more than the group: consecutive groups read
 *        two rows twice). A tile reads px 8 t .. 8 t + 9 of three rows: two aligned 64-byte loads per row (three for
 *        a pair of tiles), tap dx = those bytes shifted down by 8 dx.
 *   w    a block is [tap][cbl][64], 9 CBS 64 bytes per plane (r50_c1_gen_data.weights).
 * R50C_K 3 with R50C_S 2 (ResNet-50's conv2 of the first bottleneck of layers 2 - 4): the port is the padded INPUT
 * image from row 0, px 0, every row ([CB][XR = 2 NR + 1][XPITCH], XPITCH = 2 IPX); row group g loads
 * {CBX, 2 RPP + 1, XPITCH} at input row 2 (NROW pn + g RPP) (one row twice for consecutive groups). The kernel keeps
 * each block de-interleaved in xdec: the even px of every row ([plane][row][IPX]) and, R50C_XO bytes on, the odd px.
 * Output px c of row r reads input px 2 c + dx of rows 2 r + dy: tap dx 0 = the even tile, dx 1 = the odd tile,
 * dx 2 = the even bytes one px on. The MAC block, the weight blocks and the passes are the stride-1 form's.
 * Every helper is a macro and every array a function-local static: net_member.py prefixes macros, not functions.
 ******************************************************************************/
// AIEHLC_KERNEL_PROLOGUE_BEGIN
#include "inst_params.h" // inst_p[MESH][R50C_PSZ]: per column int32 bias[8] per plane, then a q31 record per plane; inst_wk (R50C_WSTAT)
#if defined(__chess__) || defined(AIE_API_X86EMU_H)
#include "requant_q31.h" // aiednn micro-kernel: exact TVM requantize and fused add (src/aiednn/micro)
#endif
#if defined(R50C_STAMPO) && defined(__chess__) /* the stamp probe's timer and totals (functions live in the prologue) */
__attribute__((noinline)) static unsigned r50c_cyc() { return (unsigned)aie::tile::current().cycles(); }
static unsigned r50c_st[10], r50c_keep[20], r50c_tp, r50c_out;
static int r50c_inv;
#endif
// AIEHLC_KERNEL_PROLOGUE_END

#ifndef R50C_ADD
#define R50C_ADD 0
#endif
#ifndef R50C_MESH
#define R50C_MESH 4
#endif
#ifndef R50C_WSTAT
#define R50C_WSTAT 0
#endif
#ifndef R50C_K
#define R50C_K 1
#endif
#ifndef RING_X
#define RING_X 2
#endif
#define R50C_NROW (R50C_NR / R50C_MESH)
#define R50C_NG (R50C_NROW / R50C_RPP)
#define R50C_OPC (R50C_CO / R50C_MESH)
#define R50C_NT (R50C_IPX / 64)
#define R50C_CBS (R50C_CB / R50C_NH)
#ifndef R50C_XH
#define R50C_XH 1 /* stride 2: x loads per pass (the planes of a pass arrive in R50C_XH blocks of R50C_CBX planes) */
#endif
#define R50C_CBX (R50C_CBS / R50C_XH)
#define R50C_BLKB (R50C_K * R50C_K * R50C_CBS * 64)
#define R50C_S2K3 (R50C_S == 2 && R50C_K == 3)
#define R50C_XRB (R50C_S2K3 ? 2 * R50C_RPP + 1 : R50C_RPP + R50C_K - 1) /* rows of an x block */
#define R50C_RSTEP (R50C_S2K3 ? 2 : 1) /* x rows per output row (1x1 stride 2: the port's rows are the even rows) */
#define R50C_XP (R50C_S == 2 ? R50C_IPX : R50C_PITCH) /* row pitch of the tiles the MACs read */
#define R50C_PSZ ((R50C_OPC * 176 + 63) / 64 * 64)
#define R50C_MM aie::mmul<8, 8, 8, int8_t, int8_t>
#if R50C_WHOLD
#define R50C_WCOL (R50C_OPC * R50C_NH * R50C_BLKB)
#else
#define R50C_WCOL (R50C_NG * R50C_OPC * R50C_NH * R50C_BLKB)
#endif

#if R50C_IPX % 64 != 0 || R50C_IPX > R50C_PITCH || R50C_PITCH % 64 != 0
#error "r50_c1: a row is whole 8-px tiles inside the row pitch"
#endif
#if R50C_NROW % R50C_RPP != 0 || R50C_ROWB % R50C_RPP != 0 || R50C_NROW % R50C_ROWB != 0 || R50C_CB % R50C_NH != 0
#error "r50_c1: RPP divides ROWB, ROWB divides the core's rows, NH divides the input planes"
#endif
#if R50C_S == 1 && (R50C_XPITCH != R50C_PITCH || R50C_XROW != R50C_PITCH || R50C_XBASE != (R50C_K == 3 ? 0 : R50C_BASE))
#error "r50_c1: stride 1 reads the input rows at the output's pitch"
#endif
#if R50C_K != 1 && R50C_K != 3
#error "r50_c1: a 1x1 or a 3x3 conv"
#endif
#if R50C_XR != (R50C_S2K3 ? 2 * R50C_NR + 1 : R50C_NR + R50C_K - 1)
#error "r50_c1: the x port has the run's rows (3x3: and the two border rows; 3x3 stride 2: 2 NR + 1 input rows)"
#endif
#if R50C_K == 3 && (R50C_ADD || R50C_WSTAT)
#error "r50_c1: the 3x3 form is without the add, with a weight port"
#endif
/* 3x3: the last tile's padded px 8 NT, 8 NT + 1 feed the output px 8 NT - 2, 8 NT - 1 only. Where the pitch ends with
   the run's px those two are border cells (masked) and the load that would leave the row repeats the one before. */
#if R50C_K == 3 && R50C_S == 1 && R50C_NT * 64 + 64 > R50C_PITCH && R50C_VW > 8 * R50C_NT - 2
#error "r50_c1: 3x3: the last tile reads past the row pitch and its last two px are tensor cells"
#endif
#if R50C_S == 2 && R50C_K == 1 && (R50C_XROW != 2 * R50C_XPITCH || 2 * R50C_IPX > R50C_XPITCH || R50C_XPITCH % 64 != 0 || R50C_ADD)
#error "r50_c1: stride 2 reads every other input row of 2 x IPX bytes, without the add"
#endif
/* 3x3 stride 2: the last tile's tap dx 2 reads the even px 8 NT of the row, which the de-interleaved row does not
   hold: it feeds the output px 8 NT - 1 only, which must be a border cell (masked) */
#if R50C_S2K3 && (R50C_XROW != R50C_XPITCH || R50C_XPITCH != 2 * R50C_IPX || R50C_VW > 8 * R50C_NT - 1)
#error "r50_c1: 3x3 stride 2 reads every input row of exactly 2 x IPX bytes, and the run's last px is a border cell"
#endif
#if R50C_S != 1 && R50C_S != 2
#error "r50_c1: stride 1 or 2"
#endif
#if R50C_CBS % R50C_XH != 0 || (R50C_XH != 1 && R50C_S != 2)
#error "r50_c1: R50C_XH divides the planes of a pass; several x loads per pass are the stride-2 form's"
#endif
#if R50C_B1 != 16
#error "r50_c1: the records' stage-1 shift is 16 (r50_c1_gen_data.decode_b16)"
#endif
#if R50C_WCF != R50C_WCOL
#error "r50_c1: the weight port is the column's blocks (r50_c1_gen_data.py)"
#endif
#if R50C_WSTAT && !R50C_WHOLD
#error "r50_c1: the weight table of the kernel (R50C_WSTAT) is the held form's block per column"
#endif

#pragma aie_layout(x, R50C_XBASE, R50C_CB:R50C_PLANE, R50C_XR:R50C_XROW, R50C_XPITCH:1)
#pragma aie_layout(z, R50C_BASE, R50C_NR:R50C_PITCH, R50C_CO:R50C_ZPLANE, R50C_IPX:1)
#if R50C_ADD
#pragma aie_layout(res, R50C_BASE, R50C_RRS:R50C_RSEG, R50C_CO:R50C_APLANE, R50C_RSEG:1)
#if R50C_RSEG % 64 == 0 /* the addend block starts on a 64-byte boundary: 64-byte copies */
#define R50C_OPTS_R {.depth = 2, .stage = aie::stage::memtile_ring, .align = 64}
#define R50C_RCP 64
#else
#define R50C_OPTS_R {.depth = 2, .stage = aie::stage::memtile_ring}
#define R50C_RCP 16
#endif
#if R50C_RSEG % 16 != 0 || R50C_RSEG * R50C_NH != R50C_PITCH * R50C_RPP || R50C_RRS != R50C_MESH * R50C_NG * R50C_NH
#error "r50_c1: RSEG must be RPP * PITCH / NH and a multiple of 16, RRS must be MESH * NG * NH"
#endif
/* The addend segment is HELD (not copied) while its row group is computed when it is a per-core stream of its own
   channel (R50C_WSTAT) and one segment is the group's rows (NH 1). A rider must be copied and released at once: its
   two slots held would stop the x chunk behind it in the same stream (ResNet-18 R7, r18_c3_derive.py addcopy). */
#define R50C_RHOLD (R50C_WSTAT && R50C_NH == 1)
/* The fused add of 32 lanes, exact, on 16-bit lanes (the constants INST_ADD_* are r50_c1_gen_data.add_consts, proven
   there against the q31 formula for all 256 x 256 input pairs). requant_q31.h's add_q31_s8_32 widens both operands
   to int32 lanes and multiplies 32 x 16 bit (two shuffles + two multiplies per product, six vector moves): the
   stamps of layer 15 (2026-12-09) showed 54 cycles per chain. Here, per operand y (stored int8) with x = y + c:
       Q = (x M 2^l + 2^(s-1)) >> s = (x mh + ((x ml + 2^(s-1-l)) >> 16)) >> (s - l - 16),   M = mh 2^16 + ml
   as  t = (K1 + y ml) >> 16        K1 = 2^(s-1-l) + c ml            one 8 x 16 MAC into acc32, 16-bit result
       Q = (KP + y mh + t) >> k     KP = c mh (- 128 2^k on the s side: the stored value is the sum - 128)
   three MACs and two shifts per operand, no shuffle; the sum saturates into int8. */
#define R50C_ADD1(V, SC, AR)                                                                                    \
    const aie::vector<int8_t, 32> V##s = aie::load_v<32>(SC), V##r = aie::load_v<32>(AR);                       \
    const aie::vector<int16_t, 32> V##ts = aie::mac(a_sk1, V##s, a_sml).to_vector<int16_t>(16);                 \
    const aie::vector<int16_t, 32> V##tr = aie::mac(a_rk1, V##r, a_rml).to_vector<int16_t>(16);                 \
    const aie::vector<int16_t, 32> V##qs =                                                                      \
        aie::mac(aie::mac(a_skp, V##s, a_smh), V##ts, a_one).to_vector<int16_t>(INST_ADD_SSH);                  \
    const aie::vector<int16_t, 32> V##qr =                                                                      \
        aie::mac(aie::mac(a_rkp, V##r, a_rmh), V##tr, a_one).to_vector<int16_t>(INST_ADD_RSH);                  \
    aie::accum<acc32, 32> V##a;                                                                                 \
    V##a.from_vector(aie::add(V##qs, V##qr), 0);                                                                \
    const aie::vector<int8_t, 32> V = V##a.to_vector<int8_t>(0);
#define R50C_ADDROW(SC, AR)                                                                                     \
    {                                                                                                           \
        int i = 0;                                                                                              \
        for (; i + 128 <= R50C_IPX; i += 128) {                                                                 \
            R50C_ADD1(v0, (SC) + i, (AR) + i)                                                                   \
            R50C_ADD1(v1, (SC) + i + 32, (AR) + i + 32)                                                         \
            R50C_ADD1(v2, (SC) + i + 64, (AR) + i + 64)                                                         \
            R50C_ADD1(v3, (SC) + i + 96, (AR) + i + 96)                                                         \
            aie::store_v((SC) + i, v0);                                                                         \
            aie::store_v((SC) + i + 32, v1);                                                                    \
            aie::store_v((SC) + i + 64, v2);                                                                    \
            aie::store_v((SC) + i + 96, v3);                                                                    \
        }                                                                                                       \
        for (; i < R50C_IPX; i += 64) {                                                                         \
            R50C_ADD1(v0, (SC) + i, (AR) + i)                                                                   \
            R50C_ADD1(v1, (SC) + i + 32, (AR) + i + 32)                                                         \
            aie::store_v((SC) + i, v0);                                                                         \
            aie::store_v((SC) + i + 32, v1);                                                                    \
        }                                                                                                       \
    }
#endif

/* R50C_STAMPO=n (probe; GOLDEN fails by design in one image): the cycle totals of the kernel calls n and n + 1 (call 0
   is the plain first launch), ten words each -- TOT, GAP (go-lock idle since the previous call ended), XLD (waits
   for an x block), WLD (weight blocks), RES (addend segments: wait + copy), MAC (the MAC loops and the tiles'
   requantize), REQ (the addend copy of a rider; RES is then the wait alone), POST (fused add + mask; stride 2: the even-px copy), ZST (waits for an output block),
   ZCM (commits) -- written over the
   first 80 bytes of the core's first output block in call n + 2; r50_c1_test.cc prints them. The timer is read in a
   noinline call, once per plane pair and row group: MAC holds the requantize too (per-tile stamps of
   the first form cost 27 us per image; the split is in the comment of R50C_PP). */
#if defined(R50C_STAMPO) && defined(__chess__)
#define R50C_T(k)                                                                                               \
    {                                                                                                           \
        const unsigned r50c_now = r50c_cyc();                                                                   \
        r50c_st[k] += r50c_now - r50c_tp, r50c_tp = r50c_now;                                                   \
    }
#else
#define R50C_T(k)
#endif

#define R50C_OPTS_XB {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile_ring, .ring = RING_X, .align = 64}
#define R50C_OPTS_WS {.depth = 2, .share = aie::share::broadcast, .stage = aie::stage::memtile, .keep = true, .align = 64}

/* Stride 2: the even px of one x block {CBX, RPP, XPITCH} into XD ([plane][row][IPX]); the block is released at once
   (every output plane and every later tile reads the copy). Where a row's pitch is exactly its 2 x IPX bytes the
   block's tiles are contiguous and the copy is ONE loop of four tiles per iteration, straight-line: the compiler
   does not overlap the iterations of a one-tile loop (10 bundles per tile in the listing, 12 cycles per tile in the
   stamps of layer 14 with the nested form, 2026-12-09), four independent chains in one block it interleaves. */
#if R50C_S2K3 /* 3x3: the even and the odd px of every 16-px unit; the odd half R50C_XO bytes after the even half */
#define R50C_XO (R50C_CBS * R50C_XRB * R50C_IPX)
#define R50C_XDEC1(J)                                                                                           \
    const aie::vector<int8_t, 128> c##J = aie::concat(aie::load_v<64>(s2 + (J) * 128), aie::load_v<64>(s2 + (J) * 128 + 64)); \
    const aie::vector<int8_t, 64> e##J = aie::filter_even(c##J, 8), o##J = aie::filter_odd(c##J, 8);
#define R50C_XDST(J)                                                                                            \
    aie::store_v(xd + (j + (J)) * 64, e##J);                                                                    \
    aie::store_v(xd + R50C_XO + (j + (J)) * 64, o##J);
#if (R50C_CBX * R50C_XRB * R50C_NT) % 2 == 0
#define R50C_XDU 2
#define R50C_XDBODY R50C_XDEC1(0) R50C_XDEC1(1) R50C_XDST(0) R50C_XDST(1)
#else
#define R50C_XDU 1
#define R50C_XDBODY R50C_XDEC1(0) R50C_XDST(0)
#endif
#define R50C_XDEC(XD)                                                                                           \
    {                                                                                                           \
        int8_t *xd = (XD);                                                                                      \
        for (int j = 0; j < R50C_CBX * R50C_XRB * R50C_NT; j += R50C_XDU)                                       \
            chess_prepare_for_pipelining {                                                                      \
                const int8_t *s2 = xg + j * 128;                                                                \
                R50C_XDBODY                                                                                     \
            }                                                                                                   \
    }                                                                                                           \
    aie::release(x);                                                                                            \
    R50C_T(7)
#elif R50C_S == 2 && R50C_XPITCH == 2 * R50C_IPX && (R50C_CBX * R50C_RPP * R50C_NT) % 4 == 0
#define R50C_XDEC1(J)                                                                                           \
    const aie::vector<int8_t, 64> e##J =                                                                        \
        aie::filter_even(aie::concat(aie::load_v<64>(s2 + (J) * 128), aie::load_v<64>(s2 + (J) * 128 + 64)), 8);
#define R50C_XDEC(XD)                                                                                           \
    {                                                                                                           \
        int8_t *xd = (XD);                                                                                      \
        for (int j = 0; j < R50C_CBX * R50C_RPP * R50C_NT; j += 4)                                              \
            chess_prepare_for_pipelining {                                                                      \
                const int8_t *s2 = xg + j * 128;                                                                \
                R50C_XDEC1(0)                                                                                   \
                R50C_XDEC1(1)                                                                                   \
                R50C_XDEC1(2)                                                                                   \
                R50C_XDEC1(3)                                                                                   \
                aie::store_v(xd + j * 64, e0);                                                                  \
                aie::store_v(xd + j * 64 + 64, e1);                                                             \
                aie::store_v(xd + j * 64 + 128, e2);                                                            \
                aie::store_v(xd + j * 64 + 192, e3);                                                            \
            }                                                                                                   \
    }                                                                                                           \
    aie::release(x);                                                                                            \
    R50C_T(7)
#elif R50C_S == 2
#define R50C_XDEC(XD)                                                                                           \
    {                                                                                                           \
        int8_t *xd = (XD);                                                                                      \
        for (int k = 0; k < R50C_CBX * R50C_RPP; k++)                                                           \
            for (int t = 0; t < R50C_NT; t++) {                                                                 \
                const int8_t *s2 = xg + k * R50C_XPITCH + t * 128;                                              \
                aie::store_v(xd + k * R50C_IPX + t * 64,                                                        \
                             aie::filter_even(aie::concat(aie::load_v<64>(s2), aie::load_v<64>(s2 + 64)), 8));  \
            }                                                                                                   \
    }                                                                                                           \
    aie::release(x);                                                                                            \
    R50C_T(7)
#endif

/* The MAC block: R50C_PP planes of a column x R50C_TB tiles of a row are computed together, so every x tile load
   and every weight load feeds two MACs and the inner loop (one input plane per iteration) runs up to four MACs --
   the loop is then bound by the MAC unit, not by its set-up. R50C_PP (r50_c1_gen_data.py): 2 when the column has
   an even number of planes and two planes' weights fit a block (held weights: always; else the weight block is the
   PAIR's: 2 BLKB). R50C_TB: 2 when the row has an even number of tiles.
   Measured (stamps and listings, palmyra-14, 2026-12-09): one plane and one tile per block with the bias built per
   tile: 36 cycles per 8-VMAC tile (layer 4); plane pairs: 19 per tile and plane; layer 28 (14 px, four passes, one
   plane per weight block, 8 VMACs per tile and pass): 63 cycles per tile and pass.
   The accumulators start from the plane's bias: NH 1: built once per plane pair in registers (R50C_BIAS) or, for a
   block of four, loaded from btile; NH > 1: loaded from btile in pass 0 and from the row group's partial sums sacc
   in the later passes -- one code path, a pointer select. (Starting sacc as the bias with a store loop per row
   group ended the chess back end with `Internal error: Expected scheduled opn or bundle mapping`, layer 28.)
   The requantize stays per tile, straight from the accumulator: the same chains fed from memory in a loop of their
   own ran 60 cycles per 32 lanes one at a time (the compiler does not overlap the iterations) and 30 with four
   chains per block, against 26 here -- the chain is ~21 single-unit vector operations per 32 lanes. */
#ifndef R50C_PP
#define R50C_PP (R50C_WHOLD && R50C_OPC % 2 == 0 ? 2 : 1)
#endif
#define R50C_TB (R50C_NT % 2 == 0 ? 2 : 1)
#if R50C_OPC % R50C_PP != 0 || (R50C_PP != 1 && R50C_PP != 2)
#error "r50_c1: R50C_PP is 1 or 2 and divides the column's planes"
#endif
/* the bias of plane P as the 64 lanes of a tile's accumulator (lane = pixel * 8 + channel) */
#define R50C_BIAS(BZ, P)                                                                                        \
    aie::accum<acc32, 64> BZ;                                                                                   \
    {                                                                                                           \
        const aie::vector<int32_t, 8> b8 = aie::load_v<8>((const int32_t *)pp + 8 * (P));                       \
        const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8);                                               \
        aie::accum<acc32, 32> s0;                                                                               \
        s0.from_vector(aie::concat(b16, b16), 0);                                                               \
        BZ.insert(0, s0);                                                                                       \
        BZ.insert(1, s0);                                                                                       \
    }
/* accumulator M of (plane P, tile T): declared, started, bound to its mmul. Four accumulators of 64 lanes are the
   core's eight accumulator registers: the bias of a block of four must come from memory (R50C_BMEM: btile), held
   in registers it is spilled to the stack around every block (80 bundles per block in the listing of layer 15). */
#define R50C_BMEM (R50C_NH == 1 && R50C_PP * R50C_TB > 2)
#if R50C_NH > 1 || R50C_BMEM
#if R50C_NH > 1
#define R50C_SRC(P, T) (h ? sacc[r][P][T] : btile[P])
#else
#define R50C_SRC(P, T) btile[P]
#endif
#define R50C_OPEN(M, K, P, T)                                                                                   \
    aie::accum<acc32, 64> M##a;                                                                                 \
    {                                                                                                           \
        const int32_t *sp = R50C_SRC(P, T);                                                                     \
        aie::accum<acc32, 32> s0, s1;                                                                           \
        s0.from_vector(aie::load_v<32>(sp), 0);                                                                 \
        s1.from_vector(aie::load_v<32>(sp + 32), 0);                                                            \
        M##a.insert(0, s0);                                                                                     \
        M##a.insert(1, s1);                                                                                     \
    }                                                                                                           \
    R50C_MM M(M##a);
#else
#define R50C_OPEN(M, K, P, T)                                                                                   \
    aie::accum<acc32, 64> M##a = bz##K;                                                                         \
    R50C_MM M(M##a);
#endif
/* a tile's accumulator after the last pass, requantized into the output block (plane P, tile T of row r) */
#define R50C_EPI(M, K, P, T)                                                                                    \
    {                                                                                                           \
        const aie::accum<acc32, 64> rr = M.to_accum();                                                          \
        int8_t *sc = og + (r * R50C_OPC + (P)) * R50C_IPX + (T) * 64;                                           \
        for (int hh = 0; hh < 2; hh++)                                                                          \
            aie::store_v(sc + hh * 32, aiednn::micro::requant_q31_s8_32(rr.extract<32>(hh), qk##K));            \
    }
/* the requantize constants of plane P, once per plane (pair) and pass: loaded per tile they were 73 bundles in front
   of every MAC block (listing of layer 15, 2026-12-09) */
#define R50C_QK(K, P)                                                                                           \
    aiednn::micro::q31_regs qk##K;                                                                              \
    if (h == R50C_NH - 1) {                                                                                     \
        qk##K = aiednn::micro::q31_load(pp + R50C_OPC * 32 + (P) * AIEDNN_Q31_REC);                             \
        qk##K.B1 = R50C_B1; /* the record's value, as a literal */                                              \
    }
/* ... or kept as the row group's partial sum for the next pass */
#define R50C_KEEP(M, K, P, T)                                                                                   \
    {                                                                                                           \
        const aie::accum<acc32, 64> rr = M.to_accum();                                                          \
        aie::store_v(sacc[r][P][T], rr.extract<32>(0).to_vector<int32_t>(0));                                   \
        aie::store_v(sacc[r][P][T] + 32, rr.extract<32>(1).to_vector<int32_t>(0));                              \
    }
/* F for every accumulator of the block: (plane p, tile t0), (p, t0 + 1), (p + 1, t0), (p + 1, t0 + 1) */
#if R50C_PP == 2 && R50C_TB == 2
#define R50C_EACH(F) F(m00, 0, p, t0) F(m01, 0, p, t0 + 1) F(m10, 1, p + 1, t0) F(m11, 1, p + 1, t0 + 1)
#elif R50C_TB == 2
#define R50C_EACH(F) F(m00, 0, p, t0) F(m01, 0, p, t0 + 1)
#elif R50C_PP == 2
#define R50C_EACH(F) F(m00, 0, p, t0) F(m10, 1, p + 1, t0)
#else
#define R50C_EACH(F) F(m00, 0, p, t0)
#endif
/* the px >= VW cells of a row's last 32 bytes become the border value -128: (v & 0xFF.. 00..) + (0.. -128..) */
#define R50C_TAIL (R50C_IPX - 8 * R50C_VW)
#define R50C_MK(i) ((i) >= 32 - R50C_TAIL ? 0 : -1)
#define R50C_MV(i) ((i) >= 32 - R50C_TAIL ? -128 : 0)
#define R50C_L32(F)                                                                                             \
    F(0), F(1), F(2), F(3), F(4), F(5), F(6), F(7), F(8), F(9), F(10), F(11), F(12), F(13), F(14), F(15), F(16), \
        F(17), F(18), F(19), F(20), F(21), F(22), F(23), F(24), F(25), F(26), F(27), F(28), F(29), F(30), F(31)
#if R50C_TAIL < 0 || R50C_TAIL > 32 || INST_ZP_OUT != -128
#error "r50_c1: the row's border cells are its last 0 .. 32 bytes and the border value is -128"
#endif

/* 3x3: one input row DY of a block of tiles: the loads, then the three taps (R50C_K 3). Tap (DY, DX) of plane q of
   the block is the weight tile wp + ((3 DY + DX) CBS) 64 + q BLKB; its x tile is the row's bytes shifted by DX px. */
#define R50C_SH0(A, B) A
#define R50C_SH1(A, B) aie::shuffle_down_fill(A, B, 8)
#define R50C_SH2(A, B) aie::shuffle_down_fill(A, B, 16)
#if R50C_S2K3 /* stride 2: a* = the row's even tiles, o* its odd tiles; tap 0 = even, 1 = odd, 2 = even one px on */
#define R50C_XA0 a0
#define R50C_XA1 o0
#define R50C_XA2 R50C_SH1(a0, a1)
#define R50C_XB0 a1
#define R50C_XB1 o1
#define R50C_XB2 R50C_SH1(a1, a2)
#define R50C_XA3(DX) R50C_XA##DX
#if R50C_TB == 2
#define R50C_X3(DY)                                                                                             \
    const aie::vector<int8_t, 64> a0 = aie::load_v<64>(xp + (DY) * R50C_XP),                                    \
                                  a1 = aie::load_v<64>(xp + (DY) * R50C_XP + xo1),                              \
                                  a2 = aie::load_v<64>(xp + (DY) * R50C_XP + xo2),                              \
                                  o0 = aie::load_v<64>(xp + R50C_XO + (DY) * R50C_XP),                          \
                                  o1 = aie::load_v<64>(xp + R50C_XO + (DY) * R50C_XP + 64);
#define R50C_XB3(DX) const aie::vector<int8_t, 64> xb = R50C_XB##DX;
#else
#define R50C_X3(DY)                                                                                             \
    const aie::vector<int8_t, 64> a0 = aie::load_v<64>(xp + (DY) * R50C_XP),                                    \
                                  a1 = aie::load_v<64>(xp + (DY) * R50C_XP + xo1),                              \
                                  o0 = aie::load_v<64>(xp + R50C_XO + (DY) * R50C_XP);
#define R50C_XB3(DX)
#endif
#else
#define R50C_XA3(DX) R50C_SH##DX(a0, a1)
#if R50C_TB == 2
#define R50C_X3(DY)                                                                                             \
    const aie::vector<int8_t, 64> a0 = aie::load_v<64>(xp + (DY) * R50C_XP),                                    \
                                  a1 = aie::load_v<64>(xp + (DY) * R50C_XP + xo1),                              \
                                  a2 = aie::load_v<64>(xp + (DY) * R50C_XP + xo2);
#define R50C_XB3(DX) const aie::vector<int8_t, 64> xb = R50C_SH##DX(a1, a2);
#else
#define R50C_X3(DY)                                                                                             \
    const aie::vector<int8_t, 64> a0 = aie::load_v<64>(xp + (DY) * R50C_XP),                                    \
                                  a1 = aie::load_v<64>(xp + (DY) * R50C_XP + xo1);
#define R50C_XB3(DX)
#endif
#endif
#if R50C_PP == 2 && R50C_TB == 2
#define R50C_MAC3 m00.mac(xa, w0); m01.mac(xb, w0); m10.mac(xa, w1); m11.mac(xb, w1);
#elif R50C_TB == 2
#define R50C_MAC3 m00.mac(xa, w0); m01.mac(xb, w0);
#elif R50C_PP == 2
#define R50C_MAC3 m00.mac(xa, w0); m10.mac(xa, w1);
#else
#define R50C_MAC3 m00.mac(xa, w0);
#endif
#if R50C_PP == 2
#define R50C_W3(DY, DX)                                                                                         \
    const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wp + (3 * (DY) + (DX)) * R50C_CBS * 64),                 \
                                  w1 = aie::load_v<64>(wp + R50C_BLKB + (3 * (DY) + (DX)) * R50C_CBS * 64);
#else
#define R50C_W3(DY, DX) const aie::vector<int8_t, 64> w0 = aie::load_v<64>(wp + (3 * (DY) + (DX)) * R50C_CBS * 64);
#endif
#define R50C_TAP3(DY, DX)                                                                                       \
    {                                                                                                           \
        const aie::vector<int8_t, 64> xa = R50C_XA3(DX);                                                        \
        R50C_XB3(DX)                                                                                            \
        R50C_W3(DY, DX)                                                                                         \
        R50C_MAC3                                                                                               \
    }
#define R50C_ROW3(DY)                                                                                           \
    {                                                                                                           \
        R50C_X3(DY)                                                                                             \
        R50C_TAP3(DY, 0)                                                                                        \
        R50C_TAP3(DY, 1)                                                                                        \
        R50C_TAP3(DY, 2)                                                                                        \
    }
/* 3x3: the MAC loop of a block (tiles t0 .., rows from xr, weights ws): per input plane three rows of two (three)
   loads, twelve MACs for a block of four. xo1 / xo2: the offsets of the second / third load of a row. */
#if R50C_TB == 2
#define R50C_XO2 const int xo2 = t0 * 64 + 192 <= R50C_XP ? 128 : xo1;
#else
#define R50C_XO2
#endif
#define R50C_BLOCK3                                                                                             \
    const int xo1 = t0 * 64 + 128 <= R50C_XP ? 64 : 0;                                                          \
    R50C_XO2                                                                                                    \
    for (int cbl = 0; cbl < R50C_CBS; cbl++)                                                                    \
        chess_prepare_for_pipelining {                                                                          \
            const int8_t *xp = xr + t0 * 64 + cbl * R50C_XRB * R50C_XP;                                         \
            const int8_t *wp = ws + cbl * 64;                                                                   \
            R50C_ROW3(0)                                                                                        \
            R50C_ROW3(1)                                                                                        \
            R50C_ROW3(2)                                                                                        \
        }

/* the add's constants as vectors and accumulators, once per kernel call */
#define R50C_ADD_CONSTS                                                                                        \
    const aie::vector<int16_t, 32> a_sml = aie::broadcast<int16_t, 32>((int16_t)INST_ADD_SML),                  \
                                   a_smh = aie::broadcast<int16_t, 32>((int16_t)INST_ADD_SMH),                  \
                                   a_rml = aie::broadcast<int16_t, 32>((int16_t)INST_ADD_RML),                  \
                                   a_rmh = aie::broadcast<int16_t, 32>((int16_t)INST_ADD_RMH),                  \
                                   a_one = aie::broadcast<int16_t, 32>((int16_t)1);                             \
    aie::accum<acc32, 32> a_sk1, a_skp, a_rk1, a_rkp;                                                           \
    a_sk1.from_vector(aie::broadcast<int32_t, 32>((int32_t)INST_ADD_SK1), 0);                                   \
    a_skp.from_vector(aie::broadcast<int32_t, 32>((int32_t)INST_ADD_SKP), 0);                                   \
    a_rk1.from_vector(aie::broadcast<int32_t, 32>((int32_t)INST_ADD_RK1), 0);                                   \
    a_rkp.from_vector(aie::broadcast<int32_t, 32>((int32_t)INST_ADD_RKP), 0);
/* btile: every plane's bias as the 64 lanes of a tile */
#define R50C_BTILE_FILL                                                                                         \
    for (int p = 0; p < R50C_OPC; p++) {                                                                        \
        const aie::vector<int32_t, 8> b8 = aie::load_v<8>((const int32_t *)pp + 8 * p);                         \
        const aie::vector<int32_t, 16> b16 = aie::concat(b8, b8);                                               \
        aie::store_v(btile[p], aie::concat(b16, b16));                                                          \
        aie::store_v(btile[p] + 32, aie::concat(b16, b16));                                                     \
    }

__global__ void layer_r50c1(aie::port<input_window_int8 *, aie::shape<R50C_CB, R50C_XR, R50C_XPITCH>> x,
#if !R50C_WSTAT
                            aie::port<input_window_int8 *, aie::shape<R50C_MESH, R50C_WCF>> w,
#endif
#if R50C_ADD
                            aie::port<input_window_int8 *, aie::shape<R50C_RRS, R50C_CO * R50C_RSEG>> res,
#endif
                            aie::port<output_window_int8 *, aie::shape<R50C_NR, R50C_CO * R50C_IPX>> z) {
    const int pm = aie::program_id(0), pn = aie::program_id(1);
    const int8_t *pp = (const int8_t *)inst_p + pm * R50C_PSZ;
#if defined(R50C_STAMPO) && defined(__chess__)
    r50c_tp = r50c_cyc();
    const unsigned r50c_t0 = r50c_tp;
    for (int i = 0; i < 10; i++)
        r50c_st[i] = 0;
    r50c_st[1] = r50c_tp - r50c_out;
#endif
    aie::set_rounding(aie::rounding_mode::floor); /* requant_q31.h: every rounding constant is explicit */
    aie::set_saturation(aie::saturation_mode::saturate);
#if R50C_NH > 1
    alignas(64) static int32_t sacc[R50C_RPP][R50C_OPC][R50C_NT][64]; /* partial sums of a row group between passes */
#endif
#if R50C_BMEM || R50C_NH > 1
    alignas(64) static int32_t btile[R50C_OPC][64]; /* a plane's bias as the 64 lanes of a tile */
    R50C_BTILE_FILL
#endif
#if R50C_S == 2
    alignas(64) static int8_t xdec[R50C_CBS * R50C_XRB * R50C_IPX * (R50C_S2K3 ? 2 : 1)]; /* even px [plane][row][IPX] (3x3: + odd) */
#endif
#if R50C_TAIL > 0 && R50C_TAIL < 32
    alignas(64) static const int8_t mk_and[32] = {R50C_L32(R50C_MK)}, mk_add[32] = {R50C_L32(R50C_MV)};
    const aie::vector<int8_t, 32> v_and = aie::load_v<32>(mk_and), v_add = aie::load_v<32>(mk_add);
#endif
#if R50C_ADD
    R50C_ADD_CONSTS
#if !R50C_RHOLD
    alignas(64) static int8_t arow[R50C_OPC][R50C_RPP * R50C_PITCH]; /* the addend bytes of the group's rows, per plane */
#endif
#endif
#if R50C_WSTAT /* the column's weights of this part: a table of the kernel */
    const int8_t *wall = (const int8_t *)inst_wk + pm * R50C_WCOL;
#elif R50C_WHOLD /* the column's weights of this part: one block per image */
    const int8_t *wall = aie::load_buffer(w, {pm, 0}, {1, R50C_WCOL}, R50C_OPTS_WS);
    R50C_T(3)
#endif
    for (int b = 0; b < R50C_NROW / R50C_ROWB; b++) {
        int8_t *o = aie::store_buffer(z, {R50C_NROW * pn + b * R50C_ROWB, R50C_OPC * pm * R50C_IPX},
                                      {R50C_ROWB, R50C_OPC * R50C_IPX}, {.depth = 2, .align = 64});
        R50C_T(8)
        for (int gb = 0; gb < R50C_ROWB / R50C_RPP; gb++) {
            const int g = b * (R50C_ROWB / R50C_RPP) + gb;
            int8_t *og = o + gb * R50C_RPP * R50C_OPC * R50C_IPX;
#if R50C_ADD && R50C_RHOLD
            const int8_t *ahold = 0;
#endif
            for (int h = 0; h < R50C_NH; h++) {
#if R50C_ADD /* the addend segment of this round (a rider's chunk comes before its host's) */
                {
                    const int8_t *ag = aie::load_buffer(res, {R50C_NH * (R50C_NG * pn + g) + h, R50C_OPC * pm * R50C_RSEG},
                                                        {1, R50C_OPC * R50C_RSEG}, R50C_OPTS_R);
                    R50C_T(4)
#if R50C_RHOLD
                    ahold = ag;
#else
                    for (int p = 0; p < R50C_OPC; p++)
                        for (int k = 0; k < R50C_RSEG; k += R50C_RCP)
                            aie::store_v(arow[p] + h * R50C_RSEG + k, aie::load_v<R50C_RCP>(ag + p * R50C_RSEG + k));
                    aie::release(res);
                    R50C_T(6)
#endif
                }
#endif
#if R50C_S == 2 /* stride 2: R50C_XH loads per pass; their even px are kept in xdec, the blocks released at once */
                for (int xh = 0; xh < R50C_XH; xh++) {
                    const int8_t *xg = aie::load_buffer(x, {(h * R50C_XH + xh) * R50C_CBX, R50C_RSTEP * (R50C_NROW * pn + g * R50C_RPP), 0},
                                                        {R50C_CBX, R50C_XRB, R50C_XPITCH}, R50C_OPTS_XB);
                    R50C_T(2)
                    R50C_XDEC(xdec + xh * R50C_CBX * R50C_XRB * R50C_IPX)
                }
                const int8_t *xs = xdec;
#else
                const int8_t *xg = aie::load_buffer(x, {h * R50C_CBS, R50C_NROW * pn + g * R50C_RPP, 0},
                                                    {R50C_CBS, R50C_XRB, R50C_XPITCH}, R50C_OPTS_XB);
                R50C_T(2)
                const int8_t *xs = xg;
#endif
                for (int p = 0; p < R50C_OPC; p += R50C_PP) {
#if R50C_WHOLD
                    const int8_t *ws = wall + (h * R50C_OPC + p) * R50C_BLKB;
#else /* the weight block of this pass and plane (pair) */
                    const int8_t *ws = aie::load_buffer(w, {pm, ((g * R50C_NH + h) * R50C_OPC + p) * R50C_BLKB},
                                                        {1, R50C_PP * R50C_BLKB}, R50C_OPTS_WS);
                    R50C_T(3)
#endif
#if R50C_NH == 1 && !R50C_BMEM
                    R50C_BIAS(bz0, p)
#if R50C_PP == 2
                    R50C_BIAS(bz1, p + 1)
#endif
#endif
                    R50C_QK(0, p)
#if R50C_PP == 2
                    R50C_QK(1, p + 1)
#endif
                    for (int r = 0; r < R50C_RPP; r++) {
                        const int8_t *xr = xs + r * R50C_RSTEP * R50C_XP;
                        for (int t0 = 0; t0 < R50C_NT; t0 += R50C_TB) {
                            R50C_EACH(R50C_OPEN)
#if R50C_K == 3
                            R50C_BLOCK3
#else
                            for (int cbl = 0; cbl < R50C_CBS; cbl++)
                                chess_prepare_for_pipelining {
                                    const int8_t *xp = xr + t0 * 64 + cbl * R50C_RPP * R50C_XP;
                                    const aie::vector<int8_t, 64> xv0 = aie::load_v<64>(xp), w0 = aie::load_v<64>(ws + cbl * 64);
                                    m00.mac(xv0, w0);
#if R50C_TB == 2
                                    const aie::vector<int8_t, 64> xv1 = aie::load_v<64>(xp + 64);
                                    m01.mac(xv1, w0);
#endif
#if R50C_PP == 2
                                    const aie::vector<int8_t, 64> w1 = aie::load_v<64>(ws + R50C_BLKB + cbl * 64);
                                    m10.mac(xv0, w1);
#if R50C_TB == 2
                                    m11.mac(xv1, w1);
#endif
#endif
                                }
#endif
#if R50C_NH > 1
                            if (h < R50C_NH - 1) {
                                R50C_EACH(R50C_KEEP)
                            } else
#endif
                            { /* the last pass: requantized into the output block */
                                R50C_EACH(R50C_EPI)
                            }
                        }
                        R50C_T(5)
                    }
#if !R50C_WHOLD
                    aie::release(w);
#endif
                }
#if R50C_S != 2
                aie::release(x);
#endif
                R50C_T(2)
            }
            for (int r = 0; r < R50C_RPP; r++) {
#if R50C_ADD
                for (int p = 0; p < R50C_OPC; p++)
#if R50C_RHOLD
                    R50C_ADDROW(og + (r * R50C_OPC + p) * R50C_IPX, ahold + p * R50C_RSEG + r * R50C_PITCH)
#else
                    R50C_ADDROW(og + (r * R50C_OPC + p) * R50C_IPX, arow[p] + r * R50C_PITCH)
#endif
#endif
                /* valid region: rows >= VR and px >= VW are border cells of the image and get the border value */
                if (R50C_NROW * pn + g * R50C_RPP + r >= R50C_VR) {
                    for (int p = 0; p < R50C_OPC; p++)
                        for (int i = 0; i < R50C_IPX; i += 32)
                            aie::store_v(og + (r * R50C_OPC + p) * R50C_IPX + i, aie::broadcast<int8_t, 32>((int8_t)INST_ZP_OUT));
                } else {
#if R50C_TAIL == 32 /* the row's last 32 bytes are border cells (28 px run as 32) */
                    for (int p = 0; p < R50C_OPC; p++)
                        aie::store_v(og + (r * R50C_OPC + p) * R50C_IPX + R50C_IPX - 32, aie::broadcast<int8_t, 32>((int8_t)INST_ZP_OUT));
#elif R50C_TAIL > 0 /* some of them (14 px run as 16: 16 bytes; 7 px as 8: 8 bytes) */
                    for (int p = 0; p < R50C_OPC; p++) {
                        int8_t *mt = og + (r * R50C_OPC + p) * R50C_IPX + R50C_IPX - 32;
                        aie::store_v(mt, aie::add(aie::bit_and(aie::load_v<32>(mt), v_and), v_add));
                    }
#endif
                }
            }
#if R50C_ADD && R50C_RHOLD
            aie::release(res);
#endif
        }
        R50C_T(7)
#if defined(R50C_STAMPO) && defined(__chess__)
        if (r50c_inv == R50C_STAMPO + 2 && b == 0) /* the core's first block: the kept stamps */
            for (int i = 0; i < 80; i++)
                o[i] = ((const int8_t *)r50c_keep)[i];
#endif
        aie::commit(z);
        R50C_T(9)
    }
#if R50C_WHOLD && !R50C_WSTAT
    aie::release(w);
#endif
#if defined(R50C_STAMPO) && defined(__chess__)
    r50c_out = r50c_cyc();
    r50c_st[0] = r50c_out - r50c_t0;
    if (r50c_inv == R50C_STAMPO || r50c_inv == R50C_STAMPO + 1)
        for (int i = 0; i < 10; i++)
            r50c_keep[(r50c_inv - R50C_STAMPO) * 10 + i] = r50c_st[i];
    r50c_inv++;
#endif
}
