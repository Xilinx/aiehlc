###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Layer descriptor -> instance of the aiednn conv3x3 PASS template kernels (conv2d/conv3x3_pass_kernel.cc).

The descriptor is the `.npz` of conv3x3_band.py (same schema, same policies). The pass form moves the column's
weights once per image and serves RPP output rows of a core per pass; this module derives its form:

    PassLayer(name, npz, n, knobs, part)
        run geometry   rows rounded up to the mesh, px to whole 8-px tiles when the tensor is neither (ResNet 14 /
                       7 px): the kernel runs NR x W cells and writes the border value over the cells outside the
                       tensor (VR / VW). The P8 image keeps the tensor's pitch; its planes have NR + 2 rows.
        parts          a mesh column takes at most 4 output planes: a layer with more runs as K launches over its
                       output channels (`part` = 0 .. K - 1 selects one: its weights, records, output / addend planes)
        knobs          TG (tile group, from W), NQ (passes per row group), ROWB, RPP, RING_X, ADDP: rules below,
                       overridden by the descriptor's `knobs` (a measured form of a layer is data, not a rule)
    weight_stream()    [MESH][OPC NQ BLKB]: one round of blocks [h][p] per mesh column
    param_records(), images(), layer_header(), data_header(): as the band form, on the run's image

Rules (each from a measured layer; see tutorial/aiednn/howto/convtemplate.md "pass form"):
    TG    5 when W = 8 NT and NT % 5 == 0 (40 / 80 / 160 px); 3 when W is 20 or 24; 1 when W = 8 NT (after rounding)
    ROWB  the largest divisor of the core's rows whose double-buffered output block fits 16 KB
    NQ    the smallest count whose weight block (9 CB / NQ 64 B) fits 8 KB
    RPP   ROWB when the core memory estimate fits with NQ at most twice that minimum (the partial sums are loaded
          and stored once per pass: more passes cost more than the weight stream saves), else 1
