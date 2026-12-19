#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Single member of the family `decode_engine`: one `decode_gemv` layer of a network description as an instance of
the decode kernel template in its GEMV mode alone, decode_engine<1, KDIM, 4, 4, UB, 0> (decode_engine.cc in this
directory). The template's other mode (attention over a K / V cache) and its use as a persistent kernel that an
application host drives launch by launch (app/kernelonly/qwen) are NOT a layer of this flow.

usage: decode_engine_gen_data.py <layerNNN.npz> <out dir>   (the family's data generator: a direct family, npz_out)
       decode_engine_gen_data.py --plan <layerNNN.npz>      print the instance and the build environment, or refuse

The layer (operator `decode_gemv`, quantization scheme `q4g64_fp32`), for M = 4 tokens:

    y[m][r] = sum over the K / 64 groups g, in order, of  float(d[m][r][g]) * (ws[r][g] * xs[m][g])      (fp32)
    d[m][r][g] = sum over the 64 k of group g of  W[r][k] * x[m][k]                                      (int32)

    W  int4 [R][K] (values -8 .. 7) with a bf16 scale ws per row and group of 64 K (Q4G64)
    x  int8 [4][K] with an fp32 scale xs per token and group of 64 K
    y  fp32 [4][R]; the template accumulates in the core's accfloat, so the board's y agrees with the IEEE fp32
       golden to rounding only: the check is |y - golden| <= 1e-3 x (|golden| + 1e-3), the rule of the
       application's own self test (app/kernelonly/qwen/common/qwen_gemv_host.h)

The layer file (numpy .npz): kind = "decode_gemv", k = 1, s = 1, w_q4 int8 [R][K], w_scale float32 [R][K / 64]
(every value a bf16), x_q8 int8 [4][K], x_scale float32 [4][K / 64], out float32 [4][R]. Before anything is
written the output is computed here in numpy (float32, the order above) and compared with `out` bit for bit.

The shapes this family takes (`--plan` and the generator refuse every other with the reason, exit code 1):

    K   a multiple of 2048, at most 4096       (the template's KDIM rule; the x block of a larger K is not run here)
    R   256 x UB with UB = 1 .. 16             (the 4 x 4 mesh: 16 cores x UB row blocks of 16 rows)
    M   4 tokens                               (the A rows of the template's mmul<4, 16, 16>)

Template arguments: MODES = 1, KDIM = K, MROWS = 4, MCOLS = 4, UB = R / 256, CMAJ = 0. Build environment: the
flow's two default switches set back to the compiler's defaults (AIEHLC_PLAN_INPLACE=0, AIEHLC_DM_MIN_STACK=4096),
as the Qwen application builds its 4 x 4 mesh.

Written to <out dir> (beside decode_engine_test.cc and decode_engine.cc, which net_gen2 copies there):
  decode_engine_layer.cc   the instance: DGF_K / DGF_U / DGF_ROWS as plain defines (a .cc fragment)
  decode_engine_data.h     w as the kernel's chunks [row block][K chunk][8704 B] (16 int4 tiles of 512 B, then 16 x
                           16 bf16 row scales), x as the kernel's halves (int8 tiles, then fp32 scales), the golden y
  decode_engine_test.h     the host side of the program (copied from this directory)
  decode_engine_env.txt    the ENV lines of the build

Board lines: `PERF SUMMARY decode_engine L<n> RxK M=4: steady <t> ms per launch ...`, `GOLDEN PASS: decode_engine ...`.
"""
import json
import os
import re
import shutil
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
FAMILY = "decode_engine"
TOKENS = 4                      # M
GROUP = 64                      # K per scale group
CHUNK = 8704                    # one w chunk / one x half: 8192 B of tiles, then 512 B of scales
MESH_ROWS, MESH_COLS = 4, 4
UB_MAX = 16
K_STEP, K_MAX = 2048, 4096
BUILD_ENV = {"AIEHLC_PLAN_INPLACE": "0", "AIEHLC_DM_MIN_STACK": "4096"}
HOST_HEADER = "decode_engine_test.h"


class LayerError(Exception):
    """A layer the family does not take, or a layer file that is not a decode_gemv layer."""


def die(msg):
    sys.stderr.write(f"decode_engine_gen_data.py: error: {msg}\n")
    sys.exit(1)


def member_name(npz):
    m = re.fullmatch(r"layer(\d+)\.npz", os.path.basename(npz))
    return f"L{int(m.group(1))}" if m else "L0"


def template_args(rows, k, tokens=TOKENS):
    """The template arguments of y[tokens][rows] = W[rows][k] . x, or LayerError with the shape rule it breaks."""
    cores = MESH_ROWS * MESH_COLS
    if tokens != TOKENS:
        raise LayerError(f"decode_engine computes M = {TOKENS} tokens per launch; the layer has {tokens}")
    if k <= 0 or k % K_STEP or k > K_MAX:
        raise LayerError(f"decode_engine (GEMV family) takes K = a multiple of {K_STEP} up to {K_MAX}; K is {k}")
    ub = rows // (16 * cores)
    if rows <= 0 or rows % (16 * cores) or ub > UB_MAX:
        raise LayerError(f"decode_engine (GEMV family) takes R = {16 * cores} x UB rows with UB = 1 .. {UB_MAX} "
                         f"({cores} cores of the {MESH_ROWS} x {MESH_COLS} mesh x UB row blocks of 16); R is {rows}")
    return {"MODES": 1, "KDIM": k, "MROWS": MESH_ROWS, "MCOLS": MESH_COLS, "UB": ub, "CMAJ": 0}


def bf16_bits(scale):
    """The bf16 patterns (uint16) of float32 values; LayerError when a value is not a bf16."""
    import numpy as np
    bits = np.ascontiguousarray(scale, dtype=np.float32).view(np.uint32)
    if (bits & 0xFFFF).any():
        raise LayerError("w_scale holds values that are not bf16 (the low 16 bits of the fp32 pattern are not 0)")
    return (bits >> 16).astype(np.uint16)


def load(npz):
    """(w_q4, w_scale, x_q8, x_scale, out) of a decode_gemv layer file; LayerError when it is not one."""
    import numpy as np
    try:
        dl = np.load(npz)
    except (OSError, ValueError) as ex:
        raise LayerError(f"{npz}: not a layer file: {ex}") from None
    if "kind" not in dl.files or str(dl["kind"]) != "decode_gemv":
        raise LayerError(f"{npz}: kind is {str(dl['kind']) if 'kind' in dl.files else 'missing'!r}, "
                         f"not 'decode_gemv'")
    want = {"w_q4": np.int8, "w_scale": np.float32, "x_q8": np.int8, "x_scale": np.float32, "out": np.float32}
    for name, dtype in want.items():
        if name not in dl.files or dl[name].dtype != dtype or dl[name].ndim != 2:
            raise LayerError(f"{npz}: {name} is not a {np.dtype(dtype).name} matrix")
    w, ws, x, xs, y = (dl[n] for n in want)
    rows, k = w.shape
    if (k % GROUP or ws.shape != (rows, k // GROUP) or x.shape[1] != k or xs.shape != (x.shape[0], k // GROUP)
            or y.shape != (x.shape[0], rows)):
        raise LayerError(f"{npz}: w_q4 {w.shape}, w_scale {ws.shape}, x_q8 {x.shape}, x_scale {xs.shape}, out "
                         f"{y.shape} are not [R][K], [R][K / 64], [M][K], [M][K / 64], [M][R]")
    if w.min() < -8 or w.max() > 7:
        raise LayerError(f"{npz}: w_q4 holds values outside int4 (-8 .. 7)")
    return w, ws, x, xs, y


def golden(w, ws, x, xs):
    """y[M][R] fp32: per group, in order, acc += float(d) * (ws * xs) in IEEE single (the scalar reference of the
    application's self test, qgh_ref)."""
    import numpy as np
    rows, k = w.shape
    acc = np.zeros((x.shape[0], rows), np.float32)
    wf, xf = w.astype(np.float32), x.astype(np.float32)        # |d| <= 64 x 8 x 128 < 2^24: exact in fp32
    for g in range(k // GROUP):
        s = slice(g * GROUP, (g + 1) * GROUP)
        d = xf[:, s] @ wf[:, s].T                              # [M][R], exact integers
        scale = (ws[None, :, g] * xs[:, g, None]).astype(np.float32)
        acc += (d * scale).astype(np.float32)
    return acc


def pack_w(w, ws):
    """w as the kernel's chunks: uint8 [R / 16][K / 1024][8704] -- 16 tiles of 512 B (group gg: element e =
    (k % 16) x 16 + n of quarter k / 16 in nibble e & 1 of byte e / 2), then 16 x 16 bf16 scales [gg][n]."""
    import numpy as np
    rows, k = w.shape
    rb, kc = rows // 16, k // 1024
    v = (w.astype(np.int16) & 15).astype(np.uint8).reshape(rb, 16, kc, 16, 4, 16)   # [rb][n][kc][gg][quarter][k16]
    v = v.transpose(0, 2, 3, 4, 5, 1)                                               # [rb][kc][gg][quarter][k16][n]
    v = v.reshape(rb, kc, 16, 4, 128, 2)
    tiles = (v[..., 0] | (v[..., 1] << 4)).reshape(rb, kc, 16 * 512)
    sc = bf16_bits(ws).reshape(rb, 16, kc, 16).transpose(0, 2, 3, 1)                # [rb][kc][gg][n]
    out = np.zeros((rb, kc, CHUNK), np.uint8)
    out[..., :8192] = tiles
    out[..., 8192:] = sc.astype("<u2").reshape(rb, kc, 256).view(np.uint8).reshape(rb, kc, 512)
    return out


def pack_x(x, xs):
    """x as the kernel's halves of 32 groups: uint8 [K / 2048][8704] -- per group 256 B of int8 tiles [quarter][m]
    [k16], then (at byte 8192) fp32 scales [group][m]."""
    import numpy as np
    m, k = x.shape
    halves = k // 2048
    t = x.reshape(m, halves, 32, 4, 16).transpose(1, 2, 3, 0, 4)                    # [half][g][quarter][m][k16]
    out = np.zeros((halves, CHUNK), np.uint8)
    out[:, :8192] = t.reshape(halves, 32 * 256).view(np.uint8)
    sc = xs.reshape(m, halves, 32).transpose(1, 2, 0).astype("<f4")                 # [half][g][m]
    out[:, 8192:] = sc.reshape(halves, 128).view(np.uint8).reshape(halves, 512)
    return out


def plan(npz):
    """(template arguments, w_q4, w_scale, x_q8, x_scale, golden) of a layer file; LayerError for a refusal."""
    import numpy as np
    w, ws, x, xs, y = load(npz)
    args = template_args(w.shape[0], w.shape[1], x.shape[0])
    bf16_bits(ws)
    gold = golden(w, ws, x, xs)
    bad = int((gold.view(np.uint32) != y.view(np.uint32)).sum())
    if bad:
        raise LayerError(f"{npz}: out differs from the layer's fp32 formula in {bad} of {y.size} values")
    return args, w, ws, x, xs, gold


def instance(args):
    return "decode_engine<" + ", ".join(str(args[k]) for k in ("MODES", "KDIM", "MROWS", "MCOLS", "UB",
                                                                "CMAJ")) + ">"


def c_bytes(name, arr):
    """`static const uint8_t name[] = {...};` of a byte array, 32 values per line."""
    import numpy as np
    lut = np.array([f"{v}," for v in range(256)])
    flat = lut[np.ascontiguousarray(arr).reshape(-1).view(np.uint8)]
    lines = ["".join(flat[i:i + 32]) for i in range(0, flat.size, 32)]
    return f"static const uint8_t {name}[{flat.size}] = {{\n" + "\n".join(lines) + "\n};\n"


def layer_fragment(name, args):
    """decode_engine_layer.cc: the instance as plain defines."""
    rows = 16 * args["MROWS"] * args["MCOLS"] * args["UB"]
    return (f"// {FAMILY} member {name}: {instance(args)} -- written by decode_engine_gen_data.py from the layer "
            f"file.\n// A .cc fragment on purpose: aiehlc reads template arguments from the source text.\n"
            f"#define DGF_K {args['KDIM']}\n#define DGF_U {args['UB']}\n#define DGF_ROWS {rows}\n"
            f'#define DGF_LAYER "{name}"\n')


def write_member(npz, out):
    name = member_name(npz)
    args, w, ws, x, xs, gold = plan(npz)
    with open(os.path.join(out, "decode_engine_layer.cc"), "w") as fh:
        fh.write(layer_fragment(name, args))
    with open(os.path.join(out, "decode_engine_data.h"), "w") as fh:
        fh.write(f"// {FAMILY} member {name}: w as chunks [row block][K chunk][8704], x as halves [K / 2048][8704], "
                 f"the golden y [M][R]\n// (fp32, little-endian bytes; computed in numpy by "
                 f"decode_engine_gen_data.py).\n")
        fh.write(c_bytes("dgf_w", pack_w(w, ws)) + c_bytes("dgf_x", pack_x(x, xs))
                 + c_bytes("dgf_gold", gold.astype("<f4")))
    shutil.copy(os.path.join(HERE, HOST_HEADER), os.path.join(out, HOST_HEADER))
    with open(os.path.join(out, "decode_engine_env.txt"), "w") as fh:
        fh.write("".join(f"ENV {k}={v}\n" for k, v in sorted(BUILD_ENV.items())))
    print(f"decode_engine: {name} {instance(args)}; recipe env: {json.dumps(BUILD_ENV, sort_keys=True)}")


def main(argv):
    if len(argv) == 2 and argv[0] == "--plan":
        try:
            args = plan(argv[1])[0]
        except LayerError as ex:
            die(str(ex))
        print(json.dumps({"family": FAMILY, "instance": instance(args), "knobs": args, "env": BUILD_ENV,
                          "gen_env": {}}, indent=1))
        return 0
    if len(argv) != 2 or argv[0].startswith("-"):
        die("usage: decode_engine_gen_data.py <layerNNN.npz> <out dir> | --plan <layerNNN.npz>")
    try:
        write_member(os.path.abspath(argv[0]), os.path.abspath(argv[1]))
    except LayerError as ex:
        die(str(ex))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
