# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""T0: the size of the job. How much arithmetic one file is, what the AIE can do, what 18,000 files/s asks for."""
import json
import os

NPOS, NCH, NOUT, KT = 512, 256, 512, 5          # positions, input channels, output channels, conv taps
NVALID = NPOS - KT + 1                           # 508 output positions
conv = NVALID * NOUT * KT * NCH                  # multiply-accumulates of the conv, per file
dense = NOUT * 214                               # the last layer
embed = 2048 * 64                                # one table row of 64 values per token
other = embed + NPOS * NCH * 4 + NOUT * 4        # embedding, the two LayerNorms (a few operations per value)
core = 512 * 1.0e9                               # one AIE2PS core: 512 int8 multiply-accumulates per cycle at 1 GHz
target = 18000                                   # files per second

print(f"conv: {NVALID} positions x {NOUT} outputs x {KT * NCH} window = {conv:,} MAC per file")
print(f"everything else: about {dense + other:,} operations per file = {100.0 * (dense + other) / conv:.2f} % of the conv")
for rows, cols in ((2, 4), (4, 4)):
    peak = rows * cols * core
    print(f"{rows}x{cols} mesh: {rows * cols} cores = {peak / 1e12:.3f} TMAC/s at 100 % = {peak / conv:,.0f} files/s")
need = target * conv
print(f"target {target:,} files/s = {need / 1e12:.2f} TMAC/s = {100.0 * need / (16 * core):.1f} % of the 4x4 mesh")
os.makedirs("work", exist_ok=True)
json.dump({"conv_mac": conv, "target": target, "pct_4x4": 100.0 * need / (16 * core)}, open("work/t0.json", "w"))
