# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""What a traced kernel computes (semantics) and how it is organized (tiling, staging, reuse).

Semantics are PROVEN on the trace shape: every candidate contraction (role of each size, layout of each
matrix, epilogue) is computed in numpy and compared with the kernel's actual output, element for element.
The organization is READ from the access trace: which output rectangle a block / wave writes, which K
range each phase between barriers loads, how LDS is used. Nothing is inferred from names or comments."""

from __future__ import annotations

import itertools
from collections import Counter
from dataclasses import dataclass, field

import numpy as np

from .trace import Trace


@dataclass
class GemmSem:
    a: str  # buffer names
    b: str
    c: str
    m: str  # dimension names (as bound in the launch / function)
    n: str
    k: str
    a_layout: str  # "MK" (row-major, K contiguous) or "KM"
    b_layout: str  # "NK" or "KN"
    c_layout: str  # "MN" or "NM"
    in_dtype: str
    out_dtype: str
    epilogue: str  # "wrap" (low bits, C cast), "saturate", "none" (int32 out)

    def describe(self) -> str:
        bt = "B^T" if self.b_layout == "NK" else "B"
        return (f"{self.c}[{self.m} x {self.n}] = {self.epilogue}({self.a}[{self.m} x {self.k}] . {bt}), "
                f"{self.in_dtype} x {self.in_dtype} -> {'fp32' if self.in_dtype in FLOAT else 'int32'} accumulate -> "
                f"{self.out_dtype}; layouts A {self.a_layout}, "
                f"B {self.b_layout}, C {self.c_layout}")


def _view(buf: np.ndarray, dtype: str, rows: int, cols: int) -> np.ndarray:
    n = rows * cols
    return buf.view(dtype)[:n].reshape(rows, cols)


FLOAT = ("bf16", "fp16", "fp32")
# output rounding (relative) of each float type; plus a share of the sum of |products| for the order of the sums
_OUT_REL = {"bf16": 2.0 ** -7, "fp16": 2.0 ** -10, "fp32": 0.0}
_SUM_REL = 2.0 ** -14


def _fvalues(buf: np.ndarray, dtype: str, n: int) -> np.ndarray:
    """The first n elements of a float buffer as float64 (bf16 is the upper half of an fp32)."""
    if dtype == "bf16":
        return ((buf.view(np.uint16)[:n].astype(np.uint32) << 16).view(np.float32)).astype(np.float64)
    if dtype == "fp16":
        return buf.view(np.float16)[:n].astype(np.float64)
    return buf.view(np.float32)[:n].astype(np.float64)


def _recognize_float(tr: Trace, c: str, ins: list[str], names: list[str]) -> GemmSem:
    """Floating point GEMM: the same candidates as the integer one, compared within the rounding of the output
    type plus 2^-14 of the sum of |products| (the GPU and the AIE sum in different orders). An epilogue is the
    conversion to C's type: `round` (to bf16 / fp16, nearest even) or `none` (fp32 out)."""
    dc = tr.dtype[c]
    for m, n, k in itertools.permutations(names, 3):
        dm, dn, dk = tr.dims[m], tr.dims[n], tr.dims[k]
        for a, b in ((ins[0], ins[1]), (ins[1], ins[0])):
            if tr.dtype[a] != tr.dtype[b]:
                continue
            Av = _fvalues(tr.inputs[a], tr.dtype[a], dm * dk)
            Bv = _fvalues(tr.inputs[b], tr.dtype[b], dn * dk)
            for al in ("MK", "KM"):
                A = Av.reshape(dm, dk) if al == "MK" else Av.reshape(dk, dm).T
                for bl in ("NK", "KN"):
                    B = Bv.reshape(dn, dk) if bl == "NK" else Bv.reshape(dk, dn).T
                    ref, l1 = A @ B.T, np.abs(A) @ np.abs(B).T
                    tol = _OUT_REL[dc] * np.abs(ref) + _SUM_REL * l1 + 1e-6
                    Cv = _fvalues(tr.bufs[c], dc, dm * dn)
                    for cl in ("MN", "NM"):
                        got = Cv.reshape(dm, dn) if cl == "MN" else Cv.reshape(dn, dm).T
                        if np.all(np.abs(got - ref) <= tol):
                            return GemmSem(a, b, c, m, n, k, al, bl, cl, tr.dtype[a], dc,
                                           "none" if dc == "fp32" else "round")
    raise ValueError("not a GEMM: no contraction of the two inputs (any size role, layout or epilogue) "
                     "reproduces the output within the floating point tolerance")


