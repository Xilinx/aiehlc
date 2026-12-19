#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Stream-switch port inventory of a live yolo engine (F0 of yolo26m_fabric_plan.md).

    python3 switch_inventory.py <board log> [--tag after-layer0] [--params xaie2psgbl_params.h]

The log comes from an `eng` build with -DYE_DUMP_SWITCH: "YE SW <col> <row> <P|M|C>
<M|S|T> <offset> <value>" lines, the non-zero master / slave / slot registers of
every tile in the partition (routing.cc + mt_route + the control-plane planner,
which only exist at run time). Register names and field layout come from the
driver's params header, so nothing about the AIE2PS port map is hard-coded here.

Prints, per tile, every enabled port (circuit: master <- slave; packet: slots), then
per tile and direction how many masters / slaves are used of how many exist -- the
budget the new fabric's paths must fit in.
"""
import argparse
import collections
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
PARAMS = REPO / "thirdparty/alib/internal/xaiengine/xaie2psgbl_params.h"
MODULE = {"C": "CORE_MODULE", "M": "MEM_TILE_MODULE", "P": "PL_MODULE"}


def port_maps(params):
    """module -> {'M': {off: name}, 'S': {off: name}, 'T': {off: (slave, slot)}}"""
    txt = params.read_text()
    out = {}
    for k, mod in MODULE.items():
        base = 0xB0000 if k == "M" else 0x3F000  # register windows: masters, slaves, slots
        win = lambda off, lo, hi: base + lo <= off < base + hi  # noqa: E731 (field defines are not addresses)
        m, s, t = {}, {}, {}
        for name, off in re.findall(rf"#define XAIE2PSGBL_{mod}_STREAM_SWITCH_MASTER_CONFIG_(\w+)\s+(0x[0-9A-F]+)U", txt):
            if win(int(off, 16), 0, 0x100):
                m[int(off, 16)] = name
        for name, off in re.findall(rf"#define XAIE2PSGBL_{mod}_STREAM_SWITCH_SLAVE_CONFIG_(\w+)\s+(0x[0-9A-F]+)U", txt):
            if win(int(off, 16), 0x100, 0x200):
                s[int(off, 16)] = name
        for name, slot, off in re.findall(rf"#define XAIE2PSGBL_{mod}_STREAM_SWITCH_SLAVE_(\w+?)_SLOT(\d)\s+(0x[0-9A-F]+)U", txt):
            if win(int(off, 16), 0x200, 0x400):
                t[int(off, 16)] = (name, int(slot))
        # slave index (a circuit master's CONFIGURATION field) = position in offset order
        sidx = {i: n for i, (_, n) in enumerate(sorted(s.items()))}
        out[k] = dict(M=m, S=s, T=t, sidx=sidx)
    return out


def direction(name):
    for d in ("NORTH", "SOUTH", "EAST", "WEST", "DMA", "TILE_CTRL", "FIFO", "AIE_CORE", "TRACE", "UCONTROLLER"):
        if name.startswith(d):
            return d
    return name


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("--tag", default="after-layer0")
    ap.add_argument("--params", default=str(PARAMS))
    a = ap.parse_args()
    maps = port_maps(Path(a.params))
    lines, on = [], False
    for l in open(a.log, errors="replace"):
        if l.startswith("YE SWITCH DUMP BEGIN"):
            on = l.split()[-1] == a.tag
        elif l.startswith("YE SWITCH DUMP END"):
            on = False
        elif on and l.startswith("YE SW "):
            _, _, c, r, k, g, off, v = l.split()
            lines.append((int(c), int(r), k, g, int(off, 16), int(v, 16)))
    if not lines:
        sys.exit(f"no 'YE SW' lines for tag {a.tag} in {a.log}")
    tiles = collections.defaultdict(lambda: dict(M=[], S=[], T=[]))
    for c, r, k, g, off, v in lines:
        tiles[(c, r, k)][g].append((off, v))
    budget = collections.defaultdict(lambda: [0, 0])  # (kind, dir) -> total ports, per kind
    for k, mp in maps.items():
        for g in "MS":
            for name in mp[g].values():
                budget[(k, g, direction(name))][0] += 1
    used_by_dir = collections.defaultdict(dict)
    for (c, r, k), regs in sorted(tiles.items()):
        mp = maps[k]
        print(f"== tile col {c} row {r} ({'shim' if k == 'P' else 'memtile' if k == 'M' else 'core'})")
        cnt = collections.Counter()
        for off, v in regs["M"]:
            if not v >> 31:
                continue
            n = mp["M"].get(off, hex(off))
            cnt[("M", direction(n))] += 1
            if v >> 30 & 1:
                print(f"   master {n:12s} packet  msel_en {(v >> 3) & 0xF:#x} arb {v & 7}"
                      f"{'  drop-hdr' if v >> 7 & 1 else ''}")
            else:
                print(f"   master {n:12s} <- {mp['sidx'].get(v & 0x7F, v & 0x7F)}")
        for off, v in regs["S"]:
            if not v >> 31:
                continue
            n = mp["S"].get(off, hex(off))
            cnt[("S", direction(n))] += 1
            print(f"   slave  {n:12s} {'packet' if v >> 30 & 1 else 'circuit'}")
        for off, v in regs["T"]:
            if not v >> 8 & 1:
                continue
            sn, sl = mp["T"].get(off, (hex(off), -1))
            print(f"   slot   {sn:12s} #{sl} id {(v >> 24) & 0x1F:2d} mask {(v >> 16) & 0x1F:#04x} "
                  f"msel {(v >> 4) & 3} arb {v & 7}")
        used_by_dir[(c, r, k)] = cnt
    print("\n== port budget: used / available (masters | slaves) per direction")
    for (c, r, k), cnt in sorted(used_by_dir.items()):
        parts = []
        for d in ("NORTH", "SOUTH", "EAST", "WEST", "DMA"):
            tm = budget[(k, "M", d)][0]
            ts = budget[(k, "S", d)][0]
            if tm or ts:
                parts.append(f"{d[0]} {cnt[('M', d)]}/{tm}|{cnt[('S', d)]}/{ts}")
        print(f"   col {c} row {r} {'PMC'['PMC'.index(k)]}: " + "  ".join(parts))


if __name__ == "__main__":
    main()
