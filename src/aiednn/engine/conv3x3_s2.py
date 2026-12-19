###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Layer descriptor -> instance of the aiednn conv3x3 STRIDE-2 template kernels (conv2d/conv3x3_s2_kernel.cc, the
pass form; conv2d/conv3x3_s2_row_kernel.cc, the row form).

The descriptor is the `.npz` of conv3x3_band.py (same schema, same epilogue policies) with `k = 3`, `s = 2`, no
fused add: `in_p8` is the P8 image of the 2 NR x 2 W px input (`[Cin / 8][2 NR + 2][WPADI][8]`), `out_p8` the P8
image of the NR x W px output (`[Cout / 8][NR + 2][WPADO][8]`). This module derives the instance:

    Conv3x3S2Layer(name, npz, n, knobs)
        geometry        OUTPUT rows / px (NR, W), the two row pitches, OPC = Cout / 8 / MESH planes per mesh column
        knobs           WALK ("pass": every weight block serves all the core's rows, aiednn_conv3x3s2; "row": one
                        output row at a time, the held weights replayed per row, aiednn_conv3x3s2r), G (input
                        planes per weight block), GH / XP (row form: weight blocks per accumulator group, input
                        blocks split ahead), RING_X (MemTile ring depth of the input stream), OUTGO (1: the build
                        uses the output-go lock, so a launch group is not capped by the output blocks per image;
                        0: the group is capped at MAX_BD_ITER / rows per core): rules below
    weight_stream()     [MESH][CB OPC 576]: per mesh column its blocks [cg][plane][h], each [g][tap][k][n]
    param_records()     [MESH][psz(OPC)] in the epilogue policy's layout
    images()            NV test images (the sample, and the sample rolled by (3, 12) px and lowered by 1: the
                        family inst_s2q's two variants) and their goldens; image i of a launch group is variant
                        i % NV, so the data header does not grow with the group
    layer_header() / data_header()

Rules (the measured forms of the yolo26m members: 20 px 32 33 90 91 = pass, G 2; 40 px 21 22 77 = row, G 4 GH 2
XP 4; a layer whose measured form differs carries knobs):
    W       one tile group per row, the last tile storing 32 or 64 bytes: 20 / 24 (three 8-px tiles) or 36 / 40
            (five); NR a multiple of MESH
    OPC     2, 4 or 8
    WALK    pass for rows of three tiles when its core memory estimate fits S2_CORE (the partial sums of all the
            core's rows are kept), else row
    G       pass: 2 when the input planes are even and the estimate fits, else 1; row: the largest of 4, 2, 1
            that divides the input planes
    GH      row: 2 for rows of five tiles when G GH divides the input planes, else 1
    XP      row: 4 for rows of five tiles, 2 for three, at most G GH
    RING_X  2;  OUTGO 1 when a core stores more than one block per image

Any other geometry (and the knob WALK "any") is an instance of conv2d/conv3x3_s2_any_kernel.cc, aiednn_conv3x3s2a
(class Conv3x3S2AnyLayer below; `Conv3x3S2Layer(...)` returns one when the layer is outside the two measured forms):
rows of any tile count (W a multiple of 4 px), any rows per core, 1 or more output planes per mesh column, fewer
output planes than mesh columns (px strips), a stem of fewer than 8 input channels (one P8 plane, zero weights for
the channels it does not have) and the fused residual add (`add = 1`, `add_p8` at the output geometry; the s8_lut
add constants carry the output zero point). Its rules:
    PXS     1 when the output planes split over the mesh columns (and a round has two weight blocks), else MESH:
            every column computes all planes of its px strip (W / MESH px, a multiple of 4)
    XALL    how the input rows are read, by what the shim walk of the layout allows (three address dimensions; a
            contiguous piece over BD_WRAP_BYTES takes two): 1 with the add (a block = the three rows of all input
            planes, plane after plane: one round per output row, the addend block rides it; rider and host are
            each read in one BD run per launch with one block per round); else 0 (a block = the three rows of
            one plane) when that walk fits; else, and with px strips, 2 (every padded row once, one plane per block)
    G       the largest of 4, 2, 1 that divides the input planes, leaves a round of at least two weight blocks and
            fits the core memory estimate
    TG      the largest of 5, 4, 3, 2, 1 that divides the tiles of a core's row
    ROWB    the largest divisor of the core's rows whose double-buffered output block fits Z_PORT
    RING_X  2 when a core's input rounds per image are even, else 1;  OUTGO 1 when a core stores more than one
            block per image
"""
from __future__ import annotations

import os

import numpy as np

from . import conv3x3_band as band
from .conv3x3_band import LayerError, MESH, WKEEP_BYTES, MAX_BD_ITER, GO_LOCK_MAX, POLICIES, c_array

S2_CORE = 60416       # port buffers + statics of an instance (yolo 32 at 59776 B links beside a 2 KB stack)
W_PORT = 8192         # the core buffers of the weight port (two slots of a G x 576 B block fit)
KNOBS = ("WALK", "G", "GH", "XP", "RING_X", "OUTGO")
X_PORT = 8192         # the core buffers of the input port unless the build sizes them by the block (HALO)
WALKS = {"pass": ("conv2d/conv3x3_s2_kernel.cc", "aiednn_conv3x3s2"),
         "row": ("conv2d/conv3x3_s2_row_kernel.cc", "aiednn_conv3x3s2r")}
ANY = ("conv2d/conv3x3_s2_any_kernel.cc", "aiednn_conv3x3s2a")   # the walk "any" (Conv3x3S2AnyLayer)
ANY_KNOBS = ("WALK", "G", "TG", "PXS", "XALL", "ROWB", "RING_X", "OUTGO")
Z_PORT = 8192         # any: the double-buffered output block of ROWB rows fits this
BD_WRAP_BYTES = 4092  # any: a contiguous piece of a shim BD walk up to 1023 words is one address dimension, else two
RIDER_ROUNDS = 8      # any + add: rider rounds per core and image served as one MemTile BD each (conv3x3_pass.py)
NV = 2                # test image variants
OUTGO_ENV = ("EXTRA_DEFS=-DAIEHLC_OG_OUTGO=15", "AIEHLC_DEFINES=-DAIEHLC_OUT_GO=15", "AIEHLC_OUTGO=1")


def conv_acc_s2(x_p8, weight, nr, w):
    """The int64 accumulator [Cout][nr * w] of the 3x3 stride-2 conv over one P8 image (borders included, no
    bias): output (r, c) reads padded input (2 r + dy, 2 c + dx)."""
    ci = x_p8.shape[0] * 8
    xc = x_p8[:, :2 * nr + 2, :2 * w + 2, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(ci, 2 * nr + 2, 2 * w + 2)
    acc = np.zeros((weight.shape[0], nr * w), np.int64)
    for dy in range(3):
        for dx in range(3):
            acc += weight[:, :, dy, dx].astype(np.int64) @ xc[:, dy:dy + 2 * nr:2, dx:dx + 2 * w:2].reshape(ci, nr * w)
    return acc


class Conv3x3S2Layer:
    """One layer descriptor as an instance of aiednn_conv3x3s2 (pass form) or aiednn_conv3x3s2r (row form)."""
    form = "s2"
    add = 0
    rowb = 1                                   # output rows per stored block
    micro = "conv3x3_s2.h"                     # the micro-kernel header of the program's kernel prologue
    test_header = "src/aiednn/engine/test/conv3x3_s2_test.h"   # the host test helpers of a program of this form
    test_prefix = "s2t"

    def __new__(cls, name, npz, n=20, knobs=None):
        """Conv3x3S2Layer(...) of a layer outside the pass / row forms (or with the knob WALK "any") is a
        Conv3x3S2AnyLayer; a layer of the two measured forms is what it always was."""
        if cls is Conv3x3S2Layer:
            walk = (knobs or {}).get("WALK")
            if walk == "any":
                return object.__new__(Conv3x3S2AnyLayer)
            if walk is None:
                probe = object.__new__(cls)
                try:
                    Conv3x3S2Layer.__init__(probe, name, npz, n, knobs)
                except LayerError:
                    return object.__new__(Conv3x3S2AnyLayer)   # its own __init__ takes the layer or says why not
        return object.__new__(cls)

    def __init__(self, name, npz, n=20, knobs=None):
        self.name, self.npz = name, npz
        if not name.isidentifier():
            raise LayerError(f"layer name {name!r} must be a C identifier (it names the layer record)")
        d = self.d = np.load(npz)
        self.where = f"layer {name} ({os.path.basename(npz)})"
        if str(d["kind"]) != "conv" or int(d["k"]) != 3 or int(d["s"]) != 2 or int(d["groups"]) != 1:
            raise LayerError(f"{self.where}: not a 3x3 stride-2 conv with groups 1")
        if int(d["add"]):
            raise LayerError(f"{self.where}: a fused residual add is not a form of the stride-2 template")
        cout, cin = d["weight"].shape[:2]
        if d["weight"].shape[2:] != (3, 3) or cin % 8 or cout % (8 * MESH):
            raise LayerError(f"{self.where}: weight {d['weight'].shape}: Cin must be a multiple of 8, Cout of {8 * MESH}")
        rq = str(d["rq"]) if "rq" in d.files else "s8_lut"
        if rq not in POLICIES:
            raise LayerError(f"{self.where}: no epilogue policy for rq = {rq!r} (have {', '.join(POLICIES)})")
        self.policy, self.dname = POLICIES[rq], str(d["name"])
        self.cb, self.co = cin // 8, cout // 8
        self.opc = self.co // MESH
        self._geometry(d)
        self._knobs(dict(knobs or {}), n)
        self.const = self.policy.constants(d, 0)

    def _geometry(self, d):
        x0, ref0 = d["in_p8"], d["out_p8"]
        if "out_chw" not in d.files:
            raise LayerError(f"{self.where}: the descriptor needs out_chw (the output tensor's rows and px)")
        self.nr, self.w = int(d["out_chw"].shape[1]), int(d["out_chw"].shape[2])
        self.hi, self.wpadi, self.wpado = 2 * self.nr + 2, x0.shape[2], ref0.shape[2]
        self.pitchi, self.pitcho, self.owb = 8 * self.wpadi, 8 * self.wpado, 8 * self.w
        self.planei, self.planeo = self.hi * self.pitchi, (self.nr + 2) * self.pitcho
        self.nrow, self.nt = self.nr // MESH, (self.w + 7) // 8
        if x0.shape != (self.cb, self.hi, self.wpadi, 8) or ref0.shape != (self.co, self.nr + 2, self.wpado, 8):
            raise LayerError(f"{self.where}: in_p8 {x0.shape} / out_p8 {ref0.shape} are not the P8 images of a "
                             f"{2 * self.nr} x {2 * self.w} px input ({self.cb} planes of {self.hi} rows) and a "
                             f"{self.nr} x {self.w} px output ({self.co} planes of {self.nr + 2} rows)")
        if self.nr % MESH or self.opc not in (2, 4, 8):
            raise LayerError(f"{self.where}: {self.nr} output rows / {self.co} output planes: the rows must split over "
                             f"{MESH} mesh rows and a mesh column takes 2, 4 or 8 output planes")
        if self.w not in (20, 24, 36, 40):
            raise LayerError(f"{self.where}: {self.w} output px per row: the stride-2 templates take rows of one tile "
                             f"group (three or five 8-px tiles) ending on a 32-byte step (W 20, 24, 36 or 40)")
        if self.pitchi % 64 or self.wpadi < 2 * self.w + 1 or self.wpado < self.w + 2:
            raise LayerError(f"{self.where}: input pitch {self.pitchi} B / output pitch {self.pitcho} B: the input pitch "
                             f"must be a multiple of 64 B holding px 0 .. {2 * self.w}, the output px 0 .. {self.w + 1}")
        self.zp_in, self.zp_out = int(x0[0, 0, 0, 0]), int(ref0[0, 0, 0, 0])
        kin = self.pitchi // 64
        self.evb = (max(32 * kin, 64 * (self.nt + 1)) + 63) // 64 * 64
        self.odb = (max(32 * kin, 64 * self.nt) + 63) // 64 * 64

    def core_bytes(self, walk, g, gh=1, xp=0):
        """Estimate of the core data memory of an instance: the partial sums, the split rows, the port buffers
        (x: two block-sized slots or the default window; w; z: two slots)."""
        z = 2 * self.opc * self.owb
        if walk == "pass":
            ni = 2 * self.nrow + 1
            return (self.opc * self.nrow * self.nt * 256 + g * ni * (self.evb + self.odb)
                    + max(X_PORT, 2 * ni * self.pitchi) + W_PORT + z)
        return (self.opc * self.nt * 256 + 2 * (g * gh + xp) * 3 * self.evb + max(X_PORT, 6 * self.pitchi) + W_PORT + z)

    def _knobs(self, k, n):
        bad = sorted(set(k) - set(KNOBS))
        if bad:
            raise LayerError(f"{self.where}: unknown knob(s) {bad} ({', '.join(KNOBS)})")
        g2 = 2 if self.cb % 2 == 0 and self.core_bytes("pass", 2) <= S2_CORE else 1
        self.walk = str(k.get("WALK", "pass" if self.nt == 3 and self.core_bytes("pass", g2) <= S2_CORE else "row"))
        if self.walk not in WALKS or (self.walk == "pass" and self.nt != 3):
            raise LayerError(f"{self.where}: WALK {self.walk!r}: pass (rows of three tiles) or row")
        self.kernel_file, self.kernel = WALKS[self.walk]
        if self.walk == "pass":
            if "GH" in k or "XP" in k:
                raise LayerError(f"{self.where}: GH / XP are knobs of the row form")
            self.g, self.gh, self.xp = int(k.get("G", g2)), 1, 0
            if self.g not in (1, 2) or self.cb % self.g:
                raise LayerError(f"{self.where}: G {self.g}: 1 or 2, dividing the {self.cb} input planes")
        else:
            self.g = int(k.get("G", next(g for g in (4, 2, 1) if self.cb % g == 0)))
            self.gh = int(k.get("GH", 2 if self.nt == 5 and self.cb % (2 * self.g) == 0 else 1))
            self.xp = int(k.get("XP", min(4 if self.nt == 5 else 2, self.g * self.gh)))
            if (self.g < 1 or self.gh < 1 or self.cb % (self.g * self.gh) or 2 * self.g * 576 > W_PORT
                    or not 1 <= self.xp <= min(7, self.g * self.gh)):
                raise LayerError(f"{self.where}: G {self.g} GH {self.gh} XP {self.xp}: G GH must divide the {self.cb} input "
                                 f"planes, two weight blocks of G x 576 B fit the port ({W_PORT} B), 1 <= XP <= 7 and "
                                 f"XP <= G GH (the blocks split ahead belong to the next group)")
        self.ring_x = int(k.get("RING_X", 2))
        if self.ring_x < 1:
            raise LayerError(f"{self.where}: RING_X {self.ring_x} must be at least 1")
        self.outgo = int(k.get("OUTGO", 1 if self.nrow > 1 else 0))
        if self.outgo not in (0, 1):
            raise LayerError(f"{self.where}: OUTGO {self.outgo}: 0 or 1")
        self.wcf = self.cb * self.opc * 576
        if self.wcf > WKEEP_BYTES:
            raise LayerError(f"{self.where}: the weights of a mesh column are {self.wcf} B; the column's MemTile keeps "
                             f"at most {WKEEP_BYTES} B")
        # pass: a core loads every block of its column's stream once per image; row: the column's round of several
        # blocks is replayed per output row. Either way the plan keeps one round (DDR = tensor); a round of ONE
        # block replayed (row form, CB = G GH and OPC = 1) would be laid as copies: OPC >= 2 excludes it
        self.xblock = (2 * self.nrow + 1 if self.walk == "pass" else 3) * self.pitchi
        self.est = self.core_bytes(self.walk, self.g, self.gh, self.xp)
        if self.est > S2_CORE:
            raise LayerError(f"{self.where}: the {self.walk} form needs ~{self.est} B of core data memory (limit {S2_CORE})")
        self.n_asked = int(n)
        # without the output-go lock: group size x output blocks per core and image <= MAX_BD_ITER, and a group of
        # one block per core and image hands all go's over in one lock write (GO_LOCK_MAX)
        cap = min(MAX_BD_ITER // self.nrow, GO_LOCK_MAX if self.nrow == 1 else MAX_BD_ITER)
        self.n = self.n_asked if self.outgo else min(self.n_asked, cap)
        self.nv = min(NV, self.n)

    def targs(self):
        """The template arguments, in the kernel's order, all literals."""
        form = [self.g, self.ring_x] if self.walk == "pass" else [self.g, self.gh, self.xp, self.ring_x]
        return ([self.name, self.cb, self.co, self.nr, self.w, self.pitchi, self.pitcho] + form
                + [MESH, self.opc, self.hi, self.cb * self.pitchi, self.wcf, self.co * self.owb, self.planei, self.planeo])

    def callee(self, kernel=None):
        return f"{kernel or self.kernel}<{', '.join(str(t) for t in self.targs())}>"

    def build_env(self):
        """Build environment of this instance beyond the program's common set: block-sized (haloed) input buffers
        when two slots of an x block do not fit the default window (pass form: 2 nrow + 1 rows), and with OUTGO
        the output-go lock of the image group (skill ogdecoupleguard: lock 15 is free in these kernels)."""
        return (("AIEHLC_HALO_INPUT_WINDOW=1",) if 2 * self.xblock > X_PORT else ()) + (OUTGO_ENV if self.outgo else ())

    def layout_key(self):
        return (self.form, self.cb, self.co, self.nr, self.w, self.pitchi, self.pitcho)

    def layout_pragmas(self):
        """The caller's P8 buffers mapped onto the kernel's logical tensors (what aiehlc emits above this instance)."""
        return [f"#pragma aie_layout(x, 0, {self.hi}:{self.pitchi}, {self.cb}:{self.planei}, {self.pitchi}:1)",
                f"#pragma aie_layout(z, {self.pitcho + 8}, {self.nr}:{self.pitcho}, {self.co}:{self.planeo}, {self.owb}:1)"]

    def w_ddr_bytes(self):
        """Bytes of the weight stream in the plan's DDR order (what aiehlc_plan_arrange(1, ..) writes)."""
        return MESH * self.wcf

    def test_row(self, arrange):
        """The s2t_layer initializer of src/aiednn/engine/test/conv3x3_s2_test.h."""
        n = self.name
        return (f'{{"{n}", {self.cb}, {self.co}, {self.hi}, {self.pitchi}, {self.nr}, {self.w}, {self.pitcho}, {self.n}, '
                f'{self.nv}, {self.w_ddr_bytes()}L, {n}_w, {n}_xs, {n}_refs, {arrange}}}')

    def describe(self):
        return (f"{self.cb * 8} -> {self.co * 8} ch, {2 * self.nr} x {2 * self.w} -> {self.nr} x {self.w} px, "
                f"{self.policy.name}, stride-2 {self.walk} form G {self.g}"
                f"{'' if self.walk == 'pass' else f' GH {self.gh} XP {self.xp}'} RING_X {self.ring_x} OUTGO {self.outgo} "
                f"(~{self.est} B of core memory)")

    def weight_stream(self):
        """[MESH][WCF]: per mesh column, per channel group cg (G GH planes), per output plane, per h: [g][tap][k][n]
        = W[8 (OPC pm + plane) + n][8 ((GH cg + h) G + g) + k][dy][dx], tap = 3 dy + dx (mmul operand order)."""
        gg = self.g * self.gh
        wr = np.asarray(self.d["weight"], np.int8).reshape(MESH, self.opc, 8, self.cb // gg, self.gh, self.g, 8, 3, 3)
        return np.ascontiguousarray(wr.transpose(0, 3, 1, 4, 5, 7, 8, 6, 2)).reshape(MESH, self.wcf)

    def param_records(self):
        """[MESH][psz(OPC)]: per mesh column the int32 bias of its channels, then the policy's part."""
        bias = self.policy.bias(self.d)
        par = np.zeros((MESH, self.policy.psz(self.opc)), np.int8)
        for pm in range(MESH):
            ch = np.arange(pm * self.opc * 8, (pm + 1) * self.opc * 8)
            par[pm] = self.policy.record(self.d, ch, self.opc)
            par[pm, 0:4 * len(ch)] = bias[ch].astype("<i4").view(np.int8)
        return par

    def formula(self, x_p8):
        """The layer's integer formula on one P8 input image: the stored int8 interior [Cout][NR * W]."""
        acc = conv_acc_s2(x_p8, self.d["weight"], self.nr, self.w) + self.policy.bias(self.d)[:, None]
        return self.policy.epilogue(self.d, acc, None)

    def images(self):
        """(xs, refs, None): NV P8 input images and their expected P8 outputs. Variant 0 is the sample (the formula
        is checked against out_p8 first), variant 1 the sample's interior rolled by (3, 12) px and lowered by 1."""
        d, nr, w = self.d, self.nr, self.w
        x0, ref0 = d["in_p8"], d["out_p8"]
        bad = int((self.formula(x0) != band._interior(ref0, nr, w)).sum())
        if bad:
            raise LayerError(f"{self.where}: the {self.policy.name} formula differs from out_p8 in {bad} values")
        xs, refs = [], []
        for v in range(self.nv):
            xi = x0.copy()
            if v:
                inner = x0[:, 1:2 * nr + 1, 1:2 * w + 1, :].astype(np.int64)
                xi[:, 1:2 * nr + 1, 1:2 * w + 1, :] = np.clip(np.roll(inner, (3 * v, 12 * v), axis=(1, 2)) - v, -128, 127)
            ri = ref0.copy()
            ri[:, 1:nr + 1, 1:w + 1, :] = self.formula(xi).reshape(self.co, 8, nr, w).transpose(0, 2, 3, 1)
            xs.append(xi)
            refs.append(ri)
        return np.stack(xs), np.stack(refs), None

    def layer_header(self):
        """`<name>_layer.h`: the parameter records and the layer record struct (kernel prologue)."""
        n, guard = self.name, self.name.upper() + "_LAYER_H"
        consts = "".join(f"    static constexpr int {k} = {v};\n" for k, v in self.const.items())
        return (f"/* generated by aiednn.conv3x3_s2 from {os.path.basename(self.npz)} ({self.dname}) -- do not edit */\n"
                f"#ifndef {guard}\n#define {guard}\n#include <stdint.h>\n"
                + c_array(f"{n}_p", "int8_t", self.param_records())
                + f"/* the layer record: template argument L of {self.kernel} */\nstruct {n} {{\n{consts}"
                f"    static const int8_t *params() {{ return {n}_p; }}\n"
                f"#if defined(__chess__) || defined(AIE_API_X86EMU_H)\n"
                f"    typedef {self.policy.cxx}<{n}> epilogue;\n#endif\n}};\n#endif\n")

    def data_header(self):
        """`<name>_data.h`: the weight stream, NV images and goldens of the host test."""
        xs, refs, _ = self.images()
        n = self.name
        return (f"/* generated by aiednn.conv3x3_s2 from {os.path.basename(self.npz)} -- do not edit */\n"
                "#include <stdint.h>\n" + c_array(f"{n}_w", "int8_t", self.weight_stream())
                + c_array(f"{n}_xs", "int8_t", xs) + c_array(f"{n}_refs", "int8_t", refs))


class Conv3x3S2AnyLayer(Conv3x3S2Layer):
    """One layer descriptor as an instance of aiednn_conv3x3s2a (conv2d/conv3x3_s2_any_kernel.cc): any geometry,
    the stem, the fused add."""
    walk = "any"
    kernel_file, kernel = ANY
    test_header = "src/aiednn/engine/test/conv3x3_s2a_test.h"
    test_prefix = "s2a"

    def __init__(self, name, npz, n=20, knobs=None):
        self.name, self.npz = name, npz
        if not name.isidentifier():
            raise LayerError(f"layer name {name!r} must be a C identifier (it names the layer record)")
        d = self.d = np.load(npz)
        self.where = f"layer {name} ({os.path.basename(npz)})"
        if str(d["kind"]) != "conv" or int(d["k"]) != 3 or int(d["s"]) != 2 or int(d["groups"]) != 1:
            raise LayerError(f"{self.where}: not a 3x3 stride-2 conv with groups 1")
        cout, cin = d["weight"].shape[:2]
        if d["weight"].shape[2:] != (3, 3) or cout % 8:
            raise LayerError(f"{self.where}: weight {d['weight'].shape}: Cout must be a multiple of 8")
        rq = str(d["rq"]) if "rq" in d.files else "s8_lut"
        if rq not in POLICIES:
            raise LayerError(f"{self.where}: no epilogue policy for rq = {rq!r} (have {', '.join(POLICIES)})")
        self.policy, self.dname, self.add = POLICIES[rq], str(d["name"]), int(d["add"])
        self.cb, self.co = -(-cin // 8), cout // 8
        # the weights on whole input planes: the channels a stem's plane does not have get zero weights
        self.weight = np.zeros((cout, 8 * self.cb, 3, 3), np.int8)
        self.weight[:, :cin] = d["weight"]
        self._geometry_any(d)
        self._knobs_any(dict(knobs or {}), n)
        self.const = self.policy.constants(d, self.add)

    def _geometry_any(self, d):
        x0, ref0 = d["in_p8"], d["out_p8"]
        if "out_chw" not in d.files:
            raise LayerError(f"{self.where}: the descriptor needs out_chw (the output tensor's rows and px)")
        self.nr, self.w = int(d["out_chw"].shape[1]), int(d["out_chw"].shape[2])
        self.hi, self.wpadi, self.wpado = 2 * self.nr + 2, x0.shape[2], ref0.shape[2]
        self.pitchi, self.pitcho, self.owb = 8 * self.wpadi, 8 * self.wpado, 8 * self.w
        self.planei, self.planeo = self.hi * self.pitchi, (self.nr + 2) * self.pitcho
        self.nrow = self.nr // MESH
        shapes = [("in_p8", x0, (self.cb, self.hi, self.wpadi, 8)), ("out_p8", ref0, (self.co, self.nr + 2, self.wpado, 8))]
        if self.add:
            shapes.append(("add_p8", d["add_p8"], (self.co, self.nr + 2, self.wpado, 8)))
        for key, arr, want in shapes:
            if arr.shape != want:
                raise LayerError(f"{self.where}: {key} {arr.shape} is not the P8 image {want} of a {2 * self.nr} x "
                                 f"{2 * self.w} px input / {self.nr} x {self.w} px output")
        if self.nr % MESH or self.w % 4:
            raise LayerError(f"{self.where}: {self.nr} output rows x {self.w} px: the rows must split over {MESH} mesh "
                             f"rows, the px be a multiple of 4")
        if self.pitchi % 64 or self.wpadi < 2 * self.w + 1 or self.wpado < self.w + 2:
            raise LayerError(f"{self.where}: input pitch {self.pitchi} B / output pitch {self.pitcho} B: the input pitch "
                             f"must be a multiple of 64 B holding px 0 .. {2 * self.w}, the output px 0 .. {self.w + 1}")
        self.zp_in, self.zp_out = int(x0[0, 0, 0, 0]), int(ref0[0, 0, 0, 0])

    def _form(self, pxs):
        """The per-core geometry of px-strip count pxs: planes per column, px, tiles, input row bytes, split row."""
        self.pxs = pxs
        self.opc, self.wc = self.co * pxs // MESH, self.w // pxs
        self.ntc, self.owc = (self.wc + 7) // 8, 8 * self.wc
        self.xsb = self.pitchi if pxs == 1 else (16 * self.wc + 8 + 63) // 64 * 64
        self.evb = (max(32 * (self.xsb // 64), 64 * (self.ntc + 1)) + 63) // 64 * 64

    def x_dims(self, xall):
        """Address dimensions of the shim walk of the input stream in form xall (plandma.cpp walkDims: the
        contiguous piece, one level per loop of the walk; forms 0 and 1 read the same pieces, three rows of a
        plane)."""
        wraps = lambda b: 1 if b <= BD_WRAP_BYTES else 2
        many = int(self.cb > 1)
        if xall in (0, 1):
            return wraps(3 * self.pitchi) + many + int(self.nrow > 1)
        return wraps(self.pitchi) + many + 1

    def x_block(self, xall):
        return (3 * self.pitchi, 3 * self.cb * self.pitchi, self.pitchi)[xall]

    def core_bytes_any(self, g, xall, rowb):
        """Estimate of the core data memory: the port buffers (x: two block-sized slots or the default window; w;
        z: two slots; res: two), the partial sums, the split rows, the addend row."""
        b = max(X_PORT, 2 * self.x_block(xall)) + W_PORT + 2 * rowb * self.opc * self.owc
        b += self.opc * self.ntc * 256 + 2 * (self.cb if xall else g) * 3 * self.evb
        return b + (3 * self.opc * self.owc if self.add else 0)

    def _knobs_any(self, k, n):
        bad = sorted(set(k) - set(ANY_KNOBS))
        if bad or k.get("WALK", "any") != "any":
            raise LayerError(f"{self.where}: knob(s) {bad or ['WALK']}: the any form takes {', '.join(ANY_KNOBS)} "
                             f"(WALK any); the layer is outside the pass / row forms")
        split = self.co % MESH == 0 and self.cb * (self.co // MESH) >= 2     # planes over the columns, a round of >= 2 blocks
        self._form(int(k.get("PXS", 1 if split else MESH)))
        if self.pxs not in (1, MESH) or (self.co * self.pxs) % MESH or self.w % (4 * self.pxs) or self.cb * self.opc < 2:
            raise LayerError(f"{self.where}: PXS {self.pxs}: 1 (the {self.co} output planes split over {MESH} mesh columns) "
                             f"or {MESH} (px strips of W / {MESH} px, a multiple of 4); a column's round of weight "
                             f"blocks must have at least two ({self.cb} input planes x {self.opc} output planes)")
        if self.add and self.pxs > 1:
            raise LayerError(f"{self.where}: the fused add is not a form of the px-strip walk ({self.co} output planes "
                             f"do not split over {MESH} mesh columns)")
        self.xall = int(k.get("XALL", 1 if self.add else 2 if self.pxs > 1 or self.x_dims(0) > 3 else 0))
        if self.xall not in (0, 1, 2) or (self.add and self.xall != 1) or (self.pxs > 1 and self.xall != 2):
            raise LayerError(f"{self.where}: XALL {self.xall}: 0, 1 or 2; the fused add takes input blocks of all planes "
                             f"(1), px strips the input row by row (2)")
        if self.x_dims(self.xall) > 3:
            raise LayerError(f"{self.where}: XALL {self.xall}: the shim walk of the input ({self.cb} planes, pitch "
                             f"{self.pitchi} B, {self.nrow} rows per core) needs {self.x_dims(self.xall)} address "
                             f"dimensions (a shim BD has 3)")
        self.rowb = int(k.get("ROWB", max(r for r in range(1, self.nrow + 1)
                                          if self.nrow % r == 0 and (r == 1 or 2 * r * self.opc * self.owc <= Z_PORT))))
        if self.rowb < 1 or self.nrow % self.rowb:
            raise LayerError(f"{self.where}: ROWB {self.rowb} does not divide the core's {self.nrow} rows")
        ok = [g for g in (4, 2, 1) if self.cb % g == 0 and (self.cb // g) * self.opc >= 2]
        self.g = int(k.get("G", next((g for g in ok if self.core_bytes_any(g, self.xall, self.rowb) <= S2_CORE), ok[-1])))
        if self.g < 1 or self.cb % self.g or 2 * self.g * 576 > W_PORT or (self.cb // self.g) * self.opc < 2:
            raise LayerError(f"{self.where}: G {self.g}: it must divide the {self.cb} input planes, two weight blocks of "
                             f"G x 576 B fit the port ({W_PORT} B) and a round have at least two blocks")
        self.tg = int(k.get("TG", next(t for t in (5, 4, 3, 2, 1) if self.ntc % t == 0)))
        if not 1 <= self.tg <= 5 or self.ntc % self.tg:
            raise LayerError(f"{self.where}: TG {self.tg}: 1 .. 5, dividing the {self.ntc} tiles of a core's row")
        self.gh, self.xp = 1, 0
        rounds = (self.nrow * self.cb, self.nrow, (2 * self.nrow + 1) * self.cb)[self.xall]   # input blocks per core and image
        self.ring_x = int(k.get("RING_X", 2 if rounds % 2 == 0 else 1))
        if self.ring_x < 1:
            raise LayerError(f"{self.where}: RING_X {self.ring_x} must be at least 1")
        iters = self.nrow // self.rowb                 # output blocks per core and image
        self.outgo = int(k.get("OUTGO", 1 if iters > 1 else 0))
        if self.outgo not in (0, 1):
            raise LayerError(f"{self.where}: OUTGO {self.outgo}: 0 or 1")
        self.wcf = self.cb * self.opc * 576
        if self.wcf > WKEEP_BYTES:
            raise LayerError(f"{self.where}: the weights of a mesh column are {self.wcf} B; the column's MemTile keeps "
                             f"at most {WKEEP_BYTES} B")
        self.xblock = self.x_block(self.xall)
        self.est = self.core_bytes_any(self.g, self.xall, self.rowb)
        if self.est > S2_CORE:
            raise LayerError(f"{self.where}: the any form needs ~{self.est} B of core data memory (limit {S2_CORE}): "
                             f"input block {self.xblock} B, {self.opc} planes x {self.ntc} tiles per core row")
        self.n_asked = int(n)
        cap = min(MAX_BD_ITER // iters, GO_LOCK_MAX if iters == 1 else MAX_BD_ITER)
        self.n = min(self.n_asked, GO_LOCK_MAX) if self.outgo else min(self.n_asked, cap)
        self.nv = min(NV, self.n)

    def targs(self):
        """The template arguments, in the kernel's order, all literals."""
        xs = (self.hi, self.cb * self.pitchi)
        zs = (self.nr, self.co * self.owb) if self.pxs == 1 else (self.nr * self.co, self.owb)
        return [self.name, self.cb, self.co, self.nr, self.w, self.pitchi, self.pitcho, self.g, self.tg, self.pxs,
                self.xall, self.rowb, self.add, self.ring_x, MESH, xs[0], xs[1]] + self._x_levels() + [
                self.wcf, zs[0], zs[1], self.co * self.owb, self.planei, self.planeo]

    def _x_levels(self):
        """The two outer levels (count, byte step) of the x layout: rows of planes, with XALL 1 planes of rows."""
        rows, planes = [self.hi, self.pitchi], [self.cb, self.planei]
        return planes + rows if self.xall == 1 else rows + planes

    def build_env(self):
        """Build environment beyond the program's common set: block-sized (haloed) input buffers when two slots of
        an x block do not fit the default window, the output-go lock with OUTGO, the rider's MemTile in parts for
        an add of more than RIDER_ROUNDS rows per core."""
        env = (("AIEHLC_HALO_INPUT_WINDOW=1",) if 2 * self.xblock > X_PORT else ()) + (OUTGO_ENV if self.outgo else ())
        return env + (("AIEHLC_PLAN_RIDE_PARTS=1",) if self.add and self.nrow > RIDER_ROUNDS else ())

    def layout_key(self):
        return (self.form, self.walk, self.cb, self.co, self.nr, self.w, self.pitchi, self.pitcho)

    def layout_pragmas(self):
        base = self.pitcho + 8
        xl = self._x_levels()
        out = [f"#pragma aie_layout(x, 0, {xl[0]}:{xl[1]}, {xl[2]}:{xl[3]}, {self.pitchi}:1)",
               f"#pragma aie_layout(z, {base}, {self.nr}:{self.pitcho}, {self.co}:{self.planeo}, {self.owb}:1)"]
        if self.add:
            out.append(f"#pragma aie_layout(res, {base}, {self.nr}:{self.pitcho}, {self.co}:{self.planeo}, {self.owb}:1)")
        return out

    def test_row(self, arrange):
        """The s2a_layer initializer of src/aiednn/engine/test/conv3x3_s2a_test.h."""
        n = self.name
        return (f'{{"{n}", {self.cb}, {self.co}, {self.hi}, {self.pitchi}, {self.nr}, {self.w}, {self.pitcho}, {self.n}, '
                f'{self.nv}, {self.add}, {self.w_ddr_bytes()}L, {n}_w, {n}_xs, {n}_refs, '
                f'{n + "_as" if self.add else "NULL"}, {arrange}}}')

    def describe(self):
        strips = f", {self.pxs} px strips of {self.wc} px" if self.pxs > 1 else ""
        return (f"{self.d['weight'].shape[1]} -> {self.co * 8} ch, {2 * self.nr} x {2 * self.w} -> {self.nr} x {self.w} px, "
                f"{self.policy.name}{' + add' if self.add else ''}, stride-2 any form{strips} G {self.g} TG {self.tg} "
                f"XALL {self.xall} ROWB {self.rowb} RING_X {self.ring_x} OUTGO {self.outgo} (~{self.est} B of core memory)")

    def weight_stream(self):
        """[MESH][WCF]: per mesh column, per channel group cg (G planes), per output plane: [g][tap][k][n] =
        W[8 plane + n][8 (cg G + g) + k][dy][dx], tap = 3 dy + dx. PXS 1: column pm holds its planes OPC pm ..;
        px strips: every column holds all planes."""
        cols = MESH if self.pxs == 1 else 1
        wr = self.weight.reshape(cols, self.opc, 8, self.cb // self.g, self.g, 8, 3, 3)
        wr = np.ascontiguousarray(wr.transpose(0, 3, 1, 4, 6, 7, 5, 2)).reshape(cols, self.wcf)
        return wr if cols == MESH else np.ascontiguousarray(np.repeat(wr, MESH, axis=0))

    def param_records(self):
        """[MESH][psz(OPC)]: per mesh column the int32 bias of its channels, then the policy's part."""
        bias = self.policy.bias(self.d)
        par = np.zeros((MESH, self.policy.psz(self.opc)), np.int8)
        for pm in range(MESH):
            ch = np.arange(self.opc * 8) + (pm * self.opc * 8 if self.pxs == 1 else 0)
            par[pm] = self.policy.record(self.d, ch, self.opc)
            par[pm, 0:4 * len(ch)] = bias[ch].astype("<i4").view(np.int8)
        return par

    def formula(self, x_p8, a_p8=None):
        """The layer's integer formula on one P8 input image (and addend): the stored int8 interior [Cout][NR * W]."""
        acc = conv_acc_s2(x_p8, self.weight, self.nr, self.w) + self.policy.bias(self.d)[:, None]
        addend = band._interior(a_p8, self.nr, self.w) if self.add else None
        return self.policy.epilogue(self.d, acc, addend)

    def images(self):
        """(xs, refs, addends): NV P8 input images, their expected P8 outputs and (add) the addends. Variant 0 is the
        sample (the formula, with the add and its zero point, is checked against out_p8 first); variant 1 has the
        sample's interior rolled by (3, 12) px and lowered by 1, its addend rolled by (1, 2) px and raised by 1."""
        d, nr, w = self.d, self.nr, self.w
        x0, ref0 = d["in_p8"], d["out_p8"]
        a0 = d["add_p8"] if self.add else None
        bad = int((self.formula(x0, a0) != band._interior(ref0, nr, w)).sum())
        if bad:
            raise LayerError(f"{self.where}: the {self.policy.name} formula differs from out_p8 in {bad} values")
        xs, refs, adds = [], [], []
        for v in range(self.nv):
            xi, ai = x0.copy(), (a0.copy() if self.add else None)
            if v:
                inner = x0[:, 1:2 * nr + 1, 1:2 * w + 1, :].astype(np.int64)
                xi[:, 1:2 * nr + 1, 1:2 * w + 1, :] = np.clip(np.roll(inner, (3 * v, 12 * v), axis=(1, 2)) - v, -128, 127)
                if self.add:
                    ia = a0[:, 1:nr + 1, 1:w + 1, :].astype(np.int64)
                    ai[:, 1:nr + 1, 1:w + 1, :] = np.clip(np.roll(ia, (v, 2 * v), axis=(1, 2)) + v, -128, 127)
            ri = ref0.copy()
            ri[:, 1:nr + 1, 1:w + 1, :] = self.formula(xi, ai).reshape(self.co, 8, nr, w).transpose(0, 2, 3, 1)
            xs.append(xi)
            refs.append(ri)
            adds.append(ai)
        return np.stack(xs), np.stack(refs), (np.stack(adds) if self.add else None)

    def data_header(self):
        """`<name>_data.h`: the weight stream, NV images, goldens (and addends) of the host test."""
        xs, refs, adds = self.images()
        n = self.name
        text = (f"/* generated by aiednn.conv3x3_s2 from {os.path.basename(self.npz)} -- do not edit */\n"
                "#include <stdint.h>\n" + c_array(f"{n}_w", "int8_t", self.weight_stream())
                + c_array(f"{n}_xs", "int8_t", xs) + c_array(f"{n}_refs", "int8_t", refs))
        return text + (c_array(f"{n}_as", "int8_t", adds) if self.add else "")
