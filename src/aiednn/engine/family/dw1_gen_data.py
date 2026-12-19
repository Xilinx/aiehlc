#!/usr/bin/env python3
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""dw1_gen_data.py: copy of cv1_gen_data.py with the depthwise option --dw1 (layer 99, see dw1_kernel.cc).

usage: dw1_gen_data.py <layer99.npz> <outdir> --dw1
--dw1 writes outdir/dw1_data.h (dw1_x, dw1_ref) and outdir/dw1_params.h (dw1_w, dw1_B, dw1_M, dw1_lut, DW1_S, DW1_S1):
  dw1_x   [16 core q * 82 rows][2 blocks * 704 B]   core q = pm*4+pn reads blocks 2q, 2q+1 (P8 [82][88][8] each)
  dw1_ref [16 * 80 rows][2 * 640 B]                 interior output rows of the same blocks (no border)
  dw1_w   [32 block][9 tap][8 px][8 ch]             per block, the weight of channel n replicated over the px
  dw1_B, dw1_M                                      per channel (int32 / int16), dw1_lut the SiLU table
The numpy check of the depthwise formula runs first; the files are written only if it gives 0 differences.

Original cv1 usage follows.

Write cv1_data.h (the data of the generated layer-59 kernel test) from layer59.npz.

usage: cv1_gen_data.py <layer59.npz> <out.h> [--cv2]

