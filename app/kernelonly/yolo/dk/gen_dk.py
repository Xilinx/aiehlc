#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""dk program generator (yolo26m_dataflow_engine.md): places layers on cores, lays out
each core's arena, writes every core's dk_desc (dk_desc.h), lock inits, core BDs and
stream circuits into dk_prog.h; the host (dk/host.cc) only loads it.

--plan s4a: yolo26m model.2.m.0 minus its first/last 1x1 -- L3 = m.0.cv1 and L8 = m.0.cv2 (both
read s6, broadcast from the shim), the bottleneck chain L4 .. L7 (two residual adds) and
L9 = m.0.cv3 over cat(a13, c14). Input s6 from DDR, output c16 to DDR.
--plan s4b (default): the whole of model.2 on 15 cores + one memtile concat ring (plan_s4b).

    YOLO_CONFIG_DIR=$PWD/cfg ./venv/bin/python ../../app/kernelonly/yolo/dk/gen_dk.py \
        --model yolo26m.pt [--plan s4a|s4b] --out dk_prog.h   (in worklocal/yolo26)
"""
import argparse
import glob
import os
import sys

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
import yolo_graph as yg  # noqa: E402
import yolo_quant as yq  # noqa: E402

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

W = 160
BLK = W * 8            # aligned row block
BLKP = (W + 16) * 8    # padded row block: 8 + 160 + 8 px
ARENA = 0x71000
OWN, WEST, NORTH, SOUTH = 48, 16, 32, 0
WIN_OFF = {OWN: 0, WEST: 0x20000, NORTH: 0x10000, SOUTH: 0x30000}  # neighbour addr = own addr - off
LK_IN_EMPTY, LK_IN_FULL, LK_M_EMPTY, LK_M_FULL, LK_S_EMPTY, LK_S_FULL = 0, 1, 2, 3, 4, 5
NDESC = 157


def passes(d, k):
    """Weight passes (engine chunk layout) of a conv: 128 B {B, M} + [tap][kc][nb][8 ci][8 co]."""
    wq = d["wq"]
    co, ci = wq.shape[:2]
    cb = (ci + 7) // 8
    out = bytearray()
    for pp in range(co // 16):
        prm = bytearray(128)
        for i in range(16):
            ch = pp * 16 + i
            prm[4 * i : 4 * i + 4] = int(d["B"][ch]).to_bytes(4, "little", signed=True)
            prm[64 + 2 * i : 66 + 2 * i] = int(d["M"][ch]).to_bytes(2, "little", signed=True)
        t = np.zeros((k * k, cb, 2, 8, 8), np.int64)
        for nb in range(2):
            o0 = (pp * 2 + nb) * 8
            for kc in range(cb):
                w = np.zeros((8, 8, k, k), np.int64)
                w[:, : min(8, ci - kc * 8)] = wq[o0 : o0 + 8, kc * 8 : kc * 8 + 8]
                t[:, kc, nb] = w.transpose(2, 3, 1, 0).reshape(k * k, 8, 8)
        out += bytes(prm) + t.astype(np.int8).tobytes()
    return bytes(out)


def lut_tables(lut):
    """LUT[256] -> the 4-parallel ab / cd tables (int16, each 16-entry group stored twice)."""
    l = np.asarray(lut, np.int64).astype(np.int16)
    t = np.zeros(512, np.int16)
    for j in range(16):
        t[32 * j : 32 * j + 16] = l[16 * j : 16 * j + 16]
        t[32 * j + 16 : 32 * j + 32] = l[16 * j : 16 * j + 16]
    return t.tobytes() + t.tobytes()  # ab, cd (identical)


class Core:
    def __init__(self, name, x, y):
        self.name, self.x, self.y = name, x, y
        self.top = ARENA
        self.lut_slots, self.limit = [], 0x80000
        if not os.environ.get("DK_LUT_ARENA"):  # ab first in the arena, cd last: two 16 KB banks
            self.lut_slots, self.top, self.limit = [ARENA, 0x7FC00], ARENA + 0x400, 0x7FC00
        self.blobs = []   # (addr, bytes)
        self.ins, self.ops, self.outs, self.copies = [], [], [], []
        self.locks = {}   # own lock id -> init value
        self.H, self.W = 160, 160
        self.bds = []     # (bd, addr, len, next, acq lock, rel lock, s2mm ch / mm2s ch, dir)

    def alloc(self, n, data=None):
        a = self.top
        self.top += (n + 63) // 64 * 64
        assert self.top <= self.limit, f"{self.name}: arena overflow ({self.top:#x})"
        if data is not None:
            self.blobs.append((a, bytes(data)))
        return a

    def lock(self, val):
        i = len(self.locks)
        assert i < 16, f"{self.name}: out of locks"
        self.locks[i] = val
        return i

    @property
    def tile(self):
        return (1 + self.x, 3 + self.y)  # rel col, row


def window(consumer, producer):
    """The lock base / address offset a consumer uses for a producer's memory."""
    if consumer is producer:
        return OWN
    if producer.x == consumer.x - 1 and producer.y == consumer.y:
        return WEST
    if producer.x == consumer.x and producer.y == consumer.y + 1:
        return NORTH
    if producer.x == consumer.x and producer.y == consumer.y - 1:
        return SOUTH
    raise ValueError(f"{consumer.name} cannot read {producer.name}")


