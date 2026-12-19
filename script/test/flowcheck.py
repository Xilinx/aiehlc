#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""flowcheck: do routing.cc and host.cc deliver every dataflow where the dmaphop
IR says it goes?  Static, seconds, no board.

    python3 script/test/flowcheck.py aout/worklocal [--json]

Intent  : dmaphopprovenacemap.json (written from the dmaphop IR the pipeline
          actually used, so it follows AIEHLC_DMAPHOP_IR_IN): per flow the
          producer (shim MM2S channel, or core MM2S channel + packet id) and the
          consumers (core S2MM channels, or a shim S2MM channel).
Routing : routing.cc stream-switch programming, simulated: circuit connections,
          packet-switch slots / arbiters / msel, the shim mux / demux, and the
          neighbour links (master NORTH i -> slave SOUTH i of the tile above, ...).
Host    : host.cc "Create IO" comments: a DMA IO on the producer / consumer shim
          tile and channel of every flow.
A push whose producer is a MemTile (resident_mt, mtchain) starts at that MemTile's
DMA slave (its MM2S channel); it has no shim IO.

Resident: residentroutes.json (written next to routing.cc when the dataflow plan's
          residency moved routes, planresident.h residentRouteFactsJson): a
          resident input / kept operand starts at the MemTile's MM2S channel
          instead of the shim (a transit input: the shim stream ends at the
          MemTile's S2MM capture channel, the MemTile feeds the consumers), a
          resident output ends at the MemTile's S2MM channel. The provenance map
          keeps the shim ends; without this file those routes read as missing.
          In program scope (multi-kernel) routing.cc, the map and this file are
          the LAST kernel's (routing() + every kernel's routing_<k>.inc).

A flow passes when the endpoints its data reaches are exactly its consumers, no
other flow reaches them, and host.cc has the shim IO. Exit 0 = consistent.
Why: RoutingHWVerify only checks that neighbour ports pair up; an edited dmaphop
IR (doc/design/routing_ir_reentry.md) built with 0 errors there and computed wrong
data on the board because flows were re-paired.

