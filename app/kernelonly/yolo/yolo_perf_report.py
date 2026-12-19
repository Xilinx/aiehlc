###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""yolo engine performance analysis: where a board run's time goes, per layer and per op group.

    python3 yolo_perf_report.py --net <gen dir> --log <board log> [--graph-census census.json] [--md out.md]
    python3 yolo_perf_report.py --overlap --net <gen dir> --log <YE_WAITS board log> [--cap 7.5] [--md out.md]

Reads the generated net (ye_net.json: plans, buffers) and a board log ("YE time layer"
lines, optional "YE phase" lines from a -DYE_PHASES build) and reports:

  * per layer: ideal MAC time, core-busy and core-elapsed time (kernel cycle stamps),
    DDR bytes (input incl. halo re-reads, output, addend) and their time at the measured
    caps, the measured wall time, and which of these bounds the layer
  * per op group (matrix / dot+element-wise / reduction / view / shape+transpose)
  * DDR 64 B line efficiency of every shim read and write run (useful bytes / bytes of
    the lines touched), for the current row pitch and for a 64 B-aligned one
  * core data-memory banks shared by buffers the core / DMAs touch in the same cycles

Pure (no board, no torch): the op census comes from --graph-census, written by
`yolo_perf_report.py --write-census` inside the ultralytics venv.
"""
import argparse
import json
import math
import os
import re
import sys

PEAK_MAC_S = 16 * 512 * 1.0e9  # 16 cores x 512 int8 MAC / cycle x 1 GHz (= 16.4 TOPS)
DDR_RD = 11.5e9  # B/s, whole array, measured (memory aie2ps-board-limits)
DDR_MIX = 8.0e9  # B/s, mixed read + write, the cost model's fitted cap
LINE = 64
DM_BANK = 0x2000
ARENA0, ARENA1 = 0x71600, 0x80000
SLACK = 512


def ceil_div(a, b):
    return -(-a // b)


# ---- op taxonomy ------------------------------------------------------------------------

GROUPS = ["matrix", "dot / element-wise", "reduction", "view", "shape / transpose"]
GROUP_OF = {  # graph op (or engine sub-op) -> group, and how the engine runs it
    "conv": ("matrix", "engine layer (yk1 / yk31 / yk32), VMAC 8x8x8"),
    "dwconv": ("dot / element-wise", "engine layer (ykdw): per-channel 9-tap dot on the vector unit"),
    "attn.qk": ("matrix", "inside the ykatt layer: S = q^T k"),
    "attn.pv": ("matrix", "inside the ykatt layer: e'V"),
    "attn.softmax": ("reduction", "inside the ykatt layer: row max, LUT exp, row sum (integer softmax)"),
    "maxpool": ("reduction", "engine layer (ykpu): SPPF chain as 5/9/13 clipped windows"),
    "add": ("dot / element-wise", "fused into the producing conv's epilogue (addend stream)"),
    "requant+silu": ("dot / element-wise", "fused into every conv epilogue (vector requant + LUT)"),
    "slice": ("view", "no layer: a channel-block offset into the producer's DDR buffer"),
    "concat": ("view", "no layer: producers write straight into the concat buffer"),
    "upsample": ("shape / transpose", "engine layer (ykpu): each output row pair reads one input row"),
    "attn.transpose": ("shape / transpose", "inside ykatt: K transposed on the core (aie::transpose)"),
    "s2.deinterleave": ("shape / transpose", "inside yk32: even / odd input columns split per row"),
    "input.layout": ("shape / transpose", "host: int8 [3][640][640] -> P8 [CB][H+2][W+2][8]"),
}


def write_census(model_path, out):
    """In the ultralytics venv: count the graph's ops (and MACs) per op type."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import yolo_graph as yg

    g = yg.build(yg.load_model(model_path))
    cen = {}
    for op in g.ops:
        t = op["op"]
        C, H, W = g.shapes[op["out"]]
        macs = 0
        if t == "conv":
            cin = g.shapes[op["ins"][0]][0]
            t = "dwconv" if op["groups"] > 1 else "conv"
            macs = C * H * W * (cin // op["groups"]) * op["k"] ** 2
        if t == "attn":
            n = H * W
            macs = op["heads"] * n * n * (op["kd"] + op["hd"])
        e = cen.setdefault(t, dict(count=0, macs=0, out_bytes=0))
        e["count"] += 1
        e["macs"] += macs
        e["out_bytes"] += C * H * W
    json.dump(cen, open(out, "w"), indent=1)
    print(f"wrote {out}: {cen}")


# ---- board log ---------------------------------------------------------------------------

TIME_RE = re.compile(
    r"YE time layer\s+(\d+) k(\d+) s(\d+) (\w+)\s+(\w+)\s+([\d.]+) us\s+([\d.]+)% \| host arm\s+([\d.]+) sync\s+([\d.]+)"
    r" \| busy\s+([\d.]+) compute\s+([\d.]+) drain\s+([\d.]+)")


def parse_log(path):
    t, ph, summ = {}, {}, {}
    for line in open(path, errors="replace"):
        m = TIME_RE.search(line)
        if m:
            t[int(m.group(1))] = dict(us=float(m.group(6)), arm=float(m.group(8)), sync=float(m.group(9)),
                                      busy=float(m.group(10)), compute=float(m.group(11)))
        m = re.search(r"YE phase (.+?)\s+([\d.]+) us per image", line)
        if m:
            ph[m.group(1).strip()] = float(m.group(2))
        m = re.search(r"PERF SUMMARY .* best ([\d.]+) ms per image", line)
        if m:
            summ["ms"] = float(m.group(1))
        m = re.search(r"YE batch: (\d+)", line)
        if m:
            summ["batch"] = int(m.group(1))
    return t, ph, summ


# ---- per-layer model ----------------------------------------------------------------------


def layer_traffic(L, bufs):
    """DDR bytes per image: input as the shim BDs read it (incl. halo re-reads), the unique
    input, output, addend."""
    p = L["plan"]
    I, O = bufs[L["in_buf"]], bufs[L["out_buf"]]
    cin, hin, win = L["in_shape"]
    cout, ho, wo = L["out_shape"]
    rows_in = p["G"] * p["ROWS_IN"] if p["sched"] == "chunk" else p["ROWS_IN"]
    if L["kind"] == "attn":
        rd = 4 * (p["CBI"] * hin * win * 8)  # every mesh row reads q (its share), k, v: ~ the whole qkv
    elif L["kind"] == "pool":
        rd = 4 * p["CBI"] * hin * win * 8
    else:
        rd = 4 * rows_in * p["CBI"] * p["RINPX"] * 8
    uniq = ceil_div(cin, 8) * hin * win * 8
    wr = ceil_div(cout, 8) * ho * wo * 8
    add = wr if L.get("add_buf", -1) >= 0 else 0
    return dict(rd=rd, uniq=uniq, wr=wr, add=add)


def layer_macs(L):
    cin, hin, win = L["in_shape"]
    cout, ho, wo = L["out_shape"]
    k = L["k"]
    if L["kind"] == "conv":
        return cout * ho * wo * cin * k * k
    if L["kind"] == "dw":
        return cout * ho * wo * 9
    if L["kind"] == "attn":
        p = L["plan"]
        n = hin * win
        return n * n * cout * 2  # q^T k + e'V over all heads (kd = hd / 2: ~2 x n^2 x C)
    return 0


def active_cores(L):
    return 4 * sum(1 for c in L["plan"]["cores"] if c["co"])


def classify(L, bufs, meas):
    tr = layer_traffic(L, bufs)
    macs = layer_macs(L)
    ideal = macs / (active_cores(L) * 512 * 1e9) * 1e6  # us, on the cores the plan uses
    ideal16 = macs / PEAK_MAC_S * 1e6
    ddr = ((tr["rd"] + tr["add"]) / DDR_RD + tr["wr"] / DDR_MIX) * 1e6
    m = meas or {}
    us = m.get("us", float("nan"))
    busy, comp = m.get("busy", 0.0), m.get("compute", 0.0)
    # a partition of the layer's wall time (core 0 of the first active column, per image):
    # compute = cycles in the MAC / epilogue routines, data = the core waiting on its streams
    # (input, weights, output back-pressure), overhead = wall outside the core's run (host
    # arm, ack round trips, kernel variant loads, fill / drain)
    terms = dict(compute=busy, data=max(0.0, comp - busy), overhead=max(0.0, us - max(comp, busy)))
    bound = max(terms, key=terms.get)
    return dict(tr=tr, macs=macs, ideal=ideal, ideal16=ideal16, ddr=ddr, us=us, busy=busy, comp=comp, terms=terms,
                bound=bound)


# ---- DDR line efficiency ------------------------------------------------------------------


def runs_for_layer(L, bufs, wst_of, base_off):
    """(start, length) byte runs of the layer's shim reads and writes, per image."""
    p = L["plan"]
    I, O = bufs[L["in_buf"]], bufs[L["out_buf"]]
    rd, wr = [], []
    k, s = L["k"], L["s"]
    pad = 1 if k == 1 else 0
    if L["kind"] in ("attn", "pool"):
        return rd, wr  # whole-plane reads: full rows, same accounting as a 1x1 conv
    wi, wo_ = wst_of(I), wst_of(O)
    plane_i = (I["H"] + 2) * wi * 8
    plane_o = (O["H"] + 2) * wo_ * 8
    up = L["kind"] == "up"
    for r in range(4):
        orow0 = 0 if p["spatial"] == "cols" else r * p["ROWS"]
        ocol0 = r * p["NPX"] if p["spatial"] == "cols" else 0
        x0 = ocol0 // 2 + 1 if up else ocol0 * s + pad
        y0 = orow0 // 2 + 1 if up else orow0 * s + pad
        G = p["G"] if p["sched"] == "chunk" else 1
        gstep = p["R"] // 2 if up else p["R"] * s
        for g in range(G):
            for y in range(p["ROWS_IN"]):
                for b in range(p["CBI"]):
                    a = base_off + (L["in_blk"] + b) * plane_i + ((y0 + g * gstep + y) * wi + x0) * 8
                    rd.append((a, p["RINPX"] * 8))
        for y in range(p["ROWS"]):
            for b in range(ceil_div(L["out_shape"][0], 8)):
                a = base_off + (L["out_blk"] + b) * plane_o + ((orow0 + 1 + y) * wo_ + ocol0 + 1) * 8
                wr.append((a, p["NPX"] * 8))
    return rd, wr


def line_eff(runs):
    useful = sum(n for _, n in runs)
    lines = sum((a + n - 1) // LINE - a // LINE + 1 for a, n in runs)
    partial = sum((a % LINE != 0) + ((a + n) % LINE != 0) for a, n in runs)
    return useful, lines * LINE, partial


# ---- core data-memory banks --------------------------------------------------------------


def arena(L, align):
    p = L["plan"]
    co = max(c["co"] for c in p["cores"])
    out_b = p["OSLOT"] * p["RPP"] * co * (p["NPX"] * 8 if L["kind"] == "attn" else p["MBe"] * 64)
    segs = [("W", p["wmem"]), ("RING", p["NSLOT"] * p["SLOT"] + SLACK), ("ACC", p["acc"]), ("OUT", out_b),
            ("RES", p["res"]), ("TRASH", p["trash"])]

    def place(start, al):
        a, d = start, {}
        for k, n in segs:
            if k in al and n:
                a = ceil_div(a, DM_BANK) * DM_BANK
            d[k], a = (a, n), a + n
        return d, a

    tries = [(ceil_div(ARENA0, DM_BANK) * DM_BANK, {"W", "RING", "ACC", "OUT", "RES"}),
             (ARENA0, {"RING", "ACC", "OUT", "RES"}), (ARENA0, {"RING", "OUT"}), (ARENA0, set())]
    for i, (st, al) in enumerate(tries if align else tries[-1:]):
        d, end = place(st, al)
        if end <= ARENA1:
            return d, (i if align else 3)
    return d, -1


def banks(a, n):
    return set(range((a - 0x70000) // DM_BANK, (a + n - 1 - 0x70000) // DM_BANK + 1)) if n > 0 else set()


def bank_conflicts(L, align):
    d, lvl = arena(L, align)
    b = {k: banks(*v) for k, v in d.items()}
    # pairs touched in the same cycles: MAC loop loads W + RING; input DMA writes RING
    # while the epilogue writes OUT and the output DMA reads it
    return dict(w_ring=bool(b["W"] & b["RING"]), ring_out=bool(b["RING"] & b["OUT"]),
                acc_out=bool(b["ACC"] & b["OUT"]), level=lvl)


# ---- report ------------------------------------------------------------------------------


def kind_group(L):
    return {"conv": "matrix", "dw": "dot / element-wise", "pool": "reduction", "up": "shape / transpose",
            "attn": "matrix"}[L["kind"]]


def report(net, log, census, md):
    j = json.load(open(os.path.join(net, "ye_net.json")))
    bufs = j["bufs"]
    layers = j["layers"]
    t, ph, summ = parse_log(log) if log else ({}, {}, {})
    out = []
    P = out.append
    P(f"# yolo engine performance report: `{os.path.basename(os.path.normpath(net))}`"
      + (f", log `{os.path.basename(log)}`" if log else ""))
    P("")
    tot_mac = sum(layer_macs(L) for L in layers)
    if summ.get("ms"):
        ms = summ["ms"]
        P(f"Measured **{ms:.3f} ms per image** (B = {summ.get('batch', '?')}): {2 * tot_mac / ms / 1e9:.3f} TOPS = "
          f"**{100 * tot_mac / (ms * 1e-3) / PEAK_MAC_S:.2f} %** of the 16.4 TOPS peak "
          f"({tot_mac / 1e9:.2f} GMAC; ideal at peak {tot_mac / PEAK_MAC_S * 1e3:.3f} ms).")
        P("")
    if ph:
        P("## Host-side phases (per image)")
        P("")
        P("| phase | us | share |")
        P("|---|---|---|")
        tot = sum(ph.values())
        for k, v in ph.items():
            P(f"| {k} | {v:.0f} | {100 * v / tot:.1f} % |")
        P("")
    rows = [(i, L, classify(L, bufs, t.get(i))) for i, L in enumerate(layers)]
    # bound split
    P("## What bounds each layer")
    P("")
    P("Each layer's wall time per image, partitioned: **compute** = core cycles inside the MAC + epilogue "
      "routines (kernel stamp `busy`); **data** = the core waiting on its streams (`compute - busy`: input, "
      "weights, output back-pressure); **overhead** = wall time outside the core's run (host arm, ack round "
      "trips, kernel variant loads, fill / drain). A layer is *bound* by its largest part.")
    P("")
    have = [r for r in rows if not math.isnan(r[2]["us"])]
    base_off = 0
    hpath = os.path.join(net, "ye_net.h")
    if os.path.exists(hpath):
        m = re.search(r"#define YE_BUF_BASE_OFF (\d+)", open(hpath).read())
        base_off = int(m.group(1)) if m else 0
    if have:
        wall = sum(r[2]["us"] for r in have)
        agg = {k: sum(r[2]["terms"][k] for r in have) for k in ("compute", "data", "overhead")}
        cnt = {k: sum(1 for r in have if r[2]["bound"] == k) for k in agg}
        P("| bound | layers | time attributed (us) | share of wall |")
        P("|---|---|---|---|")
        for k in agg:
            P(f"| {k} | {cnt[k]} | {agg[k]:.0f} | {100 * agg[k] / wall:.1f} % |")
        P(f"| ideal MAC (16 cores at peak) | | {sum(r[2]['ideal16'] for r in have):.0f} | "
          f"{100 * sum(r[2]['ideal16'] for r in have) / wall:.1f} % |")
        P("")
    # op groups
    P("## Op groups")
    P("")
    if census:
        cen = json.load(open(census))
        P("Graph ops (yolo_graph, before lowering) and how the engine runs each:")
        P("")
        P("| op | group | count | GMAC | engine |")
        P("|---|---|---|---|---|")
        for op, e in sorted(cen.items(), key=lambda kv: -kv[1]["macs"]):
            key = {"attn": "attn.qk", "maxpool": "maxpool"}.get(op, op)
            grp, how = GROUP_OF.get(key, ("?", "?"))
            P(f"| {op} | {grp} | {e['count']} | {e['macs'] / 1e9:.3f} | {how} |")
        P("| requant + SiLU | dot / element-wise | per conv | 0 | fused into every conv epilogue |")
        P("| softmax | reduction | per attn | 0 | inside the ykatt layer |")
        P("| K transpose, s2 deinterleave | shape / transpose | | 0 | on the core, inside the layer |")
        P("")
    P("Engine layers per group (measured):")
    P("")
    P("| group | layers | GMAC | wall us | share | MAC util | compute | data | overhead |")
    P("|---|---|---|---|---|---|---|---|---|")
    wall_all = sum(r[2]["us"] for r in have) if have else 1
    for gname in GROUPS:
        rs = [r for r in have if kind_group(r[1]) == gname]
        if not rs:
            continue
        w = sum(r[2]["us"] for r in rs)
        mac = sum(r[2]["macs"] for r in rs)
        c = {k: sum(1 for r in rs if r[2]["bound"] == k) for k in ("compute", "data", "overhead")}
        P(f"| {gname} | {len(rs)} | {mac / 1e9:.3f} | {w:.0f} | {100 * w / wall_all:.1f} % | "
          f"{100 * mac / (w * 1e-6) / PEAK_MAC_S:.2f} % | {c['compute']} | {c['data']} | {c['overhead']} |")
    P("")
    # DDR
    P("## DDR traffic and 64 B line efficiency (per image)")
    P("")
    tr = {k: sum(r[2]["tr"][k] for r in rows) for k in ("rd", "uniq", "wr", "add")}
    P(f"Reads {tr['rd'] / 1e6:.1f} MB (unique {tr['uniq'] / 1e6:.1f} MB: re-read factor "
      f"{tr['rd'] / max(tr['uniq'], 1):.2f}, i.e. **{100 * (1 - tr['uniq'] / max(tr['rd'], 1)):.0f} % of reads would "
      f"hit an on-chip cache**), writes {tr['wr'] / 1e6:.1f} MB, addends {tr['add'] / 1e6:.1f} MB. "
      f"Floor at 11.5 GB/s read + 8 GB/s write: "
      f"{((tr['rd'] + tr['add']) / DDR_RD + tr['wr'] / DDR_MIX) * 1e3:.2f} ms.")
    P("")
    for name, wst_of, base in (("row pitch W + 2 (before)", lambda b: b["W"] + 2, 0),
                               ("64 B-aligned (pitch roundup(W + 2, 8), base + 56)",
                                lambda b: ceil_div(b["W"] + 2, 8) * 8, 56)):
        name += " <- this net" if (base == base_off) else ""
        ur = lr = ur_p = uw = lw = uw_p = 0
        for i, L in enumerate(layers):
            rd, wr = runs_for_layer(L, bufs, wst_of, base)
            a, b_, c = line_eff(rd)
            ur, lr, ur_p = ur + a, lr + b_, ur_p + c
            a, b_, c = line_eff(wr)
            uw, lw, uw_p = uw + a, lw + b_, uw_p + c
        P(f"- {name}: read line efficiency **{100 * ur / max(lr, 1):.1f} %**, write line efficiency "
          f"**{100 * uw / max(lw, 1):.1f} %** ({uw_p} partial-line write edges / {ur_p} read edges)")
    P("")
    # banks
    P("## Core data-memory banks (8 x 8 KB)")
    P("")
    for align in (False, True):
        cs = [bank_conflicts(L, align) for L in layers]
        lv = [c["level"] for c in cs]
        P(f"- {'bank-aligned arena' if align else 'packed arena (before)'}: W/RING share a bank in "
          f"**{sum(c['w_ring'] for c in cs)}** / {len(cs)} layers, RING/OUT in **{sum(c['ring_out'] for c in cs)}**, "
          f"ACC/OUT in {sum(c['acc_out'] for c in cs)}"
          + (f"; layout level used: all aligned {lv.count(0)}, W packed {lv.count(1)}, RING+OUT only {lv.count(2)}, "
             f"packed {lv.count(3)}" if align else ""))
    P("")
    # per layer table
    P("## Per layer")
    P("")
    P("| # | name | kind | GMAC | ideal us | busy us | core us | DDR us | wall us | bound | MAC util |")
    P("|---|---|---|---|---|---|---|---|---|---|---|")
    for i, L, c in rows:
        util = 100 * c["macs"] / (c["us"] * 1e-6) / PEAK_MAC_S if c["us"] == c["us"] and c["us"] else 0
        P(f"| {i} | {L['name']} | {L['kind']} k{L['k']}s{L['s']} | {c['macs'] / 1e9:.4f} | {c['ideal']:.1f} | "
          f"{c['busy']:.1f} | {c['comp']:.1f} | {c['ddr']:.1f} | {c['us']:.1f} | {c['bound']} | {util:.1f} % |")
    P("")
    text = "\n".join(out)
    if md:
        open(md, "w").write(text + "\n")
    print(text)


WAIT_RE = re.compile(r"YE wait layer\s+(\d+) .*?in\s+([\d.]+) out\s+([\d.]+) w\s+([\d.]+) go\s+([\d.]+)")
DDR_MIXED_MEAS = 7.5e9  # B/s, measured read + write together (D2 probe): what a layer that does both gets


def overlap_table(net, log, cap=DDR_MIXED_MEAS, md=None):
    """Per layer: data time (DDR bytes / cap), core work, perfect-overlap bound, fully-serial sum,
    measured wall and the gap. Core work = layer cycles minus the measured lock waits of a
    KDEFS=YE_WAITS build ("YE wait layer"); busy (conv_row) where the variant is not instrumented."""
    j = json.load(open(os.path.join(net, "ye_net.json")))
    L, B = j["layers"], j["bufs"]
    t, _, summ = parse_log(log)
    w = {}
    for line in open(log, errors="replace"):
        m = WAIT_RE.search(line)
        if m:
            w[int(m.group(1))] = [float(x) for x in m.groups()[1:]]
    out = ["| # | layer | kind | MB | data us | core us | max | data+core | actual us | gap us | overlap | in / out / w / go wait us | verdict |",
           "|---|---|---|---|---|---|---|---|---|---|---|---|---|"]
    tot = dict(d=0.0, c=0.0, mx=0.0, sm=0.0, a=0.0)
    cls = {}
    for i in sorted(t):
        l, m = L[i], t[i]
        tr = layer_traffic(l, B)
        mb = (tr["rd"] + tr["add"] + tr["wr"]) / 1e6
        d = mb * 1e6 / cap * 1e6
        wt = w.get(i, [0.0] * 4)
        core = m["compute"] - sum(wt) if sum(wt) > 0 else m["busy"]
        a = m["us"]
        mx = max(d, core)
        gap = a - mx
        ov = (d + core - a) / min(d, core) if min(d, core) > 0 else float("nan")
        verdict = ("n/a (no core stamp)" if core <= 0 else "overlapped" if gap <= 0.15 * mx else
                   "partly serial" if ov > 0.3 else "serial")
        c = cls.setdefault(verdict, [0, 0.0, 0.0])
        c[0] += 1
        c[1] += a
        c[2] += gap
        kind = l["kind"] + (f" k{l['k']}s{l['s']}" if l["kind"] in ("conv", "dw") else "")
        out.append(f"| {i} | {l['name']} | {kind} | {mb:.2f} | {d:.1f} | {core:.1f} | {mx:.1f} | {d + core:.1f} | "
                   f"{a:.1f} | {gap:+.1f} | {ov:.2f} | {' / '.join(f'{x:.0f}' for x in wt)} | {verdict} |")
        for k, v in (("d", d), ("c", core), ("mx", mx), ("sm", d + core), ("a", a)):
            tot[k] += v
    out.append(f"| | **total** | | | **{tot['d']:.0f}** | **{tot['c']:.0f}** | **{tot['mx']:.0f}** | "
               f"**{tot['sm']:.0f}** | **{tot['a']:.0f}** | **{tot['a'] - tot['mx']:+.0f}** | | | |")
    out += ["", "| verdict | layers | actual us | gap us |", "|---|---|---|---|"]
    out += [f"| {k} | {v[0]} | {v[1]:.0f} | {v[2]:+.0f} |" for k, v in sorted(cls.items())]
    out.append(f"\nrun: {summ.get('ms', 0):.3f} ms / image; data at {cap / 1e9:.1f} GB/s")
    text = "\n".join(out)
    if md:
        open(md, "w").write(text + "\n")
    print(text)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--net")
    ap.add_argument("--log")
    ap.add_argument("--graph-census")
    ap.add_argument("--md")
    ap.add_argument("--write-census", nargs=2, metavar=("MODEL", "OUT"))
    ap.add_argument("--overlap", action="store_true",
                    help="per-layer compute vs data-movement overlap table (best with a KDEFS=YE_WAITS log)")
    ap.add_argument("--cap", type=float, default=DDR_MIXED_MEAS / 1e9, help="--overlap DDR cap, GB/s")
    a = ap.parse_args()
    if a.overlap:
        overlap_table(a.net, a.log, a.cap * 1e9, a.md)
        return
    if a.write_census:
        write_census(*a.write_census)
        return
    report(a.net, a.log, a.graph_census, a.md)


if __name__ == "__main__":
    main()