def ring(core, slot, nslot, empty, full, consumers=1, brd=None):
    """An output ring in core's own memory; returns its descriptor dict."""
    addr = core.alloc(slot * nslot)
    core.locks[empty] = nslot * consumers
    core.locks[full] = 0
    o = dict(addr=addr, slot=slot, nslot=nslot, lk_empty=OWN + empty, empty_val=consumers, nfull=0,
             lk_full=[0, 0, 0, 0], brd=brd or (0, 0, 0, 0), full_id=full, empty_id=empty, core=core)
    core.outs.append(o)
    return len(core.outs) - 1


def read(consumer, producer, out_i, halo, zrow=0):
    o = producer.outs[out_i]
    base = window(consumer, producer)
    if producer is not consumer:
        o["lk_full"][o["nfull"]] = OWN + o["full_id"]  # one FULL per consumer: here only one
        o["nfull"] += 1
    consumer.ins.append(dict(addr=o["addr"] - WIN_OFF[base], slot=o["slot"], nslot=o["nslot"], row_off=0,
                             rows_total=160, halo=halo, lk_full=base + o["full_id"], lk_empty=base + o["empty_id"],
                             zrow=zrow))
    return len(consumer.ins) - 1


def zrow(core, z):
    return core.alloc(4 * BLKP, np.full(4 * BLKP, z, np.int8).astype(np.int8).tobytes())


def pack(core):
    w = [0] * NDESC
    w[0] = 0x51
    w[8:14] = [core.H, len(core.ins), len(core.ops), len(core.outs), len(core.copies), core.W]
    for i, d in enumerate(core.ins):
        b = 16 + 9 * i
        w[b : b + 9] = [d["addr"], d["slot"], d["nslot"], d["row_off"], d["rows_total"], d["halo"], d["lk_full"],
                        d["lk_empty"], d["zrow"]]
    for k, op in enumerate(core.ops):
        b = 43 + 24 * k
        segs = op["seg"] + [(0, 0, 0, 0)] * (2 - len(op["seg"]))
        w[b : b + 24] = ([op["k"]] + list(segs[0]) + list(segs[1]) +
                         [op["wgt"], op["npass"], op["shift"], op["lutab"], op["lutcd"], op["out"], op["dst_off"],
                          op["dst_stride"]] + list(op.get("add", (-1, 0, 0, 0, 0, 0, 0))))
    for o_i, o in enumerate(core.outs):
        b = 115 + 14 * o_i
        w[b : b + 14] = [o["addr"], o["slot"], o["nslot"], o["lk_empty"], o["empty_val"], o["nfull"]] + o["lk_full"] + list(
            o["brd"])
    for c_i, c in enumerate(core.copies):
        b = 143 + 7 * c_i
        w[b : b + 7] = list(c)
    return w


def conv_op(core, d, k, segs, out_i, dst_off, dst_stride, add=None):
    tab = lut_tables(d["lut"])
    # The 4-parallel lookup reads ab and cd in one cycle: they must sit in different 16 KB
    # data-memory banks (0x70000 + 16 KB * k) or every fetch stalls -- 0.77 vs 0.52 cycles/B,
    # where the data is does not matter (--plan lutbench, logs/dk_lutbench.board.log). The
    # core's first op gets the reserved slots at the arena's two ends (Core.lut_slots).
    if core.lut_slots:
        ab, cd = core.lut_slots.pop(0), core.lut_slots.pop(0)
        core.blobs += [(ab, tab[:1024]), (cd, tab[1024:])]
    else:
        ab, cd = core.alloc(1024, tab[:1024]), core.alloc(1024, tab[1024:])
    wg = core.alloc(len(passes(d, k)), passes(d, k))
    # shift word: S | (S1 + 1) << 8 -- the two-stage requant (yolo_quant REQ16, default on):
    # t = sat16((acc + B) >> S1), p = sat8(t * M >> (S - S1)); S1 + 1 = 0 means one stage
    shift = int(d["S"]) | (int(d.get("S1", -1)) + 1) << 8
    op = dict(k=k, seg=segs, wgt=wg, npass=d["wq"].shape[0] // 16, shift=shift, lutab=ab, lutcd=cd,
              out=out_i, dst_off=dst_off, dst_stride=dst_stride)
    if add:
        op["add"] = add
    core.ops.append(op)


