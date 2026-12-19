###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Layer descriptor -> instance of the aiednn conv1x1 template kernel (conv2d/conv1x1_kernel.cc).

The descriptor is the `.npz` of conv3x3_band.py (same schema, same epilogue policies) with a 1x1 stride-1 weight
`[Cout][Cin][1][1]` and no fused add. This module derives the instance:

    Conv1x1Layer(name, npz, n, knobs)
        output planes   CO = Cout / 8 rounded up to whole planes and to a count the mesh columns' plane windows tile
                        (a 4-channel head runs as 4 planes, an 80-channel head as 12): the planes past the layer's
                        own have zero weights and zero bias; their value is computed with the formula, not assumed
        knobs           ROWB (output rows per block), NQ (channel parts per row), XRING (0: input broadcast from the
                        shim; N: through a MemTile ring), WSHARE (1: one held weight stream per mesh column;
                        0: one kept stream per core, MemTile ring RING_W), CO (padded output planes), HALO (1: the
                        build sizes the input buffers by the block, AIEHLC_HALO_INPUT_WINDOW), LUTB (1: the
                        activation table's two arrays in two memory banks of the core, policy ep_s8_lutb -- same
                        bytes, a faster table pass; a program option, not a rule: default 0): rules below,
                        overridden by the descriptor's `knobs` (a measured form of a layer is data, not a rule)
    weight_stream()     [MESH][CB WP 64]: per mesh column its window planes, each [cb][k][n] (mmul operand order)
    param_records(), images(), layer_header(), data_header(): as the 3x3 forms

