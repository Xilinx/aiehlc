# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Where in the source each traced event happened, and which source lines each AIE decision comes from.

The runtime (emu/hipemu_rt.cpp) notes a return address per kind of event -- an access to a buffer or to LDS
/ shared memory (with its width), a barrier, a matrix / dot instruction, a warp collective. Here those
addresses become `file:line` (llvm-symbolizer, inline frames included, so a primitive inlined from a header or
from the user's own helper still lands on the user's line). `SourceMap` then groups the sites by role
(global loads of A, LDS stores, barriers, ...) so that the mapping and the emitter can say, for every AIE
construct, which source lines it replaces.

The facts themselves are read from the access trace (recognize.py); the sites only say WHERE in the source
they were produced. Declarations, which make no event (a `__shared__` array, `__launch_bounds__`, the
padding constant), are located in the source text and marked as such."""

from __future__ import annotations

import re
import shutil
import subprocess
from dataclasses import dataclass, field
from pathlib import Path

_MATRIX_OPS = ("mfma_", "wmma_", "sdot4", "dp4a")


@dataclass
class Site:
    what: str  # buffer name, "__lds", or an operation ("barrier", "mfma_32x32x8i8", "dp4a", "shfl", ...)
    rw: str
    bytes: int  # access width (0 for an operation)
    n: int  # how many times
    line: int  # innermost frame in the user's file (0: not found)
    chain: list[int] = field(default_factory=list)  # user-file lines innermost -> outermost (helpers, callers)
    phases: tuple[int, int] = (0, 0)  # first and last barrier phase it ran in


def _symbolizer() -> str | None:
    for c in ("/opt/rocm/llvm/bin/llvm-symbolizer", shutil.which("llvm-symbolizer")):
        if c and Path(c).exists():
            return c
    return None


def symbolize(exe: Path, raw: list[dict], src: Path) -> list[Site]:
    """Raw "site" events -> Sites with user-file line numbers (frames of other files are skipped)."""
    tool = _symbolizer()
    if not raw or tool is None:
        return []
    pie = exe.read_bytes()[16] == 3  # e_type ET_DYN: the symbolizer wants addresses relative to the load base
    for ev in raw:
        ev["pc"] = ev["pc"] - ev.get("base", 0) if pie else ev["pc"]
    pcs = sorted({ev["pc"] for ev in raw})
    r = subprocess.run([tool, f"--obj={exe}", "--inlining", "--functions=none"], input="".join(f"0x{p:x}\n" for p in pcs),
                       capture_output=True, text=True)
    frames: dict[int, list[int]] = {}
    want = src.resolve().name
    for pc, block in zip(pcs, r.stdout.strip("\n").split("\n\n")):
        lines = []
        for loc in block.splitlines():
            m = re.match(r"(.*):(\d+):\d+$", loc.strip())
            if m and Path(m.group(1)).name == want and int(m.group(2)) > 0:
                lines.append(int(m.group(2)))
        frames[pc] = lines
    out = []
    for ev in raw:
        ch = frames.get(ev["pc"], [])
        out.append(Site(ev["what"], ev["rw"], ev["bytes"], ev["n"], ch[0] if ch else 0, ch,
                        tuple(ev.get("phases", (0, 0)))))
    return out


@dataclass
class Role:
    """One role of the source (e.g. "global loads of A") and the lines that play it."""
    lines: list[int]
    note: str = ""  # e.g. "16-byte loads"

    def cite(self, src_name: str) -> str:
        if not self.lines:
            return ""
        return f"{src_name}:" + ranges(self.lines) + (f" ({self.note})" if self.note else "")


class SourceMap:
    """Source lines by role, from the trace's sites plus a few declarations found in the text."""

    def __init__(self, sites: list[Site], src: Path, a: str, b: str, c: str, kernel: str = "", launch_line: int = 0,
                 kind: str = "hip"):
        self.kind = kind
        self.src = src
        self.name = src.name
        self.text = src.read_text().splitlines() if src.exists() else []
        self.roles: dict[str, Role] = {}
        self._from_sites(sites, a, b, c)
        self._from_text(kernel, launch_line)

    # -- roles from what the code did --------------------------------------------------------------------
    def _lines(self, sites, pred) -> list[int]:
        return sorted({s.line for s in sites if s.line and pred(s)})

    def _width(self, sites, pred) -> str:
        w = sorted({s.bytes for s in sites if s.line and pred(s)})
        # the width of the x86 trace's accesses: a GPU vector load may be split there (CUDA's int4 read field by
        # field is four 4-byte loads), so it is reported, not used as a fact
        return f"{'/'.join(map(str, w))}-byte accesses in the x86 trace" if w else ""

    def _put(self, role: str, sites, pred, note: str = ""):
        ls = self._lines(sites, pred)
        if ls:
            self.roles[role] = Role(ls, note)

    def _from_sites(self, sites, a, b, c):
        # shared memory used only after the last barrier of the K loop (the last phase) is the epilogue -- e.g.
        # wmma's store_matrix_sync into a shared tile that the lanes then copy to C -- not staging / operands
        last = max((s.phases[1] for s in sites), default=0)
        epi = lambda s: s.what == "__lds" and last > 0 and s.phases[0] == last
        self._put("lds_epilogue", sites, epi)
        sites = [s for s in sites if not epi(s)]
        for nm, buf in (("A", a), ("B", b)):
            pred = lambda s, buf=buf: s.what == buf and s.rw == "r"
            self._put(f"load_{nm}", sites, pred, self._width(sites, pred))
        self._put("store_C", sites, lambda s: s.what == c and s.rw == "w",
                  self._width(sites, lambda s: s.what == c and s.rw == "w"))
        self._put("lds_store", sites, lambda s: s.what == "__lds" and s.rw == "w",
                  self._width(sites, lambda s: s.what == "__lds" and s.rw == "w"))
        self._put("lds_load", sites, lambda s: s.what == "__lds" and s.rw == "r",
                  self._width(sites, lambda s: s.what == "__lds" and s.rw == "r"))
        self._put("barrier", sites, lambda s: s.what == "barrier")
        ops = sorted({s.what for s in sites if s.what.startswith(_MATRIX_OPS)})
        self._put("matrix", sites, lambda s: s.what.startswith(_MATRIX_OPS), ", ".join(ops))
        self._put("shuffle", sites, lambda s: s.what == "shfl")
        # where a helper doing the access is CALLED from (the outermost user frame): a load issued at two places
        # -- before the K loop and inside it, ahead of the compute -- is the prefetch of a double buffer
        for role, pred in (("load_call", lambda s: s.what in (a, b) and s.rw == "r"),
                           ("lds_store_call", lambda s: s.what == "__lds" and s.rw == "w")):
            outer = sorted({s.chain[-1] for s in sites if len(s.chain) > 1 and pred(s)})
            if outer:
                self.roles[role] = Role(outer)
        # the callers of an inlined helper (the outermost user frame of each matrix op): the K loop body
        outer = sorted({s.chain[-1] for s in sites if s.chain and s.what.startswith(_MATRIX_OPS)})
        if outer and outer != self.roles.get("matrix", Role([])).lines:
            self.roles["matrix_call"] = Role(outer)

    # -- roles found in the text (declarations make no event) ---------------------------------------------
    def _grep(self, pattern: str, lo: int = 0, hi: int | None = None) -> list[int]:
        rx = re.compile(pattern)
        hi = len(self.text) if hi is None else hi
        return [i + 1 for i in range(lo, hi) if rx.search(_code(self.text[i]))]

    def _from_text(self, kernel: str, launch_line: int = 0):
        lo, hi = self._kernel_span(kernel)
        for role, pat in (("shared_decl", r"__shared__"), ("block_index", r"\bblockIdx\b"),
                          ("thread_index", r"\bthreadIdx\b"), ("launch_bounds", r"__launch_bounds__")):
            ls = self._grep(pat, lo, hi)
            if ls:
                self.roles[role] = Role(ls, "in the text")
        if launch_line:
            self.roles["launch"] = Role([launch_line], "the traced launch")

    def _kernel_span(self, kernel: str) -> tuple[int, int]:
        """Lines of the kernel's definition (from its signature to the matching brace); the whole file if not
        found."""
        if not kernel:
            return 0, len(self.text)
        rx = re.compile(r"\b" + re.escape(kernel) + r"\s*\(")
        for i, t in enumerate(self.text):
            if rx.search(t) and ("__global__" in t or (i and "__global__" in self.text[i - 1])):
                depth, seen = 0, False
                for j in range(i, len(self.text)):
                    depth += _code(self.text[j]).count("{") - _code(self.text[j]).count("}")
                    seen = seen or "{" in self.text[j]
                    if seen and depth <= 0:
                        return max(0, i - 1), j + 1
        return 0, len(self.text)

    def cite(self, *roles: str) -> str:
        """`file:l1,l2 (note); l3` for the roles that were found ('' when none)."""
        parts = [self.roles[r].cite(self.name) for r in roles if r in self.roles]
        return "; ".join(p for p in parts if p)

    def short(self, *roles: str) -> str:
        """Compact form for comments in generated code: `gemm_hip.cpp 197 A loads; 230,240 __syncthreads`."""
        words = SHORT.get(self.kind, SHORT["hip"])
        parts = []
        for r in roles:
            if r not in self.roles:
                continue
            ro = self.roles[r]
            label = ro.note if r == "matrix" and ro.note else words.get(r, r)  # the instruction's own name
            parts.append(ranges(ro.lines) + " " + label)
        return f"{self.name} " + "; ".join(parts) if parts else ""

    def line_text(self, n: int) -> str:
        return self.text[n - 1].strip() if 0 < n <= len(self.text) else ""