def recognize_gemm(tr: Trace) -> GemmSem:
    outs, ins = tr.written(), tr.read_only()
    if len(outs) != 1 or len(ins) != 2:
        raise ValueError(f"not a GEMM: expected 2 read-only buffers and 1 written buffer, the trace shows "
                         f"read-only {ins}, written {outs}")
    c = outs[0]
    names = [n for n in tr.dims]
    if len(names) < 3:
        raise ValueError(f"not a GEMM: need three sizes, the launch binds {names}")
    if tr.dtype[c] in FLOAT or any(tr.dtype[x] in FLOAT for x in ins):
        return _recognize_float(tr, c, ins, names)
    for m, n, k in itertools.permutations(names, 3):
        dm, dn, dk = tr.dims[m], tr.dims[n], tr.dims[k]
        for a, b in ((ins[0], ins[1]), (ins[1], ins[0])):
            for al in ("MK", "KM"):
                A = _view(tr.inputs[a], tr.dtype[a], dm, dk) if al == "MK" else _view(tr.inputs[a], tr.dtype[a], dk, dm).T
                for bl in ("NK", "KN"):
                    B = _view(tr.inputs[b], tr.dtype[b], dn, dk) if bl == "NK" else _view(tr.inputs[b], tr.dtype[b], dk, dn).T
                    acc = A.astype(np.int64) @ B.astype(np.int64).T
                    for cl in ("MN", "NM"):
                        Cv = _view(tr.bufs[c], tr.dtype[c], dm, dn) if cl == "MN" else _view(tr.bufs[c], tr.dtype[c], dn, dm).T
                        info = np.iinfo(Cv.dtype)
                        for epi in ("wrap", "saturate", "none"):
                            if epi == "wrap":
                                want = acc.astype(Cv.dtype)
                            elif epi == "saturate":
                                want = np.clip(acc, info.min, info.max).astype(Cv.dtype)
                            else:
                                if Cv.dtype.itemsize < 4:
                                    continue
                                want = acc.astype(Cv.dtype)
                            if np.array_equal(Cv, want):
                                if epi == "none" and np.array_equal(acc.astype(Cv.dtype), want):
                                    epi = "wrap" if Cv.dtype.itemsize < 8 and Cv.dtype.itemsize < 4 else "none"
                                return GemmSem(a, b, c, m, n, k, al, bl, cl, tr.dtype[a], tr.dtype[c], epi)
    raise ValueError("not a GEMM: no contraction of the two inputs (any size role, layout or epilogue) "
                     "reproduces the output")


# ---- organization ---------------------------------------------------------------------------------------
@dataclass
class Rect:
    r0: int
    r1: int
    c0: int
    c1: int
    full: bool

    @property
    def rows(self):
        return self.r1 - self.r0

    @property
    def cols(self):
        return self.c1 - self.c0


@dataclass
class Phase:
    index: int
    a_k: tuple[int, int] | None  # K range loaded from global (None = no global load of A)
    b_k: tuple[int, int] | None
    a_rows: tuple[int, int] | None
    b_rows: tuple[int, int] | None
    lds_w: int  # bytes written / read in LDS
    lds_r: int
    lds_disjoint: bool  # wrote one LDS region while reading another (a second buffer)