"""
from __future__ import annotations

import os

import numpy as np

from . import conv3x3_band as band
from .conv3x3_band import LayerError, MESH, PORT_BYTES, WKEEP_BYTES, MAX_BD_ITER, GO_LOCK_MAX, POLICIES, c_array

MAX_OPC = 4           # output planes per mesh column
PORT_BLOCK = 8192     # a weight port block
CORE_BYTES = 53248    # core data memory the port buffers and statics of an instance may take (measured links:
                      # yolo 37 at 52.5 KB links, 38 with the add at NQ 2 (71.7 KB) does not)
ADD_SLACK = 4096      # the add's rider windows need more alignment room (38 at NQ 4: 48.6 KB, 3.3 KB free)
PART_KEYS = ("weight", "bias_B", "mult_M", "bias_q", "mult_q31", "shift_q31", "bias", "out_chw", "add_chw")
KNOBS = ("TG", "NQ", "ROWB", "RPP", "RING_X", "ADDP")
RIDER_ROUNDS = 8      # rider rounds per core and image served as one MemTile BD each (see build_env)


def parts_of(cout_planes):
    """K: output-channel parts, the smallest power of two that brings a mesh column within MAX_OPC planes."""
    k = 1
    while (cout_planes // k) // MESH > MAX_OPC:
        k *= 2
    if cout_planes % k or (cout_planes // k) % MESH or (cout_planes // k) // MESH not in (1, 2, 4):
        raise LayerError(f"{cout_planes} output planes cannot split into parts of 1, 2 or 4 planes per mesh column")
    return k


def part_view(d, h, k):
    """The descriptor restricted to part h of k of its output channels, as a dict."""
    cout = d["weight"].shape[0]
    c0, c1 = h * cout // k, (h + 1) * cout // k
    v = {n: d[n] for n in d.files}
    for n in PART_KEYS:
        if n in v:
            v[n] = v[n][c0:c1]
    for n in ("out_p8", "add_p8"):
        if n in v:
            v[n] = v[n][c0 // 8:c1 // 8]
    return v


def tile_group(w):
    """(TG, run px) of a row of w px."""
    if w in (20, 24):
        return 3, w
    wr = -(-w // 8) * 8
    return (5 if (wr // 8) % 5 == 0 else 1), wr


def lean_rows(name, npz, n=20, knobs=None, part=None):
    """`knobs` with more output rows per pass where nothing else pays for it (the generators' --ddr-lean).

    A pass loads RPP + 2 input rows for RPP output rows, so a layer pinned to RPP 1 by its knobs reads every input
    row three times from DDR (RPP 2: twice, RPP 5: 1.4 times). RPP (with ROWB, a multiple of the given one whose
    output block still fits a port) is raised as far as the instance fits the core memory estimate at the SAME NQ
    and the same launch group; the largest RPP wins, then the smallest ROWB. Measured as members of a network
    program (yolo26m, B 64, hash-exact): 64 ch at 40 px, NQ 1: RPP 1 -> 2 (ROWB 5 -> 10) 21.4 -> 19.2 us per image;
    64 ch at 20 px, NQ 1: RPP 1 -> 5: 10.9 -> 8.2. What the rule does NOT do, each measured slower: a higher NQ to
    make the x block fit (64 ch at 80 px, RPP 2 with NQ 2 -> 4: +21 %; 256 -> 64 ch, NQ 8 -> 16: +26 %; 128 ch at
    40 px: +0.5 % and the next member +1.7 %), a smaller ROWB (+31 .. +39 %, the launch group falls to 12). Layers
    with the fused add keep their knobs (RPP 2 with the add in rider parts stopped on the board)."""
    knobs = dict(knobs or {})
    base = PassLayer(name, npz, n, knobs, part)
    if base.add:
        return knobs
    best = None
    for rowb in range(base.rowb, base.nrow + 1, base.rowb):
        if base.nrow % rowb or (rowb != base.rowb and 2 * rowb * base.opc * base.ipx > PORT_BYTES):
            continue
        for rpp in range(base.rpp + 1, rowb + 1):
            if rowb % rpp or (best and (rpp, -rowb) <= best[0]):
                continue
            try:
                lay = PassLayer(name, npz, n, dict(knobs, ROWB=rowb, RPP=rpp, NQ=base.nq), part)
            except LayerError:
                continue
            if lay.est <= CORE_BYTES and lay.n == base.n:
                best = ((rpp, -rowb), dict(knobs, ROWB=rowb, RPP=rpp, NQ=base.nq))
    return best[1] if best else knobs


class PassLayer:
    """One layer descriptor (or one output-channel part of it) as an instance of aiednn_conv3x3p (ADD 0 | 1)."""
    kernel_file = "conv2d/conv3x3_pass_kernel.cc"
    knames = ("aiednn_conv3x3p", "aiednn_conv3x3p")   # one template: the parameter ADD selects the `res` port
    form = "pass"

    def __init__(self, name, npz, n=20, knobs=None, part=None):
        self.name, self.npz = name, npz
        if not name.isidentifier():
            raise LayerError(f"layer name {name!r} must be a C identifier (it names the layer record)")
        full = np.load(npz)
        self.where = f"layer {name} ({os.path.basename(npz)})"
        if str(full["kind"]) != "conv" or int(full["k"]) != 3 or int(full["s"]) != 1 or int(full["groups"]) != 1:
            raise LayerError(f"{self.where}: not a 3x3 stride-1 conv with groups 1")
        cout, cin = full["weight"].shape[:2]
        if full["weight"].shape[2:] != (3, 3) or cin % 8 or cout % (8 * MESH):
            raise LayerError(f"{self.where}: weight {full['weight'].shape}: Cin must be a multiple of 8, Cout of {8 * MESH}")
        self.parts = parts_of(cout // 8)
        if self.parts > 1 and part is None:
            raise LayerError(f"{self.where}: {cout // 8} output planes run as {self.parts} launches over the output "
                             f"channels (a mesh column takes at most {MAX_OPC}): give \"part\": 0 .. {self.parts - 1}")
        self.part = int(part or 0)
        if not 0 <= self.part < self.parts:
            raise LayerError(f"{self.where}: part {self.part} of {self.parts}")
        d = self.d = part_view(full, self.part, self.parts)
        self.dname = str(full["name"])
        rq = str(d["rq"]) if "rq" in d else "s8_lut"
        if rq not in POLICIES:
            raise LayerError(f"{self.where}: no epilogue policy for rq = {rq!r} (have {', '.join(POLICIES)})")
        self.policy = POLICIES[rq]
        self.cb, self.co, self.add = cin // 8, d["weight"].shape[0] // 8, int(d["add"])
        if "out_chw" not in d:
            raise LayerError(f"{self.where}: the descriptor needs out_chw (the tensor's rows and px)")
        self.vr, self.vw = int(d["out_chw"].shape[1]), int(d["out_chw"].shape[2])
        self._geometry(d)
        self._knobs(dict(knobs or {}), n)
        self.const = dict(self.policy.constants(d, self.add), ZP_OUT=self.zp_out)

    def _geometry(self, d):
        """The run (NR x W cells) on the P8 image, proven by enumeration: the output layout is one-to-one, the
        tensor's cells are the image's interior and every other cell the run writes is a border cell."""
        self.nr = -(-self.vr // MESH) * MESH
        self.tg, self.w = tile_group(self.vw)
        x0 = d["in_p8"]
        self.wpad = x0.shape[2]
        self.pitch, self.ipx = 8 * self.wpad, 8 * self.w
        self.prow = self.nr + 2                       # rows per plane of the image the run works on
        self.opc, self.nrow = self.co // MESH, self.nr // MESH
        if self.opc not in (1, 2, 4):
            raise LayerError(f"{self.where}: {self.co} output planes: a mesh column takes 1, 2 or 4")
        if self.pitch % 64 or self.wpad < self.vw + 2 or self.ipx > self.pitch:
            raise LayerError(f"{self.where}: P8 pitch {self.pitch} B for {self.vw} px: the pitch must be a multiple of "
                             f"64 B, hold px 0 .. W + 1 and the run's {self.w} px")
        for key, planes in (("in_p8", self.cb), ("out_p8", self.co)) + ((("add_p8", self.co),) if self.add else ()):
            s = d[key].shape
            if s[0] != planes or s[1] not in (self.vr + 2, self.prow) or s[2:] != (self.wpad, 8):
                raise LayerError(f"{self.where}: {key} {s} is not a P8 image of {planes} planes, {self.vr + 2} (or "
                                 f"{self.prow}) rows, pitch {self.wpad} px")
        self.zp_out = int(d["out_p8"][0, 0, 0, 0])
        self.plane = self.prow * self.pitch
        img = self.co * self.plane
        interior = np.zeros((self.co, self.prow, self.wpad, 8), bool)
        interior[:, 1:self.vr + 1, 1:self.vw + 1, :] = True
        interior = interior.reshape(-1)
        r, p, i = np.meshgrid(np.arange(self.nr), np.arange(self.co), np.arange(self.ipx), indexing="ij")
        addr = self.pitch + 8 + r * self.pitch + p * self.plane + i
        ok = (r < self.vr) & (i < 8 * self.vw)
        valid = np.zeros(img, bool)
        if addr.max() >= img or np.unique(addr).size != addr.size:
            raise LayerError(f"{self.where}: the run of {self.nr} x {self.w} cells writes past the image or a cell twice")
        valid[addr[ok]] = True
        if not np.array_equal(valid, interior) or interior[addr[~ok]].any():
            raise LayerError(f"{self.where}: the run's masked cells are not border cells of the P8 image")

    def tall(self, img, fill):
        """A P8 image of VR + 2 rows per plane extended to the run's NR + 2 rows of border value."""
        pad = self.prow - img.shape[1]
        return np.pad(img, ((0, 0), (0, pad), (0, 0), (0, 0)), constant_values=fill) if pad else img

    def core_bytes(self, rpp, nq, rowb):
        """Estimate of the core data memory of an instance: port buffers (two slots each) and statics."""
        cbs, nt = self.cb // nq, (self.w + 7) // 8
        b = 2 * cbs * (rpp + 2) * self.pitch + 2 * 9 * cbs * 64 + 2 * rowb * self.opc * self.ipx
        b += rpp * self.opc * nt * 256 if nq > 1 else 0
        if self.add:
            b += 2 * self.opc * (rpp * self.pitch // nq) + self.opc * rpp * self.pitch + ADD_SLACK
        return b

    def _nq_ok(self, nq, rpp):
        if self.cb % nq or 9 * (self.cb // nq) * 64 > PORT_BLOCK:
            return False
        return not self.add or ((rpp * self.pitch) % nq == 0 and (rpp * self.pitch // nq) % 16 == 0)

    def _knobs(self, k, n):
        nrow, opc = self.nrow, self.opc
        bad = sorted(set(k) - set(KNOBS))
        if bad:
            raise LayerError(f"{self.where}: unknown knob(s) {bad} ({', '.join(KNOBS)})")
        self.tg = int(k.get("TG", self.tg))
        self.rowb = int(k.get("ROWB", max(r for r in range(1, nrow + 1)
                                          if nrow % r == 0 and 2 * r * opc * self.ipx <= PORT_BYTES)))
        if nrow % self.rowb:
            raise LayerError(f"{self.where}: ROWB {self.rowb} does not divide the core's {nrow} rows")
        nq_min = min((q for q in range(1, self.cb + 1) if self._nq_ok(q, 1)), default=None)
        if nq_min is None:
            raise LayerError(f"{self.where}: no weight block count fits ({self.cb} input planes)")
        if "RPP" in k or "NQ" in k:
            self.rpp = int(k.get("RPP", self.rowb))
            self.nq = int(k.get("NQ", next((q for q in range(nq_min, self.cb + 1) if self._nq_ok(q, self.rpp)), 0)))
        else:
            pick = next(((self.rowb, q) for q in range(nq_min, 2 * nq_min + 1)
                         if self._nq_ok(q, self.rowb) and self.core_bytes(self.rowb, q, self.rowb) <= CORE_BYTES), None)
            self.rpp, self.nq = pick or (1, nq_min)
        if self.rowb % self.rpp or not self.nq or not self._nq_ok(self.nq, self.rpp):
            raise LayerError(f"{self.where}: RPP {self.rpp} / NQ {self.nq}: RPP must divide ROWB ({self.rowb}), a weight "
                             f"block (9 x CB / NQ x 64 B) be whole and <= 8 KB, an addend segment whole 16-byte steps")
        nt = (self.w + 7) // 8
        tg_ok = {1: self.w == 8 * nt and (nt * 64 + 64 <= self.pitch or self.vw <= self.w - 2),
                 3: self.w in (20, 24), 5: self.w == 8 * nt and nt % 5 == 0 and nt * 64 + 64 <= self.pitch}
        if not tg_ok.get(self.tg, False):
            raise LayerError(f"{self.where}: tile group TG {self.tg} does not take rows of {self.w} px (pitch {self.pitch} B)")
        self.addp = int(k.get("ADDP", 0))
        if self.addp not in (0, 2) or (self.addp == 2 and (not self.add or self.ipx % 128)):
            raise LayerError(f"{self.where}: ADDP {self.addp}: 0, or 2 with the fused add and plane rows of whole 128 B")
        self.ring_x = int(k.get("RING_X", max(r for r in range(1, 8) if (nrow // self.rpp * self.nq) % r == 0)))
        self.cbs = self.cb // self.nq
        self.blkb = 9 * self.cbs * 64
        self.wcf = opc * self.nq * self.blkb
        if self.wcf > WKEEP_BYTES:
            raise LayerError(f"{self.where}: one round of a mesh column's weights is {self.wcf} B; the column's MemTile "
                             f"keeps at most {WKEEP_BYTES} B (more output-channel parts)")
        # The DDR image of the kept weight stream. aiehlc lays a stream by the blocks the kernel's trace shows: a
        # round of several blocks is replayed from the MemTile (DDR and MemTile hold the round once), but a round
        # that is ONE block (opc NQ = 1: yolo26m layers 5 / 7) is the same block loaded nrow / RPP times, and the
        # plan lays that as nrow / RPP copies per column, in DDR and in the MemTile. The buffer the host hands to
        # aiehlc_plan_arrange must hold the copies: a buffer of the tensor's size was overrun by 359 KB.
        self.wcopies = nrow // self.rpp if opc * self.nq == 1 else 1
        if self.wcf * self.wcopies > WKEEP_BYTES:
            raise LayerError(f"{self.where}: a column's round is one weight block, which the plan lays as "
                             f"{self.wcopies} copies ({self.wcf * self.wcopies} B); the column's MemTile keeps at "
                             f"most {WKEEP_BYTES} B (NQ 2 or more rows per pass)")
        self.rseg = self.rpp * self.pitch // self.nq
        self.rrs = self.nr * self.nq // self.rpp
        iters = nrow // self.rowb
        self.n = min(int(n), MAX_BD_ITER // iters, GO_LOCK_MAX if iters == 1 else MAX_BD_ITER)
        self.n_asked = int(n)
        self.est = self.core_bytes(self.rpp, self.nq, self.rowb)

    @property
    def kernel(self):
        return self.knames[0] if self.add else self.knames[1]

    def build_env(self):
        """Build environment of this instance beyond the program's common set. A fused add whose rider has more
        than 8 rounds per core and image: the rider's MemTile takes a launch in parts (compiler switch, default
        off; without it a rider's host may have 24 rounds, and above 8 the cores wait for whole launches)."""
        rounds = self.nrow // self.rpp * self.nq
        return ("AIEHLC_PLAN_RIDE_PARTS=1",) if self.add and rounds > RIDER_ROUNDS else ()

    def targs(self):
        """The template arguments, in the kernel's order, all literals."""
        a = [self.name, self.cb, self.co, self.nr, self.w, self.pitch, self.rowb, self.rpp, self.nq, self.tg, self.ring_x,
             self.add, self.addp, self.vr, self.vw, MESH, self.nr + 2, self.wcf, self.co * self.ipx]
        return a + [self.rrs, self.co * self.rseg, self.plane]

    def callee(self, kernel=None):
        return f"{kernel or self.kernel}<{', '.join(str(t) for t in self.targs())}>"

    def layout_key(self):
        """The buffer layout of the instance (information: the kernel text carries the layout pragmas as
        expressions of the template parameters, so layers of any layout are instances of one copy)."""
        return (self.form, self.cb, self.co, self.nr, self.w, self.pitch, self.plane)

    def layout_pragmas(self):
        """The caller's P8 buffers mapped onto the kernel's logical tensors: the `#pragma aie_layout` lines aiehlc
        emits above this instance from the template's pragmas (the generator checks them against the kernel text)."""
        nr, pitch, plane, base = self.nr, self.pitch, self.plane, self.pitch + 8
        out = [f"#pragma aie_layout(x, 0, {self.cb}:{plane}, {nr + 2}:{pitch}, {pitch}:1)",
               f"#pragma aie_layout(z, {base}, {nr}:{pitch}, {self.co}:{plane}, {self.ipx}:1)"]
        if self.add:
            out.append(f"#pragma aie_layout(res, {base}, {self.rrs}:{self.rseg}, {self.co}:{plane}, {self.rseg}:1)")
        return out

    def w_ddr_bytes(self):
        """Bytes of the weight stream in the plan's DDR order (what aiehlc_plan_arrange(1, ..) writes): the tensor
        [MESH][WCF], times the copies of a one-block round (see wcopies)."""
        return MESH * self.wcf * self.wcopies

    def test_row(self, arrange):
        """The c3t_layer initializer of example/aiednn/conv3x3_band_test.h (run geometry, image rows per plane)."""
        n = self.name
        return (f'{{"{n}", {self.cb}, {self.co}, {self.nr}, {self.w}, {self.pitch}, {self.n}, {self.add}, '
                f'{self.w_ddr_bytes()}L, {n}_w, {n}_xs, {n}_refs, {n + "_as" if self.add else "NULL"}, {arrange}, {self.prow}}}')

    def weight_stream(self):
        """[MESH][WCF]: per mesh column one round of blocks [h][p], each [tap][cbl][k][n]."""
        blk = band.pack_weights(self.d["weight"]).reshape(self.co, 9, self.nq, self.cbs, 64)
        blk = np.ascontiguousarray(blk.transpose(0, 2, 1, 3, 4)).reshape(MESH, self.opc, self.nq, self.blkb)
        return np.ascontiguousarray(blk.transpose(0, 2, 1, 3)).reshape(MESH, self.wcf)

    def param_records(self):
        """[MESH][psz]: per mesh column the int32 bias of its channels, then the policy's part."""
        bias = self.policy.bias(self.d)
        par = np.zeros((MESH, self.policy.psz(self.opc)), np.int8)
        for pm in range(MESH):
            ch = np.arange(pm * self.opc * 8, (pm + 1) * self.opc * 8)
            par[pm] = self.policy.record(self.d, ch, self.opc)
            par[pm, 0:4 * len(ch)] = bias[ch].astype("<i4").view(np.int8)
        return par

    def formula(self, x_p8, a_p8):
        """The layer's integer formula on one P8 image: the stored int8 interior [Cout][VR * VW] of the tensor."""
        acc = band.conv_acc(x_p8, self.d["weight"], self.vr, self.vw) + self.policy.bias(self.d)[:, None]
        addend = None if a_p8 is None else band._interior(a_p8, self.vr, self.vw)
        return self.policy.epilogue(self.d, acc, addend)

    def images(self, rot_step=None):
        """(xs, refs, addends): N images of the run's geometry = the sample with its interior rows rotated by
        rot_step * i, the expected outputs, the addends rotated alike. The formula is checked against out_p8."""
        d, nr, w = self.d, self.vr, self.vw
        if rot_step is None:
            rot_step = 3 if nr % 7 == 0 else 7        # the step must move the rows
        x0, ref0 = d["in_p8"], d["out_p8"]
        a0 = d["add_p8"] if self.add else None
        bad = int((self.formula(x0, a0) != band._interior(ref0, nr, w)).sum())
        if bad:
            raise LayerError(f"{self.where}: the {self.policy.name} formula differs from out_p8 in {bad} values")
        zin, zout = int(x0[0, 0, 0, 0]), self.zp_out
        xs, refs, adds = [], [], []
        for i in range(self.n):
            idx = (np.arange(nr) + rot_step * i) % nr
            xi = x0.copy()
            xi[:, 1:nr + 1, 1:w + 1, :] = x0[:, 1 + idx, 1:w + 1, :]
            ai = None
            if self.add:
                ai = a0.copy()
                ai[:, 1:nr + 1, 1:w + 1, :] = a0[:, 1 + idx, 1:w + 1, :]
                adds.append(self.tall(ai, int(a0[0, 0, 0, 0])))
            ri = ref0.copy()
            ri[:, 1:nr + 1, 1:w + 1, :] = self.formula(xi, ai).reshape(self.co, 8, nr, w).transpose(0, 2, 3, 1)
            xs.append(self.tall(xi, zin))
            refs.append(self.tall(ri, zout))
        return np.stack(xs), np.stack(refs), (np.stack(adds) if self.add else None)

    def layer_header(self):
        """`<name>_layer.h`: the parameter records and the layer record struct (kernel prologue)."""
        n, guard = self.name, self.name.upper() + "_LAYER_H"
        consts = "".join(f"    static constexpr int {k} = {v};\n" for k, v in self.const.items())
        part = f", part {self.part} of {self.parts}" if self.parts > 1 else ""
        return (f"/* generated by aiednn.conv3x3_pass from {os.path.basename(self.npz)} ({self.dname}{part}) -- do not edit */\n"
                f"#ifndef {guard}\n#define {guard}\n#include <stdint.h>\n"
                + c_array(f"{n}_p", "int8_t", self.param_records())
                + f"/* the layer record: template argument L of {self.kernel} */\nstruct {n} {{\n{consts}"
                f"    static const int8_t *params() {{ return {n}_p; }}\n"
                f"#if defined(__chess__) || defined(AIE_API_X86EMU_H)\n"
                f"    typedef {self.policy.cxx}<{n}> epilogue;\n#endif\n}};\n#endif\n")

    def data_header(self, rot_step=None):
        """`<name>_data.h`: the weight stream, N images, goldens and addends of the host test."""
        xs, refs, adds = self.images(rot_step)
        n = self.name
        text = (f"/* generated by aiednn.conv3x3_pass from {os.path.basename(self.npz)} -- do not edit */\n"
                "#include <stdint.h>\n" + c_array(f"{n}_w", "int8_t", self.weight_stream())
                + c_array(f"{n}_xs", "int8_t", xs) + c_array(f"{n}_refs", "int8_t", refs))
        return text + (c_array(f"{n}_as", "int8_t", adds) if self.add else "")

    def describe(self):
        mask = f", valid {self.vr} x {self.vw}" if (self.vr, self.vw) != (self.nr, self.w) else ""
        part = f" part {self.part}/{self.parts}" if self.parts > 1 else ""
        return (f"{self.cb * 8} -> {self.co * 8} ch{part}, run {self.nr} x {self.w} px{mask}, {self.policy.name}"
                f"{' + add' if self.add else ''}, pass form RPP {self.rpp} NQ {self.nq} TG {self.tg} ROWB {self.rowb} "
                f"(~{self.est} B of core memory)")