def ranges(lines: list[int]) -> str:
    """[169, 170, 171, 172, 180] -> '169-172,180'"""
    out, i = [], 0
    while i < len(lines):
        j = i
        while j + 1 < len(lines) and lines[j + 1] == lines[j] + 1:
            j += 1
        out.append(str(lines[i]) if i == j else f"{lines[i]}-{lines[j]}")
        i = j + 1
    return ",".join(out)


def _code(line: str) -> str:
    return line.split("//", 1)[0]


# What each role is, in words (the report's source-line table and the tutorial use them)
ROLE_TITLES = {
    "block_index": "block index (which tile a block computes)",
    "thread_index": "thread index (which part of the tile a thread moves / computes)",
    "shared_decl": "shared-memory (LDS) arrays",
    "load_A": "global-memory loads of A",
    "load_B": "global-memory loads of B",
    "load_call": "where the global loads are issued (several places = prefetch)",
    "lds_store": "stores into shared memory (staging)",
    "lds_store_call": "where the shared-memory stores are issued",
    "barrier": "block barriers (__syncthreads)",
    "lds_load": "shared-memory reads feeding the math",
    "lds_epilogue": "shared memory used by the epilogue (after the K loop)",
    "matrix": "matrix / dot instruction",
    "matrix_call": "where the matrix helper is called (the K loop body)",
    "shuffle": "warp collectives (shuffles, votes, __syncwarp)",
    "store_C": "the epilogue: stores of C",
    "launch_bounds": "__launch_bounds__ (occupancy hint)",
    "launch": "the kernel launch",
}