--cv2 writes the data of the fast kernel cv2_kernel.cc instead (arrays cv2_x, cv2_w, cv2_ref):
  cv2_x    [42 row][32 cb][48][8]           the input of cv1_x, rows outermost (the kernel's DMA order)
  cv2_w    [4 group][8192 B]                per output group pm (planes 4 pm .. 4 pm + 3, 32 channels):
                                           wpack[j][cb][k][n] = W[(4 pm + j) 8 + n][cb 8 + k], j = 0..3
  cv2_params.h (written next to out.h)     cv2_p[4 group][512 B] (kernel constants, not a port): per group
                                           0 .. 127 B[32 pm ..] int32 LE, 128 .. 191 M[32 pm ..] int16 LE,
                                           192 .. 447 SiLU table lut[p + 128], 448 .. 511 pad
  cv2_ref  [16][42][48][8]                 the same expected output as cv1_ref

Arrays, all int8 and flat, in the order the kernel reads them:
  cv1_x    [32 cb][42 rows][48 px][8 ch]   engine P8 input (border included), 516096 B
  cv1_w    [16 core][2368 B]               per output plane q (= mesh row * 4 + column):
                                           0    .. 2047 wpack[cb][k][n] = W[q*8+n][cb*8+k], 64 B per cb
                                           2048 .. 2079 B[q*8 .. q*8+7], int32 little endian
                                           2080 .. 2095 M[q*8 .. q*8+7], int16 little endian
                                           2112 .. 2367 SiLU table lut[p + 128]
  cv1_ref  [16][42][48][8]                 expected output, P8 layout, border = out_zp
The script first re-checks the integer formula (NOTES in the conv1core directory) in numpy against
out_p8 on the interior; the header is written only if that check gives 0 differences.
"""
import os
import sys
import numpy as np

S, S1 = 22, 7
CB, OB, NPLANE_ROWS = 32, 16, 42
WBLK = 2368


def rsr(t, s):
    """Round half up arithmetic shift (t + 2^(s-1)) >> s."""
    return (t + (1 << (s - 1))) >> s


def c_array(name, ctype, arr):
    flat = np.asarray(arr).ravel()
    body = []
    for i in range(0, flat.size, 32):
        body.append("    " + ", ".join(str(int(v)) for v in flat[i:i + 32]) + ",")
    return f"alignas(64) static const {ctype} {name}[{flat.size}] = {{\n" + "\n".join(body) + "\n};\n"


WBLK2 = 8192
PBLK = 512
GROUPS = 4


def main():
    if "--dw1" in sys.argv[1:]:
        return main_dw1(sys.argv[1], sys.argv[2])
    args = [a for a in sys.argv[1:] if a != "--cv2"]
    npz, out = args[0], args[1]
    if "--cv2" in sys.argv[1:]:
        return main_cv2(npz, out)
    d = np.load(npz)
    W = d["weight"].astype(np.int64)          # (128, 256)
    B = d["bias_B"].astype(np.int64)          # (128,)
    M = d["mult_M"].astype(np.int64)          # (128,)
    lut = d["silu_lut"].astype(np.int64)      # (256,)
    assert int(d["shift_S"]) == S and int(d["shift_S1"]) == S1
    x = d["in_p8"]                            # (32, 42, 48, 8) int8
    ref = d["out_p8"]                         # (16, 42, 48, 8) int8
    assert x.shape == (CB, NPLANE_ROWS, 48, 8) and ref.shape == (OB, NPLANE_ROWS, 48, 8)

    # numpy check of the formula on the interior, before any C runs
    xi = x[:, 1:41, 1:41, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(256, 1600)
    a = W @ xi + B[:, None]
    t1 = np.clip(rsr(a, S1), -32768, 32767)
    p = np.clip(rsr(t1 * M[:, None], S - S1), -128, 127)
    v = lut[p + 128]
    refi = ref[:, 1:41, 1:41, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(128, 1600)
    mism = int((v != refi).sum())
    print(f"cv1_gen_data: numpy formula vs out_p8 interior: {mism} differ; max|acc+B| = {int(np.abs(a).max())}")
    assert mism == 0

    # per-core weight block
    wpack = np.ascontiguousarray(W.reshape(OB, 8, CB, 8).transpose(0, 2, 3, 1)).astype(np.int8)  # [ob][cb][k][n]
    blk = np.zeros((OB, WBLK), np.int8)
    blk[:, :2048] = wpack.reshape(OB, 2048)
    blk[:, 2048:2080] = B.astype("<i4").reshape(OB, 8).view(np.int8).reshape(OB, 32)
    blk[:, 2080:2096] = M.astype("<i2").reshape(OB, 8).view(np.int8).reshape(OB, 16)
    blk[:, 2112:2368] = lut.astype(np.int8)[None, :]

    with open(out, "w") as f:
        f.write("/* generated by cv1_gen_data.py from layer59.npz -- do not edit */\n")
        f.write("#include <stdint.h>\n")
        f.write(c_array("cv1_x", "int8_t", x))
        f.write(c_array("cv1_w", "int8_t", blk))
        f.write(c_array("cv1_ref", "int8_t", ref))
    print(f"cv1_gen_data: wrote {out}")


def main_cv2(npz, out):
    d = np.load(npz)
    W = d["weight"].astype(np.int64)          # (128, 256)
    B = d["bias_B"].astype(np.int64)          # (128,)
    M = d["mult_M"].astype(np.int64)          # (128,)
    lut = d["silu_lut"].astype(np.int64)      # (256,)
    assert int(d["shift_S"]) == S and int(d["shift_S1"]) == S1
    x = d["in_p8"]
    ref = d["out_p8"]
    assert x.shape == (CB, NPLANE_ROWS, 48, 8) and ref.shape == (OB, NPLANE_ROWS, 48, 8)
    xi = x[:, 1:41, 1:41, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(256, 1600)
    a = W @ xi + B[:, None]
    t1 = np.clip(rsr(a, S1), -32768, 32767)
    p = np.clip(rsr(t1 * M[:, None], S - S1), -128, 127)
    v = lut[p + 128]
    refi = ref[:, 1:41, 1:41, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(128, 1600)
    mism = int((v != refi).sum())
    print(f"cv1_gen_data --cv2: numpy formula vs out_p8 interior: {mism} differ")
    assert mism == 0
    # wpk[pm][j][cb][k][n] = W[(4 pm + j) 8 + n][cb 8 + k]
    wq = W.reshape(OB, 8, CB, 8)              # [plane][n][cb][k]
    wpk = np.ascontiguousarray(wq.transpose(0, 2, 3, 1)).astype(np.int8)  # [plane][cb][k][n]
    wpk = wpk.reshape(GROUPS, 4, CB, 8, 8).reshape(GROUPS, 4 * CB * 64)
    blk = wpk.reshape(GROUPS, WBLK2)
    par = np.zeros((GROUPS, PBLK), np.int8)
    par[:, 0:128] = B.astype("<i4").reshape(GROUPS, 32).view(np.int8).reshape(GROUPS, 128)
    par[:, 128:192] = M.astype("<i2").reshape(GROUPS, 32).view(np.int8).reshape(GROUPS, 64)
    par[:, 192:448] = lut.astype(np.int8)[None, :]
    with open(out, "w") as f:
        f.write("/* generated by cv1_gen_data.py --cv2 from layer59.npz -- do not edit */\n")
        f.write("#include <stdint.h>\n")
        f.write(c_array("cv2_x", "int8_t", np.ascontiguousarray(x.transpose(1, 0, 2, 3))))  # [row][cb][48][8]
        f.write(c_array("cv2_w", "int8_t", blk))
    with open(os.path.join(os.path.dirname(os.path.abspath(out)), "cv2_params.h"), "w") as f:
        f.write("/* generated by cv1_gen_data.py --cv2 from layer59.npz -- do not edit */\n")
        f.write("#include <stdint.h>\n")
        f.write(c_array("cv2_p", "int8_t", par))
    with open(out, "a") as f:
        f.write(c_array("cv2_ref", "int8_t", ref))

    print(f"cv1_gen_data --cv2: wrote {out}")


def main_dw1(npz, outdir):
    d = np.load(npz)
    W = d["weight"].astype(np.int64)          # (256, 1, 3, 3)
    B = d["bias_B"].astype(np.int64)          # (256,)
    M = d["mult_M"].astype(np.int64)          # (256,)
    lut = d["silu_lut"].astype(np.int64)      # (256,)
    S, S1 = int(d["shift_S"]), int(d["shift_S1"])
    assert (int(d["k"]), int(d["s"]), int(d["groups"]), int(d["has_act"]), int(d["add"])) == (3, 1, 256, 1, 0)
    x = d["in_p8"]                            # (32, 82, 88, 8) int8, border = in_zp
    ref = d["out_p8"]                         # (32, 82, 88, 8) int8
    assert x.shape == (32, 82, 88, 8) and ref.shape == (32, 82, 88, 8)

    # numpy check of the depthwise formula on the interior, before any C runs
    xp = x.astype(np.int64).transpose(0, 3, 1, 2).reshape(256, 82, 88)
    Wt = W.reshape(256, 9)
    acc = np.zeros((256, 80, 80), np.int64)
    for dy in range(3):
        for dx in range(3):
            acc += Wt[:, dy * 3 + dx][:, None, None] * xp[:, dy:dy + 80, dx:dx + 80]
    a = acc + B[:, None, None]
    t1 = np.clip(rsr(a, S1), -32768, 32767)
    p = np.clip(rsr(t1 * M[:, None, None], S - S1), -128, 127)
    v = lut[p + 128]
    refi = ref[:, 1:81, 1:81, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(256, 80, 80)
    mism = int((v != refi).sum())
    print(f"dw1_gen_data: numpy formula vs out_p8 interior: {mism} differ; max|acc+B| = {int(np.abs(a).max())}")
    assert mism == 0

    dx_arr = np.ascontiguousarray(x.reshape(16, 2, 82, 704).transpose(0, 2, 1, 3)).reshape(16 * 82, 2 * 704)
    dr_arr = np.ascontiguousarray(ref[:, 1:81, 1:81, :].reshape(16, 2, 80, 640).transpose(0, 2, 1, 3)).reshape(1280, 1280)
    wdw = np.broadcast_to(W.reshape(32, 8, 9).transpose(0, 2, 1)[:, :, None, :], (32, 9, 8, 8))
    wdw = np.ascontiguousarray(wdw).astype(np.int8).reshape(32 * 576)
    with open(os.path.join(outdir, "dw1_data.h"), "w") as f:
        f.write("/* generated by dw1_gen_data.py --dw1 from layer99.npz -- do not edit */\n")
        f.write("#include <stdint.h>\n")
        f.write(c_array("dw1_x", "int8_t", dx_arr))
        f.write(c_array("dw1_ref", "int8_t", dr_arr))
    with open(os.path.join(outdir, "dw1_params.h"), "w") as f:
        f.write("/* generated by dw1_gen_data.py --dw1 from layer99.npz -- do not edit */\n")
        f.write("#include <stdint.h>\n")
        f.write(f"#define DW1_S {S}\n#define DW1_S1 {S1}\n")
        f.write(c_array("dw1_w", "int8_t", wdw))
        f.write(c_array("dw1_B", "int32_t", B.astype("<i4")))
        f.write(c_array("dw1_M", "int16_t", M.astype("<i2")))
        f.write(c_array("dw1_lut", "int8_t", lut.astype(np.int8)))
    print(f"dw1_gen_data: wrote {outdir}/dw1_data.h and dw1_params.h")


if __name__ == "__main__":
    main()
