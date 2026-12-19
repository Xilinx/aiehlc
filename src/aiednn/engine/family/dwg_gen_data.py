#!/usr/bin/env python3
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Data header of the launch-group test of YOLO layer 99 (dwg_test.cc): distinct images.

usage: python3 dwg_gen_data.py [outdir]   (outdir defaults to this directory)

The layer's own input and output come from dw1_data.h (dw1_x, dw1_ref), read back from the C text: the
layer99.npz is not in the checkout. The packed layout is inverted here (the inverse of dw1_gen_data.py):
  padded input  X[32 block][82][88][8]   from dw1_x [16 q * 82][2 * 704]  (block 2q + i)
  golden output Y[32 block][80][80][8]   from dw1_ref [16 q * 80][2 * 640]
The numpy formula of dw1_gen_data.py (depthwise 3x3, shifts S = 20 / S1 = 7, SiLU table) is re-checked on
image 0 first: it must reproduce dw1_ref with 0 differences.

Image 0 is the layer's own input. Images 1..DISTINCT-1 are the interior (80 x 80 per channel) rolled by
(dy, dx) and offset by d, all derived from the image number, clipped to int8; the border is kept. Each
image's golden comes from the same formula. Writes dwg_data.h: dwg_xs[DISTINCT][1847296] (dw1_x layout)
and dwg_ref[DISTINCT][1638400] (dw1_ref layout). dw1_params.h is not touched.
"""
import os
import re
import sys
import numpy as np

DISTINCT = 4
S, S1 = 20, 7


def carr(path, name, dtype):
    text = open(path).read()
    m = re.search(r"%s\[(\d+)\] = \{(.*?)\};" % re.escape(name), text, re.S)
    assert m, f"{name} not in {path}"
    vals = np.array([int(v) for v in re.findall(r"-?\d+", m.group(2))], dtype=np.int64)
    assert vals.size == int(m.group(1)), name
    return vals.astype(dtype)


def rsr(t, s):
    """Round half up arithmetic shift (t + 2^(s-1)) >> s."""
    return (t + (1 << (s - 1))) >> s


def c_array(name, ctype, arr):
    flat = np.asarray(arr).ravel()
    body = []
    for i in range(0, flat.size, 32):
        body.append("    " + ", ".join(str(int(v)) for v in flat[i:i + 32]) + ",")
    return f"alignas(64) static const {ctype} {name}[{flat.size}] = {{\n" + "\n".join(body) + "\n};\n"


def unpack_x(dx):
    """dw1_x [16 q * 82][2 * 704] -> padded X [32][82][88][8]."""
    a = dx.reshape(16, 82, 2, 704).transpose(0, 2, 1, 3)  # [q][i][R][704]
    return np.ascontiguousarray(a.reshape(32, 82, 88, 8))


def pack_x(X):
    return np.ascontiguousarray(X.reshape(16, 2, 82, 704).transpose(0, 2, 1, 3)).reshape(16 * 82, 2 * 704)


def unpack_ref(dr):
    """dw1_ref [16 q * 80][2 * 640] -> Y [32][80][80][8]."""
    return np.ascontiguousarray(dr.reshape(16, 80, 2, 640).transpose(0, 2, 1, 3)).reshape(32, 80, 80, 8)


def pack_ref(Y):
    return np.ascontiguousarray(Y.reshape(16, 2, 80, 640).transpose(0, 2, 1, 3)).reshape(1280, 1280)


def formula(X, W, B, M, lut):
    """numpy depthwise formula (dw1_gen_data.py) on padded X [32][82][88][8] -> interior [32][80][80][8]."""
    xp = X.astype(np.int64).transpose(0, 3, 1, 2).reshape(256, 82, 88)
    acc = np.zeros((256, 80, 80), np.int64)
    for dy in range(3):
        for dx in range(3):
            acc += W[:, dy * 3 + dx][:, None, None] * xp[:, dy:dy + 80, dx:dx + 80]
    a = acc + B[:, None, None]
    t1 = np.clip(rsr(a, S1), -32768, 32767)
    p = np.clip(rsr(t1 * M[:, None, None], S - S1), -128, 127)
    v = lut[p + 128]  # (256, 80, 80) channel-major
    return np.ascontiguousarray(v.reshape(32, 8, 80, 80).transpose(0, 2, 3, 1))


def main():
    outdir = sys.argv[1] if len(sys.argv) > 1 else os.path.dirname(os.path.abspath(__file__))
    dw1data = os.path.join(outdir, "dw1_data.h")
    dw1par = os.path.join(outdir, "dw1_params.h")
    dx = carr(dw1data, "dw1_x", np.int64)
    dr = carr(dw1data, "dw1_ref", np.int64)
    wdw = carr(dw1par, "dw1_w", np.int64).reshape(32, 9, 8, 8)  # [block][tap][px][ch], replicated over px
    W = wdw[:, :, 0, :].transpose(0, 2, 1).reshape(256, 9)     # W[channel][tap]
    B = carr(dw1par, "dw1_B", np.int64)
    M = carr(dw1par, "dw1_M", np.int64)
    lut = carr(dw1par, "dw1_lut", np.int64)

    X0 = unpack_x(dx)
    Y0 = unpack_ref(dr)
    mism = int((formula(X0, W, B, M, lut) != Y0).sum())
    print(f"dwg_gen_data: image 0 numpy formula vs dw1_ref: {mism} differ")
    assert mism == 0

    xs, refs = [], []
    for j in range(DISTINCT):
        X = X0.copy()
        if j:
            dy, dx_ = (5 * j) % 80, (9 * j + 1) % 80
            d = (j * 5) % 13 - 6
            inter = X0[:, 1:81, 1:81, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(256, 80, 80)
            rolled = np.roll(inter, (dy, dx_), axis=(1, 2)) + d
            rolled = np.clip(rolled, -128, 127)
            X[:, 1:81, 1:81, :] = rolled.reshape(32, 8, 80, 80).transpose(0, 2, 3, 1)
        Y = formula(X, W, B, M, lut)
        assert Y.min() >= -128 and Y.max() <= 127
        xs.append(pack_x(X).ravel())
        refs.append(pack_ref(Y).ravel())
        print(f"  image {j}: out range [{int(Y.min())}, {int(Y.max())}], "
              f"{int((Y != Y0).sum())} values differ from image 0")
    xs = np.stack(xs).astype(np.int8)
    refs = np.stack(refs).astype(np.int8)
    # compact weights: one copy of each channel's 9 taps (dw1_w replicates them over the 8 pixels, 18 KB;
    # the kernel expands the two blocks of a core into its local 9 x 64 B tiles)
    wc = np.ascontiguousarray(wdw[:, :, 0, :]).astype(np.int8).reshape(32 * 72)
    with open(os.path.join(outdir, "dwg_params.h"), "w") as f:
        f.write("/* generated by dwg_gen_data.py from dw1_params.h -- do not edit */\n")
        f.write("#include <stdint.h>\n")
        f.write(f"#define DW1_S {S}\n#define DW1_S1 {S1}\n")
        f.write("/* dwg_wc [32 block][9 tap][8 ch] int8: the weight of channel 8 b + ch at tap t */\n")
        f.write(c_array("dwg_wc", "int8_t", wc))
        f.write(c_array("dwg_B", "int32_t", B.astype("<i4")))
        f.write(c_array("dwg_M", "int16_t", M.astype("<i2")))
        f.write(c_array("dwg_lut", "int8_t", lut.astype(np.int8)))
    print("dwg_gen_data: wrote dwg_params.h in", outdir)

    with open(os.path.join(outdir, "dwg_data.h"), "w") as f:
        f.write("/* generated by dwg_gen_data.py from dw1_data.h -- do not edit */\n")
        f.write("#include <stdint.h>\n")
        f.write(f"/* {DISTINCT} distinct input images, each as dw1_x [1312][1408] */\n")
        f.write(c_array("dwg_xs", "int8_t", xs))
        f.write(f"/* golden output of each image, each as dw1_ref [1280][1280] */\n")
        f.write(c_array("dwg_ref", "int8_t", refs))
    print("dwg_gen_data: wrote dwg_data.h in", outdir)


if __name__ == "__main__":
    main()
