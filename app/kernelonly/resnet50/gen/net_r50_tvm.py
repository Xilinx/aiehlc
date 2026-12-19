#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Front end of int8 ResNet-50 (TVM) for the generated-kernel flow: the deploy tree -> layers with an integer model.

usage: net_r50_tvm.py [--deploy <dir>]        every layer checked against TVM's dump, then the logits

Reads <deploy>/*_graph.json, *_params.bin, layers/*/*.c (the epilogue constants) and arm_build/layeriohex/ (the
tensors of every call of `make local TRACE=1`: net_r50_model.py --trace). What the generated C computes, read from
its text (all seven conv kernels of the network have this one form):

  conv       v = clamp(((acc + bias) << ls) * mult + 2^(rs + 30) >> (rs + 31)) + c0, 0, 255)
             bias = p3 - p2 - p4 (bias and both zero-point terms), per channel mult / ls / rs; one of ls, rs is 0.
             Here: shift = rs - ls (exact: the rounding constant is a multiple of 2^ls), and a channel whose filter is
             all zero (a dead channel, net_r50_model.py) is rewritten to mult 2^30, the layer's smallest regular
             shift and the bias that gives the same constant -- so every layer has shifts the q31 micro-kernel takes.
  downsample d = that conv's 8-bit value; TVM hands Q(d - zp) to the block's conv3 as an int32 tensor
  conv3      u = clamp(Q(v - szp, sl, sM, ss) + Q(res - rzr, rl, rM, rs), 0, 255), Q(y, l, M, s) =
             ((y << l) M + 2^(s - 1)) >> s; res = the downsample's d (block 0) or the block's input (rzr 0)
  tail       global average of Q(u, l, M, s) (the last conv3's extra term), / 49 truncated, clamp, - 128; dense with
             the same requantize; logit = (v - c0) * scale (float32)

Every inter-layer tensor is therefore an 8-bit value 0 .. 255, stored value - 128 (as in ResNet-18): the int32
tensors of TVM's graph are those values or a Q of them. `build` returns the layers ("units") of net_r50.py in
execution order and stops on the first tensor that differs from TVM's dump.
"""
import json
import os
import re
import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[3]
import gen_engine as ge  # noqa: E402  (param_offsets, dump, conv, qmul, from_nchwc: generic helpers)
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())

STAGES = (3, 4, 6, 3)
_BIAS = re.compile(r"\+ p(\d+)\[\w+\]\) - p(\d+)\[\w+\]\) - p(\d+)\[\w+\]\)\)")
_LS = re.compile(r"<< \(p(\d+)\[\w+\]\)\) \* ")
_MUL = re.compile(r"\* \(p(\d+)\[\w+\]\)\) \+ \(1 << \(\(\(p(\d+)\[")
_C0_LIT = re.compile(r">> \(\(p\d+\[\w+\] \+ 31\)\)\)\) \+ (\d+);")
_C0_PAR = re.compile(r"v_ = p(\d+)\[0\] \+")
_QT = re.compile(r"\(\((\d) != 0\) \? (.*?) \* (\d+)\) \+ \(1 << \(\(\((\d) \+ 31\) - 1\)\)\)\) >>")


class Net:
    """The TVM artifacts of a deploy tree (graph, params, per-kernel C)."""

    def __init__(self, deploy):
        self.deploy = Path(deploy)
        gpath = next(iter(sorted(self.deploy.glob("*_graph.json"))), None)
        if gpath is None:
            sys.exit(f"net_r50_tvm: no *_graph.json in {deploy}: run net_r50_model.py <dir> --trace")
        g = json.loads(gpath.read_text())
        self.nodes, self.rp = g["nodes"], g["node_row_ptr"]
        self.shape, self.dtype = g["attrs"]["shape"][1], g["attrs"]["dltype"][1]
        blob = Path(str(gpath).replace("_graph.json", "_params.bin"))
        self.pdata, self.poff = blob.read_bytes(), ge.param_offsets(blob)
        self.calls, self.call_of = [], {}
        for i, n in enumerate(self.nodes):
            if n["op"] != "null":
                self.call_of[i] = len(self.calls)
                self.calls.append(i)
        self.src = {}
        for c in sorted((self.deploy / "layers").glob("*/*.c")):
            for sym in re.findall(r"TVM_DLL int32_t (tvmgen_\w+)\(", c.read_text()):
                self.src[sym] = c

    def fn(self, call):
        return self.nodes[self.calls[call]]["attrs"]["func_name"]

    def args(self, call):
        return [e[0] for e in self.nodes[self.calls[call]]["inputs"]]

    def out_dtype(self, call):
        return self.dtype[self.rp[self.calls[call]]]

    def is_param(self, nid):
        return self.nodes[nid]["op"] == "null" and self.nodes[nid]["name"] in self.poff

    def param(self, nid):
        off, n = self.poff[self.nodes[nid]["name"]]
        dt = np.dtype(self.dtype[self.rp[nid]])
        return np.frombuffer(self.pdata[off:off + n], dtype=dt).reshape(self.shape[self.rp[nid]])

    def body(self, call):
        """The epilogue text of the call's kernel with the casts dropped and pN_1 written pN."""
        text = self.src[self.fn(call)].read_text()
        m = re.search(r"TVM_DLL int32_t " + re.escape(self.fn(call)) + r"\(.*?\n}\n", text, re.S)
        text = m.group(0)
        i = text.find("int32_t v_ = ")
        text = re.sub(r"\(\(u?int\d+_t\*\)(p\d+)_1\)", r"\1", text[i:] if i >= 0 else text)
        text = re.sub(r"\((p\d+)_1\)", r"\1", text)
        return re.sub(r"\(u?int(8|32|64)_t\*?\)", "", text)

    def dump(self, call, side="out"):
        return ge.dump(self.deploy, call, side)


def conv_info(net, call):
    """Weights, bias, requantize constants and the Q terms of one conv call (see the module text)."""
    args, body = net.args(call), net.body(call)
    par = lambda i: net.param(args[int(i)]).reshape(-1).astype(np.int64)
    mb, mm = _BIAS.search(body), _MUL.search(body)
    if not mb or not mm:
        sys.exit(f"net_r50_tvm: call {call}: the requantize of {net.fn(call)} is not the known form")
    bias = par(mb.group(1)) - par(mb.group(2)) - par(mb.group(3))
    mult, rs = par(mm.group(1)), par(mm.group(2))
    ls = par(_LS.search(body).group(1)) if _LS.search(body) else np.zeros_like(rs)
    assert not np.any((ls != 0) & (rs != 0)) and np.all(rs + 31 - ls >= 1), f"call {call}: left and right shift"
    c0 = int(_C0_LIT.search(body).group(1)) if _C0_LIT.search(body) else \
        int(par(_C0_PAR.search(body).group(1))[0]) if _C0_PAR.search(body) else 0
    w = net.param(next(a for a in args if net.is_param(a) and len(net.shape[net.rp[a]]) == 6))
    co_o, ci_o, kh, kw, ci_i, co_i = w.shape  # OIHW{ci_i}i{co_i}o
    W = w.transpose(0, 5, 1, 4, 2, 3).reshape(co_o * co_i, ci_o * ci_i, kh, kw)
    q = {}
    for l, operand, M, s in _QT.findall(body):
        zp = re.search(r"- p(\d+)\[0\]", operand)
        role = "self" if "v__1" in operand else "final" if "v__3" in operand else "res"
        q[role] = dict(l=int(l), M=int(M), s=31 + int(s), zp=int(par(zp.group(1))[0]) if zp else 0)
    acts = [net.call_of.get(a, -1) for a in args if not net.is_param(a)]
    return dict(call=call, W=W, K=kh, bias=bias, mult=mult, shift=rs - ls, c0=c0, q=q, acts=acts,
                out_dtype=net.out_dtype(call))


def canon_dead(c):
    """Channels with an all-zero filter: the same constant with mult 2^30 and the layer's smallest regular shift.
    Returns the number of channels rewritten."""
    dead = np.abs(c["W"]).reshape(c["W"].shape[0], -1).max(1) == 0
    if not dead.any():
        return 0
    live = ~dead
    s0 = int(c["shift"][live].min()) if live.any() else 0
    sh = c["shift"][dead] + 31
    t = (c["bias"][dead] * c["mult"][dead] + (np.int64(1) << (sh - 1))) >> sh      # the channel's constant
    c["bias"][dead], c["mult"][dead], c["shift"][dead] = t << (s0 + 1), 1 << 30, s0
    assert np.array_equal((c["bias"][dead] * (1 << 30) + (np.int64(1) << (s0 + 30))) >> (s0 + 31), t)
    return int(dead.sum())


def requant(acc, c):
    """acc int64 [C, H, W] with the bias -> the 8-bit value 0 .. 255."""
    sh = (c["shift"] + 31)[:, None, None]
    return np.clip(((acc * c["mult"][:, None, None] + (np.int64(1) << (sh - 1))) >> sh) + c["c0"], 0, 255)


def conv_u8(x8, c, stride):
    """x8: int [C, H, W] stored values (value - 128); the conv's 8-bit output [O, Ho, Wo]."""
    k = c["K"]
    pad = (k - 1) // 2
    xp = np.pad(x8, ((0, 0), (pad, pad), (pad, pad)), constant_values=-128) if pad else x8
    return requant(ge.conv(xp, c["W"], stride, c["bias"], K=k), c)


def _check(net, call, got, what):
    want = net.dump(call)[0]
    want = ge.from_nchwc(want).astype(np.int64) if want.ndim == 5 else want.astype(np.int64)
    bad = int((got != want).sum())
    if bad:
        sys.exit(f"net_r50_tvm: {what} (call {call}): {bad} of {want.size} values differ from TVM's dump")


def _producer(net, call):
    """The call whose 8-bit tensor `call` hands on unchanged (pad, add_cast)."""
    while re.search(r"(nn_pad|add_cast)(_\d+)?$", net.fn(call)):
        call = net.call_of[net.args(call)[0]]
    return call


def _unit(name, c, k, s, x8, u, src, **kw):
    return dict(kind="conv", name=name, tvm_call=c["call"], k=k, s=s, W=c["W"], bias_q=c["bias"], mult=c["mult"],
                shift=c["shift"], c0=c["c0"], x=x8.astype(np.int8), out=(u - 128).astype(np.int8), in_layer=src,
                add=0, **kw)


def _stem(net, units, log):
    c = conv_info(net, 1)
    assert c["K"] == 7 and "max_pool2d" in net.fn(2), "the network does not start with conv 7x7 + max pool"
    dead = canon_dead(c)
    img = net.dump(1, "in")[0][0, 0].transpose(2, 0, 1).astype(np.int64)             # [3, 230, 230], zp-padded
    u0 = requant(ge.conv(img, c["W"], 2, c["bias"], K=7), c)
    _check(net, 1, u0, "stem conv")
    p = np.pad(u0, ((0, 0), (1, 1), (1, 1)), constant_values=0)
    u1 = np.max([p[:, i:i + 112:2, j:j + 112:2] for i in range(3) for j in range(3)], axis=0)
    _check(net, 2, u1 - 128, "max pool")
    units.append(dict(kind="conv", name="conv1", tvm_call=1, k=7, s=2, W=c["W"], bias_q=c["bias"], mult=c["mult"],
                      shift=c["shift"], c0=c["c0"], xpad=img.astype(np.int8), out=(u0 - 128).astype(np.int8),
                      in_layer=-1, add=0, dead=dead))
    units.append(dict(kind="pool", name="maxpool", tvm_call=2, k=3, s=2, x=(u0 - 128).astype(np.int8),
                      out=(u1 - 128).astype(np.int8), in_layer=0, add=0))
    log.append(f"stem conv call 1 + max pool call 2: OK ({dead} dead channel(s))")
    return u1


def _block(net, units, log, calls, name, u_in, src_in, of_call):
    """One bottleneck: calls = the block's conv calls in execution order (conv1, conv2, [downsample], conv3)."""
    info = [conv_info(net, k) for k in calls]
    c1, c2, c3 = info[0], info[1], info[-1]
    cd = info[2] if len(info) == 4 else None
    dead = [canon_dead(c) for c in info]
    s = u_in.shape[1] // net.shape[net.rp[net.calls[c2["call"]]]][2]                 # the 3x3 conv's stride
    u1 = conv_u8(u_in - 128, c1, 1)
    _check(net, c1["call"], u1 - 128, name + ".conv1")
    units.append(_unit(name + ".conv1", c1, 1, 1, u_in - 128, u1, src_in, dead=dead[0]))
    i1 = len(units) - 1
    u2 = conv_u8(u1 - 128, c2, s)
    _check(net, c2["call"], u2 - 128, name + ".conv2")
    units.append(_unit(name + ".conv2", c2, 3, s, u1 - 128, u2, i1, dead=dead[1]))
    i2 = len(units) - 1
    if cd is not None:
        d = conv_u8((u_in - 128)[:, ::s, ::s], cd, 1)
        qd = cd["q"]["self"]
        _check(net, cd["call"], ge.qmul(d - qd["zp"], qd["l"], qd["M"], qd["s"]), name + ".downsample")
        units.append(_unit(name + ".downsample", cd, 1, s, u_in - 128, d, src_in, dead=dead[2]))
        res, res_src, qr = d, len(units) - 1, qd
    else:
        res, res_src, qr = u_in, src_in, c3["q"]["res"]
        assert of_call[_producer(net, c3["acts"][1])] == src_in, f"{name}: the addend is not the block's input"
    v3 = conv_u8(u2 - 128, c3, 1)
    qs = c3["q"]["self"]
    u3 = np.clip(ge.qmul(v3 - qs["zp"], qs["l"], qs["M"], qs["s"]) + ge.qmul(res - qr["zp"], qr["l"], qr["M"], qr["s"]),
                 0, 255)
    fq = c3["q"].get("final")
    got = ge.qmul(u3, fq["l"], fq["M"], fq["s"]) if fq else u3 - 128 if c3["out_dtype"] == "int8" else u3
    _check(net, c3["call"], got, name + ".conv3")
    cmb = [qs["zp"], qs["l"], qs["M"], qs["s"], qr["zp"], qr["l"], qr["M"], qr["s"]]
    units.append(_unit(name + ".conv3", c3, 1, 1, u2 - 128, u3, i2, dead=dead[-1]))
    units[-1].update(add=1, res=(res - 128).astype(np.int8), add_layer=res_src, cmb=cmb,
                     **({"final_q": [fq["l"], fq["M"], fq["s"]]} if fq else {}))
    for c in info:
        of_call[c["call"]] = len(units) - 1 if c is c3 else of_call.get(c["call"], -1)
    log.append(f"{name}: calls {calls} stride {s} {'downsample' if cd else 'identity'}: OK ({sum(dead)} dead channel(s))")
    return u3, len(units) - 1


def _tail(net, units, log, u, src):
    """Global average pool + fc as TVM computes them; returns the float32 logits (checked)."""
    n = len(net.calls)
    gap, flat, fc = n - 3, n - 2, n - 1
    assert "global_avg_pool2d" in net.fn(gap) and "dense" in net.fn(fc), "the network does not end with pool + fc"
    fq = units[src]["final_q"]
    t = ge.qmul(u, fq[0], fq[1], fq[2])
    g = np.clip(t.reshape(t.shape[0], -1).sum(1) // 49, 0, 255)                      # values >= 0: // is C's /
    _check(net, flat, g - 128, "average pool")
    args, body = net.args(fc), net.src[net.fn(fc)].read_text()
    par = lambda i: net.param(args[i]).reshape(-1).astype(np.int64)
    w = net.param(args[1])                                                           # [O / 8][I][8]
    Wd = w.transpose(0, 2, 1).reshape(-1, w.shape[1]).astype(np.int64)
    bias, mult, shift = par(3) - par(2) - par(4), par(5), par(7)
    m = re.search(r"\+ 31\)\)\)\) \+ (\d+);.*?- (\d+)\)\) \* ([-+.\de]+)f\)", body, re.S)
    c0, zp, scale = int(m.group(1)), int(m.group(2)), np.float32(m.group(3))
    acc = Wd @ (g - 128) + bias
    v = np.clip(((acc * mult + (np.int64(1) << (shift + 30))) >> (shift + 31)) + c0, 0, 255)
    logits = (v - zp).astype(np.float32) * scale
    want = net.dump(fc)[0].reshape(-1)
    if not np.array_equal(logits, want):
        sys.exit(f"net_r50_tvm: logits: {int((logits != want).sum())} of {want.size} differ from TVM's dump")
    units.append(dict(kind="gap", name="avgpool", tvm_call=gap, k=7, s=1, x=(u - 128).astype(np.int8), in_layer=src,
                      add=0, final_q=fq))
    units.append(dict(kind="fc", name="fc", tvm_call=fc, k=1, s=1, W=Wd.astype(np.int8), in_layer=len(units) - 1,
                      add=0, fc=dict(bias=bias, mult=mult, shift=shift, c0=c0, zp=zp, scale=float(scale)),
                      logits=logits))
    log.append(f"average pool + fc: OK, {logits.size} logits equal TVM's (top-1 class {int(np.argmax(logits))})")
    return logits


def build(deploy, log=None):
    """The units of the network (net_r50.py) in execution order, each proven against TVM's dump of its call."""
    net = Net(deploy)
    log = [] if log is None else log
    units = []
    u = _stem(net, units, log)
    convs = [k for k in range(len(net.calls)) if "conv2d" in net.fn(k) and k != 1]
    src, of_call, pos = 1, {2: 1}, 0
    for st, nblk in enumerate(STAGES):
        for b in range(nblk):
            n = 4 if b == 0 else 3
            u, src = _block(net, units, log, convs[pos:pos + n], f"layer{st + 1}.{b}", u, src, of_call)
            pos += n
    assert pos == len(convs), f"{len(convs) - pos} conv calls are not part of a bottleneck"
    _tail(net, units, log, u, src)
    for n, x in enumerate(units):
        x["layer_index"] = n
    return units


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    deploy = argv[argv.index("--deploy") + 1] if "--deploy" in argv else os.environ.get("R50_DEPLOY")
    if not deploy:
        sys.exit(__doc__)
    log = []
    units = build(deploy, log)
    print("\n".join(log))
    print(f"net_r50_tvm: {len(units)} layers, every tensor equals TVM's dump")


if __name__ == "__main__":
    main()
