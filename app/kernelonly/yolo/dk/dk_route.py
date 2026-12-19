#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Circuit router for the dk dataflow programs: stream nets (one source, one or more
destinations) over the AIE2PS stream switches of the partition's data columns, each net a
tree of circuit connections, every master / slave port used once.

Port counts (xaie2psgbl_reginit.c):
  core     masters N6 S4 E4 W4 DMA2   slaves S6 N4 E4 W4 DMA2
  memtile  masters N6 S4 DMA6         slaves S6 N4 DMA6       (no east / west)
  shim     masters N6 S6 E4 W4        slaves S8 N4 E4 W4      (DMA: MM2S ch0/1 enter as slave
                                                               SOUTH 3/7, S2MM ch0/1 leave as
                                                               master SOUTH 1/3)
A master DIR i reaches the neighbour's slave OPP i (NORTH i -> the tile above's SOUTH i, ...).
Tiles are (rel col, row); row 0 shim, rows 1-2 memtiles, rows 3-6 cores.
"""
from collections import deque

MST = {"core": {"NORTH": 6, "SOUTH": 4, "EAST": 4, "WEST": 4, "DMA": 2},
       "mem": {"NORTH": 6, "SOUTH": 4, "DMA": 6},
       "shim": {"NORTH": 6, "SOUTH": 6, "EAST": 4, "WEST": 4}}
SLV = {"core": {"SOUTH": 6, "NORTH": 4, "EAST": 4, "WEST": 4, "DMA": 2},
       "mem": {"SOUTH": 6, "NORTH": 4, "DMA": 6},
       "shim": {"SOUTH": 8, "NORTH": 4, "EAST": 4, "WEST": 4}}
STEP = {"NORTH": (0, 1, "SOUTH"), "SOUTH": (0, -1, "NORTH"), "EAST": (1, 0, "WEST"), "WEST": (-1, 0, "EAST")}
SHIM_MM2S = {0: 3, 1: 7}  # shim MM2S channel -> its slave SOUTH port
SHIM_S2MM = {0: 1, 1: 3}  # shim S2MM channel -> its master SOUTH port


def kind(row):
    return "shim" if row == 0 else "mem" if row <= 2 else "core"


class Router:
    def __init__(self, cols=(1, 2, 3, 4), rows=7):
        self.cols, self.rows = cols, rows
        self.used_m, self.used_s = set(), set()  # (col, row, dir, idx)
        self.conns = []                          # (col, row, slave dir, idx, master dir, idx)

    def free_m(self, t, d, i):
        return (t[0], t[1], d, i) not in self.used_m

    def free_s(self, t, d, i):
        return (t[0], t[1], d, i) not in self.used_s

    def net(self, src, dsts, name=""):
        """src: (tile, slave dir, idx); dsts: [(tile, master dir, idx)]. Adds the circuits."""
        (st, sd, si) = src
        assert self.free_s(st, sd, si), f"{name}: source slave {src} taken"
        self.used_s.add((st[0], st[1], sd, si))
        tree = {st: (sd, si)}  # tile -> its entering slave for this net
        for dst in dsts:
            path = self._bfs(tree, dst, name)
            for (t, sdir, sidx, mdir, midx) in path:
                self.used_m.add((t[0], t[1], mdir, midx))
                self.conns.append((t[0], t[1], sdir, sidx, mdir, midx))
                if mdir in STEP:
                    dx, dy, opp = STEP[mdir]
                    nt = (t[0] + dx, t[1] + dy)
                    self.used_s.add((nt[0], nt[1], opp, midx))
                    tree[nt] = (opp, midx)

    def _bfs(self, tree, dst, name):
        (dt, dd, di) = dst
        start = deque()
        prev, seen = {}, set(tree)
        for t, (sd, si) in tree.items():
            start.append((t, sd, si))
            prev[(t, sd, si)] = None
        while start:
            cur = start.popleft()
            t, sd, si = cur
            if t == dt and self.free_m(t, dd, di):
                path = [(t, sd, si, dd, di)]
                p = prev[cur]
                while p is not None:
                    path.append(p[1])
                    p = prev[p[0]]
                return path[::-1]
            k = kind(t[1])
            for mdir, (dx, dy, opp) in STEP.items():
                if mdir not in MST[k]:
                    continue
                nt = (t[0] + dx, t[1] + dy)
                if nt[0] not in self.cols or not (0 <= nt[1] < self.rows):
                    continue
                if mdir not in ("NORTH", "SOUTH") and kind(nt[1]) == "mem":
                    continue
                if opp not in SLV[kind(nt[1])]:
                    continue
                for i in range(min(MST[k][mdir], SLV[kind(nt[1])][opp])):
                    if not self.free_m(t, mdir, i) or not self.free_s(nt, opp, i):
                        continue
                    if nt in seen:
                        continue  # a net enters a tile once
                    seen.add(nt)
                    state = (nt, opp, i)
                    prev[state] = (cur, (t, sd, si, mdir, i))
                    start.append(state)
        raise RuntimeError(f"{name}: no route to {dst}")
