#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The ends of int8 ResNet-18 in the generated-kernel flow (stage S2R, steps R3 / R4); imported by net_r18.py.

  layers 0 + 1   conv1 7x7 stride 2 + max pool 3x3 stride 2: ONE member, family r18_stem (r18_stem_kernel.cc,
                 r18_stem_test.cc, r18_stem_gen_data.py, x86 r18_stem_emu.py). Layer 1 has no member of its own:
                 the pool is fused, the member writes layer 1's buffer (the P8 image layer 2 reads).
  layers 21 + 22 global average pool + fc: a host step on the A78, family r18_tail (r18_tail.h,
                 r18_tail_gen_data.py, r18_tail_test.c); no kernel.

usage (through the driver seam): NET_NPZ_DIR=<npz> net_desc.py --net r18 gen2 --layers 0 --single --out <dir>
  R18_STEM_NPZ   more npz directories (comma list; each one image of another TVM run), after NET_NPZ_DIR
  R18_DEPLOYS    the deploy trees of those directories in order: the data is also compared with TVM's dumps
  R18_N          images per launch group of the test (default 2)
Then: r18_stem_emu.py <dir>   and   build4.sh <name> <dir rel. to the repo>/r18_stem_test.cc with the ENV lines of
<dir>/build.env.
"""
import os
import shutil
import subprocess
import sys
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())

FAMILY, TAIL = "r18_stem", "r18_tail"
BUILD_ENV = {"AIEHLC_PLAN_INPLACE": "1", "AIEHLC_HALO_INPUT_WINDOW": "1", "AIEHLC_DM_MIN_STACK": "2048"}
FILES = ("r18_stem_kernel.cc", "r18_stem_test.cc")
GO_LOCK_MAX = 60  # see r18_c3x_gen_data.group_cap


def classify(u):
    """(family, status, note) of the layers this module owns; None for every other layer."""
    if u["kind"] == "conv" and u["k"] == 7:
        return FAMILY, "pass", ""
    if u["kind"] == "pool":
        return FAMILY, "fused", "fused into the stem member (layer 0); no member of its own"
    if u["kind"] in ("gap", "fc"):
        return TAIL, "host", "A78 host step (r18_tail.h), as in resnetengine; no kernel"
    return None


def families():
    return {FAMILY: dict(kernel="r18_stem_kernel.cc", test="r18_stem_test.cc", gen="r18_stem_gen_data.py",
                         test_only=r"R18S_(N|PASSES|COL0)")}


def family_n():
    return {FAMILY: "R18S_N"}


def gen_single(g2, layer, out, npz_dir, root, n, leg, form):
    """The stem member directory: kernel and test copies, data and parameter headers, build.env. Other layers: None."""
    rec = g2.entry(layer, leg)
    if rec.get("family") != FAMILY:
        return None
    if rec.get("status") != "pass":
        sys.exit(f"net_r18_stem: layer {layer} is fused into the stem member: generate layer 0")
    gen = engine_paths.finder(root)
    out = os.path.abspath(out)
    os.makedirs(out, exist_ok=True)
    dirs = [npz_dir] + [d for d in os.environ.get("R18_STEM_NPZ", "").split(",") if d]
    r = subprocess.run([sys.executable, "-I", gen("r18_stem_gen_data.py"), out] + dirs,
                       capture_output=True, text=True)
    sys.stdout.write(r.stdout)
    if r.returncode:
        sys.exit("net_r18_stem: r18_stem_gen_data.py failed:\n" + r.stderr)
    for f in FILES:
        shutil.copyfile(gen(f), os.path.join(out, f))
    nimg = int(os.environ.get("R18_N", "2"))
    if nimg > GO_LOCK_MAX:  # one output block per core and image (R18S_YB 56): an unchunked image group
        print(f"net_r18_stem: launch group capped at {GO_LOCK_MAX} images ({nimg} asked): one output block per core and "
              f"image -> an unchunked image group, whose go's are one lock write, and the go lock counts to 63")
        nimg = GO_LOCK_MAX
    build_defs = {"R18S_N": nimg}
    with open(os.path.join(out, "build.env"), "w") as f:
        f.write(f"TEST r18_stem_test.cc\nFAMILY {FAMILY}\nLAYER {layer}\nN {nimg}\n")
        f.writelines(f"DEFINE {k}={v}\n" for k, v in sorted(build_defs.items()))
        f.writelines(f"ENV {k}={v}\n" for k, v in sorted(BUILD_ENV.items()))
    print(f"net_gen2 (r18): layers 0 + 1 ({FAMILY}) -> {out}: {len(dirs)} data image(s), N {nimg}")
    return os.path.join(out, "r18_stem_test.cc"), build_defs, dict(BUILD_ENV)
