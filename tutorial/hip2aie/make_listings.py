#!/usr/bin/env python3
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Generate the hip2aie / cuda2aie tutorial listings and keep the chapters' code blocks identical to them.

    python3 tutorial/hip2aie/make_listings.py            # translate the examples, write listings, sync chapters
    python3 tutorial/hip2aie/make_listings.py --sync     # only re-sync the chapters from the listings on disk
    python3 tutorial/hip2aie/make_listings.py --check    # exit 1 if a chapter block is stale

Step 1 runs the real translator (`python -m frontend.hip2aie|cuda2aie translate`, x86 trace only -- no GPU and
no board) on the example kernels and copies what it writes into tutorial/<tool>/listings/<job>/: the generated
program, for the plan level the annotated kernel (gemm_plan_body.cc), and the report. Nothing in a listing is
written by hand.

Step 2 fills every block of a chapter that sits between
    <!-- listing: <path> [from="<text>"] [to="<text>" | to="}"] [numbered] -->
and
    <!-- /listing -->
with the lines of <path> (repo-relative) from the first line containing `from` to the first later line
containing `to` (`}`: the brace that closes the block opened at `from`), as a fenced block; `numbered` prefixes
each line with its line number in the file, so the `<- file:line` comments of the generated code can be
followed into the source listing.
"""

from __future__ import annotations

import argparse
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
DIMS = ("--dim", "M=7680", "--dim", "N=512", "--dim", "K=2560")
WMMA = ("--dim", "M=7680", "--dim", "N=128", "--dim", "K=2560", "--mesh", "2x2")  # chapter 2's wmma run

# (tool, job directory, source, --kernel / --function, level, shape and mesh)
JOBS = [
    ("hip2aie", "v4_vector", "example/hip2aie/hip/gemm_hip.cpp", ("--kernel", "gemm_mf<128, 128, 64, 2>"), "vector", DIMS),
    ("hip2aie", "v4_plan", "example/hip2aie/hip/gemm_hip.cpp", ("--kernel", "gemm_mf<128, 128, 64, 2>"), "plan", DIMS),
    ("hip2aie", "v0_scalar", "example/hip2aie/hip/gemm_hip.cpp", ("--kernel", "gemm_v0"), "scalar", DIMS),
    ("hip2aie", "cpu_scalar", "example/hip2aie/cpu/gemm_cpu.c", ("--function", "gemm_cpu"), "scalar", DIMS),
    ("cuda2aie", "v4_vector", "example/cuda2aie/cuda/gemm_cuda.cu", ("--kernel", "gemm_dp<128, 2>"), "vector", DIMS),
    ("cuda2aie", "v4_plan", "example/cuda2aie/cuda/gemm_cuda.cu", ("--kernel", "gemm_dp<128, 2>"), "plan", DIMS),
    ("cuda2aie", "v0_scalar", "example/cuda2aie/cuda/gemm_cuda.cu", ("--kernel", "gemm_v0"), "scalar", DIMS),
    ("cuda2aie", "wm_fp16_plan", "example/cuda2aie/cuda/gemm_cuda_fp.cu", ("--kernel", "gemm_wm<__half, __half>"),
     "plan", WMMA),
]
CHAPTERS = [HERE / "04_source_to_target.md", HERE / "05_primitives.md",
            REPO / "tutorial/cuda2aie/03_source_to_target.md", REPO / "tutorial/cuda2aie/04_primitives.md"]
BLOCK = re.compile(r"(<!-- listing: (?P<args>[^\n]*?) -->\n)(?P<body>.*?)(<!-- /listing -->)", re.S)
LANG = {".cu": "cuda", ".cpp": "cpp", ".cc": "cpp", ".c": "c", ".h": "cpp", ".md": "markdown"}


def translate():
    for tool, job, src, (flag, what), level, dims in JOBS:
        dst = REPO / "tutorial" / tool / "listings" / job
        with tempfile.TemporaryDirectory(dir=REPO / "tutorial") as tmp:
            cmd = [sys.executable, "-m", f"frontend.{tool}", "translate", str(REPO / src), flag, what, *dims,
                   "--level", level, "-o", tmp]
            r = subprocess.run(cmd, cwd=REPO / "src", capture_output=True, text=True)
            if r.returncode != 0:
                raise SystemExit(f"{tool} {job}: translate failed\n{r.stdout[-2000:]}\n{r.stderr[-2000:]}")
            if dst.exists():
                shutil.rmtree(dst)
            dst.mkdir(parents=True)
            prefix = {"hip2aie": "h2a", "cuda2aie": "c2a"}[tool]
            keep = [f"{prefix}_{level}.cc", f"{tool}_report.md"] + (["gemm_plan_body.cc"] if level == "plan" else [])
            for f in keep:
                shutil.copy(Path(tmp) / f, dst / f)
        print(f"[listings] {tool} {job}: {', '.join(keep)}")


def _span(lines: list[str], frm: str | None, to: str | None) -> tuple[int, int]:
    lo = 0 if frm is None else next((i for i, l in enumerate(lines) if frm in l), None)
    if lo is None:
        raise SystemExit(f"listing: `{frm}` not found")
    if to is None:
        return lo, len(lines)
    if to == "}":
        depth, seen = 0, False
        for i in range(lo, len(lines)):
            code = lines[i].split("//", 1)[0]
            depth += code.count("{") - code.count("}")
            seen = seen or "{" in code
            if seen and depth <= 0:
                return lo, i + 1
        raise SystemExit(f"listing: no closing brace after `{frm}`")
    hi = next((i for i in range(lo + 1, len(lines)) if to in lines[i]), None)
    if hi is None:
        raise SystemExit(f"listing: `{to}` not found after `{frm}`")
    return lo, hi + 1


def render(args: str) -> str:
    a = shlex.split(args)
    path = REPO / a[0]
    opts = dict(x.split("=", 1) for x in a[1:] if "=" in x)
    flags = {x for x in a[1:] if "=" not in x}
    lines = path.read_text().splitlines()
    lo, hi = _span(lines, opts.get("from"), opts.get("to"))
    w = len(str(hi))
    body = [f"{i + 1:>{w}}  {lines[i]}" if "numbered" in flags else lines[i] for i in range(lo, hi)]
    return f"```{LANG.get(path.suffix, '')}\n" + "\n".join(body) + "\n```\n"


def sync(check: bool) -> int:
    stale = 0
    for ch in CHAPTERS:
        if not ch.exists():
            continue
        text = ch.read_text()
        new = BLOCK.sub(lambda m: m.group(1) + render(m.group("args")) + m.group(4), text)
        if new != text:
            stale += 1
            if check:
                print(f"[listings] stale: {ch.relative_to(REPO)}")
            else:
                ch.write_text(new)
                print(f"[listings] synced {ch.relative_to(REPO)}")
    return 1 if check and stale else 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--sync", action="store_true", help="only re-sync the chapters")
    ap.add_argument("--check", action="store_true", help="exit 1 if a chapter block is stale")
    a = ap.parse_args()
    if not (a.sync or a.check):
        translate()
    return sync(a.check)


if __name__ == "__main__":
    sys.exit(main())