def plan_s4a(qm, ops):
    d = {n: qm.prep[ops[n]["out"]] for n in ops}
    zin = {n: qm.q[ops[n]["ins"][0]][1] for n in ops}
    n = lambda s: "model.2.m.0." + s  # noqa: E731
    L3, L8, L4, L5, L6, L7, L9 = (n("cv1"), n("cv2"), n("m.0.cv1"), n("m.0.cv2"), n("m.1.cv1"), n("m.1.cv2"), n("cv3"))
    c = {k: Core(k, *xy) for k, xy in
         [(L3, (0, 0)), (L4, (1, 0)), (L5, (2, 0)), (L6, (3, 0)), (L7, (3, 1)), (L9, (3, 2)), (L8, (2, 2))]}
    s6slot = 8 * BLK
    for name in (L3, L8):  # s6 input ring, filled by the core's own S2MM ch0 from the broadcast stream
        core = c[name]
        a = core.alloc(2 * s6slot)
        core.locks[LK_IN_EMPTY], core.locks[LK_IN_FULL] = 2, 0
        core.ins.append(dict(addr=a, slot=s6slot, nslot=2, row_off=0, rows_total=160, halo=0,
                             lk_full=OWN + LK_IN_FULL, lk_empty=OWN + LK_IN_EMPTY, zrow=0))
        for b in range(2):
            core.bds.append((b, a + b * s6slot, s6slot, (b + 1) % 2, LK_IN_EMPTY, LK_IN_FULL, 0, "s2mm"))
    # L3: s6 -> c7 (padded, for L4's 3x3)
    m3 = ring(c[L3], 4 * BLKP, 4, LK_M_EMPTY, LK_M_FULL, brd=(0, 4, BLKP, zin[L4]))
    conv_op(c[L3], d[L3], 1, [(0, 0, BLK, 8)], m3, 64, BLKP)
    # L4: c7 -> c8 (padded); forwards c7 row (L5's addend) on a side ring
    i4 = read(c[L4], c[L3], m3, 1, zrow(c[L4], zin[L4]))
    m4 = ring(c[L4], 4 * BLKP, 4, LK_M_EMPTY, LK_M_FULL, brd=(0, 4, BLKP, zin[L5]))
    # side ring: L5 reads its row oh only after L4 produced main row oh + 1, so with 2 slots
    # L4 and L5 alternate (measured 22K cycles/row = L4 + L5); 3 slots let them overlap
    s4 = ring(c[L4], 4 * BLK, 3, LK_S_EMPTY, LK_S_FULL)
    conv_op(c[L4], d[L4], 3, [(i4, 0, BLKP, 4)], m4, 64, BLKP)
    c[L4].copies.append((i4, 64, BLKP, s4, 0, BLK, 4))
    # L5: c8 + c7 -> a10 (padded)
    i5 = read(c[L5], c[L4], m4, 1, zrow(c[L5], zin[L5]))
    j5 = read(c[L5], c[L4], s4, 0)
    m5 = ring(c[L5], 4 * BLKP, 4, LK_M_EMPTY, LK_M_FULL, brd=(0, 4, BLKP, zin[L6]))
    conv_op(c[L5], d[L5], 3, [(i5, 0, BLKP, 4)], m5, 64, BLKP,
            add=(j5, 0, BLK, d[L5]["Av"], d[L5]["Aa"], d[L5]["C"], d[L5]["SH"]))
    # L6: a10 -> c11 (padded); forwards a10 (L7's addend)
    i6 = read(c[L6], c[L5], m5, 1, zrow(c[L6], zin[L6]))
    m6 = ring(c[L6], 4 * BLKP, 4, LK_M_EMPTY, LK_M_FULL, brd=(0, 4, BLKP, zin[L7]))
    s6r = ring(c[L6], 4 * BLK, 3, LK_S_EMPTY, LK_S_FULL)  # 3 slots: as L4's
    conv_op(c[L6], d[L6], 3, [(i6, 0, BLKP, 4)], m6, 64, BLKP)
    c[L6].copies.append((i6, 64, BLKP, s6r, 0, BLK, 4))
    # L7: c11 + a10 -> a13 (aligned, for L9's 1x1)
    i7 = read(c[L7], c[L6], m6, 1, zrow(c[L7], zin[L7]))
    j7 = read(c[L7], c[L6], s6r, 0)
    m7 = ring(c[L7], 4 * BLK, 2, LK_M_EMPTY, LK_M_FULL)
    conv_op(c[L7], d[L7], 3, [(i7, 0, BLKP, 4)], m7, 0, BLK,
            add=(j7, 0, BLK, d[L7]["Av"], d[L7]["Aa"], d[L7]["C"], d[L7]["SH"]))
    # L8: s6 -> c14 (aligned). s6 is broadcast to L3 and L8 in lockstep, and L9 reads c14 row j
    # only once the chain L3 -> L7 delivered a13 row j, i.e. after s6 row j + 4 arrived: L8 must
    # buffer that difference or the broadcast deadlocks (nout > 2 in steady state; 6 for slack)
    m8 = ring(c[L8], 4 * BLK, 6, LK_M_EMPTY, LK_M_FULL)
    conv_op(c[L8], d[L8], 1, [(0, 0, BLK, 8)], m8, 0, BLK)
    # L9: cat(a13, c14) -> c16 (aligned) -> its MM2S ch0 -> shim
    i9 = read(c[L9], c[L7], m7, 0)
    j9 = read(c[L9], c[L8], m8, 0)
    m9 = ring(c[L9], 8 * BLK, 2, LK_M_EMPTY, LK_M_FULL)
    o9 = c[L9].outs[m9]
    o9["lk_full"][0], o9["nfull"] = OWN + LK_M_FULL, 1  # the DMA is its consumer
    conv_op(c[L9], d[L9], 1, [(i9, 0, BLK, 4), (j9, 0, BLK, 4)], m9, 0, BLK)
    for b in range(2):
        c[L9].bds.append((b, o9["addr"] + b * 8 * BLK, 8 * BLK, (b + 1) % 2, LK_M_FULL, LK_M_EMPTY, 0, "mm2s"))
    return list(c.values()), c[L3], c[L8], c[L9], (L3, L9)


