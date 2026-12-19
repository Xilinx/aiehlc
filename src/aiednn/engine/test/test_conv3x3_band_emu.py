###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The aiednn conv3x3 band template kernels on x86, for a model that is neither yolo26m nor ResNet-18: synthetic
layers with the `shift_relu` arithmetic (power-of-two scale + ReLU), one plain and one with a fused add, described
by nothing but a layer descriptor (.npz). The golden is computed here, independently of the library's formula
(explicit loops over the taps on the unpadded tensors); the generator must accept it, and the generated program's
kernel instances must reproduce every output byte in the x86 emulation (src/aiednn/engine/test/emu_conv3x3.py).
Also: a layer the kernel cannot run is refused with a reason."""
import json
import pathlib
import subprocess
import sys

import numpy as np
import pytest

REPO = pathlib.Path(__file__).resolve().parents[4]
sys.path.insert(0, str(REPO / "src"))
from aiednn.engine import conv3x3_band as c3  # noqa: E402


def to_p8(chw, zp, wpad):
    c, h, w = chw.shape
    img = np.full((c // 8, h + 2, wpad, 8), zp, np.int8)
    img[:, 1:h + 1, 1:w + 1, :] = chw.reshape(c // 8, 8, h, w).transpose(0, 2, 3, 1)
    return img


def synth(path, add, cin=32, cout=32, h=16, w=16, shift=7, seed=3):
    rng = np.random.default_rng(seed + add)
    weight = rng.integers(-20, 21, (cout, cin, 3, 3)).astype(np.int8)
    bias = rng.integers(-2000, 2000, cout).astype(np.int32)
    x = rng.integers(-128, 128, (cin, h, w)).astype(np.int8)
    a = rng.integers(-128, 128, (cout, h, w)).astype(np.int8)
    zp = 0
    xp = np.pad(x.astype(np.int64), ((0, 0), (1, 1), (1, 1)), constant_values=zp)
    acc = np.zeros((cout, h, w), np.int64)
    for co in range(cout):          # the reference: explicit taps, no library code
        for dy in range(3):
            for dx in range(3):
                acc[co] += np.tensordot(weight[co, :, dy, dx].astype(np.int64), xp[:, dy:dy + h, dx:dx + w], axes=1)
    v = np.maximum(np.clip((acc + bias[:, None, None] + (1 << (shift - 1))) >> shift, -128, 127), 0)
    if add:
        v = np.maximum(np.clip(v + a, -128, 127), 0)
    wpad = -(-(w + 2) // 8) * 8
    d = dict(kind="conv", name=f"synth{add}", k=3, s=1, groups=1, add=add, rq="shift_relu", weight=weight, bias=bias,
             shift=shift, relu=1, in_p8=to_p8(x, zp, wpad), out_p8=to_p8(v.astype(np.int8), 0, wpad),
             out_chw=v.astype(np.int8))
    if add:
        d["add_p8"] = to_p8(a, 0, wpad)
    np.savez(path, **d)


def test_third_model_shift_relu(tmp_path):
    descs = []
    for add in (0, 1):
        npz = tmp_path / f"s{add}.npz"
        synth(npz, add)
        descs.append({"name": f"s{add}", "npz": str(npz), "n": 2})
    (tmp_path / "layers.json").write_text(json.dumps(descs))
    out = tmp_path / "gen"
    gen = subprocess.run([sys.executable, str(REPO / "example/aiednn/gen_conv3x3.py"), "--out", str(out),
                          "--layers", str(tmp_path / "layers.json")], capture_output=True, text=True)
    assert gen.returncode == 0, gen.stdout + gen.stderr
    assert "shift_relu" in gen.stdout and "2 kernel instance(s), 1 kernel text(s)" in gen.stdout
    emu = subprocess.run([sys.executable, str(REPO / "src/aiednn/engine/test/emu_conv3x3.py"), str(out)],
                         capture_output=True, text=True)
    assert emu.returncode == 0, emu.stdout + emu.stderr
    assert emu.stdout.count("EMU PASS") == 2


def test_wrong_golden_is_refused(tmp_path):
    npz = tmp_path / "s.npz"
    synth(npz, 0)
    d = dict(np.load(npz))
    d["out_p8"] = d["out_p8"].copy()
    d["out_p8"][0, 3, 3, 0] ^= 1
    np.savez(npz, **d)
    with pytest.raises(c3.LayerError, match="formula differs from out_p8 in 1 values"):
        c3.Layer("s", str(npz), 2).images()


def test_unrunnable_layers_are_refused(tmp_path):
    npz = tmp_path / "s.npz"
    synth(npz, 0, cout=24)                     # 3 output planes: not a multiple of the mesh
    with pytest.raises(c3.LayerError, match="Cout of 32"):
        c3.Layer("s", str(npz))
    synth(npz, 0, h=18)                        # rows do not split over 4 mesh rows
    with pytest.raises(c3.LayerError, match="rows must split"):
        c3.Layer("s", str(npz))
    synth(npz, 0, w=20)
    with pytest.raises(c3.LayerError, match="BAND2 needs px per row"):
        c3.Layer("s", str(npz), knobs={"BAND2": 1})
    synth(npz, 0)
    with pytest.raises(c3.LayerError, match="unknown knob"):
        c3.Layer("s", str(npz), knobs={"FULLBAND": 1})
