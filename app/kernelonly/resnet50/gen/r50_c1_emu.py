#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""x86 emulation of ONE generated member of the r50_c1 family (a net_desc.py --net r50 output directory).

usage: r50_c1_emu.py <member dir> [--images N] [--keep <dir>]

net_emu.py's model (its PRELUDE and driver are used as they are: ports as logical tensors, aie_layout pragmas,
blocks gathered into exact-size aligned allocations, every core of the 4 x 4 mesh, the AIE API x86 emulation with
its alignment checks): the member's kernel file, exactly as a board build takes it, with the build's --define
lines. The whole output image of every test image is compared with the golden (tensor cells, border cells the
run writes, and the bytes it must not touch). Prints `EMU PASS` / `EMU FAIL`; exits nonzero on any difference.
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
import net_emu  # noqa: E402  PRELUDE, MAIN, layout(), die()

KERNEL = "r50_c1_kernel.cc"


def no_w_wrapper(defs, fn):
    """A kernel without a weight port (R50C_WSTAT) behind the (x, w, [res,] z) signature the emulation drivers call
    (net_emu.py's and r18_chain_emu.py's `cores`): the C++ text of `emu_no_w`, or None for a kernel with the port."""
    if defs.get("R50C_WSTAT") != "1":
        return None
    add = defs.get("R50C_ADD") == "1"
    px = "aie::port<input_window_int8 *, aie::shape<R50C_CB, R50C_XR, R50C_XPITCH>>"
    pw = "aie::port<input_window_int8 *, aie::shape<1, 64>>"
    pr = "aie::port<input_window_int8 *, aie::shape<R50C_RRS, R50C_CO * R50C_RSEG>>"
    pz = "aie::port<output_window_int8 *, aie::shape<R50C_NR, R50C_CO * R50C_IPX>>"
    call = f"{fn}(({px})(x.base), " + (f"({pr})(r.base), " if add else "") + f"({pz})(z.base));"
    return f"static void emu_no_w({px} x, {pw}, {pr + ' r, ' if add else ''}{pz} z) {{ {call} }}"


def harness(mdir, n_images):
    lines = open(os.path.join(mdir, "build.env")).read().splitlines()
    env = dict(l.split(" ", 1) for l in lines if " " in l and not l.startswith(("DEFINE", "ENV")))
    defs = [l.split(" ", 1)[1].split("=") for l in lines if l.startswith("DEFINE ")]
    text = open(os.path.join(mdir, KERNEL)).read()
    fn = re.findall(r"__global__\s+void\s+(\w+)\s*\(", text)[0]
    lx, lz, lr = net_emu.layout(text, "x"), net_emu.layout(text, "z"), net_emu.layout(text, "res")
    n = min(n_images, int(env["N"])) if n_images else int(env["N"])
    out = ["".join(f"#define {k} {v}\n" for k, v in defs), net_emu.PRELUDE, '#include "inst_data.h"', f'#include "{KERNEL}"',
           f"#define EMU_LX emu::Lay{lx}", f"#define EMU_LZ emu::Lay{lz}", f"#define EMU_N {n}",
           f"#define EMU_LAYER {env['LAYER']}", f"#define EMU_KERNEL {fn}", "#define EMU_XS inst_xs",
           "#define EMU_REFS inst_refs", "#define EMU_W inst_w", "#define EMU_TAIL 64"]
    add = dict(defs).get("R50C_ADD") == "1"
    if add:
        out += [f"#define EMU_LR emu::Lay{lr}", "#define EMU_AS inst_as"]
    wrap = no_w_wrapper(dict(defs), fn)
    if wrap:
        out[out.index(f"#define EMU_KERNEL {fn}")] = "#define EMU_KERNEL emu_no_w"
        out.append(wrap)
    return "\n".join(out) + "\n" + net_emu.MAIN


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("member_dir")
    ap.add_argument("--images", type=int, default=0)
    ap.add_argument("--keep", default=None)
    a = ap.parse_args(argv)
    mdir = os.path.abspath(a.member_dir)
    with tempfile.TemporaryDirectory(prefix="r50_c1_emu_") as tmp:
        work = a.keep or tmp
        os.makedirs(work, exist_ok=True)
        open(os.path.join(work, "harness.cc"), "w").write(harness(mdir, a.images))
        cmd = ["g++", "-std=c++20", "-O2", "-w", f"-I{mdir}", f"-I{net_emu.REPO}/src/mlir/runtime",
               f"-I{net_emu.REPO}/src/aiednn/micro", f"-I{net_emu.REPO}/src/aiednn/engine/micro", os.path.join(work, "harness.cc"), "-o", os.path.join(work, "emu")]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode:
            net_emu.die("x86 compile of the member failed:\n" + "\n".join((r.stdout + r.stderr).splitlines()[:40]))
        r = subprocess.run([os.path.join(work, "emu")], capture_output=True, text=True)
        sys.stdout.write(r.stdout)
        if r.returncode and "EMU FAIL" not in r.stdout:
            sys.stdout.write("EMU FAIL the x86 run crashed:\n" + "\n".join(r.stderr.splitlines()[-20:]) + "\n")
        return 1 if r.returncode else 0


if __name__ == "__main__":
    sys.exit(main())
