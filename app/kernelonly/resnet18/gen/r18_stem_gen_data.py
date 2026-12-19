#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Data and parameter headers of the ResNet-18 stem member (r18_stem_kernel.cc): conv1 7x7 stride 2 with the max
pool 3x3 stride 2 fused, layers 0 + 1 of net_r18.py.

usage: r18_stem_gen_data.py <out_dir> <npz_dir> [<npz_dir> ...]

Every npz directory (net_r18.py --write-npz, one per TVM deploy tree = one image) gives one image: the padded int8
input of layer 0, the conv output (the TVM call-1 tensor) and the pooled output (the TVM call-2 tensor, the P8
image the next layer reads). Weights and requantize constants come from the first directory. With R18_DEPLOYS set
(a comma list of deploy trees, one per npz directory) the three tensors of every image are also compared with
TVM's own `make TRACE=1` dumps of calls 1 and 2 (the npz conv output is a model value, the dump is TVM's).

Writes inst_data.h (inst_w, inst_xs, inst_refs) and inst_params.h (R18S_D_* geometry, inst_p), and for the x86
emulation r18_stem_conv_ref.h (the conv outputs as P8 planes, never included by a board build).

  inst_w     [4 pn][7 kh][4 kb][2 nb][8 k][8 n]: the 16 filters of mesh index pn as mmul<8,8,8> B tiles. K lane k of
             block kb is byte b = 8 kb + k of the 32-byte tap run of one output px: tap kw = b / 4, channel b % 4;
             taps 7 and the pad channel are zero.
  inst_xs    N images [230][230][3] int8 (the zero-point padded input, HWC); the test places them at 4 B per px
  inst_refs  N images, the P8 output [8 planes][58][64][8] with the -128 border
  inst_p     [4 pn][384]: int32 bias[16] (bias and zero points folded), then 2 requant_q31.h records (144 B)
"""
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
import r18_c3_gen_data as rq  # noqa: E402  (requant_exact, decode_q31, staged, q31_record, Q31_REC)
from inst_c3_gen_data import c_array  # noqa: E402

MESH, KH, KW, S, CI, CO = 4, 7, 7, 2, 3, 64
HP, HC, HO = 230, 112, 56      # padded input, conv output, pooled output (square)
OPC = CO // 8 // MESH          # output planes per mesh index pn
PSZ = 384                      # parameter bytes per pn: 64 (bias) + 2 x 144, padded to a 64-B multiple


def conv_model(xpad, W, bias_q, mult, shift, c0):
    """xpad int [3][230][230], W [64][3][7][7] -> the stored int8 conv output [64][112][112] (value - 128)."""
    x = xpad.astype(np.int64)
    acc = np.zeros((CO, HC, HC), np.int64) + bias_q.astype(np.int64)[:, None, None]
    for kh in range(KH):
        for kw in range(KW):
            acc += np.einsum("oc,chw->ohw", W[:, :, kh, kw].astype(np.int64), x[:, kh:kh + S * HC:S, kw:kw + S * HC:S])
    v = rq.requant_exact(acc.reshape(CO, -1), mult.astype(np.int64), shift.astype(np.int64), int(c0))
    return (v - 128).reshape(CO, HC, HC), acc.reshape(CO, -1)


def pool_model(c8):
    """max pool 3x3 stride 2 pad 1 on the stored int8 tensor; the pad is -128 (uint8 0), the pool's identity."""
    p = np.pad(c8, ((0, 0), (1, 1), (1, 1)), constant_values=-128)
    return np.max([p[:, i:i + 2 * HO:2, j:j + 2 * HO:2] for i in range(3) for j in range(3)], axis=0)