Rules (each from the measured yolo26m entries; a layer whose measured form differs carries knobs):
    ROWB   the largest divisor of the core's rows whose double-buffered output block fits OUT_BYTES
    NQ     1 (the row's input planes as one block) while that block fits X_BLOCK, else the smallest divisor of CB
    XRING  0;  WSHARE 1;  HALO 0
"""
from __future__ import annotations

import os

import numpy as np

from . import conv3x3_band as band
from .conv3x3_band import LayerError, MESH, POLICIES, c_array

OUT_BYTES = 25600     # two slots of an output block (ROWB x WP x 8 W bytes): measured entries up to 2 x 12800
X_BLOCK = 20480       # an input block (CB / NQ planes of one row): the largest measured (yolo 2: 16 planes x 1280 B)
KNOBS = ("ROWB", "NQ", "XRING", "WSHARE", "RING_W", "CO", "HALO", "LUTB")
LUT_BANK_ADDR = 0x7F400   # knob LUTB: the table's second array, in memory bank 3 (the free 1 KB under the klog area)
CH_KEYS = ("bias_B", "mult_M", "bias_q", "mult_q31", "shift_q31", "bias")   # per output channel


def windows(co, mesh=MESH):
    """The plane windows of the mesh columns (the kernel's arithmetic): (WP, wstep) or None when they do not tile."""
    opc = -(-co // mesh)
    gs = min(4, opc)
    wp = -(-opc // gs) * gs
    if wp > co or (co - wp) % (mesh - 1) or (co - wp) // (mesh - 1) > wp:
        return None
    return wp, (co - wp) // (mesh - 1)


def padded_planes(co_real):
    """The smallest plane count >= co_real whose windows tile."""
    co = max(co_real, MESH)
    while windows(co) is None:
        co += 1
    return co


class Conv1x1Layer:
    """One layer descriptor as an instance of aiednn_conv1x1."""
    kernel_file = "conv2d/conv1x1_kernel.cc"
    kernel = "aiednn_conv1x1"
    form = "1x1"
    add = 0

    def __init__(self, name, npz, n=20, knobs=None):
        self.name, self.npz = name, npz
        if not name.isidentifier():
            raise LayerError(f"layer name {name!r} must be a C identifier (it names the layer record)")
        full = np.load(npz)
        self.where = f"layer {name} ({os.path.basename(npz)})"
        if str(full["kind"]) != "conv" or int(full["k"]) != 1 or int(full["s"]) != 1 or int(full["groups"]) != 1:
            raise LayerError(f"{self.where}: not a 1x1 stride-1 conv with groups 1")
        if int(full["add"]):
            raise LayerError(f"{self.where}: a fused residual add is not a form of the 1x1 template")
        cout, cin = full["weight"].shape[:2]
        if cin % 8:
            raise LayerError(f"{self.where}: weight {full['weight'].shape}: Cin must be a multiple of 8")
        rq = str(full["rq"]) if "rq" in full.files else "s8_lut"
        if rq not in POLICIES:
            raise LayerError(f"{self.where}: no epilogue policy for rq = {rq!r} (have {', '.join(POLICIES)})")
        self.policy, self.dname = POLICIES[rq], str(full["name"])
        k = dict(knobs or {})
        bad = sorted(set(k) - set(KNOBS))
        if bad:
            raise LayerError(f"{self.where}: unknown knob(s) {bad} ({', '.join(KNOBS)})")
        self.cout, self.cb, self.co_real = cout, cin // 8, -(-cout // 8)
        self.co = int(k.get("CO", padded_planes(self.co_real)))
        if self.co < self.co_real or windows(self.co) is None:
            raise LayerError(f"{self.where}: {self.co} output planes for {cout} channels: the plane windows of the "
                             f"{MESH} mesh columns do not tile them")
        self.wp, self.wstep = windows(self.co)
        self._geometry(full)
        self.d = self._padded(full)
        self._knobs(k, n)
        self.const = self.policy.constants(self.d, 0)
        if self.lutb and (self.policy.cxx != "aiednn::micro::ep_s8_lut" or not int(self.const.get("ACT", 0))):
            raise LayerError(f"{self.where}: LUTB (the table in two memory banks) needs a layer with an activation table "
                             f"(policy s8_lut, ACT 1)")

    def _geometry(self, d):
        x0, ref0 = d["in_p8"], d["out_p8"]
        if "out_chw" not in d.files:
            raise LayerError(f"{self.where}: the descriptor needs out_chw (the tensor's rows and px)")
        self.nr, self.w = int(d["out_chw"].shape[1]), int(d["out_chw"].shape[2])
        self.wpad = x0.shape[2]
        self.ipx, self.pitch = 8 * self.w, 8 * self.wpad
        self.plane, self.nrow = (self.nr + 2) * self.pitch, self.nr // MESH
        if self.nr % MESH or self.w < 8 or self.ipx % 32:
            raise LayerError(f"{self.where}: {self.nr} x {self.w} px: the rows must split over {MESH} mesh rows, a row "
                             f"be at least one 8-px tile and whole 32-byte steps")
        if x0.shape != (self.cb, self.nr + 2, self.wpad, 8) or ref0.shape != (self.co_real, self.nr + 2, self.wpad, 8) \
                or self.wpad < self.w + 2:
            raise LayerError(f"{self.where}: in_p8 {x0.shape} / out_p8 {ref0.shape} are not P8 images of "
                             f"{self.nr} x {self.w} px with {self.cb} / {self.co_real} planes of {self.nr + 2} rows")
        self.zp_out = int(ref0[0, 0, 0, 0])

    def _padded(self, full):
        """The descriptor with its per-channel arrays extended to CO planes: zero weights and bias, the requantize
        constants of the last real channel (valid; a pad plane's value is one constant, computed by the formula)."""
        d = {n: full[n] for n in full.files}
        pad = self.co * 8 - self.cout
        w = np.asarray(full["weight"]).reshape(self.cout, self.cb * 8)
        d["weight"] = np.concatenate([w, np.zeros((pad, self.cb * 8), w.dtype)])
        for key in CH_KEYS:
            if key in d:
                d[key] = np.pad(d[key], (0, pad), mode="constant" if key.startswith("bias") else "edge")
        return d

    def _knobs(self, k, n):
        nrow = self.nrow
        self.rowb = int(k.get("ROWB", max(r for r in range(1, nrow + 1)
                                          if nrow % r == 0 and (r == 1 or 2 * r * self.wp * self.ipx <= OUT_BYTES))))
        if nrow % self.rowb:
            raise LayerError(f"{self.where}: ROWB {self.rowb} does not divide the core's {nrow} rows")
        self.nq = int(k.get("NQ", next(q for q in range(1, self.cb + 1)
                                       if self.cb % q == 0 and (q == self.cb or self.cb // q * self.ipx <= X_BLOCK))))
        if self.nq < 1 or self.cb % self.nq:
            raise LayerError(f"{self.where}: NQ {self.nq} does not divide the {self.cb} input planes")
        self.xring, self.wshare, self.ring_w = int(k.get("XRING", 0)), int(k.get("WSHARE", 1)), int(k.get("RING_W", 1))
        if self.xring < 0 or self.wshare not in (0, 1) or self.ring_w < 1:
            raise LayerError(f"{self.where}: XRING {self.xring} >= 0, WSHARE {self.wshare} in (0, 1), RING_W {self.ring_w} >= 1")
        self.halo, self.lutb = int(k.get("HALO", 0)), int(k.get("LUTB", 0))
        self.wblk = self.cb * self.wp * 64
        self.n = self.n_asked = int(n)
        self.est = (2 * (self.cb // self.nq) * self.ipx + self.wblk + 2 * self.rowb * self.wp * self.ipx
                    + (self.wp * ((self.w + 7) // 8) * 256 if self.nq > 1 else 0))

    def targs(self):
        """The template arguments, in the kernel's order, all literals."""
        return [self.name, self.cb, self.co, self.nr, self.w, self.pitch, self.rowb, self.nq, self.xring, self.wshare,
                self.ring_w, MESH, self.wp, self.cb * self.ipx, self.wblk, self.co * self.ipx, self.plane]

    def callee(self, kernel=None):
        return f"{kernel or self.kernel}<{', '.join(str(t) for t in self.targs())}>"

    def build_env(self):
        """Build environment of this instance beyond the program's common set. HALO 1: block-sized input buffers
        (a measured entry's switch: yolo 35 / 36 link with it)."""
        return ("AIEHLC_HALO_INPUT_WINDOW=1",) if self.halo else ()

    def layout_key(self):
        return (self.form, self.cb, self.co, self.nr, self.w, self.pitch)

    def layout_pragmas(self):
        """The caller's P8 buffers mapped onto the kernel's logical tensors (what aiehlc emits above this instance)."""
        base = self.pitch + 8
        return [f"#pragma aie_layout(x, {base}, {self.nr}:{self.pitch}, {self.cb}:{self.plane}, {self.ipx}:1)",
                f"#pragma aie_layout(z, {base}, {self.nr}:{self.pitch}, {self.co}:{self.plane}, {self.ipx}:1)"]

    def test_row(self, arrange):
        """The c3t_layer initializer of example/aiednn/conv3x3_band_test.h."""
        n = self.name
        return (f'{{"{n}", {self.cb}, {self.co}, {self.nr}, {self.w}, {self.pitch}, {self.n}, 0, '
                f'{MESH * self.wblk}L, {n}_w, {n}_xs, {n}_refs, NULL, {arrange}}}')   # wblk: w bytes per mesh column

    def describe(self):
        pad = f" ({self.co_real} real)" if self.co != self.co_real or self.cout % 8 else ""
        return (f"{self.cb * 8} -> {self.co * 8} ch{pad}, {self.nr} x {self.w} px, {self.policy.name}, 1x1 form "
                f"ROWB {self.rowb} NQ {self.nq} XRING {self.xring} WSHARE {self.wshare}{' LUTB' if self.lutb else ''} "
                f"(~{self.est} B of core memory)")

    def weight_stream(self):
        """[MESH][WBLK]: per mesh column its window planes, each [cb][k][n] = W[plane 8 + n][cb 8 + k]."""
        wq = self.d["weight"].astype(np.int8).reshape(self.co, 8, self.cb, 8)
        wpk = np.ascontiguousarray(wq.transpose(0, 2, 3, 1))
        return np.stack([wpk[self.wstep * pm:self.wstep * pm + self.wp].reshape(-1) for pm in range(MESH)])

    def param_records(self):
        """[MESH][psz(WP)]: per mesh column the int32 bias of its window's channels, then the policy's part."""
        bias = self.policy.bias(self.d)
        par = np.zeros((MESH, self.policy.psz(self.wp)), np.int8)
        for pm in range(MESH):
            ch = np.arange(self.wstep * pm * 8, (self.wstep * pm + self.wp) * 8)
            par[pm] = self.policy.record(self.d, ch, self.wp)
            par[pm, 0:4 * len(ch)] = bias[ch].astype("<i4").view(np.int8)
        return par

    def formula(self, x_p8):
        """The layer's integer formula on one P8 image: the stored int8 interior [CO 8][NR * W] (pad planes included)."""
        acc = self.d["weight"].astype(np.int64) @ band._interior(x_p8, self.nr, self.w)
        return self.policy.epilogue(self.d, acc + self.policy.bias(self.d)[:, None], None)

    def _image(self, x_p8, ref0):
        """The expected P8 output image [CO][NR + 2][WPAD][8] of one input (borders of ref0; pad planes: zero-point
        border, the formula's constant inside)."""
        nr, w = self.nr, self.w
        ri = np.full((self.co, nr + 2, self.wpad, 8), self.zp_out, np.int8)
        ri[:self.co_real] = ref0
        ri[:, 1:nr + 1, 1:w + 1, :] = self.formula(x_p8).reshape(self.co, 8, nr, w).transpose(0, 2, 3, 1)
        return ri

    def images(self, rot_step=7):
        """(xs, refs, None): N P8 images = the sample with its interior rows rotated by rot_step * i and the expected
        outputs. The formula is checked against out_p8 (the layer's own channels) first."""
        d, nr, w = self.d, self.nr, self.w
        x0, ref0 = d["in_p8"], d["out_p8"]
        got = self.formula(x0)
        real = 8 * self.co_real   # the layer's own planes, the dead channels of a partial last plane included
        bad = int((got[:real] != band._interior(ref0, nr, w)).sum())
        if bad:
            raise LayerError(f"{self.where}: the {self.policy.name} formula differs from out_p8 in {bad} values")
        tail = got[real:]
        if tail.size and np.any(tail != tail[:, :1]):
            raise LayerError(f"{self.where}: a zero-weight pad channel does not give one constant")
        xs, refs = [], []
        for i in range(self.n):
            idx = (np.arange(nr) + rot_step * i) % nr
            xi = x0.copy()
            xi[:, 1:nr + 1, 1:w + 1, :] = x0[:, 1 + idx, 1:w + 1, :]
            xs.append(xi)
            refs.append(self._image(xi, ref0))
        return np.stack(xs), np.stack(refs), None

    def layer_header(self):
        """`<name>_layer.h`: the parameter records and the layer record struct (kernel prologue)."""
        n, guard = self.name, self.name.upper() + "_LAYER_H"
        consts = "".join(f"    static constexpr int {k} = {v};\n" for k, v in self.const.items())
        # knob LUTB: the table's second array at a fixed address of another memory bank (kernel side only), and the
        # table-bank policy (conv_epilogue.h ep_s8_lutb)
        bank = (f"#if defined(__chess__)\nstatic int16_t chess_storage(DMb : 0x{LUT_BANK_ADDR:X}) {n}_lutcd[512];\n#endif\n"
                if self.lutb else "")
        bank_fn = (f"#if defined(__chess__)\n    static int16_t *lut_bank() {{ return {n}_lutcd; }}\n#endif\n"
                   if self.lutb else "")
        return (f"/* generated by aiednn.conv1x1 from {os.path.basename(self.npz)} ({self.dname}) -- do not edit */\n"
                f"#ifndef {guard}\n#define {guard}\n#include <stdint.h>\n"
                + c_array(f"{n}_p", "int8_t", self.param_records()) + bank
                + f"/* the layer record: template argument L of {self.kernel} */\nstruct {n} {{\n{consts}"
                f"    static const int8_t *params() {{ return {n}_p; }}\n{bank_fn}"
                f"#if defined(__chess__) || defined(AIE_API_X86EMU_H)\n"
                f"    typedef {self.policy.cxx}{'b' if self.lutb else ''}<{n}> epilogue;\n#endif\n}};\n#endif\n")

    def data_header(self, rot_step=7):
        """`<name>_data.h`: the weight stream, N images and goldens of the host test."""
        xs, refs, _ = self.images(rot_step)
        n = self.name
        return (f"/* generated by aiednn.conv1x1 from {os.path.basename(self.npz)} -- do not edit */\n"
                "#include <stdint.h>\n" + c_array(f"{n}_w", "int8_t", self.weight_stream())
                + c_array(f"{n}_xs", "int8_t", xs) + c_array(f"{n}_refs", "int8_t", refs))


WKEEP_BYTES = band.WKEEP_BYTES
X_CHUNK = 6144        # an x chunk of the wide form: XP = X_CHUNK / PITCH planes of one pitch row (the family's XCAP)
WIDE_CORE = 57344     # port slots + pattern arrays of a wide instance (yolo 30: 55.2 KB links; 34 at ROWB 5: 66.6 KB)
WIDE_KNOBS = ("ROWB", "XP", "XD", "WD", "WONCE", "WKEEP", "RING_X", "RING_W", "LUTB", "XINT", "XREL")


class Conv1x1WideLayer(Conv1x1Layer):
    """One layer descriptor as an instance of aiednn_conv1x1w (the weights stream per output plane).

    Knobs (rules from the measured yolo26m entries): XP (X_CHUNK / PITCH planes, lowered to a divisor of CB), XD 3
    (2 when a row is one chunk), WD 4, WONCE 0, WKEEP (the column's stream fits the MemTile), RING_X / RING_W 1,
    ROWB (the largest divisor of the core's rows whose core memory estimate fits WIDE_CORE), XINT 0 (1: an x block
    holds the interior bytes of a plane row only, template argument XB = 8 W), XREL 0 (1: the row's input is
    released before its activation pass) -- the last two are the one-launch family inst_wv's whole-row forms."""
    kernel_file = "conv2d/conv1x1_wide_kernel.cc"
    kernel = "aiednn_conv1x1w"
    form = "1x1w"

    def __init__(self, name, npz, n=20, knobs=None):
        k = dict(knobs or {})
        bad = sorted(set(k) - set(WIDE_KNOBS))
        if bad:
            raise LayerError(f"layer {name}: unknown knob(s) {bad} ({', '.join(WIDE_KNOBS)})")
        self._wide = k
        super().__init__(name, npz, n, {"ROWB": k["ROWB"]} if "ROWB" in k else None)

    def _knobs(self, k, n):
        w, nrow = self._wide, self.nrow
        if self.co != self.co_real or self.cout % 8 or self.co % MESH:
            raise LayerError(f"{self.where}: the wide form needs Cout a multiple of {8 * MESH} (no pad planes)")
        self.xint, self.xrel = int(w.get("XINT", 0)), int(w.get("XREL", 0))
        self.xb = self.ipx if self.xint else self.pitch
        if self.xb % 64 or 64 * ((self.w + 7) // 8) > self.xb:
            raise LayerError(f"{self.where}: the wide form reads whole 64-byte tiles of a plane row of {self.xb} B"
                             f"{' (XINT: W must be a multiple of 8)' if self.xint else ''}")
        self.opc = self.co // MESH
        xp0 = max(1, X_CHUNK // self.pitch)
        self.xp = int(w.get("XP", max(p for p in range(1, self.cb + 1) if self.cb % p == 0 and p <= xp0)))
        if self.xp < 1 or self.cb % self.xp:
            raise LayerError(f"{self.where}: XP {self.xp} does not divide the {self.cb} input planes")
        self.wonce = int(w.get("WONCE", 0))
        self.wcf = (1 if self.wonce else nrow) * self.opc * self.cb * 64
        self.wkeep = int(w.get("WKEEP", self.wcf <= WKEEP_BYTES))
        if self.wkeep and self.wcf > WKEEP_BYTES or (self.wonce and not self.wkeep):
            raise LayerError(f"{self.where}: a kept weight stream is at most {WKEEP_BYTES} B per column ({self.wcf}); "
                             f"WONCE needs WKEEP")
        self.xd = int(w.get("XD", 2 if self.cb == self.xp else 3))
        self.wd = int(w.get("WD", 4))
        self.ring_x, self.ring_w = int(w.get("RING_X", 1)), int(w.get("RING_W", 1))
        core = lambda r: (self.xd * self.xp * self.xb + self.wd * self.cb * 64 + 2 * r * self.opc * self.ipx  # noqa: E731
                          + self.opc * 384)
        self.rowb = int(k.get("ROWB", max(r for r in range(1, nrow + 1)
                                          if nrow % r == 0 and (r == 1 or core(r) <= WIDE_CORE))))
        if nrow % self.rowb:
            raise LayerError(f"{self.where}: ROWB {self.rowb} does not divide the core's {nrow} rows")
        self.trem = ((self.w + 7) // 8) % 3
        self.halo, self.wblk, self.lutb = 0, self.wcf, int(w.get("LUTB", 0))
        self.n = self.n_asked = int(n)
        self.est = core(self.rowb)

    def targs(self):
        return [self.name, self.cb, self.co, self.nr, self.w, self.pitch, self.rowb, self.xp, self.xd, self.wd,
                self.wonce, self.wkeep, self.ring_x, self.ring_w, self.trem, MESH, self.cb * self.xb, self.wcf,
                self.co * self.ipx, self.plane, self.xb, self.xrel]

    def layout_pragmas(self):
        base = self.pitch + 8
        return [f"#pragma aie_layout(x, {base}, {self.nr}:{self.pitch}, {self.cb}:{self.plane}, {self.xb}:1)",
                f"#pragma aie_layout(z, {base}, {self.nr}:{self.pitch}, {self.co}:{self.plane}, {self.ipx}:1)"]

    def describe(self):
        return (f"{self.cb * 8} -> {self.co * 8} ch, {self.nr} x {self.w} px, {self.policy.name}, wide 1x1 form "
                f"ROWB {self.rowb} XP {self.xp} XD {self.xd} WD {self.wd} WONCE {self.wonce} WKEEP {self.wkeep}"
                f"{' LUTB' if self.lutb else ''}{' XINT' if self.xint else ''}{' XREL' if self.xrel else ''} "
                f"(~{self.est} B of core memory)")

    def weight_stream(self):
        """[MESH][WCF]: per mesh column, per round (row or the one round), per plane: [cb][k][n]."""
        wq = self.d["weight"].astype(np.int8).reshape(self.co, 8, self.cb, 8)
        wpk = np.ascontiguousarray(wq.transpose(0, 2, 3, 1)).reshape(MESH, self.opc * self.cb * 64)
        return np.tile(wpk, (1, 1 if self.wonce else self.nrow))

    def param_records(self):
        bias = self.policy.bias(self.d)
        par = np.zeros((MESH, self.policy.psz(self.opc)), np.int8)
        for pm in range(MESH):
            ch = np.arange(self.opc * pm * 8, (self.opc * pm + self.opc) * 8)
            par[pm] = self.policy.record(self.d, ch, self.opc)
            par[pm, 0:4 * len(ch)] = bias[ch].astype("<i4").view(np.int8)
        return par
