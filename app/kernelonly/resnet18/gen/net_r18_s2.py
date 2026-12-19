#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The stride-2 layers of int8 ResNet-18 as a generated family (stage S2R, step R2): family `r18_s2`.

Imported by net_r18.py: the 3x3 stride-2 convs (layers 6, 11, 16) and the 1x1 stride-2 downsamples (7, 12, 17).
One kernel (r18_s2_kernel.cc), one host test (r18_s2_test.cc), one data generator (r18_s2_gen_data.py); the x86
proof is net_emu_s2.py. The downsample is the same kernel with its weights on the centre tap -- or, when the layer
file of the 3x3 conv carries the downsample (ds_weight ...: net_r18.py with R18_FUSE_DS=1, step R6), it is FUSED
into that member: R2S_DS 1, a 10th tap, and the member writes both tensors into one buffer of 2 x ZPL planes (the
conv's planes, then the downsample's; `fused_kernel` gives the kernel copy its five-dim output layout).

Tensor layout (geometry): the P8 image of the yolo engine, [C/8 planes][rows][pitch px][8 channels] int8 with a
-128 (zero-point) border, pitch = roundup8(W + 2) px, interior at row 1, px 1. Two rules follow from the kernel
analysis (a tensor is walked by the same affine blocks on every core, an output element is stored once, and an
aie_layout must be one-to-one):
  output  HP = HO rounded up to 4 rows are walked. A masked row (>= HO) stores the zero point over row HO + 1 ..
          HP of the plane: the bottom border, and for HP > HO + 1 (14 rows: 16 walked) the top border row of the
          NEXT plane -- so the output buffer needs ZGUARD bytes after its last plane (one row block).
  input   a channel block is walked over XR = 2 HP + 1 rows; for HP > HO that is more than the H + 2 rows of the
          image (33 of 30 for 28 px into 14, 17 of 16 for 14 px into 7). An input PLANE therefore holds XPR =
          max(H + 2, XR) rows: the standard plane followed by XPR - (H + 2) rows that are only read by masked
          rows (any content). This is the one place where a tensor's layout differs from the standard P8 image:
          the plane stride of the buffers written by layers 10 and 15 (read by 11 / 12 and 16 / 17 only) grows
          by 3 rows and 1 row; the bytes of every standard plane row are unchanged.
          Why not a tail behind the image (as step R1's r18_c3x does for its run geometry): declaring the input
          as the image's rows, plane after plane, is refused ("dim 0 moves in both the outer and the inner loop
          ... each loop must walk its own tensor dim"), and rows of one plane overlapping the next are refused
          by the layout rule ("it is not one-to-one: stride .. is below the span ..").
`geometry` is the one place to change if the inter-layer layout does.
"""
import os
import re
import shutil
import sys
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())

MESH = 4
FAMILY = "r18_s2"
KERNEL, TEST, GEN = "r18_s2_kernel.cc", "r18_s2_test.cc", "r18_s2_gen_data.py"
Q31_REC = 144
# the kernel's geometry macros (R2S_<name>): literals of the build, in this order
DEFINES = ("CB", "OPC", "HO", "WO", "HP", "XR", "RPI", "RPO", "PLI", "PLO", "XBASE", "ZBASE", "OWB", "ZPL", "WRF", "XRING")
DS_DEFINES = ("DS", "ZCS", "ZTS", "NPB")  # a fused member only: the downsample switch, the column / tensor strides of z,
#                                           the weight blocks that carry the parameter record (0: a table in the core)
WRES_MAX = 24576  # bytes of a column's weights a core holds resident (two blocks)
PAR_TABLE_MAX = 16384  # bytes of the four columns' parameter table a core holds beside its accumulators and buffers
Z_PRAGMA = "#pragma aie_layout(z, R2S_ZBASE, R2S_HP:R2S_RPO, R2S_ZPL:R2S_PLO, R2S_OWB:1)\n"
Z_PRAGMA_DS = "#pragma aie_layout(z, R2S_ZBASE, R2S_HP:R2S_RPO, 4:R2S_ZCS, 2:R2S_ZTS, R2S_OPC:R2S_PLO, R2S_OWB:1)\n"
BUILD_ENV = {"AIEHLC_PLAN_INPLACE": "1", "AIEHLC_DM_MIN_STACK": "2048"}
TEST_DEFS = {"R2S_COL0": 7, "R2S_PASSES": 3}


def pitch(w):
    return -(-(w + 2) // 8) * 8


def psz(opt):
    """Bytes of one column's parameter record: bias int32 [8] + one q31 record per plane it stores."""
    return (opt * (32 + Q31_REC) + 63) // 64 * 64


def defines(g):
    """The geometry macro names of a member, in order (a fused member has three more)."""
    return DEFINES + (DS_DEFINES if g.get("DS") else ())


def fused_kernel(text):
    """The kernel text of a FUSED member: the output layout in five dims (row, column, tensor, plane, byte)."""
    if text.count(Z_PRAGMA) != 1:
        sys.exit("net_r18_s2.py: error: r18_s2_kernel.cc has no single z layout pragma of the plain form (the kernel changed)")
    return text.replace(Z_PRAGMA, Z_PRAGMA_DS)


X_PORT = "__global__ void r18_s2_layer(aie::port<input_window_int8 *, aie::shape<R2S_XR, R2S_CB * R2S_RPI>> x,\n"
W_PORT = "                             aie::port<input_window_int8 *, aie::shape<R2S_WROWS, R2S_WCOLS>> w,\n"


def wfirst_kernel(text):
    """The kernel text of a RESIDENT member (R2S_WRF): the weight port declared first (the core-memory allocator
    places the ports in order; the member tests launch (w, x, z) under R2S_WRF)."""
    if text.count(X_PORT + W_PORT) != 1:
        sys.exit("net_r18_s2.py: error: r18_s2_kernel.cc has no single x, w port pair of the plain form (the kernel changed)")
    w = W_PORT.replace("                             ", "__global__ void r18_s2_layer(")
    x = X_PORT.replace("__global__ void r18_s2_layer(", "                             ")
    return text.replace(X_PORT + W_PORT, w + x)


def geometry(ci, co, h, w, xrows=None, zrows=None, ds=False):
    """The R2S_* geometry of a stride-2 layer ci -> co channels on an h x w input (pad 1, kernel 3).
    xrows / zrows: rows per plane of the input / output image as the layer file has them (the network layout,
    net_r18_layout.py); None = the family's own minimum (H + 2 rows, the input extended to the rows walked).
    ds: the fused downsample: ZPLT = 2 ZPL planes in the output image, the second tensor ZTS bytes after the first."""
    ho, wo = h // 2, w // 2
    hp = -(-ho // MESH) * MESH
    rpi, rpo = 8 * pitch(w), 8 * pitch(wo)
    cb, opc = ci // 8, co // 8 // MESH
    nq, wq = opc // 4, 2304 + (256 if ds else 0)
    # resident weights (R2S_WRF): the column's weights held for the launch as two blocks in the depth-2 window when
    # they fit beside the x / z windows (R18_S2W=0: the streamed form everywhere)
    npb = -(-psz(opc * (2 if ds else 1)) // wq) if ds and MESH * psz(opc * (2 if ds else 1)) > PAR_TABLE_MAX else 0
    wrf = 2 if (os.environ.get("R18_S2W", "1") != "0" and not npb and cb % 2 == 0 and -(-wo // 8) <= 4
                and cb * nq * wq <= WRES_MAX) else 0
    xr, zpr = 2 * hp + 1, zrows or ho + 2
    xpr = max(xrows or h + 2, xr)
    assert zpr >= ho + 2, "the output planes have fewer rows than the tensor and its border"
    g = dict(CB=cb, OPC=opc, HO=ho, WO=wo, HP=hp, XR=xr, RPI=rpi, RPO=rpo, PLI=xpr * rpi, PLO=zpr * rpo, XBASE=0,
             ZBASE=rpo + 8, OWB=8 * wo, ZPL=MESH * opc, ZPR=zpr, XPR=xpr, XIMG=cb * xpr * rpi)
    g.update(DS=int(bool(ds)), ZPLT=g["ZPL"] * (2 if ds else 1), OPT=opc * (2 if ds else 1), ZCS=opc * g["PLO"],
             ZTS=g["ZPL"] * g["PLO"], WQ=2304 + (256 if ds else 0))
    # the parameter record as the column's first weight blocks when the table of four columns is too large
    g["NPB"] = npb
    assert npb == (-(-psz(g["OPT"]) // g["WQ"]) if ds and MESH * psz(g["OPT"]) > PAR_TABLE_MAX else 0)
    g["WRF"] = wrf
    xb = 2 * (hp // MESH) + 1  # the resident form's x blocks per core (one padded row each): its MemTile ring divides it
    g["XRING"] = next(k for k in (3, 5, 7, 9, xb) if xb % k == 0)
    last = g["ZBASE"] + (hp - 1) * rpo + (g["ZPLT"] - 1) * g["PLO"] + g["OWB"]   # one past the highest byte stored
    g["ZGUARD"] = max(0, -(-(last - g["ZPLT"] * g["PLO"]) // 64) * 64)
    g["ZIMG"] = g["ZPLT"] * g["PLO"] + g["ZGUARD"]
    assert ci % 8 == 0 and co % (8 * MESH * 4) == 0, "channels: 8 per plane, 4 x n planes per mesh column"
    return g


def is_member(u):
    return u["kind"] == "conv" and u["s"] == 2 and u["k"] in (1, 3)


def classify(u):
    """(family, status, missing) of a stride-2 conv of the network, or None for any other layer."""
    if not is_member(u):
        return None
    co, ci = u["W"].shape[:2]
    if ci % 8 or co % (8 * MESH * 4) or u["x"].shape[1] % 2 or u["x"].shape[2] % 2:
        return FAMILY, "open", "r18_s2 takes 8 n input channels, 128 n output channels and an even input size"
    return FAMILY, "pass", ""


def family():
    return {FAMILY: dict(kernel=KERNEL, test=TEST, gen=GEN, direct=True, test_only=r"R2S_(N|PASSES|COL0)")}


def gen_single(g2, layer, out, npz_dir, root, n, rec):
    """One r18_s2 member, built direct (kernel and test keep their names, the geometry travels as --define)."""
    gen = engine_paths.finder(root)
    out = os.path.abspath(out)
    os.makedirs(out, exist_ok=True)
    for src in (KERNEL, TEST):
        shutil.copy(gen(src), os.path.join(out, src))
    g2.run([sys.executable, "-I", gen(GEN), str(layer), out, npz_dir])
    dtext = open(os.path.join(out, "r18_s2_defs.txt")).read()
    build_defs = {k: int(v) for k, v in re.findall(r"--define\s+(\w+)=(-?\d+)", dtext)}
    if build_defs.get("R2S_DS"):  # the layer file carries the downsample: the fused member's output layout
        kpath = os.path.join(out, KERNEL)
        text = fused_kernel(open(kpath).read())
        open(kpath, "w").write(text)
    if build_defs.get("R2S_WRF"):  # resident weights: the weight port first
        kpath = os.path.join(out, KERNEL)
        text = wfirst_kernel(open(kpath).read())
        open(kpath, "w").write(text)
    nimg = int(os.environ.get("R18_N") or n or 2)
    build_defs.update(TEST_DEFS, R2S_N=nimg)
    with open(os.path.join(out, "build.env"), "w") as f:
        f.write(f"TEST {TEST}\nFAMILY {FAMILY}\nLAYER {layer}\nN {nimg}\n")
        f.writelines(f"DEFINE {k}={v}\n" for k, v in sorted(build_defs.items()))
        f.writelines(f"ENV {k}={v}\n" for k, v in sorted(BUILD_ENV.items()))
    print(f"net_gen2 (r18): layer {layer} ({FAMILY}, direct) -> {out}: {len(build_defs)} build define(s), N {nimg}")
    return os.path.join(out, TEST), build_defs, dict(BUILD_ENV)