def p8(chw):
    c, h, w = chw.shape
    wpad = -(-(w + 2) // 8) * 8
    img = np.full((c // 8, h + 2, wpad, 8), -128, np.int8)
    img[:, 1:h + 1, 1:w + 1, :] = chw.reshape(c // 8, 8, h, w).transpose(0, 2, 3, 1)
    return img


def pack_weights(W):
    """[64][3][7][7] -> inst_w [4][7][4][2][8][8] (see the module text)."""
    out = np.zeros((MESH, KH, 4, OPC, 8, 8), np.int8)
    for b in range(32):
        kw, c = b // 4, b % 4
        if kw >= KW or c >= CI:
            continue
        # W[pn * 16 + nb * 8 + n, c, kh, kw] -> out[pn, kh, kb, nb, k, n]
        out[:, :, b // 8, :, b % 8, :] = W[:, c, :, kw].reshape(MESH, OPC, 8, KH).transpose(0, 3, 1, 2)
    return out


def params(d0, acc):
    """inst_p and the proof that the decoded two-stage constants equal the exact requantize."""
    mult, shift, c0 = d0["mult_q31"].astype(np.int64), d0["shift_q31"].astype(np.int64), int(d0["c0"])
    rng = np.random.default_rng(1)
    par, bad = np.zeros((MESH, PSZ), np.int8), 0
    for pn in range(MESH):
        par[pn, 0:64] = d0["bias_q"][pn * 16:pn * 16 + 16].astype("<i4").view(np.int8)
        for p in range(OPC):
            ch = slice(pn * 16 + p * 8, pn * 16 + p * 8 + 8)
            k = rq.decode_q31(mult[ch], shift[ch], c0)
            test = np.concatenate([acc[ch], rng.integers(-(1 << 25), 1 << 25, (8, 20000)),
                                   rng.integers(-(1 << 31), 1 << 31, (8, 20000))], axis=1)
            bad += int((rq.staged(test, k) != rq.requant_exact(test, mult[ch], shift[ch], c0) - 128).sum())
            par[pn, 64 + p * rq.Q31_REC:64 + (p + 1) * rq.Q31_REC] = rq.q31_record(k)
    assert bad == 0, f"decode_q31: {bad} values differ from the exact requantize"
    return par


def tvm_check(deploy, xpad, conv8, pool8):
    """The three tensors against TVM's dumps of calls 1 and 2 (NCHWc uint8 outputs, NHWC int8 input)."""
    from pathlib import Path
    import gen_engine as ge
    x = ge.dump(Path(deploy), 1, "in")[0][0, 0].transpose(2, 0, 1)
    c = ge.from_nchwc(ge.dump(Path(deploy), 1, "out")[0]).astype(np.int64) - 128
    q = ge.from_nchwc(ge.dump(Path(deploy), 2, "out")[0]).astype(np.int64) - 128
    bad = [int((x != xpad).sum()), int((c != conv8).sum()), int((q != pool8).sum())]
    print(f"r18_stem_gen_data: against TVM dumps of {deploy}: call 1 input {bad[0]} differ, call 1 output {bad[1]} "
          f"differ (of {c.size}), call 2 output {bad[2]} differ (of {q.size})")
    assert bad == [0, 0, 0]


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    out_dir, dirs = sys.argv[1], sys.argv[2:]
    deploys = [d for d in os.environ.get("R18_DEPLOYS", "").split(",") if d]
    assert not deploys or len(deploys) == len(dirs), "R18_DEPLOYS: one deploy tree per npz directory"
    d0 = np.load(os.path.join(dirs[0], "layer000.npz"))
    assert str(d0["kind"]) == "conv" and int(d0["k"]) == KH and int(d0["s"]) == S and str(d0["rq"]) == "q31"
    W = d0["weight"].astype(np.int64)
    assert W.shape == (CO, CI, KH, KW)
    xs, convs, refs, acc0 = [], [], [], None
    for i, d in enumerate(dirs):
        a, b = np.load(os.path.join(d, "layer000.npz")), np.load(os.path.join(d, "layer001.npz"))
        assert np.array_equal(a["weight"], d0["weight"]) and np.array_equal(a["bias_q"], d0["bias_q"])
        xpad = a["in_chw_pad"].astype(np.int64)
        conv8, acc = conv_model(xpad, W, d0["bias_q"], d0["mult_q31"], d0["shift_q31"], d0["c0"])
        pool8 = pool_model(conv8)
        bad = [int((conv8 != a["out_chw"]).sum()), int((p8(pool8.astype(np.int8)) != b["out_p8"]).sum())]
        print(f"r18_stem_gen_data: image {i} ({d}): model vs npz: conv {bad[0]} differ, pooled P8 {bad[1]} differ")
        assert bad == [0, 0]
        if deploys:
            tvm_check(deploys[i], xpad, conv8, pool8)
        acc0 = acc if acc0 is None else acc0
        xs.append(xpad.transpose(1, 2, 0).astype(np.int8))           # [230][230][3]
        convs.append(p8(conv8.astype(np.int8)))                      # [8][114][120][8]
        refs.append(b["out_p8"].astype(np.int8))                     # [8][58][64][8]
    par = params(d0, acc0)
    print("r18_stem_gen_data: two-stage requantize constants vs exact: 0 differ")
    tag = "generated by r18_stem_gen_data.py from layer000.npz / layer001.npz"
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, "inst_data.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#include <stdint.h>\n")
        f.write(c_array("inst_w", "int8_t", pack_weights(W)))
        f.write(c_array("inst_xs", "int8_t", np.stack(xs)))
        f.write(c_array("inst_refs", "int8_t", np.stack(refs)))
    with open(os.path.join(out_dir, "r18_stem_conv_ref.h"), "w") as f:
        f.write(f"/* {tag}: the conv outputs (TVM call 1) as P8 planes, x86 emulation only -- do not edit */\n")
        f.write(c_array("r18s_conv_refs", "int8_t", np.stack(convs)))
    with open(os.path.join(out_dir, "inst_params.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#ifndef INST_PARAMS_H\n#define INST_PARAMS_H\n#include <stdint.h>\n")
        f.write(f"#define INST_LAYER 0\n#define R18S_D_IMAGES {len(dirs)}\n#define R18S_D_HP {HP}\n#define R18S_D_HO {HO}\n"
                f"#define R18S_D_CO {CO}\n#define R18S_D_ZP_IN ({int(xs[0][0, 0, 0])})\n#define R18S_D_PSZ {PSZ}\n")
        f.write(c_array("inst_p", "int8_t", par))
        f.write("#endif\n")
    print(f"r18_stem_gen_data: wrote {out_dir}/inst_data.h, inst_params.h, r18_stem_conv_ref.h; {len(dirs)} image(s)")


if __name__ == "__main__":
    main()
