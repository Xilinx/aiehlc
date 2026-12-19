#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""x86 chain emulation of the generated ResNet-50: the members read each other's buffers (r18_chain_emu.py's model).

usage: r50_chain_emu.py [--layers 0-11 | all] [--work <dir>] [--jobs N] [--reuse] [--chain <net_gen3 chain dir>]
       (R50_DEPLOY = the deploy tree, NET_NPZ_DIR = the layer files of net_r50.py --write-npz)

Every member of the layer range is generated as a standalone member directory (net_desc.py --net r50 gen2 --single,
two images of test data that the chain does not read), its kernel file -- the text a board build takes -- is
compiled with net_emu.py's block model and r18_chain_emu.py's driver into a program that reads its input (and
addend) image from the network's BUFFERS and scatters its output into its output buffer, through the kernel's own
aie_layout pragmas. The buffers are the layout table of net_r18_layout.py for this network's units (plane rows,
pitch, tail), initialised to the border value; a member reads what the members before it wrote, never the model's
tensor. A range that does not start at layer 0 starts from the model's tensors of the buffers it reads.

After each layer its whole output buffer (interior, borders, the extra rows of a tall plane, the tail) is compared
with the model's tensor (net_r50_tvm.py: equal to TVM's dump) in the same layout. Prints `CHAIN EMU PASS` /
`CHAIN EMU FAIL`. The host tail (average pool + fc for 2048 channels) is not a member yet: the last conv buffer is
the end of the proof. Negative control: R50_CHAIN_NEG=<layer> changes 64 bytes of that layer's buffer after its
check (every later layer that depends on them must then differ).
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[3]
sys.path.insert(0, str(HERE))
sys.path.insert(0, os.path.join(str(HERE), "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
import net_emu  # noqa: E402  PRELUDE: ports and blocks
import net_r18_layout as lay  # noqa: E402
import net_r50  # noqa: E402
import r18_chain_emu as r18ce  # noqa: E402  MAIN (the buffer driver), layout(), harness() of the ResNet-18 families
import r50_c1_emu  # noqa: E402  the wrapper of a kernel without a weight port

TAIL_FILL = r18ce.TAIL_FILL
C1 = net_r50.c1x.FAMILY


def die(msg):
    sys.exit(f"r50_chain_emu.py: error: {msg}")


def members_of(units, tab, lo, hi):
    """The members of the layers lo .. hi in launch order: dicts (name, layer, leg, x / z / addend buffer + offset)."""
    out = []
    for u in units:
        n = u["layer_index"]
        if u["kind"] != "conv" or not lo <= n <= hi:
            continue
        if u["k"] == 7:  # the stem member also covers the pool: it writes layer 1's buffer
            out.append(dict(name="m0", fam=u["family"], gen=n, layer=1, leg=None, xbuf=len(tab) - 1, xoff=0, zbuf=1,
                            zoff=0, abuf=-1, aoff=0))
            continue
        k = 1
        if u["family"] == C1:
            k = net_r50.c1x.plan_of(u)["parts"]
        elif u["family"] == net_r50.c3x.FAMILY:
            k = net_r50.c3x.parts(u)
        legged = k > 1 or u["family"] == net_r50.c3x.FAMILY
        for h in range(k):
            planes = u["out"].shape[0] // 8 // k
            m = dict(name=f"m{n}h{h}" if legged else f"m{n}", fam=u["family"], gen=n, layer=n,
                     leg=f"h{h}" if legged else None, xbuf=u["in_layer"], xoff=0, zbuf=n,
                     zoff=h * planes * tab[n]["plane"], abuf=-1, aoff=0)
            if u["add"]:
                m.update(abuf=u["add_layer"], aoff=h * planes * tab[u["add_layer"]]["plane"])
            out.append(m)
    return out


def generate(m, mroot, reuse):
    """The member directory (two test images; the chain reads the buffers, not this data)."""
    d = mroot / m["name"]
    if reuse and (d / "build.env").exists():
        return
    shutil.rmtree(d, ignore_errors=True)
    cmd = [sys.executable, engine_paths.find("net_desc.py"), "--net", "r50", "gen2", "--layers", str(m["gen"]), "--single",
           "--out", str(d)] + (["--leg", m["leg"]] if m["leg"] else [])
    r = subprocess.run(cmd, capture_output=True, text=True, env=dict(os.environ, R50_N="2", R18_N="2"))
    if r.returncode or not (d / "build.env").exists():
        die(f"member {m['name']} was not generated:\n" + (r.stdout + r.stderr)[-1500:])


def harness_c1_chain(chain, key):
    """The program text of an r50_c1 member of a net_gen3 chain directory (net_r50_chain.py: the kernel copy the
    chain build compiles, its geometry as literal defines, every file-scope name prefixed L<key>_)."""
    pre = f"L{key}_"
    kfile = pre + r50_c1_emu.KERNEL
    text = open(Path(chain) / kfile).read()
    defs = {}
    for k, v in re.findall(r"^#define %sR50C_(\w+) (-?\d+)$" % pre, text, re.M):
        defs.setdefault("R50C_" + k, v)   # the literal at the top of the copy, not the kernel's #ifndef default
    fn = re.findall(r"__global__\s+void\s+(\w+)\s*\(", text)[0]
    lx, lz, lr = r18ce.layout(text, "x"), r18ce.layout(text, "z"), r18ce.layout(text, "res")
    add = defs.get("R50C_ADD") == "1"
    out = [net_emu.PRELUDE, f'#include "{pre}inst_data.h"', f'#include "{kfile}"', f"#define EMU_LX emu::Lay{lx}",
           f"#define EMU_LZ emu::Lay{lz}", f"#define EMU_W {pre}inst_w"]
    wrap = r50_c1_emu.no_w_wrapper(defs, fn)
    out += [re.sub(r"\bR50C_", pre + "R50C_", wrap), "#define EMU_KERNEL emu_no_w"] if wrap else [f"#define EMU_KERNEL {fn}"]
    if add:
        out.append(f"#define EMU_LR emu::Lay{lr}")
    return "\n".join(out) + "\n" + r18ce.MAIN, add


def harness_c1(mdir):
    """The program text of an r50_c1 member (a direct family: the geometry is the build's --define values)."""
    lines = open(mdir / "build.env").read().splitlines()
    defs = dict(l.split(" ", 1)[1].split("=") for l in lines if l.startswith("DEFINE "))
    text = open(mdir / r50_c1_emu.KERNEL).read()
    fn = re.findall(r"__global__\s+void\s+(\w+)\s*\(", text)[0]
    lx, lz, lr = r18ce.layout(text, "x"), r18ce.layout(text, "z"), r18ce.layout(text, "res")
    add = defs.get("R50C_ADD") == "1"
    out = ["".join(f"#define {k} {v}\n" for k, v in defs.items()), net_emu.PRELUDE, '#include "inst_data.h"',
           f'#include "{r50_c1_emu.KERNEL}"', f"#define EMU_LX emu::Lay{lx}", f"#define EMU_LZ emu::Lay{lz}",
           "#define EMU_W inst_w"]
    wrap = r50_c1_emu.no_w_wrapper(defs, fn)
    out += [wrap, "#define EMU_KERNEL emu_no_w"] if wrap else [f"#define EMU_KERNEL {fn}"]
    if add:
        out.append(f"#define EMU_LR emu::Lay{lr}")
    return "\n".join(out) + "\n" + r18ce.MAIN, add


def compile_member(m, mroot, work, reuse, chain=None):
    from_chain = chain is not None and m["fam"] == C1   # the chain's own kernel copy instead of a generated member
    if not from_chain:
        generate(m, mroot, reuse)
    mdir, w = (Path(chain) if from_chain else mroot / m["name"]), work / m["name"]
    if reuse and (w / "emu").exists():
        return
    w.mkdir(parents=True, exist_ok=True)
    if from_chain:
        src, has_add = harness_c1_chain(chain, m["name"][1:])
    else:
        src, has_add = harness_c1(mdir) if m["fam"] == C1 else r18ce.harness(mdir)
    if has_add != (m["abuf"] >= 0):
        die(f"member {m['name']}: the kernel {'has an' if has_add else 'has no'} addend port, the network says otherwise")
    (w / "harness.cc").write_text(src)
    r = subprocess.run(["g++", "-std=c++20", "-O2", "-w", f"-I{mdir}", f"-I{REPO}/src/mlir/runtime",
                        f"-I{REPO}/src/aiednn/micro", f"-I{REPO}/src/aiednn/engine/micro", str(w / "harness.cc"), "-o", str(w / "emu")],
                       capture_output=True, text=True)
    if r.returncode:
        die(f"x86 compile of {m['name']} failed:\n" + "\n".join((r.stdout + r.stderr).splitlines()[:30]))


def model_buffer(t, npz, layer):
    ref = np.load(os.path.join(npz, "layer%03d.npz" % layer))["out_chw"]
    return ref, np.concatenate([lay.p8(ref, t["rows"]).reshape(-1), np.full(t["tail"], TAIL_FILL, np.int8)])


def run_chain(mem, tab, npz, work):
    """The members in launch order on one image. Returns the number of differing buffer bytes."""
    d = work / "img0"
    d.mkdir(parents=True, exist_ok=True)
    path = {b["id"]: d / f"buf{b['id']:02d}.bin" for b in tab if b["bytes"]}
    for b in tab:
        if b["bytes"]:
            buf = np.full(b["bytes"] + b["tail"], b["z"], np.int8)
            buf[b["bytes"]:] = TAIL_FILL
            buf.tofile(path[b["id"]])
    img_id = len(tab) - 1
    r18ce.stage_image(np.load(os.path.join(npz, "layer000.npz"))["in_chw_pad"], 0).tofile(path[img_id])
    made = {m["zbuf"] for m in mem}
    for b in sorted({m["xbuf"] for m in mem} | {m["abuf"] for m in mem if m["abuf"] >= 0}):
        if b not in made and b != img_id:  # the range's first readers: the model's tensor
            model_buffer(tab[b], npz, b)[1].tofile(path[b])
            print(f"buffer {b:2d} {tab[b]['name']:22s}: initial, the model's tensor")
    bad = 0
    for k, m in enumerate(mem):
        cmd = [str(work / m["name"] / "emu"), str(path[m["xbuf"]]), str(m["xoff"]), str(path[m["zbuf"]]), str(m["zoff"])]
        if m["abuf"] >= 0:
            cmd += [str(path[m["abuf"]]), str(m["aoff"])]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode:
            print(f"member {m['name']}: EMU FAIL rc={r.returncode}\n" + r.stdout[-800:] + r.stderr[-400:])
            return bad + 1
        if k + 1 < len(mem) and mem[k + 1]["layer"] == m["layer"]:
            continue  # the layer's other parts first
        b = tab[m["zbuf"]]
        got = np.fromfile(path[m["zbuf"]], np.int8)
        ref, want = model_buffer(b, npz, m["layer"])
        diff = int((got != want).sum())
        inner = int((lay.chw(got[:b["bytes"]].reshape(-1, b["rows"], b["wst"], 8), b["H"], b["W"]) != ref).sum())
        print(f"layer {m['layer']:2d} {b['name']:22s} ({m['fam']:8s}) buffer {m['zbuf']:2d}: {inner} of {ref.size} tensor "
              f"bytes differ from the model, {diff} of {got.size} buffer bytes (borders, extra rows, tail)")
        bad += diff
        if os.environ.get("R50_CHAIN_NEG") == str(m["layer"]):
            got[b["plane"] // 2 + 8:b["plane"] // 2 + 72] ^= 0x40
            got.tofile(path[m["zbuf"]])
            print(f"NEGATIVE CONTROL: 64 bytes of buffer {m['zbuf']} changed after its check; every later layer that "
                  f"depends on them must differ")
    return bad


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--layers", default="0-11", help="layer range lo-hi, or all (default 0-11: stem + stage 1)")
    ap.add_argument("--work", default=None)
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--reuse", action="store_true", help="keep member directories / programs that exist in --work")
    ap.add_argument("--chain", default=None, metavar="DIR",
                    help="a net_gen3 chain directory (net_desc.py --net r50 gen3): its r50_c1 members are compiled "
                         "from the chain's own kernel copies (literal defines, prefixed names) instead of generated ones")
    a = ap.parse_args(argv)
    npz = net_r50.npz_dir()
    units = net_r50.build()
    tab = lay.table(units)
    last = max(u["layer_index"] for u in units if u["kind"] == "conv")
    lo, hi = (0, last) if a.layers == "all" else (int(v) for v in a.layers.split("-"))
    work = Path(a.work or "r50_chain_emu_work").resolve()
    mem = members_of(units, tab, lo, hi)
    if not mem:
        die(f"no conv layer in {lo} .. {hi}")
    print(f"r50_chain_emu: layers {lo} .. {hi}: {len(mem)} members: " + " ".join(m["name"] for m in mem))
    with ThreadPoolExecutor(max(1, a.jobs)) as ex:
        list(ex.map(lambda m: compile_member(m, work / "members", work, a.reuse, a.chain), mem))
    bad = run_chain(mem, tab, npz, work)
    print(f"CHAIN EMU {'FAIL' if bad else 'PASS'}: 1 image, layers {lo} .. {hi}, {len(mem)} members, every buffer byte "
          f"against the model" + (f": {bad} differ" if bad else ""))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
