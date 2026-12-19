#!/usr/bin/env python3
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""add3_chain_gen.py OUTDIR LAYER -- the data of layer 53 for net_gen2's member path (gen_single argument order).

add_gen_data.py takes (layer053.npz, OUTDIR); net_gen2 calls its generator as (LAYER, OUTDIR) for the families built
through net_member. This wrapper maps one to the other and runs add_gen_data.main() unchanged (it writes add_data.h /
add_params.h into OUTDIR; net_gen2 remaps them to inst_data.h / inst_params.h).
Env NET_NPZ_DIR: the directory of layerNNN.npz (default: the g2 reference layers).
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # python -I: the script's dir is not on the path
import add_gen_data as ag  # noqa: E402

DEFAULT_NPZ = os.environ.get("AIEHLC_SCRATCH", "/tmp") + "/g2/ref/layers"


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    outdir, layer = sys.argv[1], int(sys.argv[2])
    assert layer in (53, 101), "add3 is the data of layers 53 / 101 (1x1 256 -> 256, 20 x 20, no activation, fused add)"
    npz_dir = os.environ.get("NET_NPZ_DIR", DEFAULT_NPZ)
    sys.argv = [sys.argv[0], os.path.join(npz_dir, "layer%03d.npz" % layer), outdir]
    ag.main()


if __name__ == "__main__":
    main()
