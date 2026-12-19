#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""x86 proof of the WHOLE generated ResNet-18 (stage S2R, step R5 prep): image -> logits through the members.

usage: r18_chain_emu.py --members <dir> | --chain <dir> --npz <npz0>[,<npz1>...] --deploy <deploy0>[,<deploy1>...]
                        [--work <dir>] [--jobs N]

  --members   a directory of standalone member directories as net_desc.py --net r18 gen2 --single writes them:
              m0 (stem + pool), m<L> (r18_c3 / r18_s2 layers), m<L>h<k> (the parts of an r18_c3x layer)
  --chain     instead of --members: a chain directory of net_desc.py --net r18 gen3 (its MEMBERS, the L<key>_ kernel
              and data copies the chain builds). A buffer no member of the chain writes starts as the model's tensor;
              the tail runs when the chain holds the last conv layer
  --npz       one layer directory per image (net_r18.py --write-npz of that image's deploy tree): the model's tensors
  --deploy    the deploy tree of each image: TVM's logits

Every member's kernel file -- the text a board build takes -- is compiled once with net_emu.py's block model
(load_buffer gathers, commit scatters, misuse is an error) into a program that reads its input (and addend) image
from the network's BUFFERS and scatters its output into its output buffer, through the kernel's own aie_layout
pragmas. The buffers are the unified layout of net_r18_layout.py (plane rows, pitch, tail), initialised to the
border value once; a member reads what the members before it wrote, never the model's tensor.

Per image: stem on TVM's input -> every member in network order -> r18_tail.h on the last buffer. After each layer
its whole output buffer (interior, borders, the extra rows of a tall plane, the tail) is compared with gen_engine's
model in the same layout, and the logits with TVM's, bit for bit. Prints `CHAIN EMU PASS` / `CHAIN EMU FAIL`.
Negative control: R18_CHAIN_NEG=<layer> changes 64 bytes of that layer's buffer after its check (must FAIL after it).
"""
import argparse
import os
import re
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

TAIL_FILL = 0x33  # bytes after a buffer's planes: any value for the readers, and nobody may write them

MAIN = r"""
namespace emu {
struct Lay { long base; int nd; long n[5], s[5]; };
static long lay_elems(const Lay &l) { long m = 1; for (int d = 0; d < l.nd; d++) m *= l.n[d]; return m; }
template <class F> static void lay_walk(const Lay &l, long size, const char *what, F f) {
    long i[5] = {0, 0, 0, 0, 0}, k = 0;
    const long n1 = l.nd > 1 ? l.n[1] : 1, n2 = l.nd > 2 ? l.n[2] : 1, n3 = l.nd > 3 ? l.n[3] : 1, n4 = l.nd > 4 ? l.n[4] : 1;
    for (i[0] = 0; i[0] < l.n[0]; i[0]++) for (i[1] = 0; i[1] < n1; i[1]++)
        for (i[2] = 0; i[2] < n2; i[2]++) for (i[3] = 0; i[3] < n3; i[3]++) for (i[4] = 0; i[4] < n4; i[4]++) {
            long a = l.base;
            for (int d = 0; d < l.nd; d++) a += i[d] * l.s[d];
            if (a < 0 || a >= size) { if (g_err++ < 5) printf("EMU ERROR layout %s: byte %ld is outside the buffer part of %ld B\n", what, a, size); k++; continue; }
            f(k++, a);
        }
}
struct Buf { unsigned char *m; long size; };
static Buf slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { printf("EMU ERROR cannot read %s\n", path); exit(2); }
    fseek(f, 0, SEEK_END); Buf b; b.size = ftell(f); fseek(f, 0, SEEK_SET);
    b.m = (unsigned char *)malloc(b.size + 1);
    if (fread(b.m, 1, b.size, f) != (size_t)b.size) exit(2);
    fclose(f);
    return b;
}
static unsigned char *gather(const Lay &l, const Buf &b, long off, const char *what) {
    unsigned char *t = (unsigned char *)malloc(lay_elems(l));
    memset(t, 0x77, lay_elems(l));
    lay_walk(l, b.size - off, what, [&](long k, long a) { t[k] = b.m[off + a]; });
    return t;
}
template <class X, class W, class Z> void cores(void (*k)(X, W, Z), unsigned char *x, unsigned char *w, unsigned char *, unsigned char *z) {
    for (g_p0 = 0; g_p0 < 4; g_p0++) for (g_p1 = 0; g_p1 < 4; g_p1++) k(X(x), W(w), Z(z));
}
template <class X, class W, class R, class Z> void cores(void (*k)(X, W, R, Z), unsigned char *x, unsigned char *w, unsigned char *r, unsigned char *z) {
    for (g_p0 = 0; g_p0 < 4; g_p0++) for (g_p1 = 0; g_p1 < 4; g_p1++) k(X(x), W(w), R(r), Z(z));
}
} // namespace emu