# ---- S4b: the whole of model.2 (cv1 -> split -> m.0 -> concat -> cv2) on 15 cores + 1 memtile ----
MT_BASE = 0x80000  # memtile DMA address of its own memory


class MemTile:
    """A memtile's rings / BDs / locks (BD lock ids are 64 + own id)."""

    def __init__(self, col, row):
        self.tile, self.top, self.locks, self.bds = (col, row), MT_BASE, {}, []

    def alloc(self, n):
        a = self.top
        self.top += (n + 63) // 64 * 64
        assert self.top <= MT_BASE + 0x80000, "memtile overflow"
        return a

    def lock(self, val):
        i = len(self.locks)
        self.locks[i] = val
        return i


def s2mm_ring(core, slot, nslot, ch, rows_total):
    """An input ring the core's own S2MM channel ch fills (one BD per slot, a BD ring)."""
    a = core.alloc(slot * nslot)
    e, f = core.lock(nslot), core.lock(0)
    b0 = len(core.bds)
    for b in range(nslot):
        core.bds.append((b0 + b, a + b * slot, slot, b0 + (b + 1) % nslot, e, f, ch, "s2mm"))
    core.ins.append(dict(addr=a, slot=slot, nslot=nslot, row_off=0, rows_total=rows_total, halo=0,
                         lk_full=OWN + f, lk_empty=OWN + e, zrow=0))
    return len(core.ins) - 1


def mm2s_ring(core, slot, nslot, ch=0):
    """An output ring whose only consumer is the core's own MM2S channel ch."""
    e, f = core.lock(nslot), core.lock(0)
    o_i = ring(core, slot, nslot, e, f)
    o = core.outs[o_i]
    o["lk_full"][0], o["nfull"] = OWN + f, 1
    b0 = len(core.bds)
    for b in range(nslot):
        core.bds.append((b0 + b, o["addr"] + b * slot, slot, b0 + (b + 1) % nslot, f, e, ch, "mm2s"))
    return o_i


