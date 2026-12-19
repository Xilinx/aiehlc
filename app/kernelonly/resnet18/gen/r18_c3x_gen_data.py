#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Data and defines of ONE output-channel part of a ResNet-18 3x3 stride-1 layer whose tensor does not fit the band
kernel as it is (14 / 7 px, 256 / 512 output channels): the r18_c3x family (net_r18_c3x.py).

usage: r18_c3x_gen_data.py <layer index> <part> <out dir> [<layers dir>]

Two mechanisms on top of r18_c3_gen_data.py (same arithmetic, same weight packing, same parameter records):

run geometry + valid-region mask
  The kernel gives every mesh row the same number of output rows, at row offsets affine in the mesh row, and stores
  plane rows in whole 32-byte steps: 14 or 7 rows / px fit neither. The layer therefore RUNS as NRr x Wr cells
  (NR rounded up to 4 rows, W to 8 px: 16 x 16, 8 x 8) and the kernel writes the border value over the cells
  outside the tensor (INST3_VR / INST3_VW: r18_c3x_derive.py). The image those cells live in:
  px    the tensor's own P8 pitch. The cells px >= W fall on the right border px and on px 0 of the next image
        row. The input row is at most the pitch (INST3_IPX2), so the lanes of masked cells read the bytes after
        the plane row inside the band (any value).
  rows  the image has NRr + 2 rows per plane instead of NR + 2 (`image_rows`: 18 for 14 px, 10 for 7 px), the extra
        ones holding the border value: the run's rows NR .. NRr - 1 and the input rows NR + 2 .. NRr + 1 are those
        rows. They cannot be the next plane's rows of an image of NR + 2 rows: the compiler takes an in-place
        layout only when it is one-to-one, and the mesh rows only at affine offsets (both tried: R1_NOTES).
  So a 14 / 7 px tensor is a P8 image with the usual borders and pitch whose planes are 2 / 1 border rows taller;
  with that, masked cells are border cells and nothing is written outside the image. `tail` bytes after an image
  are READ by the addend walk when its row reaches the pitch (14 px: 8 B).
  `place()` proves all of this by enumeration for the layer's numbers; a geometry it does not hold for stops here.

output-channel parts
  The kernel takes at most 4 output planes per mesh column. Part h of K takes the output planes h CO / K ..
  (h + 1) CO / K - 1: their weight / bias / requantize rows, their planes of the output and of the addend. One
  launch per part; the input is the whole tensor for every part. A plane's weights are NQ port blocks (8 KB each at
  most; the kernel carries the partial sums between them).

Writes into <out dir> (flat; generated, never committed):
  inst_data.h    inst_w, inst_xs, inst_refs, inst_as: as r18_c3_gen_data.py, the images with `image_rows` rows
  inst_params.h  as r18_c3_gen_data.py, plus INST3_D_VR / VW / TAIL / PART / PARTS
  defs.txt       the --define line of the part (inst_c3_defs.py tokens of the run, with the image's PITCH / PLANE /
                 BASE, the input row IPX2 and INST3_VR / INST3_VW)
  npz/           the run-form layer file inst_c3_defs.py reads (geometry only)