Shim channel <-> stream port: MM2S ch0 -> SOUTH 3, ch1 -> SOUTH 7; S2MM ch0 <-
SOUTH 1, ch1 <- SOUTH 3 on Gen5 (AIE2PS), SOUTH 2 / 3 otherwise (the ports the
driver accepts, in channel order; matches every board-verified build).
"""
import argparse
import json
import re
import sys
from collections import defaultdict, deque
from pathlib import Path

LOC = r"XAie_TileLoc\((\d+),\s*(\d+)\)"
NEIGHBOUR = {"NORTH": (0, 1, "SOUTH"), "SOUTH": (0, -1, "NORTH"), "EAST": (1, 0, "WEST"), "WEST": (-1, 0, "EAST")}


def shim_ports(aie_gen):
    mm2s = {0: 3, 1: 7}
    s2mm = {0: 1, 1: 3} if aie_gen in ("Gen5", "AIE2PS") else {0: 2, 1: 3}
    return mm2s, s2mm


class Switches:
    """routing.cc as a port graph."""

    def __init__(self, text):
        self.circuit = defaultdict(list)    # (c,r,slvT,slvI) -> [(c,r,mstT,mstI)]
        self.pkt_slave = set()               # (c,r,slvT,slvI) in packet mode
        self.slots = defaultdict(list)       # (c,r,slvT,slvI) -> [(id, mask, msel, arbiter)]
        self.pkt_master = defaultdict(list)  # (c,r) -> [(mstT, mstI, arbiter, mselEn)]
        self.shim_in = set()                 # (c, port): shim DMA -> stream mux
        self.shim_out = set()                # (c, port): stream -> shim DMA demux
        self.pl_in = set()                   # (c, port): PL -> AIE interface (XAie_PlToAieIntfEnable)
        for line in text.splitlines():
            m = re.search(rf"XAie_StrmConnCctEnable\(\w+, {LOC}, (\w+), (\d+), (\w+), (\d+)\)", line)
            if m:
                c, r, st, si, mt, mi = int(m[1]), int(m[2]), m[3], int(m[4]), m[5], int(m[6])
                self.circuit[(c, r, st, si)].append((c, r, mt, mi))
                continue
            m = re.search(rf"XAie_StrmPktSwSlavePortEnable\(\w+, {LOC}, (\w+), (\d+)\)", line)
            if m:
                self.pkt_slave.add((int(m[1]), int(m[2]), m[3], int(m[4])))
                continue
            m = re.search(rf"XAie_StrmPktSwSlaveSlotEnable\(\w+, {LOC}, (\w+), (\d+), \d+, "
                          r"XAie_PacketInit\((\d+), \d+\), (\d+), (\d+), (\d+)\)", line)
            if m:
                key = (int(m[1]), int(m[2]), m[3], int(m[4]))
                self.slots[key].append((int(m[5]), int(m[6]), int(m[7]), int(m[8])))
                continue
            m = re.search(rf"XAie_StrmPktSwMstrPortEnable\(\w+, {LOC}, (\w+), (\d+), \w+, (\d+), (\d+)\)", line)
            if m:
                self.pkt_master[(int(m[1]), int(m[2]))].append((m[3], int(m[4]), int(m[5]), int(m[6])))
                continue
            m = re.search(rf"XAie_PlToAieIntfEnable\(\w+, {LOC}, (\d+),", line)
            if m:
                self.pl_in.add((int(m[1]), int(m[3])))
                continue
            m = re.search(rf"XAie_EnableShimDmaToAieStrmPort\(\w+, {LOC}, (\d+)\)", line)
            if m:
                self.shim_in.add((int(m[1]), int(m[3])))
                continue
            m = re.search(rf"XAie_EnableAieToShimDmaStrmPort\(\w+, {LOC}, (\d+)\)", line)
            if m:
                self.shim_out.add((int(m[1]), int(m[3])))

    def masters_of(self, slave, pkt):
        """Master ports a word entering `slave` (with packet id `pkt`) leaves through."""
        out = list(self.circuit.get(slave, []))
        if slave in self.pkt_slave:
            if pkt is None:
                return out, f"packet-mode slave {slave} reached without a packet id"
            c, r = slave[0], slave[1]
            for sid, mask, msel, arb in self.slots.get(slave, []):
                if (pkt & mask) == (sid & mask):
                    for mt, mi, marb, msel_en in self.pkt_master.get((c, r), []):
                        if marb == arb and (msel_en >> msel) & 1:
                            out.append((c, r, mt, mi))
                    break
        return out, None

    def deliver(self, start, pkt, s2mm_port_to_ch):
        """Endpoints reachable from slave port `start`: ("core", c, r, ch) or ("shim", c, ch)."""
        seen, ends, notes = set(), set(), []
        todo = deque([start])
        while todo:
            slave = todo.popleft()
            if slave in seen:
                continue
            seen.add(slave)
            masters, note = self.masters_of(slave, pkt)
            if note:
                notes.append(note)
            for c, r, mt, mi in masters:
                if mt == "DMA":
                    ends.add(("core", c, r, mi))
                elif mt == "SOUTH" and r == 0 and (c, mi) in self.shim_out:
                    ends.add(("shim", c, s2mm_port_to_ch.get(mi, -1)))
                elif mt in NEIGHBOUR:
                    dc, dr, side = NEIGHBOUR[mt]
                    if r + dr >= 0:
                        todo.append((c + dc, r + dr, side, mi))
        return ends, notes


def host_ios(text):
    ios = set()
    for m in re.finditer(r"Create IO: channel_id=(\d+), bd_id=\d+, tile=\((\d+),(\d+)\), direction=(\w+)", text):
        ios.add((int(m[2]), int(m[3]), int(m[1]), m[4]))
    return ios


def resident_cuts(wl):
    """residentroutes.json: (col, shim channel, "mm2s" | "s2mm") -> the cut (row, mem_ch, cap_ch); the kernel."""
    f = wl / "residentroutes.json"
    if not f.is_file():
        return {}, None
    d = json.loads(f.read_text())
    return {(c["col"], c["shim_ch"], c["dir"]): c for c in d.get("cuts", [])}, d.get("kernel")


def shim_source(fid, sw, c, ch, port, cut, want, s2mm_port_to_ch, errors):
    """The sources of a push from shim (c,0) MM2S ch: the shim itself, or with a resident cut the MemTile's MM2S
    channel (and for a transit input the shim stream to the MemTile's capture channel)."""
    if cut is None or cut["cap_ch"] >= 0:
        if (c, port) not in sw.shim_in:
            errors.append(f"{fid}: shim ({c},0) MM2S ch{ch} -> SOUTH {port} is not enabled in routing.cc")
    if cut is None:
        got, notes = sw.deliver((c, 0, "SOUTH", port), None, s2mm_port_to_ch)
        return [(f"shim({c},0).mm2s{ch}", got, notes, want)]
    r, m = cut["row"], cut["mem_ch"]
    got, notes = sw.deliver((c, r, "DMA", m), None, s2mm_port_to_ch)
    out = [(f"mem({c},{r}).mm2s{m} (resident, for shim ({c},0) ch{ch})", got, notes, want)]
    if cut["cap_ch"] >= 0:  # transit: the shim's stream ends at the MemTile's capture channel
        got, notes = sw.deliver((c, 0, "SOUTH", port), None, s2mm_port_to_ch)
        out.append((f"shim({c},0).mm2s{ch} (transit)", got, notes, {("core", c, r, cut["cap_ch"])}))
    return out


def check(worklocal):
    wl = Path(worklocal)
    prov = json.loads((wl / "dmaphopprovenacemap.json").read_text())
    sw = Switches((wl / "routing.cc").read_text())
    ios = host_ios((wl / "host.cc").read_text())
    mm2s, s2mm = shim_ports(prov.get("aie_gen", ""))
    s2mm_port_to_ch = {p: ch for ch, p in s2mm.items()}
    errors, flows, owner = [], [], defaultdict(list)
    replaced = []
    cuts, kernel = resident_cuts(wl)
    used = set()
    for path in prov["communication_paths"]:
        fid = path["id"]
        if "plan_replaced" in path:  # realized by the dataflow plan; its routes are checked below
            replaced.append(fid)
            continue
        st = {s["role"]: s for s in path["stages"]}
        prod, cons = st["producer"], st["consumer"]
        if path["direction"] == "push" and prod["tile"].get("type") == "mem":
            # a MemTile-resident producer (resident_mt, mtchain): its MM2S channel is the
            # switch's DMA slave of that MemTile; no shim IO
            c, r, ch = prod["tile"]["col"], prod["tile"]["row"], prod["channel"]
            want = {("core", t["col"], t["row"], t["dma_port"]) for t in cons["tiles"]}
            got, notes = sw.deliver((c, r, "DMA", ch), None, s2mm_port_to_ch)
            sources = [(f"mem({c},{r}).mm2s{ch}", got, notes, want)]
        elif path["direction"] == "push":
            c, ch = prod["tile"]["col"], prod["channel"]
            want = {("core", t["col"], t["row"], t["dma_port"]) for t in cons["tiles"]}
            if (c, 0, ch, "MM2S") not in ios:
                errors.append(f"{fid}: host.cc creates no MM2S IO on shim ({c},0) ch{ch}")
            cut = cuts.get((c, ch, "mm2s"))
            used.add((c, ch, "mm2s")) if cut else None
            sources = shim_source(fid, sw, c, ch, mm2s.get(ch), cut, want, s2mm_port_to_ch, errors)
        else:
            c, ch = cons["tile"]["col"], cons["channel"]
            cut = cuts.get((c, ch, "s2mm"))
            want = {("shim", c, ch)} if cut is None else {("core", c, cut["row"], cut["mem_ch"])}  # (MemTile S2MM)
            if cut is None and (c, s2mm.get(ch)) not in sw.shim_out:
                errors.append(f"{fid}: SOUTH {s2mm.get(ch)} -> shim ({c},0) S2MM ch{ch} is not enabled in routing.cc")
            used.add((c, ch, "s2mm")) if cut else None
            if (c, 0, ch, "S2MM") not in ios:
                errors.append(f"{fid}: host.cc creates no S2MM IO on shim ({c},0) ch{ch}")
            sources = []
            for t in prod["tiles"]:
                got, notes = sw.deliver((t["col"], t["row"], "DMA", t["dma_port"]), t.get("pkt_id"), s2mm_port_to_ch)
                sources.append((f"core({t['col']},{t['row']}).mm2s{t['dma_port']}", got, notes, want))
        for name, got, notes, want in sources:
            for n in sorted(set(notes)):
                errors.append(f"{fid} from {name}: {n}")
            for e in got:
                owner[e].append(fid)
            missing, extra = want - got, got - want
            if missing:
                errors.append(f"{fid} from {name}: does not reach {sorted(missing)}")
            if extra:
                errors.append(f"{fid} from {name}: also reaches {sorted(extra)}")
        flows.append({"id": fid, "direction": path["direction"], "want": sorted(map(list, want)),
                      "reached": sorted({tuple(e) for _, g, _, _ in sources for e in g})})
    for i, r in enumerate(prov.get("plan_routes", [])):  # dmaphop.plan_route: the plan's own nets
        fid = f"plan_route_{i}"
        c, row, ch = r["src_col"], r["src_row"], r["src_ch"]
        want = {("core", *map(int, d.split(","))) for d in r["dsts"].split()}
        pl = r.get("src_pl", -1)
        if r["src_kind"] == "shim" and pl >= 0:  # PLIO: the PDI's PL mover enters on the shim's PL port `pl`
            if (c, pl) not in sw.pl_in:
                errors.append(f"{fid}: PL port {pl} of shim ({c},0) is not enabled in routing.cc")
            got, notes = sw.deliver((c, 0, "SOUTH", pl), None, s2mm_port_to_ch)
            sources = [(f"({c},{row}) pl{pl}", got, notes, want)]
        elif r["src_kind"] == "shim":
            cut = cuts.get((c, ch, "mm2s"))
            used.add((c, ch, "mm2s")) if cut else None
            sources = shim_source(fid, sw, c, ch, mm2s.get(ch), cut, want, s2mm_port_to_ch, errors)
            if cut is None:  # (the name of a plain plan route as before)
                sources = [(f"({c},{row}) ch{ch}",) + sources[0][1:]]
        else:
            got, notes = sw.deliver((c, row, "DMA", ch), None, s2mm_port_to_ch)
            sources = [(f"({c},{row}) ch{ch}", got, notes, want)]
        for name, got, notes, w in sources:
            for n in sorted(set(notes)):
                errors.append(f"{fid}: {n}")
            for e in got:
                owner[e].append(fid)
            if w - got:
                errors.append(f"{fid} from {name}: does not reach {sorted(w - got)}")
            if got - w:
                errors.append(f"{fid} from {name}: also reaches {sorted(got - w)}")
        flows.append({"id": fid, "direction": "plan", "want": sorted(map(list, want)),
                      "reached": sorted({tuple(e) for _, g, _, _ in sources for e in g})})
    for e, fids in owner.items():
        if len(set(fids)) > 1:
            errors.append(f"{e} is reached by several flows: {sorted(set(fids))}")
    for k in sorted(set(cuts) - used):  # a cut route no flow of the map names: the facts and the map disagree
        errors.append(f"residentroutes.json: the {k[2].upper()} cut of shim ({k[0]},0) ch{k[1]} belongs to no flow")
    return {"ok": not errors, "errors": errors, "flows": flows, "plan_replaced": replaced,
            "resident": len(used), "kernel": kernel}


def main():
    ap = argparse.ArgumentParser(description="routing.cc / host.cc vs the dmaphop IR's dataflows")
    ap.add_argument("worklocal", help="aout/worklocal of an aiehlc build (or a routing_ir check dir)")
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()
    r = check(a.worklocal)
    if a.json:
        print(json.dumps(r, indent=1))
    else:
        for e in r["errors"]:
            print("FLOWCHECK ERROR:", e)
        extra = f", {len(r['plan_replaced'])} replaced by the dataflow plan" if r["plan_replaced"] else ""
        if r["kernel"] is not None:
            extra += f", {r['resident']} through a MemTile (residency, residentroutes.json; kernel {r['kernel']})"
        print(f"flowcheck: {'OK' if r['ok'] else 'FAIL'} -- {len(r['flows'])} flows{extra}, {len(r['errors'])} error(s)")
    return 0 if r["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