def contiguous_dims(nbytes):
    """Shim BD dims (byte stride, word/count wrap) walking nbytes contiguously (wraps <= 1023)."""
    n = nbytes // 2560
    assert n * 2560 == nbytes
    if n <= 1023:
        return [(4, 640), (2560, n)]
    a = next(a for a in range(2, 1024) if n % a == 0 and n // a <= 1023)
    return [(4, 640), (2560, a), (2560 * a, n // a)]


def plan_s4b(qm, ops):
    """model.2 on 15 cores. cv1 (128 -> 128) as 4 cores of 32 co (s5a s5b s6a s6b), c3 rows
    broadcast from the shim; s6a / s6b streamed to L3 and L8 (S2MM ch0 / ch1, 2 segments) and,
    with s5a / s5b and c16 (L9), into 5 memtile rings; the memtile MM2S sends each row as two
    half rows of cat(s5, s6, c16) (5 parts each) broadcast to the 4 cv2 cores (W = 80, 64 co),
    which write [H][2][32 cb][80][8] to DDR through 4 shim S2MM channels."""
    d = {n: qm.prep[ops[n]["out"]] for n in ops}
    zin = {n: qm.q[ops[n]["ins"][0]][1] for n in ops}
    n = lambda s: "model.2." + s  # noqa: E731
    CV1, CV2 = n("cv1"), n("cv2")
    L3, L8, L4, L5, L6, L7, L9 = (n("m.0.cv1"), n("m.0.cv2"), n("m.0.m.0.cv1"), n("m.0.m.0.cv2"), n("m.0.m.1.cv1"),
                                  n("m.0.m.1.cv2"), n("m.0.cv3"))
    place = {L3: (0, 0), L4: (1, 0), L5: (2, 0), L6: (3, 0), L7: (3, 1), L9: (3, 2), L8: (2, 2),
             "c1a": (0, 1), "c1b": (1, 1), "c1c": (2, 1), "c1d": (0, 2),
             "k2a": (1, 2), "k2b": (0, 3), "k2c": (1, 3), "k2d": (2, 3)}
    c = {k: Core(k, *xy) for k, xy in place.items()}
    mt = MemTile(2, 1)
    # cv1: c3 rows (16 cb, 20 KB) -> 32 co each
    d1 = d[CV1]
    for i, nm in enumerate(("c1a", "c1b", "c1c", "c1d")):
        core = c[nm]
        sub = dict(d1)
        sub["wq"], sub["B"], sub["M"] = d1["wq"][32 * i: 32 * i + 32], d1["B"][32 * i: 32 * i + 32], d1["M"][32 * i: 32 * i + 32]
        ii = s2mm_ring(core, 16 * BLK, 2, 0, 160)
        oo = mm2s_ring(core, 4 * BLK, 2)
        conv_op(core, sub, 1, [(ii, 0, BLK, 16)], oo, 0, BLK)
    # m.0 (as S4a), s6 from two streams
    for nm in (L3, L8):
        a6 = s2mm_ring(c[nm], 4 * BLK, 2, 0, 160)
        b6 = s2mm_ring(c[nm], 4 * BLK, 2, 1, 160)
        c[nm].s6 = (a6, b6)
    lk = c[L3].lock
    m3 = ring(c[L3], 4 * BLKP, 4, lk(4), lk(0), brd=(0, 4, BLKP, zin[L4]))
    conv_op(c[L3], d[L3], 1, [(c[L3].s6[0], 0, BLK, 4), (c[L3].s6[1], 0, BLK, 4)], m3, 64, BLKP)
    lk = c[L4].lock
    z4 = zrow(c[L4], zin[L4])
    i4 = read(c[L4], c[L3], m3, 1, z4)
    m4 = ring(c[L4], 4 * BLKP, 4, lk(4), lk(0), brd=(0, 4, BLKP, zin[L5]))
    s4 = ring(c[L4], 4 * BLK, 3, lk(3), lk(0))
    conv_op(c[L4], d[L4], 3, [(i4, 0, BLKP, 4)], m4, 64, BLKP)
    c[L4].copies.append((i4, 64, BLKP, s4, 0, BLK, 4))
    lk = c[L5].lock
    i5 = read(c[L5], c[L4], m4, 1, zrow(c[L5], zin[L5]))
    j5 = read(c[L5], c[L4], s4, 0)
    m5 = ring(c[L5], 4 * BLKP, 4, lk(4), lk(0), brd=(0, 4, BLKP, zin[L6]))
    conv_op(c[L5], d[L5], 3, [(i5, 0, BLKP, 4)], m5, 64, BLKP,
            add=(j5, 0, BLK, d[L5]["Av"], d[L5]["Aa"], d[L5]["C"], d[L5]["SH"]))
    lk = c[L6].lock
    i6 = read(c[L6], c[L5], m5, 1, zrow(c[L6], zin[L6]))
    m6 = ring(c[L6], 4 * BLKP, 4, lk(4), lk(0), brd=(0, 4, BLKP, zin[L7]))
    s6r = ring(c[L6], 4 * BLK, 3, lk(3), lk(0))
    conv_op(c[L6], d[L6], 3, [(i6, 0, BLKP, 4)], m6, 64, BLKP)
    c[L6].copies.append((i6, 64, BLKP, s6r, 0, BLK, 4))
    lk = c[L7].lock
    i7 = read(c[L7], c[L6], m6, 1, zrow(c[L7], zin[L7]))
    j7 = read(c[L7], c[L6], s6r, 0)
    m7 = ring(c[L7], 4 * BLK, 2, lk(2), lk(0))
    conv_op(c[L7], d[L7], 3, [(i7, 0, BLKP, 4)], m7, 0, BLK,
            add=(j7, 0, BLK, d[L7]["Av"], d[L7]["Aa"], d[L7]["C"], d[L7]["SH"]))
    lk = c[L8].lock
    m8 = ring(c[L8], 4 * BLK, 6, lk(6), lk(0))
    conv_op(c[L8], d[L8], 1, [(c[L8].s6[0], 0, BLK, 4), (c[L8].s6[1], 0, BLK, 4)], m8, 0, BLK)
    i9 = read(c[L9], c[L7], m7, 0)
    j9 = read(c[L9], c[L8], m8, 0)
    m9 = mm2s_ring(c[L9], 8 * BLK, 2)
    conv_op(c[L9], d[L9], 1, [(i9, 0, BLK, 4), (j9, 0, BLK, 4)], m9, 0, BLK)
    # memtile: 5 part rings (s5a s5b s6a s6b c16), NSLOT rows each
    NSLOT = 10
    parts = [("c1a", 4), ("c1b", 4), ("c1c", 4), ("c1d", 4), (L9, 8)]
    pr = []
    s2mm_bd = {0: 10, 1: 24, 2: 11, 3: 25, 4: 12}  # even channels own BDs 0-23, odd 24-47
    for p, (src, ncb) in enumerate(parts):
        slot = ncb * BLK
        a = mt.alloc(slot * NSLOT)
        e, f = mt.lock(NSLOT), mt.lock(0)
        pr.append((a, ncb, slot, e, f))
        bd = s2mm_bd[p]
        mt.bds.append(dict(bd=bd, addr=a, len=slot, dims=[], it=(slot // 4, NSLOT), acq=e, rel=f, next=bd, ch=p,
                           s2mm=1, start=1))
    # MM2S ch0: per row, half 0 then half 1, parts in cat order; half 0 only waits on FULL
    seq = [(h, p) for h in range(2) for p in range(len(parts))]
    for k, (h, p) in enumerate(seq):
        a, ncb, slot, e, f = pr[p]
        mt.bds.append(dict(bd=k, addr=a + h * (BLK // 2), len=ncb * BLK // 2, dims=[(1, 160), (320, ncb)],
                           it=(slot // 4, NSLOT), acq=f, rel=f if h == 0 else e, next=(k + 1) % len(seq), ch=0,
                           s2mm=0, start=1 if k == 0 else 0))
    # cv2: 4 cores x 64 co, half rows
    d2 = d[CV2]
    outs = []
    for g, nm in enumerate(("k2a", "k2b", "k2c", "k2d")):
        core = c[nm]
        core.H, core.W = 320, 80
        sub = dict(d2)
        sub["wq"], sub["B"], sub["M"] = d2["wq"][64 * g: 64 * g + 64], d2["B"][64 * g: 64 * g + 64], d2["M"][64 * g: 64 * g + 64]
        ii = s2mm_ring(core, 24 * BLK // 2, 2, 0, 320)
        oo = mm2s_ring(core, 8 * BLK // 2, 2)
        conv_op(core, sub, 1, [(ii, 0, BLK // 2, 24)], oo, 0, BLK // 2)
        outs.append(core)
    in_col = 1
    nets = [
        (((in_col, 0), "SOUTH", 3), [(c[k].tile, "DMA", 0) for k in ("c1a", "c1b", "c1c", "c1d")], "c3"),
        ((mt.tile, "DMA", 0), [(c[k].tile, "DMA", 0) for k in ("k2a", "k2b", "k2c", "k2d")], "cat17"),
        ((c["c1c"].tile, "DMA", 0), [(c[L3].tile, "DMA", 0), (c[L8].tile, "DMA", 0), (mt.tile, "DMA", 2)], "s6a"),
        ((c["c1d"].tile, "DMA", 0), [(c[L3].tile, "DMA", 1), (c[L8].tile, "DMA", 1), (mt.tile, "DMA", 3)], "s6b"),
        ((c["c1a"].tile, "DMA", 0), [(mt.tile, "DMA", 0)], "s5a"),
        ((c["c1b"].tile, "DMA", 0), [(mt.tile, "DMA", 1)], "s5b"),
        ((c[L9].tile, "DMA", 0), [(mt.tile, "DMA", 4)], "c16"),
    ]
    ios = [dict(col=in_col, ch=0, s2mm=0, buf=0, off=0, len=160 * 16 * BLK, dims=contiguous_dims(160 * 16 * BLK))]
    ochan = [(1, 0), (2, 0), (3, 0), (4, 0)]
    for g, core in enumerate(outs):
        col, ch = ochan[g]
        nets.append(((core.tile, "DMA", 0), [((col, 0), "SOUTH", {0: 1, 1: 3}[ch])], f"c18.{g}"))
        ios.append(dict(col=col, ch=ch, s2mm=1, buf=1, off=g * 4 * BLK, len=320 * 4 * BLK,
                        dims=[(4, 640), (2560, 2), (32 * 640, 320)]))
    return dict(cores=list(c.values()), mts=[mt], nets=nets, ios=ios, first=CV1, last=CV2, in_bytes=160 * 16 * BLK,
                out_bytes=160 * 32 * BLK, out_layout=lambda t: to_rows(t, False).reshape(160, 32, 2, 80, 8).transpose(
                    0, 2, 1, 3, 4))


def to_rows(t, pad):
    C, H, Wd = t.shape
    cb = (C + 7) // 8
    x = np.zeros((cb * 8, H, Wd), np.int64)
    x[:C] = t
    return x.reshape(cb, 8, H, Wd).transpose(2, 0, 3, 1).astype(np.int8)  # [H][CB][W][8]


def c_array(name, data):
    vals = np.frombuffer(bytes(data), np.int8)
    return f"alignas(64) static const int8_t {name}[{len(vals)}] = {{{','.join(str(int(v)) for v in vals)}}};\n"


def plan_lutbench(qm, ops):
    """One core times post() (SiLU LUT over a 640 B block, 8 calls) for ab / cd / data at
    every bank pair: kernel.cc lut_bench, results printed by host.cc (DK bench lines)."""
    lut = next(iter(qm.prep[o["out"]] for o in ops.values()))["lut"]
    tab = lut_tables(lut)
    core = Core("lutbench", 0, 0)
    bank = lambda b, off: 0x70000 + b * 0x2000 + off  # noqa: E731
    tpos = lambda b, k: bank(b, (0x1000, 0x1800)[k]) if b == 0 else bank(b, (0x400, 0xC00)[k])  # noqa: E731
    datas = [bank(4, 0), bank(2, 0), bank(5, 0), bank(4, 0x1400)]
    # (ab, cd, data, 0): every ab bank x cd bank with the data in bank 4, then a few pairs
    # with the data elsewhere (the 4th word comes back as the cycle count)
    cfg = [(tpos(i, 0), tpos(j, 1), datas[0], 0) for i in range(8) for j in range(8)]
    cfg += [(tpos(i, 0), tpos(j, 1), dd, 0) for dd in datas[1:] for (i, j) in ((5, 7), (6, 7), (0, 1), (3, 4), (5, 6))]
    seen = set()
    for (ab, cd, dd, _) in cfg:
        for a, data in ((ab, tab[:1024]), (cd, tab[1024:])):
            if a not in seen:
                seen.add(a)
                core.blobs.append((a, data))
    rng = np.random.default_rng(1)
    for dd in datas:
        core.blobs.append((dd, rng.integers(-128, 128, 640).astype(np.int8).tobytes()))
    words = np.array([list(c) for c in cfg], np.int32).tobytes()
    core.blobs.append((0x7F000, words))
    core.H = -len(cfg)
    return dict(cores=[core], mts=[], nets=[], ios=[], first=None, last=None, in_bytes=64, out_bytes=0,
                bench=len(cfg))


def s4a_plan(qm, ops):
    cores, src_a, src_b, sink, (first, last) = plan_s4a(qm, ops)
    nets = [(((src_a.tile[0], 0), "SOUTH", 3), [(src_a.tile, "DMA", 0), (src_b.tile, "DMA", 0)], "s6"),
            ((sink.tile, "DMA", 0), [((sink.tile[0], 0), "SOUTH", 1)], "c16")]
    nb = 160 * 8 * BLK
    ios = [dict(col=src_a.tile[0], ch=0, s2mm=0, buf=0, off=0, len=nb, dims=contiguous_dims(nb)),
           dict(col=sink.tile[0], ch=0, s2mm=1, buf=1, off=0, len=nb, dims=contiguous_dims(nb))]
    return dict(cores=cores, mts=[], nets=nets, ios=ios, first=first, last=last, in_bytes=nb, out_bytes=nb,
                out_layout=lambda t: to_rows(t, False))


def emit(P, x, gold, path):
    from dk_route import Router
    r = Router()
    for src, dsts, name in P["nets"]:
        r.net(src, dsts, name)
    routes, cores = r.conns, P["cores"]
    out = ["/* generated by dk/gen_dk.py -- do not edit */", "#pragma once", "#include <stdint.h>",
           f"#define DKP_NCORE {len(cores)}", f"#define DKP_IN_BYTES {P['in_bytes']}",
           f"#define DKP_OUT_BYTES {P['out_bytes']}", f"#define DKP_BENCH {P.get('bench', 0)}",
           "typedef struct { int col, row; int32_t desc[%d]; } dkp_core;" % NDESC,
           "typedef struct { int core; uint32_t addr; int len; const int8_t *data; } dkp_blob;",
           "typedef struct { int core, id, val; } dkp_lock;",
           "typedef struct { int core, bd; uint32_t addr; int len, next, acq, rel, ch, s2mm, start; } dkp_bd;",
           "typedef struct { int col, row; const char *slv; int sp; const char *mst; int mp; } dkp_route;",
           "typedef struct { int col, ch, s2mm, buf; long off, len; int ndim; int stride[3], wrap[3]; } dkp_io;",
           "typedef struct { int col, row, bd; uint32_t addr; int len, ndim, step[3], wrap[3], it_step, it_wrap, acq,"
           " rel, next, ch, s2mm, start; } dkp_mtbd;",
           "typedef struct { int col, row, id, val; } dkp_mtlock;", ""]
    body = ""
    blobs, locks, bds = [], [], []
    for ci, core in enumerate(cores):
        for bi, (addr, data) in enumerate(core.blobs):
            nm = f"dkp_b{ci}_{bi}"
            body += c_array(nm, data)
            blobs.append(f"{{{ci}, {addr:#x}u, {len(data)}, {nm}}}")
        for lid, v in sorted(core.locks.items()):
            locks.append(f"{{{ci}, {lid}, {v}}}")
        seen = set()
        for (bd, addr, ln, nxt, acq, rel, ch, dr) in core.bds:
            st = (ch, dr) not in seen
            seen.add((ch, dr))
            bds.append(f"{{{ci}, {bd}, {addr:#x}u, {ln}, {nxt}, {acq}, {rel}, {ch}, {1 if dr == 's2mm' else 0}, {int(st)}}}")
    out.append(body)
    out.append("static const dkp_core dkp_cores[DKP_NCORE] = {" + ",".join(
        f"{{{c.tile[0]}, {c.tile[1]}, {{{','.join(str(v) for v in pack(c))}}}}}" for c in cores) + "};")
    arr = lambda typ, name, items, cnt: (out.append(  # noqa: E731
        f"static const {typ} {name}[{max(1, len(items))}] = {{{','.join(items) or '{0}'}}};"),
        out.append(f"#define {cnt} {len(items)}"))
    arr("dkp_blob", "dkp_blobs", blobs, "DKP_NBLOB")
    arr("dkp_lock", "dkp_locks", locks, "DKP_NLOCK")
    arr("dkp_bd", "dkp_bds", bds, "DKP_NBD")
    arr("dkp_route", "dkp_routes", [f'{{{q[0]}, {q[1]}, "{q[2]}", {q[3]}, "{q[4]}", {q[5]}}}' for q in routes],
        "DKP_NROUTE")
    ios = []
    for io in P["ios"]:
        dims = io["dims"] + [(0, 1)] * (3 - len(io["dims"]))
        ios.append(f"{{{io['col']}, {io['ch']}, {io['s2mm']}, {io['buf']}, {io['off']}, {io['len']}, {len(io['dims'])}, "
                   f"{{{','.join(str(a) for a, _ in dims)}}}, {{{','.join(str(b) for _, b in dims)}}}}}")
    arr("dkp_io", "dkp_ios", ios, "DKP_NIO")
    mtbds, mtlocks = [], []
    for m in P["mts"]:
        for b in m.bds:
            dims = b["dims"] + [(0, 1)] * (3 - len(b["dims"]))
            mtbds.append(f"{{{m.tile[0]}, {m.tile[1]}, {b['bd']}, {b['addr']:#x}u, {b['len']}, {len(b['dims'])}, "
                         f"{{{','.join(str(a) for a, _ in dims)}}}, {{{','.join(str(w) for _, w in dims)}}}, "
                         f"{b['it'][0]}, {b['it'][1]}, {b['acq']}, {b['rel']}, {b['next']}, {b['ch']}, {b['s2mm']}, "
                         f"{b['start']}}}")
        for lid, v in sorted(m.locks.items()):
            mtlocks.append(f"{{{m.tile[0]}, {m.tile[1]}, {lid}, {v}}}")
    arr("dkp_mtbd", "dkp_mtbds", mtbds, "DKP_NMTBD")
    arr("dkp_mtlock", "dkp_mtlocks", mtlocks, "DKP_NMTLOCK")
    out.append(c_array("dkp_in", x))
    out.append(c_array("dkp_gold", gold))
    open(path, "w").write("\n".join(out) + "\n")
    for c in cores:
        print(f"{c.name:22s} tile {c.tile} arena {c.top - ARENA:6d} B ins {len(c.ins)} ops {len(c.ops)} outs {len(c.outs)}")
    for m in P["mts"]:
        print(f"memtile {m.tile}: {m.top - MT_BASE} B, {len(m.bds)} BDs, {len(m.locks)} locks")
    print(f"wrote {path}: input {len(x)} B, golden {len(gold)} B, {len(routes)} circuits")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--model", default="yolo26m.pt")
    ap.add_argument("--data", default="coco128")
    ap.add_argument("--calib", type=int, default=4)
    ap.add_argument("--plan", default="s4b", choices=["s4a", "s4b", "lutbench"])
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    g = yg.build(yg.load_model(a.model), 640)
    files = sorted(glob.glob(os.path.join(a.data, "images", "*", "*.jpg")))
    qm = yq.build_qmodel(g, [yg.letterbox(f)[0] for f in files[-a.calib :]], yg.run_float)
    T = yq.run_int(qm, yq.quant_input(qm, yg.letterbox(files[0])[0]))
    pre = "model.2.m.0." if a.plan == "s4a" else "model.2."
    ops = {op["name"]: op for op in g.ops if op["op"] == "conv" and op["name"].startswith(pre)}
    P = {"s4a": s4a_plan, "s4b": plan_s4b, "lutbench": plan_lutbench}[a.plan](qm, ops)
    if P.get("bench"):
        return emit(P, bytes(64), b"", a.out)
    x = T[ops[P["first"]]["ins"][0]].numpy()
    gold = T[qm.prep[ops[P["last"]]["out"]].get("final", ops[P["last"]]["out"])].numpy()
    emit(P, to_rows(x, False).tobytes(), np.ascontiguousarray(P["out_layout"](gold)).tobytes(), a.out)


if __name__ == "__main__":
    main()
