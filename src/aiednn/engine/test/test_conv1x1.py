###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The aiednn conv1x1 template kernels (conv2d/conv1x1_kernel.cc, conv1x1_wide_kernel.cc).

- a third model (`shift_relu` arithmetic, synthetic layers described by nothing but a descriptor, the golden computed
  here with explicit loops) runs through the generator and the x86 emulation: a 16-px layer (aligned loads, two
  accumulator groups), a 20-px layer whose 12 output channels are padded to 4 planes (unaligned loads, the shifted
  last tile), a layer in two channel parts (NQ 2: partial sums), the per-core weight stream (WSHARE 0, XRING 2), and
  the wide form with a remainder pass of two tiles (40 px) and of none (24 px);
- the template's layout pragmas give each instance its layout; no kernel is over 200 lines;
- negative controls: a wrong golden is refused by the generator; a wrong weight byte fails the emulation;
- the member adapter writes the family-format files of a 1x1 and of a wide member."""
import json
import pathlib
import re
import subprocess
import sys

import numpy as np

REPO = pathlib.Path(__file__).resolve().parents[4]
sys.path.insert(0, str(REPO / "src"))
from aiednn.engine import chain_member as cm  # noqa: E402
from aiednn.engine import conv1x1 as c1  # noqa: E402
from aiednn.engine import conv3x3_band as c3  # noqa: E402

SRC = REPO / "src" / "aiednn" / "engine" / "conv2d"
GEN = REPO / "example" / "aiednn" / "gen_conv3x3.py"
EMU = REPO / "src" / "aiednn" / "engine" / "test" / "emu_conv3x3.py"


def to_p8(chw, zp, wpad):
    c, h, w = chw.shape
    planes = -(-c // 8)
    full = np.full((planes * 8, h, w), zp, np.int8)
    full[:c] = chw
    img = np.full((planes, h + 2, wpad, 8), zp, np.int8)
    img[:, 1:h + 1, 1:w + 1, :] = full.reshape(planes, 8, h, w).transpose(0, 2, 3, 1)
    return img


def synth(path, cin=32, cout=64, h=16, w=16, shift=6, seed=3):
    """A shift_relu 1x1 layer; the reference is an explicit sum over the input channels, no library code."""
    rng = np.random.default_rng(seed)
    weight = rng.integers(-30, 31, (cout, cin, 1, 1)).astype(np.int8)
    bias = rng.integers(-3000, 3000, cout).astype(np.int32)
    x = rng.integers(-128, 128, (cin, h, w)).astype(np.int8)
    acc = np.zeros((cout, h, w), np.int64)
    for co in range(cout):
        for ci in range(cin):
            acc[co] += int(weight[co, ci, 0, 0]) * x[ci].astype(np.int64)
    v = np.maximum(np.clip((acc + bias[:, None, None] + (1 << (shift - 1))) >> shift, -128, 127), 0).astype(np.int8)
    wpad = -(-(w + 2) // 8) * 8
    np.savez(path, kind="conv", name="synth1x1", k=1, s=1, groups=1, add=0, rq="shift_relu", weight=weight, bias=bias,
             shift=shift, relu=1, in_p8=to_p8(x, 0, wpad), out_p8=to_p8(v, 0, wpad), out_chw=v)


def run_gen(tmp_path, descs):
    (tmp_path / "layers.json").write_text(json.dumps(descs))
    out = tmp_path / "gen"
    gen = subprocess.run([sys.executable, str(GEN), "--out", str(out), "--layers", str(tmp_path / "layers.json")],
                         capture_output=True, text=True)
    return out, gen


def run_emu(out):
    return subprocess.run([sys.executable, str(EMU), str(out)], capture_output=True, text=True)


def test_third_model_1x1_forms(tmp_path):
    synth(tmp_path / "a.npz")                                   # 16 px, 8 planes per column: two groups
    synth(tmp_path / "b.npz", cin=16, cout=12, h=20, w=20)      # 12 channels -> 4 planes, unaligned 20-px rows
    synth(tmp_path / "w.npz", cin=64, cout=32, h=8, w=40)       # wide: remainder pass of two tiles
    synth(tmp_path / "v.npz", cin=32, cout=32, h=8, w=24)       # wide: passes of three only
    descs = [{"name": "a16", "npz": str(tmp_path / "a.npz"), "n": 2, "form": "1x1"},
             {"name": "b20", "npz": str(tmp_path / "b.npz"), "n": 2, "form": "1x1"},
             {"name": "q2", "npz": str(tmp_path / "a.npz"), "n": 2, "form": "1x1", "knobs": {"NQ": 2, "ROWB": 2}},
             {"name": "pc", "npz": str(tmp_path / "a.npz"), "n": 2, "form": "1x1", "knobs": {"WSHARE": 0, "XRING": 2}},
             {"name": "w40", "npz": str(tmp_path / "w.npz"), "n": 2, "form": "1x1w"},
             {"name": "w24", "npz": str(tmp_path / "v.npz"), "n": 2, "form": "1x1w", "knobs": {"WONCE": 1}}]
    out, gen = run_gen(tmp_path, descs)
    assert gen.returncode == 0, gen.stdout + gen.stderr
    assert "96 -> 32 ch (2 real)" not in gen.stdout and "16 -> 32 ch (2 real)" in gen.stdout
    emu = run_emu(out)
    assert emu.returncode == 0, emu.stdout + emu.stderr
    assert emu.stdout.count("EMU PASS") == 6
    # negative control: one weight byte of the first layer changed -> that layer fails, the others pass
    data = out / "a16_data.h"
    text = data.read_text()
    m = re.search(r"a16_w\[\d+\] = \{\n\s+(-?\d+),", text)
    data.write_text(text[:m.start(1)] + str(int(m.group(1)) ^ 64) + text[m.end(1):])
    emu = run_emu(out)
    assert emu.returncode != 0 and "EMU FAIL a16" in emu.stdout and emu.stdout.count("EMU PASS") == 5


def test_wrong_golden_is_refused(tmp_path):
    npz = tmp_path / "s.npz"
    synth(npz)
    d = dict(np.load(npz))
    d["out_p8"] = d["out_p8"].copy()
    d["out_p8"][0, 3, 3, 0] ^= 1
    np.savez(npz, **d)
    _, gen = run_gen(tmp_path, [{"name": "s", "npz": str(npz), "n": 2, "form": "1x1"}])
    assert gen.returncode != 0 and "formula differs from out_p8" in gen.stdout + gen.stderr


def test_rules_windows_and_pragmas(tmp_path):
    assert c1.windows(16) == (4, 4) and c1.windows(32) == (8, 8) and c1.windows(12) == (3, 3) and c1.windows(4) == (1, 1)
    assert c1.padded_planes(1) == 4 and c1.padded_planes(10) == 12 and c1.padded_planes(16) == 16
    synth(tmp_path / "a.npz")
    lay = c1.Conv1x1Layer("a", str(tmp_path / "a.npz"))
    assert (lay.co, lay.wp, lay.rowb, lay.nq, lay.xring, lay.wshare) == (8, 2, 4, 1, 0, 1)
    text = (SRC / "conv1x1_kernel.cc").read_text()
    assert c3.instance_pragmas(text, "aiednn_conv1x1", lay.targs()) == lay.layout_pragmas() == [
        "#pragma aie_layout(x, 200, 16:192, 4:3456, 128:1)", "#pragma aie_layout(z, 200, 16:192, 8:3456, 128:1)"]
    synth(tmp_path / "w.npz", cin=64, cout=32, h=8, w=40)
    wide = c1.Conv1x1WideLayer("w", str(tmp_path / "w.npz"))
    assert (wide.xp, wide.xd, wide.wd, wide.trem, wide.wkeep) == (8, 2, 4, 2, 1)
    text = (SRC / "conv1x1_wide_kernel.cc").read_text()
    assert c3.instance_pragmas(text, "aiednn_conv1x1w", wide.targs()) == wide.layout_pragmas()
    try:
        c1.Conv1x1Layer("a", str(tmp_path / "a.npz"), knobs={"RPP": 2})
        raise AssertionError("an unknown knob must be refused")
    except c3.LayerError as e:
        assert "unknown knob" in str(e)
    # the table-bank knob needs a layer with an activation table (this model has none)
    for cls, npz in ((c1.Conv1x1Layer, "a.npz"), (c1.Conv1x1WideLayer, "w.npz")):
        try:
            cls("a", str(tmp_path / npz), knobs={"LUTB": 1})
            raise AssertionError("LUTB without a table must be refused")
        except c3.LayerError as e:
            assert "LUTB" in str(e)
    assert "lut_bank" not in lay.layer_header() and "ep_shift_relu<a> epilogue" in lay.layer_header()


def test_no_function_over_200_lines():
    for f in ("conv1x1_kernel.cc", "conv1x1_wide_kernel.cc"):
        text = (SRC / f).read_text()
        assert text[text.index("\ntemplate <"):].count("\n") <= 200, f


def test_member_files_in_the_family_format(tmp_path):
    synth(tmp_path / "a.npz")
    synth(tmp_path / "w.npz", cin=64, cout=32, h=8, w=40)
    for family, npz, stem, pre in (("inst_cv", "a.npz", "aiednn_c1", "INST_"), ("inst_w", "w.npz", "aiednn_c1w", "INSTW_")):
        assert cm.probe(family, "7", str(tmp_path / npz), 20) is None
        test, defs, env, lay = cm.write_member("7", str(tmp_path / npz), str(tmp_path), 20, family=family)
        assert test == f"L7_{stem}_test_m.cc" and defs[pre + "N"] == 20 and env["AIEHLC_PLAN_INPLACE"] == "1"
        kernel = (tmp_path / f"L7_{stem}_kernel.cc").read_text()
        assert len(re.findall(r"__global__\s+void\s+(\w+)\s*\(", kernel)) == 1 and f"#define {pre}CO {lay.co}\n" in kernel
        body = (tmp_path / test).read_text()
        assert f"_L7<L7_rec, {lay.cb}, {lay.co}," in body and f'#include "L7_{stem}_kernel.cc"' in body
        data = (tmp_path / "L7_inst_data.h").read_text()
        assert all(f" {n}[" in data for n in ("inst_w", "inst_x", "inst_ref"))
    assert "Q form" not in (cm.probe("inst_w", "7", str(tmp_path / "a.npz"), 20) or "")
    assert cm.probe("inst_s2", "7", str(tmp_path / "a.npz"), 20) == "family inst_s2 has no template"