# Which source roles each mapping decision (mapping.py topic) comes from
TOPIC_ROLES = {
    "operation": ("load_A", "load_B", "matrix", "store_C", "lds_epilogue"),
    "data type": ("matrix",),
    "layouts": ("load_A", "load_B", "store_C"),
    "work division": ("block_index", "thread_index"),
    "grid -> cores": ("launch", "block_index"),
    "K staging": ("shared_decl", "load_A", "load_B", "lds_store", "barrier"),
    "overlap of load and compute": ("load_call", "lds_store_call", "barrier"),
    "compute": ("matrix", "matrix_call", "lds_load"),
    "operand layout": ("lds_store", "lds_load"),
    "bank conflicts": ("shared_decl", "lds_store", "lds_load"),
    "operand reuse": ("block_index", "load_A", "load_B"),
    "launch": ("launch", "launch_bounds"),
}

# Short role names per source language, for comments in the generated code
SHORT = {
    "hip": {"block_index": "blockIdx", "thread_index": "threadIdx", "shared_decl": "__shared__", "load_A": "A loads",
            "load_B": "B loads", "load_call": "load calls", "lds_store": "LDS stores",
            "lds_store_call": "LDS store calls", "barrier": "__syncthreads", "lds_load": "LDS fragment reads",
            "lds_epilogue": "LDS epilogue",
            "matrix": "MFMA", "matrix_call": "K-loop body", "shuffle": "wave collectives", "store_C": "C stores",
            "launch_bounds": "__launch_bounds__", "launch": "launch"},
}
SHORT["cuda"] = dict(SHORT["hip"], lds_store="shared stores", lds_store_call="shared store calls",
                     lds_load="shared fragment reads", lds_epilogue="shared-memory epilogue", shuffle="warp collectives")
SHORT["cpu"] = dict(SHORT["hip"], load_A="A reads", load_B="B reads", matrix="multiply-add", store_C="C stores")
