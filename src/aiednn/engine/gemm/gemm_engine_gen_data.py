#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Single member of the family `gemm_engine`: one `matmul` layer of a network description as an instance of the
int8 GEMM kernel template gemm_engine<MDIM, NDIM, KDIM, MCOLS, RING, KEEP, PARTS> (gemm_engine.cc in this directory).

usage: gemm_engine_gen_data.py <layerNNN.npz> <out dir>   (the family's data generator: a direct family, form npz_out)
       gemm_engine_gen_data.py --plan <layerNNN.npz>      print the instance and the build environment, or refuse

The layer (network description operator `matmul`, quantization scheme `low_byte`):

    C[M x N] = A[M x K] . B[N x K]^T      A, B int8; every sum accumulated in int32; C = the LOW BYTE of the sum
                                          (two's complement wrap: no bias, no shift, no rounding, no saturation)

The layer file (numpy .npz): kind = "matmul", k = 1, s = 1, in_mk int8 [M][K] (the layer's input rows), weight int8
[N][K], out_mn int8 [M][N] (the expected output). Before anything is written the output is computed here in numpy
from in_mk and weight and compared with out_mn: a layer file whose output differs in one value is refused.

The shapes the template takes (its static_asserts; `--plan` and the generator refuse every other shape with the
reason, exit code 1):

    M   a multiple of 128, at most 8192          (2 A strips of 64-row tiles, at most 64 tiles per core)
    N   128 x MCOLS with MCOLS = 2 .. 8          (one 64-column B tile per core of the 4 x MCOLS mesh)
    K   a multiple of 128, 256 .. 4096           (chunks of 128; B's slice 128 x K must fit a 512 KB MemTile, as
                                                 this family always keeps B in the MemTiles: KEEP = 1)
    (M / 128) x (K / 128) divisible by 2 x RING for a RING of 2 .. 10 (A's MemTile ring; the deepest one is taken)

The template arguments follow from the shape alone: MDIM = M, NDIM = N, KDIM = K, MCOLS = N / 128, RING as above,
KEEP = 1, PARTS = 2. The build environment of the instance is the one the gemm_plan application builds with: the
flow's two default switches set back to the compiler's defaults (AIEHLC_PLAN_INPLACE=0: A and B are laid out by the
generated aiehlc_plan_arrange; AIEHLC_DM_MIN_STACK=4096).

Written to <out dir> (beside gemm_engine_test.cc and gemm_engine.cc, which net_gen2 copies there):
  gemm_engine_layer.cc   the instance: the template arguments as plain defines (a .cc fragment: aiehlc reads
                         template arguments from the source text)
  gemm_engine_data.h     in_mk, weight and the golden output (row-major)
  gemm_engine_test.h     the host side of the program (copied from this directory)
  gemm_engine_env.txt    the ENV lines of the build (what --plan prints as "env")

The board lines: `PERF SUMMARY gemm_engine L<n> MxNxK: steady <t> ms per launch ...` and `GOLDEN PASS: gemm_engine
L<n> ...` (every byte of C compared with the golden of this generator).
"""
import json
import os
import re
import shutil
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
FAMILY = "gemm_engine"
TILE = 64                      # rows of an A / B chunk and of an output tile
KCHUNK = 128                   # K bytes of a chunk
MESH_ROWS = 4
MCOLS_MIN, MCOLS_MAX = 2, 8
TILES_MAX = 64                 # output tiles per core (M / 128)
RING_MIN, RING_MAX = 2, 10
MEMTILE_BYTES = 512 * 1024
BUILD_ENV = {"AIEHLC_PLAN_INPLACE": "0", "AIEHLC_DM_MIN_STACK": "4096"}
HOST_HEADER = "gemm_engine_test.h"


class LayerError(Exception):
    """A layer the template does not take, or a layer file that is not a matmul layer."""


def die(msg):
    sys.stderr.write(f"gemm_engine_gen_data.py: error: {msg}\n")
    sys.exit(1)


def member_name(npz):
    m = re.fullmatch(r"layer(\d+)\.npz", os.path.basename(npz))
    return f"L{int(m.group(1))}" if m else "L0"


def template_args(m, n, k):
    """The template arguments of C[m x n] = A[m x k] . B[n x k]^T, or LayerError with the shape rule it breaks."""
    if m <= 0 or m % (2 * TILE) or m // (2 * TILE) > TILES_MAX:
        raise LayerError(f"gemm_engine takes M = a multiple of {2 * TILE} up to {2 * TILE * TILES_MAX} "
                         f"(2 A strips of whole {TILE}-row tiles, at most {TILES_MAX} tiles per core); M is {m}")
    mcols = n // (2 * TILE)
    if n % (2 * TILE) or not MCOLS_MIN <= mcols <= MCOLS_MAX:
        raise LayerError(f"gemm_engine takes N = {2 * TILE} x MCOLS with MCOLS = {MCOLS_MIN} .. {MCOLS_MAX} "
                         f"(one {TILE}-column B tile per core of the {MESH_ROWS} x MCOLS mesh); N is {n}")
    if k % KCHUNK or k < 2 * KCHUNK:
        raise LayerError(f"gemm_engine takes K = a multiple of {KCHUNK}, at least {2 * KCHUNK} "
                         f"(whole chunks of {KCHUNK}, at least 2); K is {k}")
    if 2 * TILE * k > MEMTILE_BYTES:
        raise LayerError(f"gemm_engine keeps B in the MemTiles (KEEP = 1): its slice {2 * TILE} x K must fit "
                         f"{MEMTILE_BYTES} B, K at most {MEMTILE_BYTES // (2 * TILE)}; K is {k}")
    chunks = (m // (2 * TILE)) * (k // KCHUNK)
    ring = next((r for r in range(RING_MAX, RING_MIN - 1, -1) if chunks % (2 * r) == 0), None)
    if ring is None:
        raise LayerError(f"gemm_engine needs (M / {2 * TILE}) x (K / {KCHUNK}) divisible by 2 x RING for a RING of "
                         f"{RING_MIN} .. {RING_MAX} (A's MemTile ring); M {m}, K {k} give {chunks} chunks")
    return {"MDIM": m, "NDIM": n, "KDIM": k, "MCOLS": mcols, "RING": ring, "KEEP": 1, "PARTS": 2}


def load(npz):
    """(in_mk, weight, out_mn) of a matmul layer file; LayerError when it is not one."""
    import numpy as np
    try:
        dl = np.load(npz)
    except (OSError, ValueError) as ex:
        raise LayerError(f"{npz}: not a layer file: {ex}") from None
    if "kind" not in dl.files or str(dl["kind"]) != "matmul":
        raise LayerError(f"{npz}: kind is {str(dl['kind']) if 'kind' in dl.files else 'missing'!r}, not 'matmul'")
    for name in ("in_mk", "weight", "out_mn"):
        if name not in dl.files or dl[name].dtype != np.int8 or dl[name].ndim != 2:
            raise LayerError(f"{npz}: {name} is not an int8 matrix")
    a, b, c = dl["in_mk"], dl["weight"], dl["out_mn"]
    if a.shape[1] != b.shape[1] or c.shape != (a.shape[0], b.shape[0]):
        raise LayerError(f"{npz}: in_mk {a.shape}, weight {b.shape}, out_mn {c.shape} are not "
                         f"[M][K], [N][K], [M][N]")
    return a, b, c


def golden(a, b):
    """C = the low byte of A . B^T (int8 [M][N]). float64 holds every sum exactly: |sum| <= K x 2^14 < 2^53."""
    import numpy as np
    acc = (a.astype(np.float64) @ b.astype(np.float64).T).astype(np.int64)
    return (acc & 0xFF).astype(np.uint8).view(np.int8)


def plan(npz):
    """(template arguments, in_mk, weight, golden) of a layer file; LayerError for a layer the template refuses
    or a file whose out_mn is not the layer's formula."""
    a, b, c = load(npz)
    args = template_args(a.shape[0], b.shape[0], a.shape[1])
    gold = golden(a, b)
    bad = int((gold != c).sum())
    if bad:
        raise LayerError(f"{npz}: out_mn differs from the low byte of in_mk . weight^T in {bad} of {c.size} values")
    return args, a, b, gold


def instance(args):
    return "gemm_engine<" + ", ".join(str(args[k]) for k in ("MDIM", "NDIM", "KDIM", "MCOLS", "RING", "KEEP",
                                                              "PARTS")) + ">"


def c_array(name, arr):
    """`static const int8_t name[] = {...};` of an int8 array (row-major), 32 values per line."""
    import numpy as np
    lut = np.array([f"{v}," for v in range(-128, 128)])
    flat = lut[arr.reshape(-1).astype(np.int16) + 128]
    lines = ["".join(flat[i:i + 32]) for i in range(0, flat.size, 32)]
    return f"static const int8_t {name}[{arr.size}] = {{\n" + "\n".join(lines) + "\n};\n"


def layer_fragment(name, args):
    """gemm_engine_layer.cc: the instance as plain defines."""
    head = (f"// {FAMILY} member {name}: {instance(args)} -- written by gemm_engine_gen_data.py from the layer file.\n"
            "// A .cc fragment on purpose: aiehlc reads template arguments from the source text.\n")
    defs = [("GEF_M", args["MDIM"]), ("GEF_N", args["NDIM"]), ("GEF_K", args["KDIM"]), ("GEF_MCOLS", args["MCOLS"]),
            ("GEF_RING", args["RING"]), ("GEF_KEEP", args["KEEP"]), ("GEF_PARTS", args["PARTS"])]
    return head + "".join(f"#define {k} {v}\n" for k, v in defs) + f'#define GEF_LAYER "{name}"\n'


def write_member(npz, out):
    name = member_name(npz)
    args, a, b, gold = plan(npz)
    with open(os.path.join(out, "gemm_engine_layer.cc"), "w") as fh:
        fh.write(layer_fragment(name, args))
    with open(os.path.join(out, "gemm_engine_data.h"), "w") as fh:
        fh.write(f"// {FAMILY} member {name}: input [M][K], weight [N][K] and the golden output [M][N] (the low "
                 f"byte of every int32 sum,\n// computed in numpy by gemm_engine_gen_data.py), row-major.\n")
        fh.write(c_array("gef_a", a) + c_array("gef_b", b) + c_array("gef_gold", gold))
    shutil.copy(os.path.join(HERE, HOST_HEADER), os.path.join(out, HOST_HEADER))
    with open(os.path.join(out, "gemm_engine_env.txt"), "w") as fh:
        fh.write("".join(f"ENV {k}={v}\n" for k, v in sorted(BUILD_ENV.items())))
    print(f"gemm_engine: {name} {instance(args)}; recipe env: {json.dumps(BUILD_ENV, sort_keys=True)}")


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
        die("usage: gemm_engine_gen_data.py <layerNNN.npz> <out dir> | --plan <layerNNN.npz>")
    try:
        write_member(os.path.abspath(argv[0]), os.path.abspath(argv[1]))
    except LayerError as ex:
        die(str(ex))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
