#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""plancheck: does the application's host code lay out every dataflow-plan input the way
the plan's shims read it?  Static, seconds, no board.

    python3 script/test/plancheck.py aout/worklocal

A dataflow plan (aiehlc_plan*.h, planemit.cpp) streams an input from a DDR *image*, not
from the row-major tensor: aiehlc_plan_arrange(arg, tensor, image) writes it (column by
column, each column's chunks in the order its MemTile deals them to the cores). When that
image is not the tensor itself and the host passes the row-major tensor, every core still
receives whole, well-formed blocks -- of the wrong part of the tensor -- and the kernel-side
block check (aie_block_io.h, BLKE) cannot see it: it compares the requested block with the
descriptor, never the data, and a plan build turns it off (AIEHLC_BLOCK_CHECK 0).
Seen: fft4x4_batch.cc on palmyra-21, core (pm, pn) frame f got frame pn*4F + 4f + pm.

For every plan input this compiles the generated aiehlc_plan_arrange on x86, runs it on a
probe tensor and reports whether the image differs from the tensor; it then looks for a
call of aiehlc_plan_arrange* in the application source (app_source.txt and the files it
includes with quotes). Exit 1 (a warning in aiehlc.sh, non-fatal) when an input needs the
arrangement and the source never calls it.
"""
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

MAX_PROBE = 256 << 20  # bytes of the largest tensor probed


def plan_args(text):
    """[(arg, tensor bytes)] of the streams aiehlc_plan_arrange handles."""
    out = []
    for m in re.finditer(r"if \(arg == (\d+)\) \{ /\* [^:]*: (?:(\d+) x (\d+) x (\d+) B|in place)", text):
        out.append((int(m[1]), int(m[2]) * int(m[3]) * int(m[4]) if m[2] else None))
    sizes = {}
    m = re.search(r"#define AIEHLC_PLAN_ARG_BYTES\(arg\) \((.*?)0L\)", text)
    if m:
        for a, b in re.findall(r"\(arg\) == (\d+) \? (\d+)L", m[1]):
            sizes[int(a)] = int(b)
    return [(a, n or sizes.get(a)) for a, n in out]


def probe(header, func, args):
    """{arg: True when the image equals the tensor} (None: not probed)."""
    todo = [(a, n) for a, n in args if n and n <= MAX_PROBE]
    if not todo:
        return {a: None for a, _ in args}
    calls = "".join(
        '    { long n = %dL; unsigned char *s = malloc(n), *d = malloc(4 * n + 4096); if (!s || !d) return 2;\n'
        '      for (long i = 0; i < n; i++) s[i] = (unsigned char)((i / 4 * 2654435761u) >> (8 * (i %% 4)));\n'
        '      memset(d, 0xa5, 4 * n + 4096); %s(%d, s, d);\n'
        '      printf("%d %%d\\n", memcmp(s, d, n) == 0); free(s); free(d); }\n' % (n, func, a, a) for a, n in todo)
    with tempfile.TemporaryDirectory() as d:
        c = os.path.join(d, "probe.c")
        Path(c).write_text('#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n#include "%s"\n'
                           'int main(void) {\n%s    return 0;\n}\n' % (header, calls))
        exe = os.path.join(d, "probe")
        r = subprocess.run(["gcc", "-O1", "-w", "-o", exe, c], capture_output=True, text=True)
        if r.returncode:
            print("plancheck: cannot compile %s's arrange (skipped): %s" % (header, r.stderr.strip()[:300]))
            return {a: None for a, _ in args}
        r = subprocess.run([exe], capture_output=True, text=True, timeout=600)
    got = {int(a): v == "1" for a, v in (l.split() for l in r.stdout.splitlines() if l.strip())}
    return {a: got.get(a) for a, _ in args}


def app_text(worklocal):
    """The application source and the files it includes with quotes (same directory tree)."""
    f = Path(worklocal) / "app_source.txt"
    if not f.is_file():
        return None
    seen, text, todo = set(), "", [Path(l.strip()) for l in f.read_text().splitlines() if l.strip()]
    while todo:
        p = todo.pop()
        if p in seen or not p.is_file() or len(seen) > 64:
            continue
        seen.add(p)
        t = p.read_text(errors="replace")
        text += t
        for inc in re.findall(r'#\s*include\s+"([^"]+)"', t):
            q = (p.parent / inc).resolve()
            if q.is_file() and "aiehlc_plan" not in q.name:
                todo.append(q)
    return text if seen else None


def main():
    wl = Path(sys.argv[1] if len(sys.argv) > 1 else "aout/worklocal")
    headers = sorted(wl.glob("aiehlc_plan*.h"))
    src = app_text(wl)
    bad = 0
    for h in headers:
        text = h.read_text()
        m = re.search(r"static inline void (aiehlc_plan_arrange\w*)\(int arg", text)
        if not m:
            continue
        func, args = m[1], plan_args(text)
        ident = probe(str(h.resolve()), func, args)
        need = [a for a, _ in args if ident.get(a) is False]
        for a, _ in args:
            state = {True: "the tensor itself", False: "REARRANGED", None: "not probed"}[ident.get(a)]
            print("plancheck: %s arg %d: DDR image = %s" % (h.name, a, state))
        if not need:
            continue
        called = src is not None and re.search(r"\baiehlc_plan_arrange\w*\s*\(", src)
        if src is None:
            print("plancheck: no app_source.txt -- cannot tell whether the host arranges arg(s) %s" % need)
        elif not called:
            bad += 1
            print("plancheck: WARNING: %s: arg(s) %s are streamed from the DDR image %s(arg, tensor, image)"
                  " writes, but the application source never calls %s; passing the row-major tensor delivers"
                  " the wrong blocks to the cores (no BLKE). Call it on the host, or ignore this if the host"
                  " builds the image some other way." % (h.name, need, func, func))
    if not headers:
        print("plancheck: no aiehlc_plan*.h (not a dataflow-plan build)")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