@dataclass
class Organization:
    grid: tuple[int, int, int]  # at the trace shape
    block_threads: int
    waves_per_block: int
    block_tile: tuple[int, int]  # output rows x cols per block
    wave_tile: tuple[int, int] | None
    block_map: dict  # i0 / j0 as affine in blockIdx: {"i0": {"x": .., "y": .., "z": .., "c": ..}, ...}
    k_chunk: int  # K elements per staged chunk (= K when the kernel does not stage)
    phases_per_chunk: float
    staged_lds: bool  # operands go through __shared__
    double_buffer: bool
    lds_bytes: int
    lds_row: tuple[int, int] | None  # (data bytes, stride bytes) of the staged rows (padding = stride - data)
    compute: str  # "mfma_32x32x8i8" / "mfma_16x16x16i8" / "sdot4" / "scalar"
    compute_count: int  # instructions (MFMA counted per wave)
    regblock: tuple[int, int] | None  # MFMA tiles per wave (rows x cols)
    per_thread_outputs: int
    notes: list[str] = field(default_factory=list)


def _elem_rc(off: np.ndarray, elem: int, _layout_rows: int, layout_cols: int, transposed: bool):
    """(row, col) in the logical matrix of byte offsets into a buffer stored layout_rows x layout_cols."""
    e = off // elem
    r, c = e // layout_cols, e % layout_cols
    return (c, r) if transposed else (r, c)


def _rect(rows: np.ndarray, cols: np.ndarray) -> Rect:
    r0, r1, c0, c1 = int(rows.min()), int(rows.max()) + 1, int(cols.min()), int(cols.max()) + 1
    full = len(set(zip(rows.tolist(), cols.tolist()))) == (r1 - r0) * (c1 - c0)
    return Rect(r0, r1, c0, c1, full)


def _fit(points: list[tuple[tuple[int, int, int], int]]) -> dict:
    X = np.array([[1, b[0], b[1], b[2]] for b, _ in points], dtype=float)
    y = np.array([v for _, v in points], dtype=float)
    coef, *_ = np.linalg.lstsq(X, y, rcond=None)
    coef = np.round(coef).astype(int)
    if not np.array_equal(X @ coef, y):
        raise ValueError("block -> tile mapping is not affine in blockIdx")
    return {"c": int(coef[0]), "x": int(coef[1]), "y": int(coef[2]), "z": int(coef[3])}


