#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Single member of the family `aiednn_s2`: one 3x3 stride-2 layer of ANY geometry as an instance of the AIEDNN
stride-2 template (src/aiednn/engine/conv3x3_s2.py: the pass / row forms of the measured yolo26m shapes, the any
form conv2d/conv3x3_s2_any_kernel.cc for every other one -- any rows / px, 1 or more planes per mesh column, px
strips, a 3-channel stem, the fused add).

usage: aiednn_s2_gen_data.py <layerNNN.npz> <out dir>          (net_gen2.py FAMILIES["aiednn_s2"], a direct family)
       aiednn_s2_gen_data.py --plan <layerNNN.npz>             print the instance and the build environment it needs

Written to <out dir> (what example/aiednn/gen_conv3x3.py writes for one layer of form "s2"):
  aiednn_s2_test.cc        the program: kernel prologue, the template text verbatim, the launch, the self-checking
                           main() (it replaces the placeholder net_gen2 copied there)
  L<n>_layer.h             the layer record (parameter records, policy constants)
  L<n>_data.h              the weight stream, two test images (image i of a launch group is variant i % 2), their
                           goldens and addends
  conv3x3_s2a_test.h / conv3x3_s2_test.h   the host test helpers
  aiednn_s2_env.txt        the ENV lines the build needs (see below)

Before anything is written the layer's integer formula (3x3 stride-2 accumulator, two-stage requantize, table,
fused add with its zero point) is computed from the descriptor's own arrays and compared with its out_p8: a layer
whose formula differs in one value is refused.

Environment: S2A_N images per launch group (default 20; net_gen2's --n is a build define the program does not
read), S2A_KNOBS a JSON object of template knobs (conv3x3_s2.py), S2A_PASSES timed launch groups (default 4).

The build environment of the instance (block-sized input buffers, the output-go lock, rider parts: `--plan`
prints it, the generator writes it to aiednn_s2_env.txt) must be the layer's recipe `env` / LAYER_ENV entry of
the network description: net_gen2 writes build.env from the description after this script has run. The board
lines are `GOLDEN PASS: conv3x3s2 L<n> N=..` and `PERF SUMMARY conv3x3s2 L<n> N=..: <t> us per image`.
"""
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", ".."))
sys.path.insert(0, os.path.join(REPO, "src"))
sys.path.insert(0, os.path.join(REPO, "example", "aiednn"))
from aiednn.engine import conv3x3_band as band  # noqa: E402
from aiednn.engine import conv3x3_s2 as s2  # noqa: E402

FAMILY = "aiednn_s2"
PROGRAM = "aiednn_s2_test"                                     # FAMILIES["aiednn_s2"]["test"] without its suffix
COMMON_ENV = ("AIEHLC_DM_MIN_STACK=2048", "AIEHLC_PLAN_INPLACE=1")   # gen_conv3x3.ENV: what net_gen2 sets by itself


def die(msg):
    sys.stderr.write(f"aiednn_s2_gen_data.py: error: {msg}\n")
    sys.exit(1)


def member_name(npz):
    m = re.fullmatch(r"layer(\d+)\.npz", os.path.basename(npz))
    return f"L{int(m.group(1))}" if m else "L0"


def knobs():
    try:
        k = json.loads(os.environ.get("S2A_KNOBS", "") or "{}")
    except ValueError as e:
        die(f"S2A_KNOBS is not a JSON object: {e}")
    return k or None


def plan(npz, n=None):
    """The instance of layer file `npz` and the build environment its recipe must carry (beyond COMMON_ENV)."""
    lay = s2.Conv3x3S2Layer(member_name(npz), npz, int(n or os.environ.get("S2A_N", 20)), knobs())
    env = dict(e.split("=", 1) for e in lay.build_env())
    return lay, env


def main(argv):
    if len(argv) == 2 and argv[0] == "--plan":
        try:
            lay, env = plan(argv[1])
        except band.LayerError as e:
            die(str(e))
        print(json.dumps({"family": FAMILY, "walk": lay.walk, "n": lay.n, "env": env, "instance": lay.callee(),
                          "describe": lay.describe()}, indent=1))
        return 0
    if len(argv) != 2:
        die("usage: aiednn_s2_gen_data.py <layerNNN.npz> <out dir> | --plan <layerNNN.npz>")
    npz, out = os.path.abspath(argv[0]), os.path.abspath(argv[1])
    try:
        lay, env = plan(npz)
        lay.images()                       # the integer formula against out_p8, before anything is written
    except band.LayerError as e:
        die(str(e))
    import gen_conv3x3                     # the one-program generator of the template instances
    desc = os.path.join(out, "aiednn_s2_layers.json")
    with open(desc, "w") as f:
        json.dump([{"name": lay.name, "npz": npz, "n": int(os.environ.get("S2A_N", 20)), "form": "s2",
                    **({"knobs": knobs()} if knobs() else {})}], f)
    sys.argv = ["gen_conv3x3.py", "--out", out, "--layers", desc, "--name", PROGRAM,
                "--passes", os.environ.get("S2A_PASSES", "4")]
    gen_conv3x3.main()
    os.remove(os.path.join(out, "build.env"))            # net_gen2 writes the member's build.env
    with open(os.path.join(out, "aiednn_s2_env.txt"), "w") as f:
        f.write("".join(f"ENV {k}={v}\n" for k, v in sorted(env.items())))
    print(f"aiednn_s2: {lay.name} N {lay.n}; recipe env: {json.dumps(env, sort_keys=True)}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
