#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The r18_c3x family of the ResNet-18 network description (net_r18.py imports this module; S2R step R1).

ResNet-18's 3x3 stride-1 layers at 14 px and 7 px (layers 13, 14, 15, 18, 19, 20) on the 3x3 band kernel:

  run geometry + valid-region mask   the layer runs as 16 x 16 / 8 x 8 cells; the cells outside the tensor are border
                                     cells of its P8 image and get the border value (r18_c3x_derive.py). The image
                                     keeps the tensor's pitch and borders; its planes have image_rows(H) = 18 / 10
                                     rows instead of 16 / 9 (r18_c3x_gen_data.py, `place` proves the geometry).
  output-channel parts               256 / 512 output channels = 2 / 4 launches of 16 output planes (4 per mesh
                                     column), each with its planes of the output and the addend: --leg h0 .. h3.
  weight blocks                      a plane's weights are 4 / 8 port blocks of 4608 B (INST3_NQ).

    net_desc.py --net r18 gen2 --layers 13 --single --leg h0 --out <dir>     one part as a member directory
    net_emu.py <dir>                                                         x86: every byte against the golden

Environment of the generator, for the negative controls only: R18X_NOMASK=1 (no mask), R18X_NEG=part|wblk.
"""
import os
import re
import shutil
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
import r18_c3x_gen_data as xg  # noqa: E402

FAMILY = "r18_c3x"
PASS_KERNEL = "r18_c3p_kernel.cc"  # the pass form (default; R18X_FORM=band: the derived inst_c3_kernel.cc)
MESH = 4


def needs(u):
    """A 3x3 stride-1 conv unit of net_r18.build() that the plain r18_c3 member cannot take."""
    if u["kind"] != "conv" or u["k"] != 3 or u["s"] != 1:
        return False
    return xg.needs_x(u["out"].shape[1], u["out"].shape[2], u["W"].shape[0] // 8)


def image_rows(h):
    """Rows per plane of the P8 image of an h-row tensor that an r18_c3x member reads or writes (h + 2 when h splits
    over the mesh rows). Every producer and consumer of such a tensor uses this plane height."""
    return xg.image_rows(h)


def parts(u):
    return xg.parts_of(u["W"].shape[0] // 8)


def knobs(u):
    """INST3_* knobs of a part (x86-proven and built; no board run yet): streamed weights in NQ blocks per plane,
    one output block per core and image, two static band rows with the fused add where the input row is the whole
    Wr + 2 px (7 px; at 14 px the row is the image pitch and the three-slot band's slack takes the last tile's reads)."""
    h, w = u["out"].shape[1], u["out"].shape[2]
    nrr, wr = xg.run_geometry(h, w)
    k = {"INST3_WSTREAM": 1, "INST3_ROWB": nrr // MESH, "INST3_NQ": xg.weight_blocks(u["W"].shape[1] // 8)}
    if u["add"]:
        k.update({"INST3_ADD": 1, "INST3_BAND2": int(wr + 2 <= -(-(w + 2) // 8) * 8)})
    return k


def families():
    return {FAMILY: dict(kernel="inst_c3_kernel.cc", test="r18_c3x_test.cc", gen="r18_c3x_gen_data.py",
                         derive="r18_c3x_derive.py", strip_add=True,
                         test_only=r"INST3_(N|PASSES|COL0|ROW0|ROW1|ROT_STEP|GAP)")}


def _sources(g2, gen, F, tmp, add):
    """The derived kernel and the test in tmp (the INST3_ADD blocks removed for a layer without the add)."""
    ctl = {k: v for k, v in os.environ.items() if k == "R18X_NOMASK"}
    derived = os.path.join(tmp, "derived_" + F["kernel"])
    if xg.pass_form():  # the pass form is its own kernel text under the family's kernel file name (same ports and macros)
        shutil.copyfile(gen(PASS_KERNEL), derived)
    else:
        open(derived, "w").write(g2.run([sys.executable, "-I", gen(F["derive"]),
                                         gen(F["kernel"])], ctl))
    src = {F["kernel"]: derived, F["test"]: gen(F["test"])}
    for name in (F["kernel"], F["test"]):
        text = open(src[name]).read()
        if not add:
            text = g2.run([sys.executable, "-I", gen("inst_c3_strip_add.py"), src[name]])
        open(os.path.join(tmp, name), "w").write(text)


def gen_single(g2, layer, out, npz_dir, root, n, leg, form):
    """One part of an r18_c3x layer as a member directory (net_r18.gen_single calls this first). Other families: None."""
    rec = g2.entry(layer)
    if rec.get("family") != FAMILY or rec.get("status") != "pass":
        return None
    k = rec["parts"]
    legs = [f"h{h}" for h in range(k)]
    if leg is None and k == 1:
        leg = "h0"
    if leg not in legs:
        g2.die(f"layer {layer} runs as {k} launches over its output channels (the 3x3 kernel takes at most 4 output "
               f"planes per mesh column): give --leg {' | '.join(legs)}")
    F = g2.FAMILIES[FAMILY]
    gen = engine_paths.finder(root)
    out = os.path.abspath(out)
    tmp = os.path.join(out, "_raw")
    os.makedirs(tmp, exist_ok=True)
    env = {key: str(v) for key, v in rec["explicit"].items()}
    env.setdefault("INST3_ADD", "0")
    env.update({key: v for key, v in g2.EXTRA_KNOBS.items() if key.startswith("INST3_")})
    if os.environ.get("R18_N"):
        env["INST3_N"] = os.environ["R18_N"]
    ctl = {key: v for key, v in os.environ.items() if key in ("R18X_NEG", "R18X_GO_MAX", "R18X_FORM")}
    geo = g2.c3_run([sys.executable, "-I", gen(F["gen"]), str(layer), leg[1:], tmp, npz_dir],
                    dict(env, **ctl))
    for line in geo.splitlines():  # a lowered launch group, with its reason
        if "launch group capped" in line:
            print(line)
    nimg = int(re.search(r"(\d+) images\b(?! \()", geo).group(1))
    tail = int(re.search(r"tail (\d+);", geo).group(1))
    defs = {key: int(v) for key, v in re.findall(r"--define\s+(\w+)=(-?\d+)", open(os.path.join(tmp, "defs.txt")).read())}
    assert defs.pop("INST3_N") == nimg
    _sources(g2, gen, F, tmp, rec["add"] == "yes")
    kw = g2.kernel_words(os.path.join(tmp, F["kernel"]))
    test_only = re.compile(F["test_only"])
    kept = [f"{key}={v}" for key, v in defs.items() if not test_only.fullmatch(key) and key in kw]
    build_defs = dict({key: v for key, v in defs.items() if test_only.fullmatch(key)}, INST3_N=nimg)
    prefix = f"L{layer}_"
    g2.run([sys.executable, "-I", gen("net_member.py"), os.path.join(tmp, F["kernel"]), prefix] + kept
           + ["-o", os.path.join(out, prefix + F["kernel"]), "--data", tmp, "--test", os.path.join(tmp, F["test"]),
              "--single-plan"])
    shutil.rmtree(tmp, ignore_errors=True)
    env_b = dict(g2.C3_BUILD_ENV)
    with open(os.path.join(out, "build.env"), "w") as f:
        f.write(f"TEST {prefix + F['test']}\nFAMILY {FAMILY}\nLAYER {layer}\nN {nimg}\nLEG {leg}\n")
        f.write(f"EMU_TAIL {tail}\n")
        f.writelines(f"DEFINE {key}={v}\n" for key, v in sorted(build_defs.items()))
        f.writelines(f"ENV {key}={v}\n" for key, v in sorted(env_b.items()))
        f.writelines(f"KNOB {key}={v}\n" for key, v in sorted(dict(env, **ctl).items()))
    print(f"net_gen2 (r18): layer {layer} part {leg} of {k} ({FAMILY}) -> {out}: {len(kept)} literal define(s), "
          f"N {nimg}, tail {tail} B")
    return os.path.join(out, prefix + F["test"]), build_defs, env_b