def organization(tr: Trace, g: GemmSem) -> Organization:
    dm, dn, dk = tr.dims[g.m], tr.dims[g.n], tr.dims[g.k]
    ec, ea, eb = tr.elem[g.c], tr.elem[g.a], tr.elem[g.b]
    c_dims = (dm, dn) if g.c_layout == "MN" else (dn, dm)
    a_dims = (dm, dk) if g.a_layout == "MK" else (dk, dm)
    b_dims = (dn, dk) if g.b_layout == "NK" else (dk, dn)
    blocks = sorted({a.block for a in tr.accesses})
    notes = []
    # output rectangle per block / wave
    btile: tuple[int, int] | None = None
    wtile: tuple[int, int] | None = None
    pts_i, pts_j = [], []
    for b in blocks:
        ws = tr.acc(buf=g.c, rw="w", block=b)
        off = np.concatenate([w.offsets() for w in ws])
        i, j = _elem_rc(off, ec, *c_dims, g.c_layout == "NM")
        R = _rect(i, j)
        if not R.full:
            notes.append(f"block {b} writes a non-rectangular part of {g.c}")
        btile = btile or (R.rows, R.cols)
        pts_i.append((b, R.r0))
        pts_j.append((b, R.c0))
        if b == blocks[0] and len(ws) > 1:
            w0 = ws[0]
            i, j = _elem_rc(w0.offsets(), ec, *c_dims, g.c_layout == "NM")
            W = _rect(i, j)
            if W.full:  # a wave owns a rectangle (MFMA kernels); per-thread strided ownership has none
                wtile = (W.rows, W.cols)
            else:
                notes.append(f"a wave's outputs are strided (rows {W.r0}..{W.r1 - 1} not all owned): no wave tile")
    assert btile is not None
    bmap = {"i0": _fit(pts_i), "j0": _fit(pts_j)}
    for ax, n in zip("xyz", tr.grid):
        if n == 1 and not tr.cpu and any(bmap[t][ax] == 0 for t in ("i0", "j0")) and len(blocks) > 1:
            notes.append(f"blockIdx.{ax} has one block at the trace shape: its tile step is not identified")
    # phases of the first block
    b0 = blocks[0]
    phases, chunks = [], []
    nph = max([a.phase for a in tr.acc(block=b0)] + [0]) + 1
    for p in range(nph):
        def krange(buf, dims, transposed, elem):
            acc = tr.acc(buf=buf, rw="r", phase=p, block=b0)
            if not acc:
                return None, None
            off = np.concatenate([a.offsets() for a in acc])
            r, kk = _elem_rc(off, elem, *dims, transposed)
            return (int(kk.min()), int(kk.max()) + 1), (int(r.min()), int(r.max()) + 1)
        ak, ar = krange(g.a, a_dims, g.a_layout == "KM", ea)
        bk, br = krange(g.b, b_dims, g.b_layout == "KN", eb)
        lw = tr.acc(buf="__lds", rw="w", phase=p, block=b0)
        lr = tr.acc(buf="__lds", rw="r", phase=p, block=b0)
        sw = set(np.concatenate([a.offsets() for a in lw]).tolist()) if lw else set()
        sr = set(np.concatenate([a.offsets() for a in lr]).tolist()) if lr else set()
        phases.append(Phase(p, ak, bk, ar, br, len(sw), len(sr), bool(sw and sr and not (sw & sr))))
        if ak:
            chunks.append(ak[1] - ak[0])
    k_chunk = Counter(chunks).most_common(1)[0][0] if chunks else dk
    nchunks = max(1, dk // k_chunk)
    staged = any(ph.lds_w for ph in phases)
    double = any(ph.lds_disjoint and (ph.a_k or ph.b_k) for ph in phases)
    lds_row = None
    lw0 = tr.acc(buf="__lds", rw="w", phase=0, block=b0)
    if lw0:
        rs = sorted(r for a in lw0 for r in a.ranges)
        if len(rs) > 2:
            strides = Counter(rs[i + 1][0] - rs[i][0] for i in range(len(rs) - 1))
            lens = Counter(n for _, n in rs)
            lds_row = (lens.most_common(1)[0][0], strides.most_common(1)[0][0])
    st = tr.stats
    threads = tr.block[0] * tr.block[1] * tr.block[2]
    warp = st.get("warp", 64)  # lanes per wave (AMD 64) / warp (NVIDIA 32)
    fmf = [(key, st[key]) for key in ("mfma_32x32x8bf16", "mfma_32x32x8f16", "mfma_32x32x2f32") if st.get(key)]
    # wmma: every lane of the emulation computes the whole tile, the instruction count is per warp
    wmm = [(key, st[key]) for key in ("wmma_16x16x16s8", "wmma_16x16x16f16", "wmma_16x16x16bf16", "wmma_16x16x8tf32")
           if st.get(key)]
    if wmm:
        compute, cnt, mt = wmm[0][0], wmm[0][1] // warp, 16
    elif fmf:
        compute, cnt, mt = fmf[0][0], fmf[0][1] // 64, 32
    elif st.get("mfma_32x32x8i8"):
        compute, cnt, mt = "mfma_32x32x8i8", st["mfma_32x32x8i8"] // 64, 32
    elif st.get("mfma_16x16x16i8"):
        compute, cnt, mt = "mfma_16x16x16i8", st["mfma_16x16x16i8"] // 64, 16
    elif st.get("sdot4"):
        compute, cnt, mt = "sdot4", st["sdot4"], 0
    elif st.get("dp4a"):
        compute, cnt, mt = "dp4a", st["dp4a"], 0
    else:
        compute, cnt, mt = "scalar", dm * dn * dk, 0
    regblock = (wtile[0] // mt, wtile[1] // mt) if (mt and wtile) else None
    return Organization(tr.grid, threads, max(1, threads // warp), btile, wtile, bmap, k_chunk,
                        (st.get("barriers", 0) / max(1, len(blocks))) / nchunks, staged, double,
                        st.get("lds_span", 0), lds_row, compute, cnt, regblock,
                        btile[0] * btile[1] // max(1, threads), notes)