Negative controls (env R18X_NEG, the output must then FAIL): `part` = the parameter records of another part,
`wblk` = one weight byte of the last block of the part's last plane changed.
"""
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
import inst_c3_gen_data as base  # noqa: E402
import r18_c3_gen_data as rg     # noqa: E402

MESH = 4
MAX_OPC = 4       # output planes per mesh column of the band kernel
PORT_BLOCK = 8192  # a weight port block


def run_geometry(nr, w):
    """(NRr, Wr): the run's rows and px (rows split over the mesh, a row is whole 8-px tiles)."""
    return -(-nr // MESH) * MESH, -(-w // 8) * 8


def image_rows(nr):
    """Rows per plane of the P8 image of a tensor of nr rows: the run's rows and the two border rows."""
    return -(-nr // MESH) * MESH + 2


def tall(img, nr):
    """A P8 image [planes][nr + 2][pitch][8] with its planes extended to image_rows(nr) rows of border value."""
    pad = image_rows(nr) - img.shape[1]
    return np.pad(img, ((0, 0), (0, pad), (0, 0), (0, 0)), constant_values=-128) if pad else img


def parts_of(cout_planes):
    """K: output-channel parts, the smallest power of two that brings the planes per mesh column within MAX_OPC."""
    k = 1
    while (cout_planes // k) // MESH > MAX_OPC:
        k *= 2
    assert cout_planes % k == 0 and (cout_planes // k) % MESH == 0 and (cout_planes // k) // MESH in (1, 2, 4), \
        f"{cout_planes} output planes cannot split into parts of 1, 2 or 4 planes per mesh column"
    return k


def weight_blocks(cb):
    """NQ: weight port blocks per plane (the smallest divisor of CB whose block of 9 x CB / NQ x 64 B fits)."""
    return min(q for q in range(1, cb + 1) if cb % q == 0 and 9 * (cb // q) * 64 <= PORT_BLOCK)


def needs_x(nr, w, cout_planes):
    return nr % MESH != 0 or w % 4 != 0 or (cout_planes // MESH) > MAX_OPC


def place(nr, w, cb, co):
    """Proves the run geometry on the image and returns (tail, ipx2).
    The output layout is one-to-one, the cells of the tensor are the image's interior, every other cell the run
    writes is a border cell INSIDE the image; the input and addend layouts are one-to-one. tail = bytes after an
    image the addend walk reads (64-byte multiple); ipx2 = bytes of an input plane row."""
    nrr, wr = run_geometry(nr, w)
    wpad = -(-(w + 2) // 8) * 8
    pitch, plane = 8 * wpad, image_rows(nr) * 8 * wpad
    img = co * plane
    ipx2 = min(8 * (wr + 2), pitch)
    assert 8 * wr <= pitch and (nrr + 2) * pitch <= plane, "a layout of the run is not one-to-one"
    interior = np.zeros((co, image_rows(nr), wpad, 8), bool)
    interior[:, 1:nr + 1, 1:w + 1, :] = True
    interior = interior.reshape(-1)
    r, p, i = np.meshgrid(np.arange(nrr), np.arange(co), np.arange(8 * wr), indexing="ij")
    addr = pitch + 8 + r * pitch + p * plane + i
    assert addr.max() < img and np.unique(addr).size == addr.size, "the run writes after the image or a cell twice"
    ok = (r < nr) & (i < 8 * w)
    valid = np.zeros(img, bool)
    valid[addr[ok]] = True
    assert np.array_equal(valid, interior), "the cells of the tensor are not the image's interior"
    assert not interior[addr[~ok]].any(), "a masked cell falls on a tensor cell"
    reach = max(8 + (nrr + 1) * pitch + 8 * wr - plane, 0)   # the addend's last padded row, px 1 .. Wr
    return -(-reach // 64) * 64, ipx2


def part_view(dl, h, k):
    """The layer file restricted to part h of k (output channels / planes), as a dict."""
    cout = dl["weight"].shape[0]
    c0, c1 = h * cout // k, (h + 1) * cout // k
    d = {n: dl[n] for n in dl.files}
    for n in ("weight", "bias_q", "mult_q31", "shift_q31", "out_chw", "add_chw"):
        if n in d:
            d[n] = d[n][c0:c1]
    for n in ("out_p8", "add_p8"):
        if n in d:
            d[n] = d[n][c0 // 8:c1 // 8]
    return d


def run_defs(layer, dp, nr, w, ipx2, npz_out, env):
    """inst_c3_defs.py's define set for the RUN geometry, with the image's layout and the valid region."""
    import inst_c3_defs as defs
    nrr, wr = run_geometry(nr, w)
    os.makedirs(npz_out, exist_ok=True)
    np.savez(os.path.join(npz_out, "layer%03d.npz" % layer), layer_index=layer, kind="conv", k=3, s=1, has_act=0,
             add=int(dp["add"]), weight=dp["weight"],
             out_chw=np.zeros((dp["weight"].shape[0], nrr, wr), np.int8))
    d = defs.defs(layer, npz_out, env)
    wpad = -(-(w + 2) // 8) * 8
    d.update({"INST3_IPX2": ipx2, "INST3_PITCH": 8 * wpad, "INST3_PLANE": image_rows(nr) * 8 * wpad,
              "INST3_BASE": 8 * wpad + 8, "INST3_VR": nr, "INST3_VW": w})
    assert not (d["INST3_BAND2"] and ipx2 != 8 * (wr + 2)), "INST3_BAND2 needs the whole input row of Wr + 2 px"
    if nr % d["INST3_ROT_STEP"] == 0:  # the test images are row rotations of image 0: the step must move the rows
        d["INST3_ROT_STEP"] = 3
    d["INST3_N"] = group_cap(layer, d, nrr // MESH)
    if pass_form():
        pass_defs(d, dp, nrr)
    return d


def pass_form():
    """R18X_FORM=band selects the band form (the derived inst_c3_kernel.cc); the default is the pass form
    (r18_c3p_kernel.cc): the column's weights once per image instead of once per output row of the core."""
    return os.environ.get("R18X_FORM", "pass") != "band"


def pass_defs(d, dp, nrr):
    """The define set of the pass form (r18_c3p_kernel.cc) on top of the band form's: one round of OPC x NH weight
    blocks per mesh column, the x ring over the NH passes, the addend in NH segments of the core's rows."""
    cb, opc, nh, nrow = dp["weight"].shape[1] // 8, dp["weight"].shape[0] // 8 // MESH, d["INST3_NQ"], nrr // MESH
    assert d["INST3_ROWB"] == nrow, "the pass form stores one block of the core's rows"
    d["INST3_WRF"], d["INST3_WCF"] = 1, opc * nh * 9 * (cb // nh) * 64
    d["RING_X"] = max(r for r in range(1, 8) if nh % r == 0)
    if d["INST3_ADD"]:
        seg = nrow * d["INST3_PITCH"] // nh
        assert seg * nh == nrow * d["INST3_PITCH"] and seg % 16 == 0, "the addend segment must be whole 16-byte steps"
        d["INST3_RSEG"], d["INST3_RRS"] = seg, MESH * nh


def pass_weights(W3, d, cb, co):
    """inst_w of the pass form: [MESH][h][p][BLKB], the blocks themselves as r18_c3_gen_data.weight_stream packs them."""
    nh, opc = d["INST3_NQ"], co // MESH
    blkb = 9 * (cb // nh) * 64
    blk = base.pack_weights(W3).reshape(co, 9, nh, cb // nh, 64)
    blk = np.ascontiguousarray(blk.transpose(0, 2, 1, 3, 4)).reshape(MESH, opc, nh, blkb)
    return np.ascontiguousarray(blk.transpose(0, 2, 1, 3)).reshape(MESH, opc * nh * blkb)


# go's the runtime hands over in one lock write (the lock counts to 63; the runtime's own bound is 60).
# R18X_GO_MAX: for the probe of that limit only (63 passes, 64 hangs).
GO_LOCK_MAX = int(os.environ.get("R18X_GO_MAX", "60"))


def group_cap(layer, d, nrow):
    """The launch group size of a part. A part stores ONE output block per core and image (ROWB = NROW), so its image
    group is not chunked: every shim BD walks the images with its iteration and the runtime gives all N go's of the
    group in one write of the cores' go lock. That lock is a 6-bit counter (0 .. 63): at N = 64 the write does not
    hold the count, no core starts an image and the group hangs on the output shims (`wait_io TIMEOUT tile(c,0)
    ch=0 dir=0`, board 2026-12-08, part 18 h0; 32 passes). inst_c3_defs.py only knows the output BD iteration rule
    (N x iterations <= 64), so the cap is applied here; net_r18_c3x.gen_single repeats the line."""
    n = d["INST3_N"]
    if nrow // d["INST3_ROWB"] == 1 and n > GO_LOCK_MAX:
        print(f"r18_c3x_gen_data: layer {layer}: launch group capped at {GO_LOCK_MAX} images ({n} asked): one output "
              f"block per core and image -> an unchunked image group, whose go's are one lock write, and the go "
              f"lock counts to 63")
        return GO_LOCK_MAX
    return n


def images(dp, d, W3, cb, co, nr, w):
    """N test images: image i is image 0 with its interior rows rotated by ROT_STEP i; goldens by the exact formula."""
    x0, ref0 = dp["in_p8"], dp["out_p8"]
    a0 = dp["add_p8"] if d["INST3_ADD"] else None
    wpad = d["INST3_PITCH"] // 8
    xs, refs, ass = [], [], []
    for i in range(rg.data_images(d["INST3_N"])):
        idx = (np.arange(nr) + d["INST3_ROT_STEP"] * i) % nr
        xi = x0.copy()
        xi[:, 1:nr + 1, 1:w + 1, :] = x0[:, 1 + idx, 1:w + 1, :]
        ai = None
        if a0 is not None:
            ai = a0.copy()
            ai[:, 1:nr + 1, 1:w + 1, :] = a0[:, 1 + idx, 1:w + 1, :]
            ass.append(tall(ai, nr))
        vi, _ = rg.formula(xi, W3, dp, cb, co, nr, w, ai)
        xs.append(tall(xi, nr))
        refs.append(tall(base.to_p8(vi, ref0, nr, w, wpad, co), nr))
    assert len(xs) < 2 or not np.array_equal(xs[0], xs[1]), "the test images are all the same"
    return xs, refs, ass


def params(dp, recs, co):
    opc = co // MESH
    par = np.zeros((MESH, rg.psz(opc)), np.int8)
    bias = dp["bias_q"].astype(np.int64)
    for pm in range(MESH):
        ch = np.arange(pm * opc * 8, (pm + 1) * opc * 8)
        par[pm, 0:4 * len(ch)] = bias[ch].astype("<i4").view(np.int8)
        for p in range(opc):
            o = opc * 48 + p * rg.Q31_REC
            par[pm, o:o + rg.Q31_REC] = recs[pm * opc + p]
    return par


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    layer, h, out_dir = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3]
    layers = sys.argv[4] if len(sys.argv) > 4 else os.environ.get("NET_NPZ_DIR", "")
    neg = os.environ.get("R18X_NEG", "")
    dl = np.load(os.path.join(layers, "layer%03d.npz" % layer))
    assert int(dl["layer_index"]) == layer and str(dl["kind"]) == "conv" and str(dl["rq"]) == "q31", "not a q31 conv layer"
    assert int(dl["k"]) == 3 and int(dl["s"]) == 1 and int(dl["has_act"]) == 0
    cb, cof = dl["weight"].shape[1] // 8, dl["weight"].shape[0] // 8
    nr, w = int(dl["out_chw"].shape[1]), int(dl["out_chw"].shape[2])
    k = parts_of(cof)
    assert 0 <= h < k, f"layer {layer} has the parts 0 .. {k - 1}"
    co = cof // k
    dp = part_view(dl, h, k)
    tail, ipx2 = place(nr, w, cb, co)
    env = dict(os.environ)
    env.setdefault("INST3_NQ", str(weight_blocks(cb)))
    d = run_defs(layer, dp, nr, w, ipx2, os.path.join(out_dir, "npz"), env)
    add = d["INST3_ADD"]
    wpad = d["INST3_PITCH"] // 8
    W3 = dp["weight"].astype(np.int64)
    # the layer file's planes: nr + 2 rows (extended here, `tall`) or already image_rows(nr) (the network layout)
    assert dp["in_p8"].shape[1] in (nr + 2, image_rows(nr)) and dp["in_p8"].shape[1] == dp["out_p8"].shape[1]
    assert dp["in_p8"].shape[::2] == (cb, wpad) and dp["out_p8"].shape[::2] == (co, wpad)
    assert int(dl["out_buf_z"]) == int(dl["out_zp"]) == -128 and int(dl["in_buf_z"]) == -128
    a0 = dp["add_p8"] if add else None

    v0, acc0 = rg.formula(dp["in_p8"], W3, dp, cb, co, nr, w, a0)
    want = dp["out_p8"][:, 1:nr + 1, 1:w + 1, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(co * 8, nr, w)
    mism = int((v0 != want).sum())
    recs = rg.check_decode(acc0, dp, co)
    nrr, wr = run_geometry(nr, w)
    print(f"r18_c3x_gen_data: layer {layer} ({dl['name']}) part {h} of {k}: CB={cb} CO={co} tensor {nr}x{w} run "
          f"{nrr}x{wr} on {image_rows(nr)} image rows ADD={add} NQ={d['INST3_NQ']} tail {tail}; exact formula vs out_p8 interior: "
          f"{mism} differ; two-stage constants vs exact: 0 differ")
    assert mism == 0
    xs, refs, ass = images(dp, d, W3, cb, co, nr, w)
    wst = pass_weights(W3, d, cb, co) if pass_form() else rg.weight_stream(W3, d, cb, co, nrr)
    if neg == "part":  # the parameter records of another part
        o = part_view(dl, (h + 1) % k, k)
        _, acc_o = rg.formula(o["in_p8"], o["weight"].astype(np.int64), o, cb, co, nr, w, None)
        par = params(o, rg.check_decode(acc_o, o, co), co)
    else:
        par = params(dp, recs, co)
    if neg == "wblk":  # the last block of the last plane of the last mesh column, in every output row's copy
        blk = 9 * (cb // d["INST3_NQ"]) * 64
        per_row = wst.shape[1] if pass_form() else wst.shape[1] // (nrr // MESH)
        for y in range(wst.shape[1] // per_row):
            wst[MESH - 1, (y + 1) * per_row - blk + 5] ^= 0x40
    if neg:
        print(f"r18_c3x_gen_data: NEGATIVE CONTROL {neg}: this member must FAIL")

    tag = (f"generated by r18_c3x_gen_data.py for layer {layer} part {h} of {k} from "
           f"{os.path.basename(layers)}/layer{layer:03d}.npz")
    with open(os.path.join(out_dir, "inst_data.h"), "w") as f:
        f.write(f"/* {tag} -- do not edit */\n#include <stdint.h>\n")
        f.write(base.c_array("inst_w", "int8_t", wst))
        f.write(base.c_array("inst_xs", "int8_t", np.stack(xs)))
        f.write(base.c_array("inst_refs", "int8_t", np.stack(refs)))
        if add:
            f.write(base.c_array("inst_as", "int8_t", np.stack(ass)))
    path = os.path.join(out_dir, "inst_params.h")
    rg.write_params(path, tag, layer, dl, (cb, co, nrr, wr), par, add)
    text = open(path).read().replace("#endif\n", "")
    text += "".join(f"#define INST3_D_{n} {v}\n" for n, v in (("VR", nr), ("VW", w), ("TAIL", tail), ("PART", h), ("PARTS", k))) + "#endif\n"
    open(path, "w").write(text)
    open(os.path.join(out_dir, "defs.txt"), "w").write(" ".join(f"--define {n}={v}" for n, v in d.items()) + "\n")
    print(f"r18_c3x_gen_data: wrote {out_dir}/inst_data.h, inst_params.h, defs.txt; {d['INST3_N']} images, "
          f"{co // MESH} planes per column")


if __name__ == "__main__":
    main()
