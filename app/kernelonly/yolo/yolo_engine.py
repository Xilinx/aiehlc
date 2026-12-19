###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""YOLO26 -> the AIE engine: plan every layer, write the blob, the goldens and
the host's layer table.

    python yolo_engine.py --model yolo26n.pt --out <dir> [--calib 16] [--image bus.jpg]

Writes into <dir>:
    ye_blob.bin    per layer, per mesh column: 2 KB head + weight chunks (yeng_desc.h)
    ye_gold.bin    every DDR buffer's final content for the image (P8 layout)
    ye_net.h       buffers + layers for the host (eng/host.cc)
    ye_plan.txt    the per-layer plan and its time estimate
The integer semantics are yolo_quant's (the golden IS run_int), so a layer is
right iff its output region equals ye_gold.bin's.
"""
import argparse
import glob
import os
import sys

import numpy as np
import torch

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import yolo_graph as yg  # noqa: E402
import yolo_quant as yq  # noqa: E402
from yolo_plan import lower, ceil_div  # noqa: E402

MESH = 4
ARENA0, ARENA1 = 0x71600, 0x80000  # eng/aieml.bcf
ARENA = ARENA1 - ARENA0
HEAD = 512
PRM_CHUNK = 128  # a weight chunk opens with its pass's B int32[16], M int16[16]
SLACK = 512
D0_MAX = 255  # core BD d0 wrap, words (8 bits)
IT_MAX = 64   # BD iteration wrap (6 bits)
CYC_GHZ = 1.0
DDR_RD = 11.5  # GB/s, whole array (measured, memory aie2ps-board-limits)
MAC_CYC = 512  # int8 MACs per cycle per core (VMAC 8x8x8)

YK = dict(conv=1, dw=2, pool=3, up=4, attn=5, idle=6)
YH = [
    "MAGIC", "LAYER", "KIND", "MODE", "K", "S", "CBI", "CQ", "Q", "CO", "NP", "P", "NPX", "MB", "WSTC", "RINPX", "ROWS",
    "R", "G", "ROWS_IN", "WRES", "FLAGS", "SHIFT", "AV", "AA", "AC", "ASH", "CBA", "CB0", "NSLOT", "SLOT", "CHUNK",
    "A_W", "A_RING", "A_ACC", "A_OUT", "A_RES", "OSLOT", "ZIN", "RPP", "KS", "KPOS", "TPRE", "TPOST", "A_TRASH",
    "A_LUTCD", "SHIFT1",
]
YHI = {k: i for i, k in enumerate(YH)}
YF_LUT, YF_ADD = 1, 2


def roundup(a, b):
    return ceil_div(a, b) * b


# ---- buffers: P8 = [CB][H + 2][WST][8] per image -----------------------------------


DDR_ALIGN64 = False  # --ddr-align64: every interior row starts on a 64 B DDR line


def buf_geom(b):
    # row pitch: W + 2 px, or (--ddr-align64) rounded up to 8 px = 64 B, with the host
    # placing each buffer at a line + 56 B (YE_BUF_BASE_OFF) so column 1 is line-aligned
    b.wst = roundup(b.W + 2, 8) if DDR_ALIGN64 else b.W + 2
    b.plane = (b.H + 2) * b.wst * 8
    b.bytes = b.CB * b.plane
    return b


# ---- conv planning ---------------------------------------------------------------------


def split_counts(n, parts=MESH):
    return [n // parts + (1 if i < n % parts else 0) for i in range(parts)]


NSLOT1_ANY = True  # any CHUNK plan may fall back to one input slot (the tuned override decides per layer)
NSLOT1_OK = True  # --no-nslot1: without the one-input-slot candidates (A/B)
# --k3s2-core-deint: 3x3 s2 CHUNK plans the DMA cannot deinterleave (K split, addend, > 31 rows per chunk) are
# legal too; they run on kernel variant yk32d, which deinterleaves on the core (k3s2_deint). HRNet's fuse
# downsamples need it; off by default (yolo26m: byte-identical output)
K32D_OK = False


def conv_candidates(L):
    """Every legal plan of a CONV layer (dicts), each with a time estimate (ns).

    KS (CHUNK only): the 4 cores of a mesh row form 4 / KS cascade chains of KS
    cores; a chain covers 1 / (4 / KS) of the output blocks, its cores split
    the input blocks KS ways and pass partial sums west -> east, the last one
    runs the epilogue and emits. KS = 1 is the plain output-channel split."""
    Cin, Hin, Win = L["in_shape"]
    Cout, Ho, Wo = L["out_shape"]
    k, s = L["k"], L["s"]
    CBI, CBO = ceil_div(Cin, 8), ceil_div(Cout, 8)
    add = "addend" in L
    out = []
    for spatial in ("rows", "cols"):
        if spatial == "rows":
            NPX, ROWS = Wo, Ho // MESH
        else:
            NPX, ROWS = Wo // MESH, Ho
            if Wo % MESH:
                continue
        if NPX * 2 > D0_MAX:
            continue
        MBe = roundup(ceil_div(NPX, 8), 2)
        # input px the stream carries per row, and the core's slot stride
        RINPX = (NPX - 1) * s + k
        if RINPX > 255:  # RING: core BD d1 wrap (px); CHUNK checks d0 below
            continue
        need = MBe * 8 * s + (8 if k == 3 else 0) + (8 if s == 2 else 0)
        # 3x3 s2 rows are deinterleaved on the core ([even | odd], kernel k3s2_deint):
        # the odd half must stay 64-byte aligned
        WSTC = roundup(max(RINPX, need), 16 if (k == 3 and s == 2) else 8)
        for sched in ("ring", "chunk"):
            for KS in ((1,) if sched == "ring" else (1, 2, 4)):
                if CBI % KS:
                    continue
                NS = MESH // KS
                cobN = split_counts(CBO, NS)
                if KS > 1 and min(cobN) == 0:
                    continue
                CO = max(cobN)
                P = ceil_div(CO, 2)
                KB = CBI // KS
                cores = []
                for c in range(MESH):
                    j, kpos = c // KS, c % KS
                    cores.append(dict(co=cobN[j], cb0=sum(cobN[:j]), kpos=kpos, emit=cobN[j] if kpos == KS - 1 else 0,
                                      tpre=kpos * KB, tpost=CBI - (kpos + 1) * KB))
                idle = any(c["co"] == 0 for c in cores)
                out_slot = CO * MBe * 64
                for CQ in [c for c in range(1, KB + 1) if KB % c == 0]:
                    Q = KB // CQ
                    if sched == "ring" and Q != 1:
                        continue
                    if KS > 1 and Q != 1:  # a cascade group is one chained task (core queue depth)
                        continue
                    if sched == "chunk" and RINPX * 2 > D0_MAX:
                        continue
                    if sched == "ring" and add and s != 1:
                        continue
                    chunk = PRM_CHUNK + k * k * CQ * 2 * 64  # pass params + B tiles
                    for R in [r for r in range(1, ROWS + 1) if ROWS % r == 0] if sched == "chunk" else [ROWS]:
                        G = ROWS // R
                        ROWS_IN = (R - 1) * s + k
                        if sched == "chunk" and ROWS_IN > 255:
                            continue
                        if sched == "chunk" and G > (2 if add else 4) * IT_MAX:  # host splits over <= 4 input BDs
                            continue
                        if sched == "ring":
                            # rows per output packet: as many as memory allows (each OOO
                            # packet costs ~1 us at the shim), at most 64 packets
                            RPPS = [r for r in range(ROWS, 0, -1) if ROWS % r == 0 and ROWS // r <= IT_MAX]
                            if add and (ROWS - 1) * s + k > IT_MAX:
                                continue
                        else:  # a packet spans whole groups
                            RPPS = [r for r in range(ROWS, 0, -1)
                                    if r % R == 0 and ROWS % r == 0 and ROWS // r <= IT_MAX]
                        for RPP, WRES in [(rp, wr) for rp in RPPS for wr in (True, False)]:
                            if WRES and P * Q > IT_MAX:
                                continue
                            if sched == "ring" and not WRES:
                                continue
                            if not WRES and Q * P > 255:  # one group's chunks are one start-queue task
                                continue
                            if HEAD + P * Q * chunk > 510 * 1024:  # the column's memtile weight cache
                                continue
                            wmem = P * Q * chunk if WRES else 2 * chunk
                            trash = 0
                            if sched == "ring":
                                SLOT = CBI * WSTC * 8
                                NSLOT = min(k + 2 * s, 8)
                                if add:
                                    NSLOT = max(NSLOT, k + 1)
                                acc = 0
                                res = 2 * CBO * MBe * 64 if add else 0
                            else:
                                SLOT = CQ * ROWS_IN * WSTC * 8
                                NSLOT = 2
                                acc = P * R * MBe * 2 * 256 if Q > 1 else 0
                                res = 2 * CBO * R * MBe * 64 if add else 0
                                trash = 2048 if KS > 1 or (add and idle) else 0
                            if k == 3 and s == 2:  # + the deinterleave scratch (half a row) after 2 KB of trash
                                assert WSTC * 4 <= 1024
                                trash = 2048 + 1024
                            OSLOT = 2
                            pkt = RPP * out_slot
                            mem = wmem + NSLOT * SLOT + SLACK + acc + OSLOT * pkt + res + trash
                            if mem > ARENA:
                                OSLOT = 1
                                mem = wmem + NSLOT * SLOT + SLACK + acc + OSLOT * pkt + res + trash
                            # R1 (full-K pass): a 1x1 CHUNK plan with Q = 1 whose two input slots do not fit runs on
                            # ONE slot -- the accumulators then stay in registers over the whole K (no ACC rows)
                            if mem > ARENA and NSLOT1_OK and sched == "chunk" and KS == 1 and (NSLOT1_ANY or (k == 1 and Q == 1)):
                                NSLOT = 1
                                mem = wmem + NSLOT * SLOT + SLACK + acc + OSLOT * pkt + res + trash
                            if mem > ARENA:
                                continue
                            # 3x3 s2 CHUNK: the core's DMA deinterleaves the rows (kernel g_dd); yk32 has no
                            # on-core k3s2_deint any more, so a plan the DMA cannot serve runs on yk32d
                            # (--k3s2-core-deint) or is not legal
                            k32d = k == 3 and s == 2 and sched == "chunk" and (
                                KS != 1 or add or CQ * ROWS_IN > 31 or CQ * ROWS_IN * NSLOT > 64)
                            if k32d and not K32D_OK:
                                continue
                            p = dict(spatial=spatial, sched=sched, NPX=NPX, ROWS=ROWS, MBe=MBe, RINPX=RINPX,
                                     WSTC=WSTC, CBI=CBI, CBO=CBO, CQ=CQ, Q=Q, CO=CO, P=P, KS=KS, KB=KB, cores=cores,
                                     cob=[c["emit"] for c in cores], cob0=[c["cb0"] for c in cores], R=R, G=G,
                                     ROWS_IN=ROWS_IN if sched == "chunk" else (ROWS - 1) * s + k, WRES=WRES,
                                     chunk=chunk, SLOT=SLOT, NSLOT=NSLOT, acc=acc, OSLOT=OSLOT, RPP=RPP, res=res,
                                     trash=trash, wmem=wmem, mem=mem)
                            if k32d:
                                p["K32D"] = 1
                            p["t"], p["parts"] = estimate(L, p)
                            out.append(p)
    return out


COEF = dict(fixed=44973.0, mac1x1=0.182, mac3x3s1=1.290, mac3x3s2=2.798, pair=264.8, spill=0.0, ddr=0.1247,
            wstream=0.2028, ddr_out=0.1383)  # bottleneck fit on yolo26x per-layer board times (B = 4, per image)


def dw_candidates(L):
    """Depthwise 3x3 s1 plans: output blocks split over the columns; a core
    lands only its own input blocks (drop before / after, chained per group)."""
    C, Ho, Wo = L["out_shape"]
    CB = ceil_div(C, 8)
    add = "addend" in L
    cob = split_counts(CB)
    CO = max(cob)
    P = ceil_div(CO, 2)
    out = []
    for spatial in ("rows", "cols"):
        NPX, ROWS = (Wo, Ho // MESH) if spatial == "rows" else (Wo // MESH, Ho)
        if spatial == "cols" and Wo % MESH or NPX * 2 > D0_MAX:
            continue
        MBe = roundup(ceil_div(NPX, 8), 2)
        RINPX = NPX + 2
        if RINPX * 2 > D0_MAX:
            continue
        WSTC = roundup(max(RINPX, MBe * 8 + 8), 8)
        cores = [dict(co=cob[c], cb0=sum(cob[:c]), kpos=0, emit=cob[c], tpre=sum(cob[:c]),
                      tpost=CB - sum(cob[:c + 1])) for c in range(MESH)]
        chunk = PRM_CHUNK + 9 * 2 * 64
        for R in [r for r in range(1, ROWS + 1) if ROWS % r == 0]:
            G, ROWS_IN = ROWS // R, R + 2
            if G > IT_MAX:  # one input BD (the drop chain needs a single span)
                continue
            for RPP in [r for r in range(ROWS, 0, -1) if r % R == 0 and ROWS % r == 0 and ROWS // r <= IT_MAX]:
                for WRES in (True, False):
                    wmem = P * chunk if WRES else 2 * chunk
                    SLOT = CO * ROWS_IN * WSTC * 8
                    res = 2 * CB * R * MBe * 64 if add else 0
                    pkt = RPP * CO * MBe * 64
                    for OSLOT in (2, 1):
                        mem = wmem + 2 * SLOT + SLACK + OSLOT * pkt + res + 2048
                        if mem <= ARENA:
                            break
                    if mem > ARENA:
                        continue
                    p = dict(spatial=spatial, sched="chunk", NPX=NPX, ROWS=ROWS, MBe=MBe, RINPX=RINPX, WSTC=WSTC,
                             CBI=CB, CBO=CB, CQ=CO, Q=1, CO=CO, P=P, KS=1, KB=CO, cores=cores, cob=cob,
                             cob0=[c["cb0"] for c in cores], R=R, G=G, ROWS_IN=ROWS_IN, WRES=WRES, chunk=chunk, SLOT=SLOT,
                             NSLOT=2, acc=0, OSLOT=OSLOT, RPP=RPP, res=res, trash=2048, wmem=wmem, mem=mem, dw=True)
                    visits = ROWS * P * (MBe // 2)
                    # inp: the shim reads R + 2 rows per group of R (halo rows re-read, (R + 2) / R x),
                    # plus one group's fill before the first output; without it every R ties and
                    # the smallest-memory R = 1 (3x reads) won (YE_WAITS, 2026-10-30)
                    parts = dict(mac=visits * 2 * 9 * 2.0, pair=visits * COEF["pair"],
                                 w=(1 if WRES else G) * P * chunk * COEF["wstream"],
                                 out=ROWS * CB * NPX * 8 * 4 * COEF["ddr_out"],
                                 inp=(G + 1) * ROWS_IN * CB * RINPX * 8 * MESH * COEF["ddr"])
                    p["t"], p["parts"] = COEF["fixed"] + sum(parts.values()), parts
                    out.append(p)
    return out


def up_candidates(L):
    """Nearest 2x upsample: output blocks split over the columns (each core
    lands its own input blocks), a group of R output rows reads R / 2 input rows."""
    C, Ho, Wo = L["out_shape"]
    CB = ceil_div(C, 8)
    cob = split_counts(CB)
    CO = max(cob)
    P = ceil_div(CO, 2)
    out = []
    for spatial in ("rows", "cols"):
        NPX, ROWS = (Wo, Ho // MESH) if spatial == "rows" else (Wo // MESH, Ho)
        if spatial == "cols" and Wo % MESH or NPX * 2 > D0_MAX or NPX % 2:
            continue
        MBe = roundup(ceil_div(NPX, 8), 2)
        RINPX = NPX // 2
        WSTC = roundup(max(RINPX, MBe * 4), 8)
        cores = [dict(co=cob[c], cb0=sum(cob[:c]), kpos=0, emit=cob[c], tpre=sum(cob[:c]),
                      tpost=CB - sum(cob[:c + 1])) for c in range(MESH)]
        for R in [r for r in range(2, ROWS + 1, 2) if ROWS % r == 0]:
            G, ROWS_IN = ROWS // R, R // 2
            if G > IT_MAX:
                continue
            for RPP in [r for r in range(ROWS, 0, -1) if r % R == 0 and ROWS % r == 0 and ROWS // r <= IT_MAX]:
                SLOT = CO * ROWS_IN * WSTC * 8
                pkt = RPP * CO * MBe * 64
                for OSLOT in (2, 1):
                    mem = P * PRM_CHUNK + 2 * SLOT + SLACK + OSLOT * pkt + 2048
                    if mem <= ARENA:
                        break
                if mem > ARENA:
                    continue
                p = dict(spatial=spatial, sched="chunk", NPX=NPX, ROWS=ROWS, MBe=MBe, RINPX=RINPX, WSTC=WSTC, CBI=CB,
                         CBO=CB, CQ=CO, Q=1, CO=CO, P=P, KS=1, KB=CO, cores=cores, cob=cob,
                         cob0=[c["cb0"] for c in cores], R=R, G=G, ROWS_IN=ROWS_IN, WRES=True, chunk=PRM_CHUNK,
                         SLOT=SLOT, NSLOT=2, acc=0, OSLOT=OSLOT, RPP=RPP, res=0, trash=2048, wmem=P * PRM_CHUNK,
                         mem=mem, dw=True, up=True)
                parts = dict(out=ROWS * CB * NPX * 8 * 4 * COEF["ddr_out"], pkt=ROWS / RPP * 1500)
                p["t"], p["parts"] = COEF["fixed"] + sum(parts.values()), parts
                out.append(p)
    return out


def estimate(L, p):
    """ns per image: fixed + the slowest of the core (issued MAC cycles + tile
    visits + accumulator spills), the layer's DDR traffic (reads incl. halo
    re-reads, writes, addend: the array shares one ~8 GB/s mixed cap) and the
    column's weight stream. Fitted to the yolo26x per-layer board times
    (median error 9 %); yolo_engine --tune measures the close calls."""
    k, s = L["k"], L["s"]
    pairs = p["ROWS"] * p["P"] * p["Q"] * (p["MBe"] // 2)
    mac = pairs * 4 * p["CQ"] * k * k
    t_core = (mac * (COEF["mac1x1"] if k == 1 else COEF["mac3x3s1"] if s == 1 else COEF["mac3x3s2"]) +
              pairs * COEF["pair"] + pairs * (COEF["spill"] if p["Q"] > 1 else 0))
    rows_in = p["G"] * p["ROWS_IN"] if p["sched"] == "chunk" else p["ROWS_IN"]
    out_b = p["ROWS"] * MESH * p["CBO"] * p["NPX"] * 8  # rows: ROWS = Ho / 4; cols: NPX = Wo / 4
    ddr_b = MESH * rows_in * p["CBI"] * p["RINPX"] * 8 + out_b * (2 if "addend" in L else 1)
    w_b = p["P"] * p["Q"] * p["chunk"] * (1 if p["WRES"] else p["G"])
    parts = dict(core=t_core, ddr=ddr_b * COEF["ddr"], w=w_b * COEF["wstream"])
    return COEF["fixed"] + max(parts.values()), parts


COEF_SUM = dict(fixed=58340.0, mac1x1=0.02276, mac3x3s1=1.017, mac3x3s2=2.105, pair=169.7, ddr_out=0.1383,
                wstream=0.1907)  # the earlier additive fit (yolo26n + x); its picks seed --tune


def estimate_sum(L, p):
    k, s = L["k"], L["s"]
    pairs = p["ROWS"] * p["P"] * p["Q"] * (p["MBe"] // 2)
    mac = pairs * 4 * p["CQ"] * k * k
    c = COEF_SUM
    return (c["fixed"] + mac * (c["mac1x1"] if k == 1 else c["mac3x3s1"] if s == 1 else c["mac3x3s2"]) +
            pairs * c["pair"] + p["P"] * p["Q"] * p["chunk"] * (1 if p["WRES"] else p["G"]) * c["wstream"] +
            p["ROWS"] * p["CBO"] * p["NPX"] * 8 * 4 * c["ddr_out"])


def pool_candidates(L):
    """Max pool (clipped K x K window, s 1): output blocks split over the columns,
    output rows over the mesh rows; every core holds all H input rows of its
    blocks (the window clips at the image edge, no halo bookkeeping)."""
    C, H, W = L["out_shape"]
    CB = ceil_div(C, 8)
    cob = split_counts(CB)
    CO = max(cob)
    P = ceil_div(CO, 2)
    if H % MESH or W % 4 or W * 2 > D0_MAX:
        return []
    NPX, ROWS = W, H // MESH
    MBe = roundup(ceil_div(NPX, 8), 2)
    WSTC = roundup(W, 4)
    cores = [dict(co=cob[c], cb0=sum(cob[:c]), kpos=0, emit=cob[c], tpre=sum(cob[:c]),
                  tpost=CB - sum(cob[:c + 1])) for c in range(MESH)]
    SLOT = CO * H * WSTC * 8
    res = roundup((W + 16) * 8, 64)  # one vertical-max row, 8 px of edge replicas each side
    out = []
    for RPP in [r for r in range(ROWS, 0, -1) if ROWS % r == 0]:
        pkt = RPP * CO * MBe * 64
        for OSLOT in (2, 1):
            mem = P * PRM_CHUNK + SLOT + SLACK + OSLOT * pkt + res + 2048
            if mem <= ARENA:
                break
        if mem > ARENA:
            continue
        p = dict(spatial="rows", sched="chunk", NPX=NPX, ROWS=ROWS, MBe=MBe, RINPX=W, WSTC=WSTC, CBI=CB,
                 CBO=CB, CQ=CO, Q=1, CO=CO, P=P, KS=1, KB=CO, cores=cores, cob=cob,
                 cob0=[c["cb0"] for c in cores], R=ROWS, G=1, ROWS_IN=H, WRES=True, chunk=PRM_CHUNK,
                 SLOT=SLOT, NSLOT=1, acc=0, OSLOT=OSLOT, RPP=RPP, res=res, trash=2048, wmem=P * PRM_CHUNK,
                 mem=mem, dw=True)
        parts = dict(out=ROWS * CB * NPX * 8 * 4 * COEF["ddr_out"], pkt=ROWS / RPP * 1500)
        p["t"], p["parts"] = COEF["fixed"] + sum(parts.values()), parts
        out.append(p)
    return out


def attn_dmax(d):
    """Largest logit gap the kernel needs: past it the exp index saturates at 255,
    so dd may be clamped there first (dd * Me then fits int32, dd int16)."""
    Me, Se = d["Me"], d["Se"]
    dm = ceil_div(255 * (1 << Se) - (1 << (Se - 1)), Me)
    assert dm <= 32767 and dm * Me + (1 << (Se - 1)) < 2**31, (dm, Me, Se)
    return dm


def attn_emulate(L, qkv):
    """The kernel's algebra (yolo_quant.attn_int reordered for int8 / int32 lanes):
    dd clamped at Dmax, e' = e - 128 from the LUT, den and num recovered with
    128 N and 128 sum_j v."""
    op, d = L["op"], L["prep"]
    nh, kd, hd = op["heads"], op["kd"], op["hd"]
    C, H, W = qkv.shape
    N = H * W
    x = qkv.reshape(C, N).astype(np.int64)
    dm = attn_dmax(d)
    lut = np.asarray(d["lut_e"], np.int64) - 128
    outs = []
    for h in range(nh):
        q, k = x[h * kd:(h + 1) * kd], x[nh * kd + h * kd:nh * kd + (h + 1) * kd]
        v = x[2 * nh * kd + h * hd:2 * nh * kd + (h + 1) * hd]
        S = q.T @ k
        dd = np.minimum(S.max(1, keepdims=True) - S, dm)
        idx = np.minimum((dd * d["Me"] + (1 << (d["Se"] - 1))) >> d["Se"], 255)
        e1 = lut[idx]
        den = e1.sum(1) + 128 * N
        num = e1 @ v.T + 128 * v.sum(1)[None]
        r = (1 << 30) // den
        w = (num * r[:, None] + (1 << (29 - yq.ATT_F))) >> (30 - yq.ATT_F)
        o = np.clip((w * d["Mg"] + (1 << (d["Sg"] + yq.ATT_F - 1))) >> (d["Sg"] + yq.ATT_F), -128, 127)
        outs.append(o.T)
    return np.concatenate(outs, 0).reshape(nh * hd, H, W)


def attn_candidates(L):
    """Attention: units (head, part of P) go round-robin to the mesh columns
    (column c: units c, c + 4, ..) so each head of the row broadcast feeds the
    columns in parallel; query rows over the mesh rows. Per head the row stream
    carries [Q of the row's tokens][K][V] (all tokens); a core lands the heads
    its units touch and drops the rest. Output: one 1-row packet per row, the
    core's blocks strided by 4 units (plan P = parts, the header's p)."""
    op = L["op"]
    nh, kd, hd = op["heads"], op["kd"], op["hd"]
    C, H, W = L["in_shape"]
    CQ, CBA, ROWS = kd // 8, hd // 8, H // MESH
    P = 1 if nh >= MESH else ceil_div(MESH, nh)
    if kd != 32 or hd % 8 or CBA % P or H % MESH or W % 4 or W * 2 > D0_MAX or (H * W) % 8:
        return []
    bpu = CBA // P
    cores = []
    for c in range(MESH):
        co = len(range(c, nh * P, MESH)) * bpu
        cores.append(dict(co=co, cb0=c * bpu, kpos=0, emit=co, tpre=0, tpost=0))
    cob = [cc["co"] for cc in cores]
    CO = max(cob)
    nj = H * W // 8
    SLOT = (CQ * ROWS * W + CQ * H * W + CBA * H * W) * 8
    pkt = CO * W * 8  # a 1-row packet; rows packed at W px
    res = roundup(nj, 4) * 32 + 512  # e' strip + row max / 128 sum_j v scratch
    mem = PRM_CHUNK + SLOT + SLACK + ROWS * pkt + res + 2048
    if mem > ARENA:
        return []
    p = dict(spatial="rows", sched="chunk", NPX=W, ROWS=ROWS, MBe=ceil_div(W, 8), RINPX=W, WSTC=W, CBI=C // 8,
             CBO=nh * CBA, CQ=CQ, Q=1, CO=CO, P=P, KS=1, KB=CO, cores=cores, cob=cob,
             cob0=[cc["cb0"] for cc in cores], R=ROWS, G=nh, ROWS_IN=H, WRES=True, chunk=PRM_CHUNK, SLOT=SLOT,
             NSLOT=1, acc=0, OSLOT=ROWS, RPP=1, res=res, trash=2048, wmem=PRM_CHUNK, mem=mem, CBA=CBA)
    heads_col = max(len({u // P for u in range(c, nh * P, MESH)}) for c in range(MESH))
    parts = dict(out=ROWS * nh * CBA * W * 8 * 4 * COEF["ddr_out"], pkt=ROWS * 1500, inp=nh * SLOT * 0.25,
                 core=heads_col * ROWS * W / 4 * (2 * nj * 6 + nj * 4 + bpu * nj * 1.2) / CYC_GHZ)
    p["t"], p["parts"] = COEF["fixed"] + sum(parts.values()), parts
    return [p]


OVERRIDE = {}  # layer name -> plan key measured best on the board (--plan-override, from --tune)


def plan_key(p):
    return [p["spatial"], p["sched"], p["KS"], p["CQ"], p["R"], p["RPP"], int(p["WRES"])]


def candidates(L):
    return (dw_candidates(L) if L["kind"] == "dw" else up_candidates(L) if L["kind"] == "up" else
            pool_candidates(L) if L["kind"] == "pool" else attn_candidates(L) if L["kind"] == "attn" else
            conv_candidates(L))


TRASH_MAX = 4 * 61440  # a core drops at most 4 chained trash BDs of 60 KB (kernel arm_trash)


def trash_ok(p):
    if p["sched"] != "chunk":
        return True
    blk = p["ROWS_IN"] * p["RINPX"] * 8
    return all(max(c["tpre"], c["tpost"]) * blk <= TRASH_MAX for c in p["cores"])


def plan_conv(L):
    if "force_plan" in L:
        return L["force_plan"]
    c = [p for p in candidates(L) if trash_ok(p)]
    if not c:
        raise RuntimeError(f"no plan fits for {L['name']} {L['in_shape']} -> {L['out_shape']}")
    if L["name"] in OVERRIDE:
        o = OVERRIDE[L["name"]]
        m = [p for p in c if plan_key(p) == (o["key"] if isinstance(o, dict) else o)]
        if m:
            return min(m, key=lambda p: p["mem"])
        print(f"WARNING: plan override for {L['name']} matches no candidate; using the model's choice")
    return min(c, key=lambda p: (p["t"], p["mem"]))


def tune_layers(layers, n, m, retune=None):
    """The n conv layers the model thinks heaviest, each as up to m candidate plans
    (the model's top picks plus the best of every schedule family): copies that
    read the golden inputs and write the same output, timed on the board.
    `retune` ({layer name: measured us}, from a board log of the overridden net):
    re-measure already-tuned layers too, ranked by their MEASURED time (the model
    misranks m's layers by up to 2x), with the current override as candidate 0."""
    heavy = []
    for li, L in enumerate(layers):
        if L["kind"] not in ("conv", "dw"):
            continue
        if L["name"] in OVERRIDE and not retune:  # measured in an earlier round
            continue
        c = sorted([p for p in candidates(L) if trash_ok(p)], key=lambda p: (p["t"], p["mem"]))
        if c and retune is not None:
            o = OVERRIDE.get(L["name"])
            o = o["key"] if isinstance(o, dict) else o
            cur = [p for p in c if plan_key(p) == o]
            c = cur[:1] + [p for p in c if plan_key(p) != o]
            heavy.append((retune.get(L["name"], 0.0) * 1e3, li, c))
        elif c:
            heavy.append((c[0]["t"], li, c))
    heavy.sort(reverse=True)
    out, info = [], []
    skip = int(os.environ.get("YE_TUNE_SKIP", "0"))  # a later round: the layers after the `skip` slowest
    for _, li, c in heavy[skip:skip + n]:
        pick, keys = [], set()
        fam = {}
        for p in c:
            f = (p["spatial"], p["sched"], p["KS"], p["Q"] == 1, p["WRES"])
            fam.setdefault(f, p)
        if layers[li]["kind"] == "dw":  # the pick before the input term (R = 1): never worse than before
            old = min(c, key=lambda p: (p["t"] - p["parts"]["inp"], p["mem"]))
        else:
            old = min(c, key=lambda p: (estimate_sum(layers[li], p), p["mem"]))
        first = c[:1] if retune is not None else []  # the current override, re-measured alongside
        for p in first + c[: max(1, m // 2)] + [old] + list(fam.values()):
            k = tuple(plan_key(p))
            if k not in keys and len(pick) < m:
                keys.add(k)
                pick.append(p)
        for i, p in enumerate(pick):
            out.append(dict(layers[li], name=f"{layers[li]['name']}#{i}", force_plan=p))
            info.append(dict(layer=layers[li]["name"], cand=i, key=plan_key(p), est_us=p["t"] / 1e3,
                             ddr_b=int(p["parts"].get("ddr", p["parts"].get("inp", 0)) / COEF["ddr"])))
    return out, info


# ---- blob: heads + weight chunks -------------------------------------------------------


DM_BANK = 0x2000  # core data memory: 8 banks of 8 KB (0x70000 + n * 0x2000)
BANK_ALIGN = True  # --no-bank-align packs the arena (the layout before 2026-10-29)


def arena_layout(L, p):
    """Core arena addresses. The MAC loop reads W and RING in the same cycle (two load
    units), the input DMA writes RING while the core reads it, the output DMA reads OUT
    while the epilogue writes it: each in its own 8 KB bank where the arena has room
    (yolo26n: almost always). Tries, in order: every buffer bank-aligned from bank 1;
    W packed at ARENA0 and the rest aligned; only RING and OUT aligned; packed."""
    out_b = p["OSLOT"] * p["RPP"] * p["CO"] * (p["NPX"] * 8 if L["kind"] == "attn" else p["MBe"] * 64)
    segs = [("A_W", p["wmem"]), ("A_RING", p["NSLOT"] * p["SLOT"] + SLACK), ("A_ACC", p["acc"]),
            ("A_OUT", out_b), ("A_RES", p["res"]), ("A_TRASH", p["trash"])]
    def place(start, align):
        a, d = start, {}
        for k, n in segs:
            if k in align and n:
                a = roundup(a, DM_BANK)
            d[k], a = a, a + n
        return d, a
    tries = [(roundup(ARENA0, DM_BANK), {"A_W", "A_RING", "A_ACC", "A_OUT", "A_RES"}),
             (ARENA0, {"A_RING", "A_ACC", "A_OUT", "A_RES"}), (ARENA0, {"A_RING", "A_OUT"}), (ARENA0, set())]
    for start, align in (tries if BANK_ALIGN else tries[-1:]):
        d, end = place(start, align)
        if end <= ARENA1:
            d["A_LUTCD"] = lutcd_slot([(d[k], d[k] + n) for k, n in segs if n])
            return d
    raise AssertionError((L["name"], end - ARENA1))


LUT_BANK0_END = 0x74000  # ye_lut_ab (0x70c00) is in the first 16 KB bank of core memory
YE_LUT_CD = 0x71000      # eng/aieml.bcf ye_lut_cd: the fallback, next to ab


def lutcd_slot(used):
    """A free 64 B-aligned 1 KB of the arena past the first 16 KB bank for the LUT's cd table
    (ab and cd in one 16 KB bank: 0.77 instead of 0.52 cycles/B, skill aielutbankconflict);
    ye_lut_cd (next to ab, the slow placement) when the layer leaves no such room."""
    a = max(ARENA0, LUT_BANK0_END)
    for s, e in sorted(used) + [(ARENA1, ARENA1)]:
        if s - a >= 1024:
            return a
        a = max(a, roundup(e, 64))
    return YE_LUT_CD


def head_words(L, p, c, li):
    d = L["prep"]
    h = np.zeros(HEAD // 4, np.int64)
    cc = p["cores"][c]
    co = cc["co"]
    W = dict(MAGIC=0x31474559, LAYER=li, KIND=YK[L["kind"]] if co else YK["idle"],
             MODE=0 if p["sched"] == "ring" else 1, K=L["k"], S=L["s"], CBI=p["CBI"],
             CQ=co if p.get("dw") else p["CQ"], Q=p["Q"], CO=co, NP=2, P=ceil_div(co, 2), NPX=p["NPX"],
             MB=p["MBe"], WSTC=p["WSTC"], RINPX=p["RINPX"], ROWS=p["ROWS"], R=p["R"], G=p["G"], ROWS_IN=p["ROWS_IN"],
             WRES=int(p["WRES"]), FLAGS=(YF_LUT if L["act"] == "silu" else 0) | (YF_ADD if "addend" in L else 0),
             SHIFT=d["S"], SHIFT1=d.get("S1", -1) + 1, CBA=p["CBO"], CB0=cc["cb0"], NSLOT=p["NSLOT"], SLOT=p["SLOT"], CHUNK=p["chunk"],
             OSLOT=p["OSLOT"], ZIN=L["zin"], RPP=p["RPP"], KS=p["KS"], KPOS=cc["kpos"],
             TPRE=cc["tpre"] if p["sched"] == "chunk" else 0, TPOST=cc["tpost"] if p["sched"] == "chunk" else 0)
    if "addend" in L:
        W.update(AV=d["Av"], AA=d["Aa"], AC=d["C"], ASH=d["SH"])
    if L["kind"] == "attn":  # AV Me, ASH Se, AC Dmax, AA Mg, SHIFT Sg + F; CQ kd / 8, CBA hd / 8, G heads
        W.update(K=0, CQ=p["CQ"], P=1, NP=p["P"], CBA=p["CBA"], FLAGS=YF_LUT, AV=d["Me"], ASH=d["Se"],
                 AC=attn_dmax(d), AA=d["Mg"], SHIFT=d["Sg"] + yq.ATT_F, MB=p["MBe"])
    W.update(arena_layout(L, p))
    for k, v in W.items():
        h[YHI[k]] = v
    b = bytearray(h.astype("<i4").tobytes())
    if L["act"] == "silu":
        b[256:512] = d["lut"].astype(np.int8).tobytes()
    if L["kind"] == "attn":  # e' = LUT_E[idx] - 128 at key idx - 128 (position idx)
        b[256:512] = (np.asarray(d["lut_e"], np.int64) - 128).astype(np.int8).tobytes()
    return bytes(b)


def chunks_dw(L, p, c):
    """Depthwise: per pass {B, M} + [tap 9][nb 2][8 px][8 ch] (weight replicated over px)."""
    d = L["prep"]
    wq = d["wq"][:, 0]  # (C, 3, 3)
    C = wq.shape[0]
    cc = p["cores"][c]
    out = []
    for pp in range(ceil_div(cc["co"], 2)):
        prm = bytearray(PRM_CHUNK)
        t = np.zeros((9, 2, 8, 8), np.int64)
        for nb in range(2):
            blk = pp * 2 + nb
            if blk >= cc["co"]:
                continue
            for n in range(8):
                ch = (cc["cb0"] + blk) * 8 + n
                if ch >= C:
                    continue
                t[:, nb, :, n] = wq[ch].reshape(9)[:, None]
                i = nb * 8 + n
                prm[4 * i : 4 * i + 4] = int(d["B"][ch]).to_bytes(4, "little", signed=True)
                prm[64 + 2 * i : 66 + 2 * i] = int(d["M"][ch]).to_bytes(2, "little", signed=True)
        out.append(bytes(prm) + t.astype(np.int8).tobytes())
    return out


def chunks(L, p, c):
    """Column c's weight chunks: pass p outer for RING, q outer / p inner for CHUNK
    (the order the kernel acquires them): [tap][kc][nb][8 ci][8 co] each."""
    wq = L["prep"]["wq"]  # (Cout, Cin, k, k)
    k = L["k"]
    cc = p["cores"][c]
    co = cc["co"]
    kb0 = cc["tpre"] if p["sched"] == "chunk" else 0
    Cout, Cin = wq.shape[:2]
    Wp = np.zeros((roundup(Cout, 8) + 16, p["CBI"] * 8, k, k), np.int64)
    Wp[:Cout, :Cin] = wq
    out = []
    order = [(q, pp) for q in range(p["Q"]) for pp in range(ceil_div(co, 2))]
    for q, pp in order:
        t = np.zeros((k * k, p["CQ"], 2, 8, 8), np.int64)
        for nb in range(2):
            blk = pp * 2 + nb
            if blk >= co:
                continue
            o0 = (cc["cb0"] + blk) * 8
            for kc in range(p["CQ"]):
                i0 = (kb0 + q * p["CQ"] + kc) * 8
                # [kh][kw][8 ci][8 co]
                w = Wp[o0 : o0 + 8, i0 : i0 + 8]  # (8 co, 8 ci, k, k)
                t[:, kc, nb] = w.transpose(2, 3, 1, 0).reshape(k * k, 8, 8)
        prm = bytearray(PRM_CHUNK)
        d = L["prep"]
        for i in range(16):
            ch = (cc["cb0"] + pp * 2) * 8 + i
            if pp * 16 + i < co * 8 and ch < Cout:
                prm[4 * i : 4 * i + 4] = int(d["B"][ch]).to_bytes(4, "little", signed=True)
                prm[64 + 2 * i : 66 + 2 * i] = int(d["M"][ch]).to_bytes(2, "little", signed=True)
        out.append(bytes(prm) + t.astype(np.int8).tobytes())
    return out


# ---- golden ------------------------------------------------------------------------------


def to_p8(t, b, blk0, z):
    """int tensor (C, H, W) -> writes its blocks of buffer image array (CB, H+2, WST, 8)."""
    C, H, W = t.shape
    a = np.asarray(t, np.int64)
    pad = np.zeros((ceil_div(C, 8) * 8, H, W), np.int64)
    pad[:C] = a
    return pad.reshape(-1, 8, H, W).transpose(0, 2, 3, 1)  # (cb, H, W, 8)


def hrnet_front(a):
    """HRNet-W32 (--model = mmpose checkpoint) at --imgsz: graph, calibration crops, test crop.
    Crops are COCO val2017 people (GT boxes, the eval's affine crop), normalized as mmpose does."""
    sys.path.insert(0, os.path.join(HERE, "../../../app/kernelonly/multicampose/tools"))
    import hrnet_graph as hg
    from hrnet_common import Geometry, load_model
    import cv2
    from pycocotools.coco import COCO
    hw = tuple(a.imgsz) if a.imgsz else (256, 192)
    g = hg.build(load_model(a.model).double(), hw)
    geo = Geometry(*hw)
    c = COCO(os.path.join(a.coco, "annotations/person_keypoints_val2017.json"))
    anns = [x for x in c.loadAnns(c.getAnnIds(catIds=[1], iscrowd=False)) if x["num_keypoints"] >= 10]
    crops = []
    for x in anns[: a.calib + 1]:
        im = cv2.imread(os.path.join(a.coco, "images/val2017", c.imgs[x["image_id"]]["file_name"]))
        cc, s = geo.box_cs(x["bbox"])
        crops.append(geo.crop(im, cc, s)[0].astype(np.float64))
    return g, crops[1:], crops[0]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--model", default="yolo26n.pt")
    ap.add_argument("--out", required=True)
    ap.add_argument("--data", default="coco128")
    ap.add_argument("--calib", type=int, default=16)
    ap.add_argument("--image", default=None)
    ap.add_argument("--hash-golden", action="store_true",
                    help="ship only the image buffer; layers are checked by FNV-1a hashes of their output regions")
    ap.add_argument("--tune", type=int, default=0,
                    help="build a tuning net: the N heaviest conv / dw layers x --tune-m candidate plans (tune.json)")
    ap.add_argument("--tune-m", type=int, default=6)
    ap.add_argument("--tune-retune", default=None,
                    help="board log of the --plan-override net: re-tune the --tune N layers it measured slowest, "
                         "overridden ones included")
    ap.add_argument("--hrnet-fuse-low", action="store_true",
                    help="HRNet: 1x1 fusion convs at the low resolution (hrnet_graph.FUSE_LOW)")
    ap.add_argument("--k3s2-core-deint", action="store_true",
                    help="3x3 s2 CHUNK plans the DMA cannot deinterleave run on kernel variant yk32d (HRNet)")
    ap.add_argument("--plan-override", default=None, help="tune_pick.py output: {layer name: plan key}")
    ap.add_argument("--no-bank-align", action="store_true", help="pack the core arena (no 8 KB bank separation)")
    ap.add_argument("--ddr-align64", action="store_true", help="64 B-aligned DDR rows (pitch roundup(W + 2, 8))")
    ap.add_argument("--front", default="yolo", choices=["yolo", "hrnet"],
                    help="graph front end: ultralytics YOLO (detect / pose) or HRNet-W32 top-down pose")
    ap.add_argument("--imgsz", nargs=2, type=int, default=None, metavar=("H", "W"),
                    help="input size (YOLO default 640 x 640; HRNet default 256 x 192)")
    ap.add_argument("--coco", default=None, help="HRNet: COCO root (val2017 + person_keypoints) for crops")
    ap.add_argument("--reuse-buffers", action="store_true",
                    help="plain tensors share DDR buffers by liveness (HRNet: ~24 MB -> a few MB per image); "
                         "per-layer golden checks no longer apply (implies --hash-golden): verify end to end")
    ap.add_argument("--calib-mode", default="minmax", choices=["minmax", "avgminmax"],
                    help="activation ranges: global extremes, or per-image extremes averaged")
    a = ap.parse_args()
    if a.reuse_buffers:
        import yolo_plan
        yolo_plan.REUSE = True
        a.hash_golden = True
    global BANK_ALIGN, DDR_ALIGN64, K32D_OK
    K32D_OK = a.k3s2_core_deint
    BANK_ALIGN = not a.no_bank_align
    DDR_ALIGN64 = a.ddr_align64
    if a.plan_override:
        OVERRIDE.update(__import__("json").load(open(a.plan_override)))
    os.makedirs(a.out, exist_ok=True)
    if a.front == "hrnet":
        if a.hrnet_fuse_low:
            os.environ["HRNET_FUSE_LOW"] = "1"  # read when hrnet_graph is imported (hrnet_front)
        g, calib_imgs, img = hrnet_front(a)
    else:
        imgsz = tuple(a.imgsz) if a.imgsz else 640
        model = yg.load_model(a.model)
        g = yg.build(model, imgsz)
        files = sorted(glob.glob(os.path.join(a.data, "images", "*", "*.jpg")))
        calib_imgs = [yg.letterbox(f, imgsz)[0] for f in files[-a.calib :]]
        img, _ = yg.letterbox(a.image or files[0], imgsz)
    yq.CALIB_MODE = a.calib_mode
    qm = yq.build_qmodel(g, calib_imgs, yg.run_float)
    import pickle  # the integer model itself: an app's reference pipeline runs yq.run_int on it
    with open(os.path.join(a.out, "qm.pkl"), "wb") as f:
        pickle.dump(qm, f)
    quant_gate(qm, img)
    img_q = yq.quant_input(qm, img)
    T = yq.run_int(qm, img_q)
    layers, bufs = lower(qm)
    for b in bufs.values():
        buf_geom(b)
    names = list(bufs)
    if a.tune:
        retune = None
        if a.tune_retune:  # "YE time layer <i> ... <us> us" of that net -> by layer name
            import re
            us = {int(m.group(1)): float(m.group(2))
                  for m in re.finditer(r"YE time layer +(\d+) .*? ([\d.]+) us", open(a.tune_retune).read())}
            retune = {L["name"]: us[i] for i, L in enumerate(layers) if i in us}
        layers, info = tune_layers(layers, a.tune, a.tune_m, retune)
        __import__("json").dump(info, open(os.path.join(a.out, "tune.json"), "w"), indent=1)
        used = {qm.g.inputs[0]}
        for L in layers:
            used |= {L["in"][0].name, L["out"][0].name} | ({L["addend"][0].name} if "addend" in L else set())
        names = [n for n in names if n in used]
    bidx = {n: i for i, n in enumerate(names)}

    # golden: every buffer's final content
    gold = {}
    for n, b in bufs.items():
        gold[n] = np.full((b.CB, b.H + 2, b.wst, 8), b.z, np.int64)
    place, _ = __import__("yolo_plan").assign_buffers(qm)
    for t, (b, blk0) in place.items():
        if t not in T:
            continue
        if any(op["op"] == "add" and op["fused_into"] == t for op in g.ops):
            continue  # the conv's pre-add value is never stored
        v = to_p8(T[t], b, blk0, b.z)
        C = T[t].shape[0]
        nb = ceil_div(C, 8)
        dst = gold[b.name][blk0 : blk0 + nb, 1 : b.H + 1, 1 : b.W + 1]
        dst[...] = v  # a partial last block: lanes >= C are 0 (the conv's zero weights and bias) ...
        prod = next((op for op in g.ops if op["out"] == t), None)
        if C % 8 and prod is not None and prod["op"] == "conv" and prod["act"] == "silu":
            # ... except after a LUT: a padded lane's p is 0, so the core writes LUT[0 + 128]
            # (yolo26n-pose's 85-channel cv4 convs; the next conv's weights for it are 0)
            dst[nb - 1, :, :, C % 8:] = int(qm.prep[t]["lut"][128])
    # (the image buffer holds 3 channels in block 0; lanes 3..7 stay z)

    # every DDR region an engine layer writes is written by that layer alone
    # (the golden holds each buffer's FINAL content; an in-place overwrite would
    # make a reader's golden input differ from what it really reads)
    owner = {}
    for li, L in enumerate(layers if not (a.tune or a.reuse_buffers) else []):  # tune copies / pooled buffers
        for (b, blk0) in L.get("outs", [L["out"]]):
            for k in range(ceil_div(L["out_shape"][0], 8)):
                key = (b.name, blk0 + k)
                assert key not in owner, f"layer {li} {L['name']} rewrites {key} of layer {owner[key]}"
                owner[key] = li
    if not a.tune and os.environ.get("YE_REORDER", "1") != "0":
        layers = reorder_layers(layers)
    blob = bytearray()
    lines = []
    rep = []
    tot = 0
    macs_tot = 0
    for li, L in enumerate(layers):
        L["zin"] = L["in"][0].z
        ent = dict(kind=L["kind"], name=L["name"])
        if L["kind"] == "up":
            L.update(k=1, s=1, act=None, prep=dict(S=0))
        if L["kind"] == "pool":
            L.update(act=None, prep=dict(S=0))
        if L["kind"] == "attn":
            L.update(k=0, s=1, act=None)
            L["prep"]["S"] = 0
            want = T[L["op"]["out"]].numpy() if hasattr(T[L["op"]["out"]], "numpy") else T[L["op"]["out"]]
            got = attn_emulate(L, np.asarray(T[L["op"]["ins"][0]]))
            assert (got == np.asarray(want)).all(), f"attn emulation mismatch {L['name']}"
        if L["kind"] in ("conv", "dw", "up", "pool", "attn"):
            p = plan_conv(L)
            L["plan"] = p
            offs, lens = [], []
            for c in range(MESH):
                while len(blob) % 64:
                    blob.append(0)
                offs.append(len(blob))
                s = head_words(L, p, c, li)
                assert len(s) == HEAD
                if p["cores"][c]["co"]:
                    s += b"".join(chunks_dw(L, p, c) if L["kind"] == "dw" else
                                  [bytes(PRM_CHUNK)] if L["kind"] == "attn" else
                                  [bytes(PRM_CHUNK)] * ceil_div(p["cores"][c]["co"], 2) if L["kind"] in ("up", "pool") else
                                  chunks(L, p, c))
                blob += s
                lens.append(len(s))
            ent.update(p=p, offs=offs, lens=lens)
            tot += p["t"]
            Cin, Hin, Win = L["in_shape"]
            Cout, Ho, Wo = L["out_shape"]
            mac = 0 if L["kind"] in ("up", "pool", "attn") else Ho * Wo * Cout * (1 if L["kind"] == "dw" else Cin) * L["k"] ** 2
            macs_tot += mac
            rep.append(f"{li:3d} {L['name']:28s} {str(L['in_shape']):16s}->{str(L['out_shape']):16s} k{L['k']}s{L['s']} "
                       f"{p['spatial']:4s} {p['sched']:5s} R{p['R']:2d} G{p['G']:2d} CQ{p['CQ']:2d} Q{p['Q']:2d} "
                       f"P{p['P']} {'WRES' if p['WRES'] else 'wstr'} mem {p['mem']:5d} t {p['t']/1e3:6.1f}us "
                       + " ".join(f"{k} {v/1e3:5.1f}" for k, v in p["parts"].items()))
        else:
            rep.append(f"{li:3d} {L['name']:28s} {str(L['in_shape']):16s}->{str(L['out_shape']):16s} {L['kind']} (CPU)")
        lines.append((L, ent))
    open(os.path.join(a.out, "ye_plan.txt"), "w").write(
        "\n".join(rep) + f"\nconv est {tot/1e6:.3f} ms  GMAC {macs_tot/1e9:.3f}  "
        f"util {macs_tot/(tot*1e-9)/(16*MAC_CYC*1e9)*100:.1f}% of 16x512 MAC/cycle\n")
    print(open(os.path.join(a.out, "ye_plan.txt")).read().splitlines()[-1])
    with open(os.path.join(a.out, "ye_blob.bin"), "wb") as f:
        f.write(blob)
    goff = {}
    img_buf = qm.g.inputs[0]
    with open(os.path.join(a.out, "ye_gold.bin"), "wb") as f:
        for n in names:
            goff[n] = f.tell() if (not a.hash_golden or n == img_buf) else 0
            if not a.hash_golden or n == img_buf:
                f.write(gold[n].astype(np.int8).tobytes())
    hashes = [region_hashes(L, gold) for L in layers]
    # serving contract (eng/host.cc YE_SERVE, web/aie_serve.py): the image in, the six head tensors out
    if not a.tune:  # (a tuning net has no head buffers)
        pl = __import__("yolo_plan").assign_buffers(qm)[0]
        sin, zin = qm.q[g.inputs[0]]
        IO["input"] = dict(buf=bidx[g.inputs[0]], C=3, H=g.shapes[g.inputs[0]][1], W=g.shapes[g.inputs[0]][2],
                           scale=float(sin), zp=int(zin))
        IO["model"] = os.path.splitext(os.path.basename(a.model))[0]
        IO["outputs"] = []
        for t in g.outputs:
            b, blk = pl[t]
            so, zo = qm.q[t]
            C, H, W = g.shapes[t]
            IO["outputs"].append(dict(name=t, buf=bidx[b.name], blk=blk, C=C, CB=ceil_div(C, 8), H=H, W=W, scale=float(so),
                                      zp=int(zo)))
    write_header(a.out, qm, g, layers, bufs, names, bidx, goff, lines, len(blob), T, img_q, hashes, a.hash_golden)


def quant_gate(qm, img):
    """The export's own accuracy gate: the integer model (== the board) against the float graph on the test
    image. A bit-exact board says nothing about this; an export whose outputs do not follow the float model is
    refused (YE_QCHECK_MIN, default 0.5; 0 turns the gate off, the line is still printed)."""
    c, t, _ = yq.quant_check(qm, img, yg.run_float)
    print(f"quant check: integer vs float outputs on the test image, smallest correlation {c:.4f} ({t})")
    qmin = float(os.environ.get("YE_QCHECK_MIN", "0.5"))
    if qmin > 0 and c < qmin:
        raise SystemExit(f"quant check FAILED: correlation {c:.4f} < {qmin:g} -- the integer model lost the "
                         "float model's outputs (see yolo_quant.py, two-stage requantize; YE_QCHECK_MIN=0 to export anyway)")


def layer_variant(L):
    """The kernel variant a layer runs on (eng/host.cc layer_kv): the host loads another core program when
    two consecutive layers differ in it (~40 us per switch on yolo26m)."""
    kind = L["kind"]
    if kind == "attn":
        return "att"
    if kind in ("up", "pool"):
        return "pu"
    if kind == "dw":
        return "dw"
    L.setdefault("zin", L["in"][0].z)
    p = plan_conv(L)
    if p.get("K32D"):
        return "k32d"
    return ("k1" if L["k"] == 1 else "k31" if L["s"] == 1 else "k32") + ("r" if p["sched"] != "chunk" else "")


def reorder_layers(layers, beam=2000):
    """Execution order with fewer kernel-variant switches, among the orders that keep every layer after the
    layers whose DDR regions it reads (input, addend) or shares (output). A beam search over topological
    orders; a ready layer of the loaded variant is always taken first. yolo26m: 66 -> 54 switches per pass."""
    n = len(layers)
    var = [layer_variant(L) for L in layers]

    def regions(pairs, ch):
        return [(b.name, blk0, blk0 + ceil_div(ch, 8)) for (b, blk0) in pairs]

    deps, written = [set() for _ in range(n)], []
    for i, L in enumerate(layers):
        outs = regions(L.get("outs", [L["out"]]), L["out_shape"][0])
        reads = regions([L["in"]], L["in_shape"][0]) + (regions([L["addend"]], L["out_shape"][0]) if "addend" in L else [])
        for (nm, lo, hi) in reads + outs:
            deps[i] |= {j for j, (wn, wl, wh) in written if wn == nm and wl < hi and lo < wh}
        written += [(i, r) for r in outs]

    def count(order):
        return sum(1 for a, b in zip([None] + [var[i] for i in order], [var[i] for i in order]) if a != b)

    states = {(frozenset(), None): (0, [])}
    for _ in range(n):
        nxt = {}
        for (done, cur), (c, order) in states.items():
            ready = [i for i in range(n) if i not in done and deps[i] <= done]
            same = [i for i in ready if var[i] == cur]
            if same:
                cand = same[:1]
            else:
                first = {}
                for i in ready:
                    first.setdefault(var[i], i)
                cand = list(first.values())
            for i in cand:
                key, val = (done | {i}, var[i]), (c + (var[i] != cur), order + [i])
                if key not in nxt or nxt[key][0] > val[0]:
                    nxt[key] = val
        states = dict(sorted(nxt.items(), key=lambda kv: (kv[1][0], kv[1][1]))[:beam])
    c, order = min(states.values(), key=lambda v: (v[0], v[1]))
    before = count(range(n))
    if c >= before:
        return layers
    print(f"layer order: {before} -> {c} kernel-variant switches per pass (YE_REORDER=0 keeps the graph order)")
    return [layers[i] for i in order]


def region_hashes(L, gold):
    """FNV-1a 64 over each output region of the layer, bytes in (block, row, px, lane) order --
    the order host.cc's check_region walks."""
    out = []
    for (b, blk0) in L.get("outs", [L["out"]]):
        nb = ceil_div(L["out_shape"][0], 8)
        H, W = L["out_shape"][1], L["out_shape"][2]
        reg = gold[b.name][blk0 : blk0 + nb, 1 : H + 1, 1 : W + 1].astype(np.int8)
        out.append(fnv1a_fast(reg.tobytes()))
    return out


def fnv1a_fast(b):
    import ctypes
    lib = _fnv_lib()
    return lib.fnv1a(ctypes.c_char_p(b), ctypes.c_size_t(len(b)))


_FNV = None


def _fnv_lib():
    global _FNV
    if _FNV is None:
        import ctypes
        import subprocess
        import tempfile
        d = tempfile.mkdtemp()
        open(os.path.join(d, "f.c"), "w").write(
            "#include <stdint.h>\n#include <stddef.h>\nuint64_t fnv1a(const unsigned char *p, size_t n)"
            "{uint64_t h=0xCBF29CE484222325ULL;for(size_t i=0;i<n;i++){h^=p[i];h*=0x100000001B3ULL;}return h;}\n")
        subprocess.check_call(["gcc", "-O2", "-shared", "-fPIC", "-o", os.path.join(d, "f.so"), os.path.join(d, "f.c")])
        _FNV = ctypes.CDLL(os.path.join(d, "f.so"))
        _FNV.fnv1a.restype = ctypes.c_uint64
    return _FNV


IO = {}  # serving contract, filled by main()


def write_header(out, qm, g, layers, bufs, names, bidx, goff, lines, blob_len, T, img_q, hashes, hash_golden):
    h = []
    h.append("/* generated by yolo_engine.py -- do not edit */")
    h.append("#ifndef YE_NET_H\n#define YE_NET_H")
    h.append(f"#define YE_NBUF {len(names)}\n#define YE_NLAYERS {len(layers)}\n#define YE_BLOB_BYTES {blob_len}")
    h.append(f"#define YE_IMG_BUF {bidx[qm.g.inputs[0]]}")
    h.append(f'#define YE_BLOB_PATH "{os.path.abspath(os.path.join(out, "ye_blob.bin"))}"')
    h.append(f'#define YE_GOLD_PATH "{os.path.abspath(os.path.join(out, "ye_gold.bin"))}"')
    h.append(f"#define YE_BUF_BASE_OFF {56 if DDR_ALIGN64 else 0} /* buffer start mod 64: column 1 on a line */")
    h.append("typedef struct { int CB, H, W, wst, z; long plane, bytes, gold_off; } ye_buf_t;")
    h.append("static const ye_buf_t ye_bufs[YE_NBUF] = {")
    for n in names:
        b = bufs[n]
        h.append(f"    {{{b.CB}, {b.H}, {b.W}, {b.wst}, {b.z}, {b.plane}L, {b.bytes}L, {goff[n]}L}}, /* {n} */")
    h.append("};")
    k32d = any(L["kind"] == "conv" and e["p"].get("K32D") for L, e in lines)
    if k32d:  # some 3x3 s2 CHUNK layer runs on yk32d (--k3s2-core-deint); field absent otherwise
        h.append("#define YE_K32D 1")
    h.append(
        "typedef struct {\n    int kind, mode, k, s, spatial; /* spatial 0 rows, 1 cols */\n"
        "    int in_buf, in_blk, cbi, out_buf, out_blk, cbo, add_buf, add_blk;\n"
        "    int Hin, Win, Ho, Wo, npx, rows, R, G, rows_in, rinpx, rpp, wres, q, p, cq, cba;\n"
        "    int co[4], cb0[4];\n    long blob_off[4], blob_len[4];\n"
        "    int aux; /* CPU fallback: index into the aux tables, -1 */\n"
        + ("    int k32d; /* 1: kernel variant yk32d (3x3 s2 CHUNK deinterleaved on the core) */\n" if k32d else "")
        + "} ye_layer_t;")
    h.append("static const ye_layer_t ye_layers[YE_NLAYERS] = {")
    for L, e in lines:
        ib, iblk = L["in"]
        ob, oblk = L["out"]
        Cin, Hin, Win = L["in_shape"]
        Cout, Ho, Wo = L["out_shape"]
        if L["kind"] in ("conv", "dw", "up", "pool", "attn"):
            p = e["p"]
            ab, ablk = L.get("addend", (None, 0))
            h.append(
                f"    {{{YK[L['kind']]}, {0 if p['sched']=='ring' else 1}, {L['k']}, {L['s']}, {0 if p['spatial']=='rows' else 1}, "
                f"{bidx[ib.name]}, {iblk}, {p['CBI']}, {bidx[ob.name]}, {oblk}, {p['CBO']}, "
                f"{bidx[ab.name] if ab else -1}, {ablk}, {Hin}, {Win}, {Ho}, {Wo}, {p['NPX']}, {p['ROWS']}, "
                f"{p['R']}, {p['G']}, {p['ROWS_IN']}, {p['RINPX']}, {p['RPP']}, {int(p['WRES'])}, {p['Q']}, {p['P']}, "
                f"{p['CQ']}, {p.get('CBA', 0)}, "
                f"{{{', '.join(map(str, p['cob']))}}}, {{{', '.join(map(str, p['cob0']))}}}, "
                f"{{{', '.join(f'{x}L' for x in e['offs'])}}}, {{{', '.join(f'{x}L' for x in e['lens'])}}}, -1"
                f"{', 1' if p.get('K32D') else ''}}}, /* {L['name']} */")
        else:
            h.append(
                f"    {{{YK[L['kind']]}, 0, 0, 0, 0, {bidx[ib.name]}, {iblk}, {ceil_div(Cin, 8)}, {bidx[ob.name]}, {oblk}, "
                f"{ceil_div(Cout, 8)}, -1, 0, {Hin}, {Win}, {Ho}, {Wo}, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, {{0}}, {{0}}, {{0}}, {{0}}, "
                f"{aux_index(L)}}}, /* {L['name']} */")
    h.append("};")
    if hash_golden:
        h.append("#define YE_GOLD_HASH 1 /* ye_gold.bin holds the image only; layers check by hash */")
    h.append("static const unsigned long long ye_hash[YE_NLAYERS][3] = {")
    for hs in hashes:
        hs = list(hs) + [0] * (3 - len(hs))
        h.append("    {" + ", ".join(f"0x{x:016x}ULL" for x in hs) + "},")
    h.append("};")
    h += aux_tables(qm, layers, bidx)
    if IO:  # serving: input image geometry, the head tensors to return
        h.append(f'#define YE_MODEL "{IO["model"]}"')
        h.append(f"#define YE_IN_H {IO['input']['H']}\n#define YE_IN_W {IO['input']['W']}")
        h.append(f"#define YE_NOUT {len(IO['outputs'])}")
        h.append("static const int ye_out[YE_NOUT][5] = { /* buf, blk, CB, H, W */")
        for o in IO["outputs"]:
            h.append(f"    {{{o['buf']}, {o['blk']}, {o['CB']}, {o['H']}, {o['W']}}}, /* {o['name']} */")
        h.append("};")
    h.append("#endif")
    open(os.path.join(out, "ye_net.h"), "w").write("\n".join(h) + "\n")
    import json  # the same tables for tooling (debug dumps, reports)
    js = dict(bufs=[dict(name=n, CB=bufs[n].CB, H=bufs[n].H, W=bufs[n].W, wst=bufs[n].wst, z=bufs[n].z,
                         plane=bufs[n].plane, bytes=bufs[n].bytes, gold_off=goff[n]) for n in names], layers=[])
    for L, e in lines:
        d = dict(name=L["name"], kind=L["kind"], in_buf=bidx[L["in"][0].name], in_blk=L["in"][1],
                 out_buf=bidx[L["out"][0].name], out_blk=L["out"][1], in_shape=L["in_shape"], out_shape=L["out_shape"])
        if "p" in e:
            d["plan"] = {k: (v if not isinstance(v, (np.integer,)) else int(v)) for k, v in e["p"].items() if k != "parts"}
            d["offs"], d["lens"] = e["offs"], e["lens"]
            d.update(k=L["k"], s=L["s"], act=L["act"])
            if "addend" in L:
                d["add_buf"], d["add_blk"] = bidx[L["addend"][0].name], L["addend"][1]
        js["layers"].append(d)
    js["io"] = IO
    json.dump(js, open(os.path.join(out, "ye_net.json"), "w"), indent=1, default=int)


_aux = []


def aux_index(L):
    _aux.append(L)
    return len(_aux) - 1


def aux_tables(qm, layers, bidx):
    """Constants for the CPU fallback of dw / pool / up / attn layers (host.cc)."""
    out = ["/* CPU fallback layers */", f"#define YE_NAUX {max(len(_aux), 1)}"]
    out.append("typedef struct { int kind; int ob[3], oblk[3]; int C; const signed char *w; const int *B, *M; int S;"
               " const signed char *lut; int add_buf, add_blk, Av, Aa, AC, ASH;"
               " int heads, kd, hd, Me, Se, Mg, Sg; const unsigned char *lute; } ye_aux_t;")
    defs = []
    ents = []
    for i, L in enumerate(_aux):
        e = dict(kind=YK[L["kind"]], ob=[0, 0, 0], oblk=[0, 0, 0], C=L["out_shape"][0], w="0", B="0", M="0", S=0,
                 lut="0", add_buf=-1, add_blk=0, Av=0, Aa=0, AC=0, ASH=0, heads=0, kd=0, hd=0, Me=0, Se=0, Mg=0, Sg=0,
                 lute="0")
        outs = L.get("outs", [L["out"]])
        for j, (b, blk) in enumerate(outs):
            e["ob"][j], e["oblk"][j] = bidx[b.name], blk
        if L["kind"] == "dw":
            d = L["prep"]
            defs.append(f"static const signed char ye_aux{i}_w[] = {{{', '.join(map(str, d['wq'].reshape(-1)))}}};")
            defs.append(f"static const int ye_aux{i}_B[] = {{{', '.join(map(str, d['B']))}}};")
            defs.append(f"static const int ye_aux{i}_M[] = {{{', '.join(map(str, d['M']))}}};")
            e.update(w=f"ye_aux{i}_w", B=f"ye_aux{i}_B", M=f"ye_aux{i}_M", S=d["S"])
            if L["act"] == "silu":
                defs.append(f"static const signed char ye_aux{i}_lut[] = {{{', '.join(map(str, d['lut']))}}};")
                e["lut"] = f"ye_aux{i}_lut"
            if "addend" in L:
                ab, ablk = L["addend"]
                e.update(add_buf=bidx[ab.name], add_blk=ablk, Av=d["Av"], Aa=d["Aa"], AC=d["C"], ASH=d["SH"])
        elif L["kind"] == "attn":
            d = L["prep"]
            op = L["op"]
            defs.append(f"static const unsigned char ye_aux{i}_lute[] = {{{', '.join(map(str, d['lut_e']))}}};")
            e.update(heads=op["heads"], kd=op["kd"], hd=op["hd"], Me=d["Me"], Se=d["Se"], Mg=d["Mg"], Sg=d["Sg"],
                     lute=f"ye_aux{i}_lute")
        ents.append("    {%d, {%s}, {%s}, %d, %s, %s, %s, %d, %s, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %s},"
                    % (e["kind"], ", ".join(map(str, e["ob"])), ", ".join(map(str, e["oblk"])), e["C"], e["w"], e["B"],
                       e["M"], e["S"], e["lut"], e["add_buf"], e["add_blk"], e["Av"], e["Aa"], e["AC"], e["ASH"],
                       e["heads"], e["kd"], e["hd"], e["Me"], e["Se"], e["Mg"], e["Sg"], e["lute"]))
    out += defs
    out.append("static const ye_aux_t ye_aux[YE_NAUX] = {")
    out += ents or ["    {0}"]
    out.append("};")
    return out


if __name__ == "__main__":
    main()
