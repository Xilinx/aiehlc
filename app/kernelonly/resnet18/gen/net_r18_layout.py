#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The ONE inter-layer tensor layout of int8 ResNet-18 in the generated-kernel flow (stage S2R, step R5 prep).

Every tensor between two members is a P8 image [C/8 planes][rows][pitch px][8 ch] int8 (value - 128) whose interior
is rows 1 .. H, px 1 .. W and whose every other byte inside the planes is the border value -128. What the families
need beyond the plain H + 2 rows is all in the ROW COUNT of a plane (`plane_rows`):

  rows = max(roundup4(H) + 2,                 a 3x3 stride-1 member runs roundup4(H) rows (r18_c3x: 14 -> 16, 7 -> 8)
             2 roundup4(H / 2) + 1)           only for a tensor a stride-2 member reads: it walks 2 HP + 1 input rows

  tensor       rows   why
  56 px        58     H + 2 (56 splits over the mesh rows; the stride-2 readers of buffer 5 walk 57)
  28 px        30     H + 2
  28 px, buffer 10   33   read by the stride-2 members 11 / 12, which run 16 output rows: 2 x 16 + 1
  14 px        18     the run's 16 rows + 2 (R1); covers the 17 rows the stride-2 members 16 / 17 walk
  7 px         10     the run's 8 rows + 2 (R1)

The pitch is roundup8(W + 2) px. `tail` = bytes after the last plane that a consumer READS (any value): the addend
walk of a 14-px r18_c3x member reaches 8 B past the image (64 after rounding). No member WRITES outside the planes
(the 128-B guard the stride-2 members needed behind a 16-row plane is gone with 18 rows). Rows H + 2 .. rows - 1
hold the border value; members that run more rows than the tensor has store the border value there.

This module is the source of the table; the layer files carry it (net_r18.write_npz writes in_p8 / out_p8 / add_p8
with these rows, r18_net.json the buffer table) and every family's generator takes the plane rows from the layer
file it is given. A directory of layer files written before this module therefore still generates the members as
they were.

usage: net_r18_layout.py [--deploy <tvmrelay_deploy>]      prints the table
"""
import sys

import numpy as np
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())

MESH = 4
BORDER = -128
IMAGE_ROWS, IMAGE_PITCH = 232, 928   # the network input as the stem member reads it: [232 rows][232 px][4] int8


def pitch_px(w):
    return -(-(w + 2) // 8) * 8


def run_rows(h):
    return -(-h // MESH) * MESH


def plane_rows(h, s2_read=False):
    """Rows per plane of the P8 image of an h-row tensor (s2_read: a stride-2 member reads it)."""
    rows = run_rows(h) + 2
    return max(rows, 2 * run_rows(h // 2) + 1) if s2_read else rows


def addend_tail(h, w):
    """Bytes after the image the addend walk of a 3x3 stride-1 member reads (r18_c3x_gen_data.place's reach)."""
    wr = w if h % MESH == 0 and w % 4 == 0 else -(-w // 8) * 8   # the run's px: masked members run whole 8-px tiles
    reach = 8 + (run_rows(h) + 1) * 8 * pitch_px(w) + 8 * wr - plane_rows(h) * 8 * pitch_px(w)
    return -(-max(reach, 0) // 64) * 64


def p8(chw, rows=None, zp=BORDER):
    """int8 [C][H][W] -> the P8 image [C/8][rows][pitch][8] with the border value (rows None: H + 2)."""
    c, h, w = chw.shape
    img = np.full((c // 8, rows or h + 2, pitch_px(w), 8), zp, np.int8)
    img[:, 1:h + 1, 1:w + 1, :] = chw.reshape(c // 8, 8, h, w).transpose(0, 2, 3, 1)
    return img


def chw(img, h, w):
    """The interior of a P8 image as [C][h][w]."""
    return img[:, 1:h + 1, 1:w + 1, :].transpose(0, 3, 1, 2).reshape(img.shape[0] * 8, h, w)


def table(units):
    """One row per layer output buffer (id = layer index) of net_r18.build()'s units, then the network input.
    Keys: id, name, C, H, W, wst (pitch px), rows, pitch, plane, bytes (planes only), tail, z, writer, readers."""
    units = [u for u in units if "twin_of" not in u]
    readers = {u["layer_index"]: [] for u in units}
    for u in units:
        if u["in_layer"] >= 0:
            readers[u["in_layer"]].append((u["layer_index"], "x", u))
        if u["add"]:
            readers[u["add_layer"]].append((u["layer_index"], "add", u))
    out = []
    for u in units:
        n, o = u["layer_index"], u.get("out")
        if o is None:
            out.append(dict(id=n, name=u["name"], C=0, H=0, W=0, wst=0, rows=0, pitch=0, plane=0, bytes=0, tail=0,
                            z=BORDER, writer=n, readers=[]))
            continue
        c, h, w = o.shape
        s2 = any(k == "x" and r["kind"] == "conv" and r["s"] == 2 and r["k"] in (1, 3) for _, k, r in readers[n])
        rows, pitch = plane_rows(h, s2), 8 * pitch_px(w)
        tail = max([addend_tail(h, w) for _, k, r in readers[n] if k == "add"] + [0])
        out.append(dict(id=n, name=u["name"], C=c, H=h, W=w, wst=pitch_px(w), rows=rows, pitch=pitch,
                        plane=rows * pitch, bytes=(c // 8) * rows * pitch, tail=tail, z=BORDER, writer=n,
                        readers=[f"{i}{'a' if k == 'add' else ''}" for i, k, _ in readers[n]]))
    out.append(dict(id=len(units), name="image", C=4, H=230, W=230, wst=IMAGE_PITCH // 8, rows=IMAGE_ROWS,
                    pitch=IMAGE_PITCH, plane=IMAGE_ROWS * IMAGE_PITCH, bytes=IMAGE_ROWS * IMAGE_PITCH, tail=0, z=0,
                    writer=-1, readers=["0"]))
    return out


def rows_of(tab, buf):
    return tab[buf]["rows"]


def describe(tab):
    lines = ["buf name                     C    HxW   pitch rows  plane    bytes  tail readers"]
    for b in tab:
        if not b["bytes"]:
            continue
        lines.append(f"{b['id']:3d} {b['name']:24s} {b['C']:3d} {b['H']:3d}x{b['W']:<3d} {b['pitch']:5d} {b['rows']:4d} "
                     f"{b['plane']:6d} {b['bytes']:8d} {b['tail']:5d} {' '.join(b['readers'])}")
    return "\n".join(lines)


def main(argv=None):
    import net_r18
    argv = list(sys.argv[1:] if argv is None else argv)
    deploy = argv[argv.index("--deploy") + 1] if "--deploy" in argv else None
    print(describe(table(net_r18.build(deploy))))


if __name__ == "__main__":
    main()
