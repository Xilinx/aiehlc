# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""The per-output scalar body of a GEMM written as loops (CPU code, or a naive HIP kernel where one thread
computes one output): the accumulator declaration, the reduction statement and the epilogue, with the
loop variable of each role.

hip2aie's direct (L0) translation keeps these statements VERBATIM and only rewrites their array subscripts
into accesses of the block the AIE core holds -- `A[i * K + k]` becomes `A_BLK(i, k)` -- so the user's own
arithmetic (casts, accumulator type, epilogue) runs on the core. The subscripts are checked to be the
affine form the recognized layout implies before anything is rewritten."""

from __future__ import annotations

import re
from dataclasses import dataclass

from . import source as S
from .recognize import GemmSem


@dataclass
class ScalarBody:
    acc: str  # accumulator variable
    acc_decl: str  # e.g. "int acc = 0;"
    reduce: str  # rewritten reduction statement, e.g. "acc += A_BLK(i, k) * B_BLK(j, k);"
    epilogue: str  # rewritten epilogue, e.g. "C_BLK(i, j) = (int8_t)acc;"
    i: str  # loop variables by role
    j: str
    k: str
    lines: dict  # role -> source line of the original statement
    original: dict  # role -> original statement text
    dropped: list[str]  # statements of the source that the AIE loop nest replaces (index setup, bounds checks)


_FOR = re.compile(r"for\s*\(\s*(?:const\s+)?(?:int|long|unsigned|size_t|int64_t|int32_t)?\s*([A-Za-z_]\w*)\s*=")


def _statement_after(text: str, i: int) -> tuple[str, int]:
    """The statement starting at text[i:] (a braced block or up to its ';'); returns (text, end)."""
    while text[i] in " \t\n":
        i += 1
    if text[i] == "{":
        j = S._match(text, i, "{", "}")
        return text[i:j + 1], j + 1
    j = text.index(";", i)
    return text[i:j + 1], j + 1


def _subscripts(stmt: str, buf: str) -> list[tuple[int, int, str]]:
    """(start, end, index expr) of every buf[...] in stmt."""
    out = []
    for m in re.finditer(r"\b" + re.escape(buf) + r"\s*\[", stmt):
        lb = m.end() - 1
        rb = S._match(stmt, lb, "[", "]")
        out.append((m.start(), rb + 1, stmt[lb + 1:rb]))
    return out


def _ids(expr: str) -> set[str]:
    return set(re.findall(r"\b[A-Za-z_]\w*\b", S._CAST.sub("", expr)))


def _check_layout(idx: str, row: str, k: str, layout_row_major: bool, dims: dict[str, int], rows_dim: str,
                  k_dim: str, what: str):
    aff = S.affine(idx, [row, k])
    cr = S.eval_c(aff.get(row, "0"), dims)
    ck = S.eval_c(aff.get(k, "0"), dims)
    c0 = S.eval_c(aff.get("", "0"), dims)
    want = (dims[k_dim], 1) if layout_row_major else (1, dims[rows_dim])
    if (cr, ck, c0) != (want[0], want[1], 0):
        raise ValueError(f"{what} subscript `{idx}` is {cr}*{row} + {ck}*{k} + {c0}, the recognized layout needs "
                         f"{want[0]}*{row} + {want[1]}*{k}")


def extract(fn: S.Function, g: GemmSem, dims: dict[str, int], file_text: str) -> ScalarBody:
    body = S.strip_comments(fn.body)
    base_line = file_text.count("\n", 0, fn.body_offset) + 1

    def line_of(pos: int) -> int:
        return base_line + body.count("\n", 0, pos)

    # the reduction: a for loop whose statement is `<acc> += ...` reading both inputs
    for m in _FOR.finditer(body):
        lp = body.index("(", m.start())
        rp = S._match(body, lp, "(", ")")
        stmt, end = _statement_after(body, rp + 1)
        inner = stmt.strip("{} \n\t")
        rm = re.match(r"\s*([A-Za-z_]\w*)\s*\+=\s*(.*);\s*$", inner, re.S)
        if not rm or not _subscripts(inner, g.a) or not _subscripts(inner, g.b):
            continue
        acc, k = rm.group(1), m.group(1)
        red_pos = body.index(inner.strip(), rp)
        break
    else:
        raise ValueError(f"no scalar reduction loop `acc += ... {g.a}[..] ... {g.b}[..]` in `{fn.name}`")
    dm = re.search(r"[^;{}]*\b" + re.escape(acc) + r"\s*=\s*[^;]*;", body[:m.start()])
    if not dm:
        raise ValueError(f"no declaration of the accumulator `{acc}` before the reduction loop")
    acc_decl = " ".join(dm.group(0).split())
    # the match starts right after the previous `;` / `{`, newline included: the line is that of its first token
    decl_pos = dm.start() + len(dm.group(0)) - len(dm.group(0).lstrip())
    em = None
    for em_ in re.finditer(r"\b" + re.escape(g.c) + r"\s*\[[^;]*=[^;]*\b" + re.escape(acc) + r"\b[^;]*;", body[end:]):
        em = em_
        break
    if not em:
        raise ValueError(f"no epilogue `{g.c}[..] = ... {acc} ...;` after the reduction loop")
    epi = " ".join(em.group(0).split())
    epi_pos = end + em.start()
    red = " ".join(inner.split())
    sizes = {g.m, g.n, g.k}
    # roles of the index variables
    a_subs, b_subs, c_subs = _subscripts(red, g.a), _subscripts(red, g.b), _subscripts(epi, g.c)
    i_c = {v for _, _, e in a_subs for v in _ids(e)} - sizes - {k}
    j_c = {v for _, _, e in b_subs for v in _ids(e)} - sizes - {k}
    if len(i_c) != 1 or len(j_c) != 1:
        raise ValueError(f"cannot tell the row variables apart: {g.a} uses {sorted(i_c)}, {g.b} uses {sorted(j_c)}")
    i, j = i_c.pop(), j_c.pop()
    for _, _, e in a_subs:
        _check_layout(e, i, k, g.a_layout == "MK", dims, g.m, g.k, g.a)
    for _, _, e in b_subs:
        _check_layout(e, j, k, g.b_layout == "NK", dims, g.n, g.k, g.b)
    for _, _, e in c_subs:
        aff = S.affine(e, [i, j])
        ci, cj = S.eval_c(aff.get(i, "0"), dims), S.eval_c(aff.get(j, "0"), dims)
        want = (dims[g.n], 1) if g.c_layout == "MN" else (1, dims[g.m])
        if (ci, cj) != want:
            raise ValueError(f"{g.c} subscript `{e}` does not match the recognized layout {g.c_layout}")

    def rewrite(stmt: str, buf: str, macro: str, args: str) -> str:
        out, last = [], 0
        for s0, s1, _ in _subscripts(stmt, buf):
            out.append(stmt[last:s0] + f"{macro}({args})")
            last = s1
        return "".join(out) + stmt[last:]

    red_w = rewrite(rewrite(red, g.a, "A_BLK", f"{i}, {k}"), g.b, "B_BLK", f"{j}, {k}")
    epi_w = rewrite(epi, g.c, "C_BLK", f"{i}, {j}")
    # what the AIE loop nest replaces: the source statements that are neither of the three
    dropped = []
    prefix = body[:m.start()]
    loops = [f.group(1) for f in _FOR.finditer(prefix)]
    if loops:
        dropped.append(f"the loops over {', '.join(loops)} (the AIE core's tile loops take their place)")
    while _FOR.search(prefix):  # remove each for (...) header
        f = _FOR.search(prefix)
        lp = prefix.index("(", f.start())
        prefix = prefix[:f.start()] + prefix[S._match(prefix, lp, "(", ")") + 1:]
    for st in re.split(r";", prefix):
        st = " ".join(st.split())
        st = st.strip("{} ")
        if st and acc_decl.rstrip(";") not in st:
            dropped.append(st + ";")
    return ScalarBody(acc, acc_decl, red_w, epi_w, i, j, k,
                      {"acc_decl": line_of(decl_pos), "reduce": line_of(red_pos), "epilogue": line_of(epi_pos)},
                      {"acc_decl": acc_decl, "reduce": red, "epilogue": epi}, dropped)
