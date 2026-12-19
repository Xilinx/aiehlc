###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Lower a quantized YOLO26 graph to engine layers and plan each one.

Engine layers (kinds): CONV (groups 1, k 1/3, s 1/2), DW (3x3 s1 depthwise),
POOL (SPPF: the 5/9/13 max chain from one input), UP (nearest x2), ATTN.
slice / concat / add produce no layer: concat and slice are channel-block
offsets into shared DDR buffers, an add is fused into the epilogue of the conv
producing its last operand (the other operand streams in as the "addend").

DDR activation layout (per buffer): L8 = [H + 2][CB][WST][8] int8, a 1-pixel
border holding the buffer's zero point. Pixel (h, w) of channel c sits at
row h + 1, block c // 8, column w + 1, lane c % 8.

Work split on the 4 x 4 mesh: mesh row r takes output rows [r Hb, (r+1) Hb);
mesh column c takes a share of the output channel blocks (split "co"), or --
when there are fewer than 4 blocks -- a quarter of the output width ("w").
"""
import math

import numpy as np

MESH = 4
ARENA = 0x80000 - 0x71C00  # core data memory free for the engine (see eng aieml.bcf)
HDR_BYTES = 256
LUT_BYTES = 256
RING_SLACK = 256
TILE = 64  # one [8 ci][8 co] int8 B tile


def ceil_div(a, b):
    return -(-a // b)


def roundup(a, b):
    return ceil_div(a, b) * b


class Buf:
    def __init__(self, name, C, H, W, z):
        self.name, self.C, self.H, self.W, self.z = name, C, H, W, z
        self.CB = ceil_div(C, 8)
        self.wst = roundup(W + 2, 8)
        self.bytes = (H + 2) * self.CB * self.wst * 8


def assign_buffers(qm):
    """tensor -> (Buf, block offset). Concat outputs own a buffer and place their
    inputs in it; slices are views; fused adds alias the conv's output."""
    g = qm.g
    place = {}
    bufs = {}
    prod = {op["out"]: op for op in g.ops}

    # 1. concat outputs (process outermost first: a concat input may itself be a concat? not in YOLO26)
    cat_of = {}
    for op in g.ops:
        if op["op"] == "concat":
            for i in op["ins"]:
                assert i not in cat_of, f"{i} feeds two concats"
                cat_of[i] = op
    order = list(g.shapes)

    # a concat input that is a slice: its parent lives inside the concat buffer
    parent_in_cat = {}
    for op in g.ops:
        if op["op"] != "concat":
            continue
        off = 0
        for i in op["ins"]:
            pi = prod.get(i)
            if pi is not None and pi["op"] == "slice":
                par = pi["ins"][0]
                assert (off - pi["c0"]) % 8 == 0 and off - pi["c0"] >= 0
                want = (op["out"], (off - pi["c0"]) // 8)
                assert parent_in_cat.get(par, want) == want, f"{par} sliced into two concats"
                parent_in_cat[par] = want
            off += g.shapes[i][0]

    def get(t):
        if t in place:
            return place[t]
        if t in parent_in_cat:
            cat, blk = parent_in_cat[t]
            b, o = get(cat)
            place[t] = (b, o + blk)
            return place[t]
        op = prod.get(t)
        if op is not None and op["op"] == "slice":
            b, o = get(op["ins"][0])
            assert op["c0"] % 8 == 0
            place[t] = (b, o + op["c0"] // 8)
            return place[t]
        if t in cat_of:
            cop = cat_of[t]
            b, o = get(cop["out"])
            off = 0
            for i in cop["ins"]:
                if i == t:
                    break
                off += g.shapes[i][0]
            assert off % 8 == 0, f"concat offset {off} of {t}"
            place[t] = (b, o + off // 8)
            return place[t]
        C, H, W = g.shapes[t]
        b = Buf(t, C, H, W, qm.q[t][1])
        bufs[t] = b
        place[t] = (b, 0)
        return place[t]

    # fused adds: the conv's output storage is the add's output storage
    alias = {}
    for op in g.ops:
        if op["op"] == "add":
            alias[op["fused_into"]] = op["out"]
    if REUSE:
        _pool_buffers(qm, alias, place, bufs, cat_of, parent_in_cat, prod)
    for t in order:
        if t in alias:
            continue
        get(t)
    for c, a in alias.items():
        place[c] = place[a]
    return place, bufs


REUSE = False  # yolo_engine.py --reuse-buffers: plain tensors share DDR buffers by liveness


def _pool_buffers(qm, alias, place, bufs, cat_of, parent_in_cat, prod):
    """Liveness-based DDR buffer sharing for plain tensors (no concat / slice role): tensors with the
    same (H, W, zero point) -- the border is the zero point, written once at load -- take a free
    pool buffer whose channel blocks suffice. The image and the graph outputs keep their own."""
    g = qm.g
    users = {}
    for i, op in enumerate(g.ops):
        for x in op["ins"]:
            users.setdefault(x, []).append(i)
    storage = lambda t: alias.get(t, t)
    first, last = {}, {}
    for i, op in enumerate(g.ops):
        st = storage(op["out"])
        first.setdefault(st, i)
        for x in [op["out"]] + list(op["ins"]):
            last[storage(x)] = max(last.get(storage(x), -1), i)
    for t in g.outputs + g.inputs:
        last[storage(t)] = len(g.ops) + 1
    special = set(g.inputs) | set(g.outputs) | set(cat_of) | set(parent_in_cat)
    special |= {t for t, op in prod.items() if op["op"] in ("slice", "concat")}
    free, n = {}, 0
    ending = {}
    for st, e in last.items():
        ending.setdefault(e, []).append(st)
    for i, op in enumerate(g.ops):
        st = storage(op["out"])
        if first.get(st) == i and st not in special and st not in place:
            C, H, W = g.shapes[st]
            z = qm.q[st][1]
            key = (H, W, z)
            pool = sorted(free.get(key, []), key=lambda b: b.CB)
            b = next((b for b in pool if b.CB >= ceil_div(C, 8)), None)
            if b is None:
                b = Buf(f"pool{n}", C, H, W, z)
                n += 1
                bufs[b.name] = b
            else:
                free[key].remove(b)
            place[st] = (b, 0)
        for dead in ending.get(i, []):
            if dead in place and dead not in special and place[dead][0].name.startswith("pool"):
                b = place[dead][0]
                free.setdefault((b.H, b.W, b.z), []).append(b)


class Layer:
    pass


def lower(qm):
    """Graph -> list of engine layers (dicts), in execution order."""
    g = qm.g
    place, bufs = assign_buffers(qm)
    prod = {op["out"]: op for op in g.ops}
    layers = []
    skip = set()
    for op in g.ops:
        o = op["op"]
        if op["out"] in skip or o in ("slice", "concat", "add"):
            continue
        L = dict(op=op, name=op.get("name", op["out"]))
        src = op["ins"][0]
        L["in"] = place[src]
        L["in_shape"] = g.shapes[src]
        L["out_shape"] = g.shapes[op["out"]]
        L["out"] = place[op["out"]]
        if o == "conv":
            d = qm.prep[op["out"]]
            L["kind"] = "dw" if op["groups"] > 1 else "conv"
            L.update(k=op["k"], s=op["s"], act=op["act"], prep=d)
            if "add" in d:
                L["addend"] = place[d["add"]]
        elif o == "maxpool":
            # SPPF: mp1 = mp(y), mp2 = mp(mp1), mp3 = mp(mp2). A max over a clipped
            # window composes, so mp_j = the clipped (4 j + 5)^2 window max of y:
            # three independent POOL layers, all reading y
            chain = [op]
            while True:
                nxt = [p for p in g.ops if p["op"] == "maxpool" and p["ins"][0] == chain[-1]["out"]]
                if not nxt:
                    break
                chain.append(nxt[0])
            for p in chain[1:]:
                skip.add(p["out"])
            for j, p in enumerate(chain):
                layers.append(dict(L, name=p.get("name", p["out"]), kind="pool", k=op["k"] + j * (op["k"] - 1), s=1,
                                   out=place[p["out"]]))
            continue
        elif o == "upsample":
            L["kind"] = "up"
        elif o == "attn":
            L["kind"] = "attn"
            L["prep"] = qm.prep[op["out"]]
        else:
            raise NotImplementedError(o)
        layers += split_cout(L)
    return layers, bufs


WCOL_MAX = 480 << 10  # weight bytes per mesh column a layer may cache in one memtile


# {layer name: parts}: output-channel slices as layers of their own (overrides/<model>_split.json or YE_SPLIT
# "name=n,name=n"). A slice of 64 / 32 channels is 16 / 8 per core, so its weights stay in the core (WRES) and are
# sent once per image instead of once per row group; each slice re-reads the input.
SPLIT = {}
for _kv in filter(None, __import__("os").environ.get("YE_SPLIT", "").split(",")):
    SPLIT[_kv.split("=")[0]] = int(_kv.split("=")[1])


def split_cout(L):
    """A conv whose weights would not fit one memtile per mesh column becomes
    sub-convs over output-channel slices (each re-reads the input, writes its own
    output blocks); the result is the same tensor."""
    if L["kind"] != "conv":
        return [L]
    Cout, Cin = L["out_shape"][0], L["in_shape"][0]
    per_col = Cout * Cin * L["k"] ** 2 / MESH
    force = SPLIT.get(L["name"], 0)  # forced part count: slices small enough to keep their weights in the cores
    if per_col <= WCOL_MAX and not force:
        return [L]
    n = 2
    while per_col / n > WCOL_MAX or Cout % n or (Cout // n) % 32:
        n += 1
        assert n <= Cout // 32, f"cannot split {L['name']}"
    if force:
        assert force >= n and Cout % force == 0 and (Cout // force) % 32 == 0, f"bad split {L['name']} = {force}"
        n = force
    d = L["prep"]
    out = []
    for i in range(n):
        c0, c1 = i * Cout // n, (i + 1) * Cout // n
        S = dict(L, name=f"{L['name']}.part{i}", out_shape=(c1 - c0,) + tuple(L["out_shape"][1:]),
                 out=(L["out"][0], L["out"][1] + c0 // 8))
        S["prep"] = dict(d, wq=d["wq"][c0:c1], B=d["B"][c0:c1], M=d["M"][c0:c1])
        if "addend" in L:
            S["addend"] = (L["addend"][0], L["addend"][1] + c0 // 8)
        out.append(S)
    return out


# ---- planning -----------------------------------------------------------------


def split_counts(n, parts=MESH):
    return [n // parts + (1 if i < n % parts else 0) for i in range(parts)]


def plan_conv(L, eff=0.7):
    """Pick the per-core tiling of a CONV layer; returns the plan dict."""
    Cin, Hin, Win = L["in_shape"]
    Cout, Ho, Wo = L["out_shape"]
    k, s = L["k"], L["s"]
    CBI, CBO = ceil_div(Cin, 8), ceil_div(Cout, 8)
    inb = L["in"][0]
    outb = L["out"][0]
    Hb = Ho // MESH
    assert Ho % MESH == 0
    if CBO >= MESH:
        split = "co"
        cob = split_counts(CBO)
        px = [(0, Wo)] * MESH
    else:
        split = "w"
        cob = [CBO] * MESH
        q = ceil_div(Wo, MESH)
        px = [(min(c * q, Wo), min((c + 1) * q, Wo)) for c in range(MESH)]
    co_core = max(cob)
    npx = max(b - a for a, b in px)
    MB = ceil_div(npx, 8)
    NP = 2 if co_core >= 2 else 1
    P = ceil_div(co_core, NP)
    best = None
    wst = inb.wst
    for R in [r for r in range(1, Hb + 1) if Hb % r == 0]:
        rows_in = (R - 1) * s + k
        G = Hb // R
        for CQ in [c for c in range(1, CBI + 1) if CBI % c == 0]:
            Q = CBI // CQ
            chunk = k * k * CQ * NP * TILE
            wres = P * Q * chunk
            in_buf = rows_in * CQ * wst * 8
            acc = (P * R if Q > 1 else 1) * MB * NP * 256
            out = R * co_core * MB * 64
            res = 0
            if "addend" in L:
                res = 2 * outb.CB * outb.wst * 8 + R * co_core * MB * 64
            fixed = 2 * in_buf + RING_SLACK + acc + 2 * out + res
            for WRES in (True, False):
                wmem = wres if WRES else 2 * chunk
                if fixed + wmem > ARENA:
                    continue
                # time estimate per image per core (cycles @ 1 GHz)
                macs = R * G * MB * 8 * co_core * 8 * CBI * 8 * k * k
                t_mac = macs / 256 / eff + G * Q * P * MB * 40  # + loop overheads
                t_epi = G * R * MB * co_core * 64 / 32 * 2  # ~2 cycles per 32 lanes
                in_bytes = G * Q * rows_in * CQ * wst * 8 + (G * R * outb.CB * outb.wst * 8 if res else 0)
                t_in = in_bytes / (11.5 / MESH)  # bytes / (GB/s) = ns ~ cycles; DDR share per mesh row
                t_w = 0 if WRES else G * P * Q * chunk / 4.0  # memtile -> core 4 B/cycle
                t_out = Hb * co_core * npx * 8 * MESH / (11.5 / MESH * 1.0)  # output per mesh row (shared shim)
                t = max(t_mac + t_epi, t_in, t_w, t_out)
                cand = (t, dict(split=split, cob=cob, px=px, MB=MB, NP=NP, P=P, R=R, G=G, CQ=CQ, Q=Q, rows_in=rows_in,
                                WRES=WRES, chunk=chunk, mem=fixed + wmem, t=t, t_mac=t_mac + t_epi, t_in=t_in,
                                t_w=t_w, t_out=t_out, macs_real=Ho * Wo * Cout * Cin * k * k))
                if best is None or cand[0] < best[0]:
                    best = cand
    assert best is not None, f"no plan fits for {L['name']}"
    return best[1]


def plan_all(layers, eff=0.7):
    tot = 0
    rep = []
    for L in layers:
        if L["kind"] == "conv":
            p = plan_conv(L, eff)
            L["plan"] = p
            tot += p["t"]
            rep.append((L["name"], L["in_shape"], L["out_shape"], L["k"], L["s"], p))
        else:
            # rough: data movement only
            C, H, W = L["out_shape"]
            t = C * H * W * (3 if L["kind"] == "pool" else 1) / 11.5 * 2
            L["plan"] = dict(t=t)
            tot += t
            rep.append((L["name"], L["in_shape"], L["out_shape"], L["kind"], None, L["plan"]))
    return tot, rep


if __name__ == "__main__":
    import glob
    import os
    import sys

    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import yolo_graph as yg
    import yolo_quant as yq

    path = sys.argv[1] if len(sys.argv) > 1 else "yolo26n.pt"
    g = yg.build(yg.load_model(path))
    files = sorted(glob.glob("coco128/images/*/*.jpg"))[-2:]
    qm = yq.build_qmodel(g, [yg.letterbox(f)[0] for f in files], yg.run_float)
    layers, bufs = lower(qm)
    tot, rep = plan_all(layers)
    macs = 0
    for name, i, o, k, s, p in rep:
        if s is not None:
            macs += p["macs_real"]
            print(f"{name:28s} {str(i):16s}->{str(o):16s} k{k}s{s} {p['split']:2s} R{p['R']:2d} G{p['G']:2d} "
                  f"CQ{p['CQ']:2d} Q{p['Q']} P{p['P']} {'WRES' if p['WRES'] else 'wstr'} mem {p['mem']:5d} "
                  f"t {p['t']/1e3:6.1f}us (mac {p['t_mac']/1e3:6.1f} in {p['t_in']/1e3:6.1f} w {p['t_w']/1e3:6.1f} "
                  f"out {p['t_out']/1e3:6.1f})")
        else:
            print(f"{name:28s} {str(i):16s}->{str(o):16s} {k:5s} t {p['t']/1e3:6.1f}us")
    print(f"layers {len(layers)}  est {tot/1e6:.3f} ms  GMAC {macs/1e9:.3f}  util {macs/(tot*1e-9)/4.096e12*100:.1f}%")
