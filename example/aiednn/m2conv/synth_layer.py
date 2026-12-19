#!/usr/bin/env python3
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Write a synthetic 3x3 s1 conv layer descriptor (.npz, conv3x3_band.py schema, shift_relu) for gen_conv3x3.py.

    python3 example/aiednn/m2conv/synth_layer.py OUT.npz --cin 128 --cout 128 --h 28 --w 28
Random int8 input / weights (fixed seed), golden from the module's own reference (test_conv3x3_pass.synth).
"""
import argparse, importlib.util, pathlib, sys

root = pathlib.Path(__file__).resolve().parents[2]
sys.path[:0] = [str(root / "src/aiednn/engine"), str(root / "src")]
spec = importlib.util.spec_from_file_location("tp", root / "src/aiednn/engine/test/test_conv3x3_pass.py")
tp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tp)
ap = argparse.ArgumentParser()
ap.add_argument("out")
for k, d in (("cin", 128), ("cout", 128), ("h", 28), ("w", 28), ("seed", 5)):
    ap.add_argument(f"--{k}", type=int, default=d)
ap.add_argument("--add", type=int, default=0)
a = ap.parse_args()
tp.synth(pathlib.Path(a.out), a.add, cin=a.cin, cout=a.cout, h=a.h, w=a.w, seed=a.seed)
print(f"wrote {a.out}: 3x3 s1 {a.cin}->{a.cout} {a.h}x{a.w} shift_relu add={a.add}")