/* usage: emu <x file> <x offset> <z file> <z offset> [<addend file> <addend offset>]   (z file: read, updated, written) */
int main(int argc, char **argv) {
    if (argc < 5) return 2;
    const emu::Lay lx = EMU_LX, lz = EMU_LZ;
    emu::Buf xb = emu::slurp(argv[1]), zb = emu::slurp(argv[3]);
    const long xo = atol(argv[2]), zo = atol(argv[4]);
    unsigned char *x = emu::gather(lx, xb, xo, "x"), *r = nullptr;
#ifdef EMU_LR
    if (argc < 7) return 2;
    const emu::Lay lr = EMU_LR;
    emu::Buf rb = emu::slurp(argv[5]);
    r = emu::gather(lr, rb, atol(argv[6]), "res");
#endif
    const long zn = emu::lay_elems(lz);
    unsigned char *z = (unsigned char *)malloc(zn);
    memset(z, 0x55, zn); /* a logical output byte no core stores shows as 0x55 in the buffer */
    emu::cores(EMU_KERNEL, x, (unsigned char *)EMU_W, r, z);
    emu::lay_walk(lz, zb.size - zo, "z", [&](long k, long a) { zb.m[zo + a] = z[k]; });
    if (emu::g_err) { printf("EMU FAIL %d kernel-model error(s)\n", emu::g_err); return 1; }
    FILE *f = fopen(argv[3], "wb");
    if (!f || fwrite(zb.m, 1, zb.size, f) != (size_t)zb.size) return 2;
    fclose(f);
    return 0;
}
"""

TAIL_MAIN = r"""
#include <stdio.h>
#include <string.h>
#include "r18_tail_params.h"
#include "r18_tail.h"
int main(int argc, char **argv) { /* usage: tail <last buffer file> <logits file (float bits)> */
    static int8_t img[(R18T_FEAT / 8) * R18T_PLANE];
    FILE *f = fopen(argv[1], "rb");
    if (!f || fread(img, 1, sizeof img, f) != sizeof img) return 2;
    fclose(f);
    float lg[R18T_NCLASS];
    r18_tail_logits(img, lg);
    f = fopen(argv[2], "wb");
    if (!f || fwrite(lg, 4, R18T_NCLASS, f) != R18T_NCLASS) return 2;
    fclose(f);
    return 0;
}
"""


def die(msg):
    sys.exit(f"r18_chain_emu.py: error: {msg}")


def layout(text, name):
    """The aie_layout pragma of port `name` (1 .. 5 extent:stride pairs) as an emu::Lay initializer, or None."""
    m = re.search(r"^#pragma aie_layout\(%s,([^)]*)\)" % name, text, re.M)
    if not m:
        return None
    parts = [p.strip() for p in m.group(1).split(",")]
    dims = [p.split(":") for p in parts[1:]]
    pad = ["1"] * (5 - len(dims))
    return "{%s, %d, {%s}, {%s}}" % (parts[0], len(dims), ", ".join([d[0] for d in dims] + pad),
                                     ", ".join([d[1] for d in dims] + pad))


def harness(mdir, key=None, fam=None):
    """The C++ source of one member's program: the member's own kernel and data files around MAIN.
    key: the member is the L<key>_ copy of a chain directory (family fam), not a standalone directory."""
    defs = []
    if key is None:
        env = dict(l.split(" ", 1) for l in open(mdir / "build.env").read().splitlines() if " " in l)
        fam = env["FAMILY"]
    stem = {"r18_c3": "inst_c3", "r18_c3x": "inst_c3", "r18_s2": "r18_s2", "r18_stem": "r18_stem"}.get(fam)
    if stem is None:
        die(f"{mdir}: family {fam!r} has no chain emulation")
    if key is not None:      # a chain's copies: every name carries the member prefix, the geometry is literal
        pre = f"L{key}_"
        kernel, data, w = f"{pre}{stem}_kernel.cc", pre + "inst_data.h", pre + ("r18_s2_w" if fam == "r18_s2" else "inst_w")
    elif stem == "inst_c3":
        pre = f"L{int(env['LAYER'])}_"
        kernel, data, w = pre + "inst_c3_kernel.cc", pre + "inst_data.h", pre + "inst_w"
    elif fam == "r18_s2":    # built direct: the geometry is the build's --define values
        kernel, data, w = "r18_s2_kernel.cc", "r18_s2_data.h", "r18_s2_w"
        defs = [f"#define {l.split(' ', 1)[1].replace('=', ' ')}" for l in open(mdir / "build.env").read().splitlines()
                if l.startswith("DEFINE ")]
    else:
        kernel, data, w = "r18_stem_kernel.cc", "inst_data.h", "inst_w"
    text = open(mdir / kernel).read()
    fn = re.findall(r"__global__\s+void\s+(\w+)\s*\(", text)[0]
    lx, lz, lr = layout(text, "x"), layout(text, "z"), layout(text, "res")
    if not lx or not lz:
        die(f"{mdir / kernel}: no aie_layout pragma for x and z")
    lines = defs + [net_emu.PRELUDE, f'#include "{data}"', f'#include "{kernel}"', f"#define EMU_LX emu::Lay{lx}",
                    f"#define EMU_LZ emu::Lay{lz}", f"#define EMU_KERNEL {fn}", f"#define EMU_W {w}"]
    if lr:
        lines.append(f"#define EMU_LR emu::Lay{lr}")
    return "\n".join(lines) + "\n" + MAIN, bool(lr)


def compile_member(mdir, work, key=None, fam=None):
    work.mkdir(parents=True, exist_ok=True)
    src, has_add = harness(mdir, key, fam)
    (work / "harness.cc").write_text(src)
    r = subprocess.run(["g++", "-std=c++20", "-O2", "-w", f"-I{mdir}", f"-I{REPO}/src/mlir/runtime",
                        f"-I{REPO}/src/aiednn/micro", f"-I{REPO}/src/aiednn/engine/micro", str(work / "harness.cc"), "-o", str(work / "emu")],
                       capture_output=True, text=True)
    if r.returncode:
        die(f"x86 compile of {mdir.name} failed:\n" + "\n".join((r.stdout + r.stderr).splitlines()[:30]))
    return has_add


def members_of(units, tab, mroot, chain=None):
    """The network's members in launch order: dicts (name, dir, layer, x / z / add buffer and byte offset).
    chain: the directory of a generated chain; only its MEMBERS, taken from its L<key>_ copies."""
    out = []
    for u in units:
        n = u["layer_index"]
        if u["kind"] != "conv" or u["status"] == "fused":  # a fused downsample: written by the member before it
            continue
        if u["k"] == 7:  # the stem member also covers the pool: it writes layer 1's buffer
            out.append(dict(name="m0", key="0", fam=u["family"], layer=1, xbuf=len(tab) - 1, xoff=0, zbuf=1, zoff=0,
                            abuf=-1, aoff=0))
            continue
        k = u["parts"] if u.get("parts") else 1
        for h in range(k):
            planes = u["out"].shape[0] // 8 // k
            key = f"{n}h{h}" if u.get("parts") else str(n)
            m = dict(name="m" + key, key=key, fam=u["family"], layer=n, xbuf=u["in_layer"], xoff=0, zbuf=n,
                     zoff=h * planes * tab[n]["plane"], abuf=-1, aoff=0)
            if u["add"]:
                m.update(abuf=u["add_layer"], aoff=(u.get("add_blk", 0) + h * planes) * tab[u["add_layer"]]["plane"])
            out.append(m)
    if chain is not None:
        keys = next(l for l in open(chain / "build.env") if l.startswith("MEMBERS ")).split()[1:]
        if [m["key"] for m in out if m["key"] in keys] != keys:
            die(f"{chain}: MEMBERS {keys} are not members of the network in launch order")
        out = [dict(m, dir=chain) for m in out if m["key"] in keys]
        return out
    for m in out:
        m["dir"] = mroot / m["name"]
        if not (m["dir"] / "build.env").exists():
            die(f"member directory {m['dir']} is missing (net_desc.py --net r18 gen2 --single)")
    return out


def stage_image(xpad, i):
    """[3][230][230] int8 (zero-point padded) -> the staged image [232][232][4]: data at px 2 .. 231, junk elsewhere."""
    img = ((np.arange(lay.IMAGE_ROWS * lay.IMAGE_PITCH, dtype=np.int64) * 37 + 11 + i) & 0xFF).astype(np.uint8).view(np.int8)
    img = img.reshape(lay.IMAGE_ROWS, lay.IMAGE_PITCH // 4, 4).copy()
    img[:230, 2:232, :3] = xpad.transpose(1, 2, 0)
    return img.reshape(-1)


def run_image(i, mem, tab, npz, work, tail_exe, want_logits):
    """One image through every member and the tail. Returns the number of differing bytes + logits."""
    d = work / f"img{i}"
    d.mkdir(parents=True, exist_ok=True)
    path = {b["id"]: d / f"buf{b['id']:02d}.bin" for b in tab if b["bytes"]}
    for b in tab:
        if b["bytes"]:
            buf = np.full(b["bytes"] + b["tail"], b["z"], np.int8)
            buf[b["bytes"]:] = TAIL_FILL
            buf.tofile(path[b["id"]])
    img_id = len(tab) - 1
    stage_image(np.load(os.path.join(npz, "layer000.npz"))["in_chw_pad"], i).tofile(path[img_id])
    made = {m["zbuf"] for m in mem}
    for b in sorted({m["xbuf"] for m in mem} | {m["abuf"] for m in mem if m["abuf"] >= 0}):
        if b not in made and b != img_id:  # a chain's first readers: the model's tensor (a part of the network)
            t = tab[b]
            buf = np.concatenate([lay.p8(np.load(os.path.join(npz, "layer%03d.npz" % b))["out_chw"], t["rows"]).reshape(-1),
                                  np.full(t["tail"], TAIL_FILL, np.int8)])
            buf.tofile(path[b])
            print(f"image {i} buffer {b:2d} {t['name']:22s}: initial, the model's tensor")
    bad = 0
    for k, m in enumerate(mem):
        cmd = [str(work / m["name"] / "emu"), str(path[m["xbuf"]]), str(m["xoff"]), str(path[m["zbuf"]]), str(m["zoff"])]
        if m["abuf"] >= 0:
            cmd += [str(path[m["abuf"]]), str(m["aoff"])]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode:
            print(f"image {i} member {m['name']}: EMU FAIL rc={r.returncode}\n" + r.stdout[-800:] + r.stderr[-400:])
            return bad + 1
        if k + 1 < len(mem) and mem[k + 1]["layer"] == m["layer"]:
            continue  # the layer's other parts first
        b = tab[m["zbuf"]]
        got = np.fromfile(path[m["zbuf"]], np.int8)
        ref = np.load(os.path.join(npz, "layer%03d.npz" % m["layer"]))["out_chw"]
        want = np.concatenate([lay.p8(ref, b["rows"]).reshape(-1), np.full(b["tail"], TAIL_FILL, np.int8)])
        diff = int((got != want).sum())
        inner = int((lay.chw(got[:b["bytes"]].reshape(-1, b["rows"], b["wst"], 8), b["H"], b["W"]) != ref).sum())
        print(f"image {i} layer {m['layer']:2d} {b['name']:22s} buffer {m['zbuf']:2d}: {inner} of {ref.size} tensor bytes "
              f"differ from the model, {diff} of {got.size} buffer bytes (borders, extra rows, tail)")
        bad += diff
        if os.environ.get("R18_CHAIN_NEG") == str(m["layer"]):  # negative control: the chain must carry this on
            got[b["plane"] // 2 + 8:b["plane"] // 2 + 72] ^= 0x40
            got.tofile(path[m["zbuf"]])
            print(f"image {i}: NEGATIVE CONTROL: 64 bytes of buffer {m['zbuf']} changed after its check; every later "
                  f"layer that depends on them and the logits must differ")
    last = mem[-1]["zbuf"]
    if not any(r.startswith("21") for r in tab[last]["readers"]):
        return bad  # a part of the network that does not end at the last conv layer: no tail
    subprocess.run([str(tail_exe), str(path[last]), str(d / "logits.bin")], check=True)
    lg = np.fromfile(d / "logits.bin", "<u4")
    want = np.asarray(want_logits, "<f4").reshape(-1).view("<u4")
    ld = int((lg != want).sum())
    top = int(np.argmax(lg.view("<f4")))
    print(f"image {i} logits: {ld} of {lg.size} differ from TVM (float bits); top1 class {top} logit {lg.view('<f4')[top]:.6f}")
    return bad + ld


def tvm_logits(deploy):
    import r18_tail_gen_data as tg
    return tg.tail_of(deploy)["logits"]


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--members", default=None)
    ap.add_argument("--chain", default=None)
    ap.add_argument("--npz", required=True)
    ap.add_argument("--deploy", required=True)
    ap.add_argument("--work", default=None)
    ap.add_argument("--jobs", type=int, default=3)
    a = ap.parse_args(argv)
    npzs, deploys = a.npz.split(","), a.deploy.split(",")
    if len(npzs) != len(deploys):
        die("one --npz directory per --deploy tree")
    os.environ["R18_DEPLOY"] = deploys[0]
    import net_r18
    units = [u for u in net_r18.build(deploys[0]) if "twin_of" not in u]
    for u in units:
        if u["family"] == "r18_c3x":
            u["parts"] = net_r18.c3x.parts(u)
    tab = lay.table(units)
    if bool(a.members) == bool(a.chain):
        die("give --members <dir> or --chain <dir>")
    chain = Path(a.chain).resolve() if a.chain else None
    mroot = chain or Path(a.members).resolve()
    work = Path(a.work or mroot / "_chain_emu").resolve()
    mem = members_of(units, tab, mroot, chain)
    print(f"r18_chain_emu: {len(mem)} members: " + " ".join(m["name"] for m in mem))
    with ThreadPoolExecutor(max(1, a.jobs)) as ex:
        adds = list(ex.map(lambda m: compile_member(m["dir"], work / m["name"], m["key"] if chain else None, m["fam"]),
                           mem))
    for m, has in zip(mem, adds):
        if has != (m["abuf"] >= 0):
            die(f"member {m['name']}: the kernel {'has' if has else 'has no'} addend port, the network says otherwise")
    tdir = work / "tail"
    subprocess.run([sys.executable, str(HERE / "r18_tail_gen_data.py"), str(tdir), deploys[0]], check=True,
                   capture_output=True)
    (tdir / "tail_main.c").write_text(TAIL_MAIN)
    subprocess.run(["gcc", "-O2", "-std=gnu11", f"-I{tdir}", f"-I{HERE}", str(tdir / "tail_main.c"), "-o",
                    str(tdir / "tail")], check=True)
    bad = 0
    for i, (npz, dep) in enumerate(zip(npzs, deploys)):
        bad += run_image(i, mem, tab, npz, work, tdir / "tail", tvm_logits(dep))
    tail = any(r.startswith("21") for r in tab[mem[-1]["zbuf"]]["readers"])
    print(f"CHAIN EMU {'FAIL' if bad else 'PASS'}: {len(npzs)} image(s), {len(mem)} members"
          + (" + the host tail, every buffer byte against the model and the logits against TVM" if tail else
             ", every buffer byte against the model (no tail: the chain does not end at the last conv layer)")
          + (f": {bad} differ" if bad else ""))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
