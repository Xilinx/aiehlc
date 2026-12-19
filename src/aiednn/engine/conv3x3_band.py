###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Layer descriptor -> instance of the aiednn conv3x3 band template kernels (conv2d/conv3x3_band_kernel.cc).

A layer descriptor is a `.npz` (the schema the generated yolo26m and ResNet-18 flows already write per layer):

    weight   int8  [Cout][Cin][3][3]          k = 3, s = 1, Cin / Cout multiples of 8 (Cout of 32)
    add      0 | 1                            fused residual add (the addend has the output's geometry)
    in_p8    int8  [Cin / 8][H + 2][WPAD][8]  one sample input in the P8 layout (zero-point border, px 0 .. W + 1)
    out_p8   int8  [Cout / 8][H + 2][WPAD][8] the model's expected output of that input (the golden)
    add_p8   int8  as out_p8                  the sample addend (add = 1)
    rq       the arithmetic (absent = "s8_lut"):
      "s8_lut"      bias_B int32, mult_M int16, shift_S, shift_S1, silu_lut int8[256], has_act,
                    add_Av, add_Aa, add_C, add_SH                          (the yolo engine)
      "q31"         bias_q int32, mult_q31 int32, shift_q31 int32, c0, cmb int64[8]   (TVM / QNN)
      "shift_relu"  bias int32, shift, relu                                (power-of-two scale)

What a model supplies is that file per layer. Everything else is derived here:

    Layer(desc)            geometry, legality, the template arguments (ROWB, NQ, RING_X, port shapes), the launch
                           group size, the kernel name and the launch callee
    weight_stream()        the w tensor of the kernel ([MESH][WCF], mmul operand order, one copy per output row)
    param_records()        the [MESH][psz] column records in the epilogue policy's layout
    images()               N test images (the sample with its interior rows rotated), addends and goldens,
                           recomputed with the policy's integer formula and checked against out_p8 first
    layer_header() / data_header()   the generated `<name>_layer.h` (kernel side) and `<name>_data.h` (host test)

Policies (src/aiednn/engine/micro/conv_epilogue.h): POLICIES maps the rq kind to a Policy (record layout, constants of
the layer record, numpy formula). A model with another arithmetic adds one Policy here and one struct there.
"""
from __future__ import annotations

import os
import re

import numpy as np

MESH = 4
PORT_BYTES = 16384      # the double-buffered output block must fit this (2 x ROWB x OPC x IPX)
WKEEP_BYTES = 491520    # a column's weight stream is kept in its MemTile up to 480 KB
MAX_BD_ITER = 64        # launch group size x output blocks per core and image
GO_LOCK_MAX = 60        # an unchunked group (one output block per core and image) hands all go's over in one lock write
Q31_REC = 144           # AIEDNN_Q31_REC of requant_q31.h


class LayerError(ValueError):
    """The layer cannot be an instance of the conv3x3 band kernels; the message says why."""


def rsr(t, s):
    """Round half up arithmetic shift (t + 2^(s-1)) >> s."""
    return (t + (np.int64(1) << (s - 1))) >> s if s > 0 else t


def instance_pragmas(text, kernel, args):
    """The `#pragma aie_layout` lines of one instance of template kernel `kernel` in `text`, as aiehlc's
    kernel_template.cpp emits them above the instance: for each port of the instance the last pragma above the
    template, the template parameters replaced by `args` (all of them, in order) and every number folded."""
    plain = re.sub(r"//[^\n]*", "", text)
    k = re.search(r"\btemplate\s*<([^{;]*?)>\s*__global__\s+void\s+%s\s*\(" % re.escape(kernel), plain)
    if not k:
        raise LayerError(f"template kernel {kernel} not found in the kernel text")
    params = [p.split("=")[0].split()[-1] for p in k.group(1).split(",")]
    if len(params) != len(args):
        raise LayerError(f"{kernel}: {len(args)} arguments for {len(params)} template parameters")
    env = {p: a for p, a in zip(params, args) if isinstance(a, int)}

    def fold(expr):
        return int(eval(expr.replace("/", "//"), {"__builtins__": {}}, env))  # integer expressions of the parameters

    sig, live, stack = [], True, []
    for line in plain[k.end():plain.index("{", k.end())].split("\n"):   # the port list of THIS instance
        t = line.strip()
        if t.startswith("#if"):
            stack.append(live)
            live = live and bool(fold(t[3:]))
        elif t.startswith("#endif"):
            live = stack.pop()
        elif live:
            sig.append(line)
    ports = set(re.findall(r">\s*(\w+)\s*[,)]", "\n".join(sig)))
    last = {}
    for g in re.finditer(r"^#pragma aie_layout\((\w+),([^\n]*)\)\s*$", plain[:k.start()], re.M):
        last[g.group(1)] = (g.start(), g.group(2))
    out = []
    for port, (_, rest) in sorted(last.items(), key=lambda kv: kv[1][0]):
        if port not in ports:
            continue
        fields = [f.strip() for f in rest.split(",")]
        dims = ", ".join("%d:%d" % tuple(fold(h) for h in f.split(":")) for f in fields[1:])
        out.append(f"#pragma aie_layout({port}, {fold(fields[0])}, {dims})")
    return out


def c_array(name, ctype, arr):
    flat = np.asarray(arr).ravel()
    body = ["    " + ", ".join(str(int(v)) for v in flat[i:i + 24]) + "," for i in range(0, flat.size, 24)]
    return f"alignas(64) static const {ctype} {name}[{flat.size}] = {{\n" + "\n".join(body) + "\n};\n"


def pack_weights(w):
    """[Cout][Cin][3][3] -> [Cout / 8][9 * Cin / 8 * 64]: per output plane [tap][cb][k][n] (mmul B operand order)."""
    cout, cin = w.shape[0], w.shape[1]
    ob, cb = cout // 8, cin // 8
    wr = np.asarray(w, np.int8).reshape(ob, 8, cb, 8, 3, 3)     # [ob][n][cb][k][dy][dx]
    return np.ascontiguousarray(wr.transpose(0, 4, 5, 2, 3, 1).reshape(ob, 9 * cb * 64)).astype(np.int8)


def _interior(p8, nr, w):
    """A P8 image [planes][nr + 2][wpad][8] -> its interior as [planes * 8][nr * w] int64."""
    return p8[:, 1:nr + 1, 1:w + 1, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(p8.shape[0] * 8, nr * w)


def conv_acc(x_p8, weight, nr, w):
    """The int64 accumulator [Cout][nr * w] of the 3x3 conv over one P8 image (borders included, no bias)."""
    ci = x_p8.shape[0] * 8
    xc = x_p8[:, :nr + 2, :w + 2, :].astype(np.int64).transpose(0, 3, 1, 2).reshape(ci, nr + 2, w + 2)
    acc = np.zeros((weight.shape[0], nr * w), np.int64)
    for dy in range(3):
        for dx in range(3):
            acc += weight[:, :, dy, dx].astype(np.int64) @ xc[:, dy:dy + nr, dx:dx + w].reshape(ci, nr * w)
    return acc


class PolicyS8Lut:
    """ep_s8_lut: the yolo engine's two-stage requantize, SiLU table, one-rounding add."""
    name, cxx = "s8_lut", "aiednn::micro::ep_s8_lut"

    @staticmethod
    def psz(opc):
        return (opc * 48 + 256 + 63) // 64 * 64

    @staticmethod
    def bias(d):
        return d["bias_B"].astype(np.int64)

    @staticmethod
    def constants(d, add):
        c = {"S": int(d["shift_S"]), "S1": int(d["shift_S1"]), "ACT": int(d["has_act"])}
        names = ("add_Av", "add_Aa", "add_C", "add_SH")
        c.update({n.upper(): int(d[n]) if add else 0 for n in names})
        if not (1 <= c["S1"] <= 31 and 1 <= c["S"] - c["S1"] <= 31):
            raise LayerError(f"s8_lut: shifts S={c['S']} S1={c['S1']} outside 1 <= S1 <= 31, 1 <= S - S1 <= 31")
        return c

    @staticmethod
    def record(d, ch, opc):
        rec = np.zeros(PolicyS8Lut.psz(opc), np.int8)
        rec[32 * opc:48 * opc] = d["mult_M"].astype(np.int64)[ch].astype("<i2").view(np.int8)
        if int(d["has_act"]):
            rec[48 * opc:48 * opc + 256] = d["silu_lut"].astype(np.int8)
        return rec

    @staticmethod
    def epilogue(d, a, addend):
        s, s1 = int(d["shift_S"]), int(d["shift_S1"])
        t1 = np.clip(rsr(a, s1), -32768, 32767)
        v = np.clip(rsr(t1 * d["mult_M"].astype(np.int64)[:, None], s - s1), -128, 127)
        if int(d["has_act"]):
            v = d["silu_lut"].astype(np.int64)[v + 128]
        if addend is not None:
            v = np.clip(rsr(v * int(d["add_Av"]) + addend * int(d["add_Aa"]) + int(d["add_C"]), int(d["add_SH"])),
                        -128, 127)
        return v


class PolicyQ31:
    """ep_q31: TVM / QNN (31-bit multiplier and shift per channel, clamp 0..255; two-operand add)."""
    name, cxx = "q31", "aiednn::micro::ep_q31"
    CMB = ("SZP", "SL", "SM", "SS", "RZR", "RL", "RM", "RS")

    @staticmethod
    def psz(opc):
        return (opc * 48 + max(256, opc * Q31_REC) + 63) // 64 * 64

    @staticmethod
    def bias(d):
        return d["bias_q"].astype(np.int64)

    @staticmethod
    def constants(d, add):
        cmb = [int(t) for t in d["cmb"]] if add else [0] * 8
        return dict(zip(PolicyQ31.CMB, cmb))

    @staticmethod
    def exact(a, mult, shift, c0):
        sh = (shift + 31)[:, None]
        return np.clip(((a * mult[:, None] + (np.int64(1) << (sh - 1))) >> sh) + c0, 0, 255)

    @staticmethod
    def decode(mult, shift, c0):
        """The two-stage constants of requant_q31.h for one 8-channel block (see that header)."""
        s = shift.astype(np.int64) + 31 - 16
        a = int(s.min()) - 1
        if a < 0:
            raise LayerError("q31: requantize shift too small for the two-stage form")
        b = s - a
        b1 = np.minimum(b, 14)
        b2 = b - b1
        big1, big2 = int(max(1, b1.max())), int(b2.max())
        ml = ((mult & 0xFFFF) ^ 0x8000) - 0x8000
        mh = (mult - ml) >> 16
        if not np.all(np.abs(mh) < 32768):
            raise LayerError("q31: multiplier outside the int32 range")
        r1 = np.where(b2 >= 1, 0, np.int64(1) << (big1 - 1))
        r2 = np.where(b2 >= 1, np.int64(1) << max(big2 - 1, 0), 0) + ((np.int64(c0) - 128) << big2)
        return dict(ml=ml, mh=mh, p1=np.int64(1) << (big1 - b1), p2=np.int64(1) << (big2 - b2), r1=r1, r2=r2,
                    a=a, B1=big1, B2=big2)

    @staticmethod
    def staged(a, k):
        """requant_q31_s8_32 in numpy (floor shifts): a int64 [8][n] -> stored int8 values."""
        col = lambda v: v[:, None]  # noqa: E731
        p = a * col(k["mh"]) + ((a * col(k["ml"])) >> 16)
        q2 = ((p >> k["a"]) * col(k["p1"]) + col(k["r1"])) >> k["B1"]
        return np.clip((q2 * col(k["p2"]) + col(k["r2"])) >> k["B2"], -128, 127)

    @staticmethod
    def record(d, ch, opc):
        mult, shift, c0 = d["mult_q31"].astype(np.int64), d["shift_q31"].astype(np.int64), int(d["c0"])
        rec = np.zeros(PolicyQ31.psz(opc), np.int8)
        rng = np.random.default_rng(1)
        for p in range(opc):
            c8 = ch[8 * p:8 * p + 8]
            k = PolicyQ31.decode(mult[c8], shift[c8], c0)
            test = np.concatenate([rng.integers(-(1 << 25), 1 << 25, (8, 4000)),
                                   rng.integers(-(1 << 31), 1 << 31, (8, 4000))], axis=1)
            if np.any(PolicyQ31.staged(test, k) != PolicyQ31.exact(test, mult[c8], shift[c8], c0) - 128):
                raise LayerError("q31: the two-stage constants differ from the exact requantize")
            o = opc * 48 + p * Q31_REC
            rec[o:o + 32] = k["r1"].astype("<i4").view(np.int8)
            rec[o + 32:o + 64] = k["r2"].astype("<i4").view(np.int8)
            for i, n in enumerate(("ml", "mh", "p1", "p2")):
                rec[o + 64 + 16 * i:o + 80 + 16 * i] = k[n].astype("<i2").view(np.int8)
            rec[o + 128:o + 140] = np.array([k["a"], k["B1"], k["B2"]], "<i4").view(np.int8)
        return rec

    @staticmethod
    def epilogue(d, a, addend):
        v = PolicyQ31.exact(a, d["mult_q31"].astype(np.int64), d["shift_q31"].astype(np.int64), int(d["c0"]))
        if addend is not None:
            szp, sl, sm, ss, rzr, rl, rm, rs = (int(t) for t in d["cmb"])
            qmul = lambda x, l, m, s: ((x << l) * m + (np.int64(1) << (s - 1))) >> s  # noqa: E731
            v = np.clip(qmul(v - szp, sl, sm, ss) + qmul(addend + 128 - rzr, rl, rm, rs), 0, 255)
        return v - 128


class PolicyShiftRelu:
    """ep_shift_relu: sat8(rsr(acc, SHIFT)), ReLU; add = sat8(v + a), ReLU."""
    name, cxx = "shift_relu", "aiednn::micro::ep_shift_relu"

    @staticmethod
    def psz(opc):
        return (opc * 32 + 63) // 64 * 64

    @staticmethod
    def bias(d):
        return d["bias"].astype(np.int64)

    @staticmethod
    def constants(d, add):
        c = {"SHIFT": int(d["shift"]), "RELU": int(d["relu"])}
        if not 1 <= c["SHIFT"] <= 31:
            raise LayerError(f"shift_relu: shift {c['SHIFT']} outside 1..31")
        return c

    @staticmethod
    def record(d, ch, opc):
        return np.zeros(PolicyShiftRelu.psz(opc), np.int8)

    @staticmethod
    def epilogue(d, a, addend):
        relu = lambda v: np.maximum(v, 0) if int(d["relu"]) else v  # noqa: E731
        v = relu(np.clip(rsr(a, int(d["shift"])), -128, 127))
        return v if addend is None else relu(np.clip(v + addend, -128, 127))


POLICIES = {p.name: p for p in (PolicyS8Lut, PolicyQ31, PolicyShiftRelu)}


class Layer:
    """One layer descriptor as an instance of aiednn_conv3x3 / aiednn_conv3x3_add."""
    kernel_file = "conv2d/conv3x3_band_kernel.cc"
    knames = ("aiednn_conv3x3_add", "aiednn_conv3x3")
    form = "band"

    def __init__(self, name, npz, n=20, knobs=None):
        self.name, self.npz = name, npz
        if not name.isidentifier():
            raise LayerError(f"layer name {name!r} must be a C identifier (it names the layer record)")
        d = self.d = np.load(npz)
        self.where = f"layer {name} ({os.path.basename(npz)})"
        if str(d["kind"]) != "conv" or int(d["k"]) != 3 or int(d["s"]) != 1 or int(d["groups"]) != 1:
            raise LayerError(f"{self.where}: not a 3x3 stride-1 conv with groups 1")
        cout, cin = d["weight"].shape[:2]
        if d["weight"].shape[2:] != (3, 3) or cin % 8 or cout % (8 * MESH):
            raise LayerError(f"{self.where}: weight {d['weight'].shape}: Cin must be a multiple of 8, Cout of {8 * MESH}")
        rq = str(d["rq"]) if "rq" in d.files else "s8_lut"
        if rq not in POLICIES:
            raise LayerError(f"{self.where}: no epilogue policy for rq = {rq!r} (have {', '.join(POLICIES)})")
        self.policy = POLICIES[rq]
        self.cb, self.co, self.add = cin // 8, cout // 8, int(d["add"])
        x0, ref0 = d["in_p8"], d["out_p8"]
        self.nr, self.w = x0.shape[1] - 2, self._px(d, x0)
        self.wpad = x0.shape[2]
        self.opc, self.nrow = self.co // MESH, self.nr // MESH
        if self.nr % MESH or self.opc not in (1, 2, 4):
            raise LayerError(f"{self.where}: {self.nr} rows / {self.co} output planes: rows must split over {MESH} "
                             f"mesh rows and a mesh column takes 1, 2 or 4 output planes")
        if x0.shape != (self.cb, self.nr + 2, self.wpad, 8) or ref0.shape != (self.co, self.nr + 2, self.wpad, 8):
            raise LayerError(f"{self.where}: in_p8 {x0.shape} / out_p8 {ref0.shape} are not P8 images of "
                             f"{self.nr} x {self.w} px with {self.cb} / {self.co} planes of {self.nr + 2} rows")
        if self.add and d["add_p8"].shape != ref0.shape:
            raise LayerError(f"{self.where}: add_p8 {d['add_p8'].shape} differs from out_p8 {ref0.shape}")
        self.ipx, self.ipx2, self.pitch = 8 * self.w, 8 * (self.w + 2), 8 * self.wpad
        self.plane = (self.nr + 2) * self.pitch
        self._knobs(dict(knobs or {}), n)
        self.const = self.policy.constants(d, self.add)

    @staticmethod
    def _px(d, x0):
        if "out_chw" in d.files:
            return int(d["out_chw"].shape[2])
        raise LayerError("the descriptor needs out_chw (or its width) to tell the px per row from the P8 pitch")

    def _knobs(self, k, n):
        """ROWB, NQ, BAND2, RING_X, ADDCOPY (descriptor `knobs` override the rules) and the launch group size."""
        cb, opc, nrow = self.cb, self.opc, self.nrow
        self.rowb = int(k.pop("ROWB", max(r for r in range(1, nrow + 1)
                                          if nrow % r == 0 and 2 * r * opc * self.ipx <= PORT_BYTES)))
        self.nq = int(k.pop("NQ", 2 if 9 * cb * 64 > 8192 else 1))
        self.band2 = int(k.pop("BAND2", 0))
        self.ring_x = int(k.pop("RING_X", max(r for r in range(1, 8) if (nrow + 2) % r == 0)))
        self.addcopy = int(k.pop("ADDCOPY", 1))
        if k:
            raise LayerError(f"{self.where}: unknown knob(s) {sorted(k)} (ROWB, NQ, BAND2, RING_X, ADDCOPY)")
        if nrow % self.rowb:
            raise LayerError(f"{self.where}: ROWB {self.rowb} does not divide the core's {nrow} rows")
        if cb % self.nq or 9 * (cb // self.nq) * 64 > 8192:
            raise LayerError(f"{self.where}: NQ {self.nq}: a weight block (9 x CB / NQ x 64 B) must be whole and <= 8 KB")
        if self.band2 and self.w % 8:
            raise LayerError(f"{self.where}: BAND2 needs px per row ({self.w}) a multiple of 8")
        self.wcf = nrow * opc * 9 * cb * 64
        if self.wcf > WKEEP_BYTES:
            raise LayerError(f"{self.where}: the weight stream of a mesh column is {self.wcf} B; this kernel keeps it "
                             f"in the MemTile (at most {WKEEP_BYTES} B)")
        iters = nrow // self.rowb
        self.n = min(int(n), MAX_BD_ITER // iters, GO_LOCK_MAX if iters == 1 else MAX_BD_ITER)
        self.n_asked = int(n)

    @property
    def kernel(self):
        return self.knames[0] if self.add else self.knames[1]

    def targs(self):
        """The template arguments, in the kernel's order, all literals."""
        a = [self.name, self.cb, self.co, self.nr, self.w, self.rowb, self.nq, self.band2, self.ring_x]
        if self.add:
            a.append(self.addcopy)
        return a + [MESH, self.nr + 2, self.cb * self.ipx2, self.co * self.ipx, self.wcf, self.pitch, self.plane]

    def callee(self, kernel=None):
        return f"{kernel or self.kernel}<{', '.join(str(t) for t in self.targs())}>"

    def build_env(self):
        return ()

    def layout_key(self):
        """The buffer layout of the instance (information: the kernel text carries the layout pragmas as
        expressions of the template parameters, so layers of any layout are instances of one copy)."""
        return (self.form, self.cb, self.co, self.nr, self.w, self.pitch)

    def test_row(self, arrange):
        """The c3t_layer initializer of example/aiednn/conv3x3_band_test.h."""
        n = self.name
        return (f'{{"{n}", {self.cb}, {self.co}, {self.nr}, {self.w}, {self.pitch}, {self.n}, {self.add}, '
                f'{MESH * self.wcf}L, {n}_w, {n}_xs, {n}_refs, {n + "_as" if self.add else "NULL"}, {arrange}}}')

    def describe(self):
        return (f"{self.cb * 8} -> {self.co * 8} ch, {self.nr} x {self.w} px, {self.policy.name}"
                f"{' + add' if self.add else ''}, band form")

    def layout_pragmas(self):
        """The caller's P8 buffers mapped onto the kernel's logical tensors: the `#pragma aie_layout` lines aiehlc
        emits above this instance from the template's pragmas (the generator checks them against the kernel text)."""
        nr, pitch, plane = self.nr, self.pitch, self.plane
        out = [f"#pragma aie_layout(x, 0, {nr + 2}:{pitch}, {self.cb}:{plane}, {self.ipx2}:1)",
               f"#pragma aie_layout(z, {pitch + 8}, {nr}:{pitch}, {self.co}:{plane}, {self.ipx}:1)"]
        if self.add:
            out.append(f"#pragma aie_layout(res, 8, {nr + 2}:{pitch}, {self.co}:{plane}, {self.ipx}:1)")
        return out

    def weight_stream(self):
        """[MESH][WCF]: per mesh column, for each output row of a core, its planes' NQ blocks [tap][cbl][k][n]."""
        cbs = self.cb // self.nq
        blk = pack_weights(self.d["weight"]).reshape(self.co, 9, self.nq, cbs, 64)
        blk = np.ascontiguousarray(blk.transpose(0, 2, 1, 3, 4)).reshape(self.co, self.nq * 9 * cbs * 64)
        wcol = np.zeros((MESH, self.wcf), np.int8)
        for pm in range(MESH):
            planes = blk[pm * self.opc:(pm + 1) * self.opc].reshape(-1)
            wcol[pm] = np.tile(planes, self.nrow)
        return wcol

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
        """The layer's integer formula on one P8 image: the stored int8 interior [Cout][NR * W]."""
        acc = conv_acc(x_p8, self.d["weight"], self.nr, self.w) + self.policy.bias(self.d)[:, None]
        return self.policy.epilogue(self.d, acc, None if a_p8 is None else _interior(a_p8, self.nr, self.w))

    def images(self, rot_step=7):
        """(xs, refs, addends): N P8 images = the sample with its interior rows rotated by rot_step * i, the
        expected outputs and (add) the addends rotated alike. The formula is checked against out_p8 first."""
        d, nr, w = self.d, self.nr, self.w
        x0, ref0 = d["in_p8"], d["out_p8"]
        a0 = d["add_p8"] if self.add else None
        bad = int((self.formula(x0, a0) != _interior(ref0, nr, w)).sum())
        if bad:
            raise LayerError(f"{self.where}: the {self.policy.name} formula differs from out_p8 in {bad} values")
        xs, refs, adds = [], [], []
        for i in range(self.n):
            idx = (np.arange(nr) + rot_step * i) % nr
            xi = x0.copy()
            xi[:, 1:nr + 1, 1:w + 1, :] = x0[:, 1 + idx, 1:w + 1, :]
            ai = None
            if self.add:
                ai = a0.copy()
                ai[:, 1:nr + 1, 1:w + 1, :] = a0[:, 1 + idx, 1:w + 1, :]
                adds.append(ai)
            ri = ref0.copy()
            ri[:, 1:nr + 1, 1:w + 1, :] = self.formula(xi, ai).reshape(self.co, 8, nr, w).transpose(0, 2, 3, 1)
            xs.append(xi)
            refs.append(ri)
        return np.stack(xs), np.stack(refs), (np.stack(adds) if self.add else None)

    def layer_header(self):
        """`<name>_layer.h`: the parameter records and the layer record struct (kernel prologue)."""
        n, guard = self.name, self.name.upper() + "_LAYER_H"
        consts = "".join(f"    static constexpr int {k} = {v};\n" for k, v in self.const.items())
        return (f"/* generated by aiednn.conv3x3_band from {os.path.basename(self.npz)} ({self.d['name']}) -- do not edit */\n"
                f"#ifndef {guard}\n#define {guard}\n#include <stdint.h>\n"
                + c_array(f"{n}_p", "int8_t", self.param_records())
                + f"/* the layer record: template argument L of {self.kernel} */\nstruct {n} {{\n{consts}"
                f"    static const int8_t *params() {{ return {n}_p; }}\n"
                f"#if defined(__chess__) || defined(AIE_API_X86EMU_H)\n"
                f"    typedef {self.policy.cxx}<{n}> epilogue;\n#endif\n}};\n#endif\n")

    def data_header(self, rot_step=7):
        """`<name>_data.h`: the weight stream, N images, goldens and addends of the host test."""
        xs, refs, adds = self.images(rot_step)
        n = self.name
        text = (f"/* generated by aiednn.conv3x3_band from {os.path.basename(self.npz)} -- do not edit */\n"
                "#include <stdint.h>\n" + c_array(f"{n}_w", "int8_t", self.weight_stream())
                + c_array(f"{n}_xs", "int8_t", xs) + c_array(f"{n}_refs", "int8_t", refs))
        return text + (c_array(f"{n}_as", "int8_t", adds) if self.add else "")
