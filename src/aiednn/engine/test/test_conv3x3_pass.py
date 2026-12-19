###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The aiednn conv3x3 PASS template kernels (conv2d/conv3x3_pass_kernel.cc).

- one template kernel: the `res` port and every line of the fused add stand inside `#if ADD` groups, the layout
  pragmas above the template give each instance its own layout; the kernel is not over 200 lines;
- a third model (`shift_relu` arithmetic, synthetic layers described by nothing but a descriptor, the golden
  computed here with explicit loops) runs through the generator and the x86 emulation in the pass form: a plain
  layer and one with a fused add (TG 1, RPP = the core's rows), a 14 x 14 px tensor (run 16 x 16 with the
  valid-region mask), a 40-px layer with five-tile groups and RPP 1;
- negative controls: a wrong golden is refused by the generator, a layer with more than 4 output planes per mesh
  column needs `part`, a kernel text without the mask fails the emulation of the masked layer."""
import json
import pathlib
import re
import subprocess
import sys

import numpy as np

REPO = pathlib.Path(__file__).resolve().parents[4]
sys.path.insert(0, str(REPO / "src"))
from aiednn.engine import conv3x3_band as c3  # noqa: E402
from aiednn.engine import conv3x3_pass as c3p  # noqa: E402

SRC = REPO / "src" / "aiednn" / "engine" / "conv2d" / "conv3x3_pass_kernel.cc"
GEN = REPO / "example" / "aiednn" / "gen_conv3x3.py"
EMU = REPO / "src" / "aiednn" / "engine" / "test" / "emu_conv3x3.py"


def kernel():
    text = SRC.read_text()
    starts = [m.start() for m in re.finditer(r"^template <", text, re.M)]
    assert len(starts) == 1, "one template kernel expected (the parameter ADD selects the add)"
    return text[starts[0]:].rstrip("\n")


def add_regions(text):
    """(lines inside an `#if ADD` group, lines outside)."""
    inside, outside, depth = [], [], []
    for line in text.split("\n"):
        t = line.strip()
        if t.startswith("#if"):
            depth.append(t == "#if ADD")
        elif t.startswith("#endif"):
            depth.pop()
        elif any(depth):
            inside.append(line)
        else:
            outside.append(line)
    assert not depth
    return inside, outside


def test_add_parameter_selects_port_and_lines():
    inside, outside = add_regions(kernel())
    assert any(re.search(r"aie::shape<RRS, RW>> res,", l) for l in inside)
    out = "\n".join(outside)
    for word in ("res", "arow", "ak", "rseg", "RRS", "RW", "ADDP"):
        body = out[out.index("__global__"):]
        assert not re.search(r"\b%s\b" % word, body), word
    head = SRC.read_text()
    for port in ("x", "z", "res"):
        assert re.search(r"^#pragma aie_layout\(%s, " % port, head, re.M), port


def test_instance_pragmas_follow_the_arguments():
    text = SRC.read_text()
    plain = ["L", 16, 16, 20, 20, 192, 5, 5, 2, 3, 2, 0, 0, 20, 20, 4, 22, 36864, 2560, 8, 7680, 4224]
    assert c3.instance_pragmas(text, "aiednn_conv3x3p", plain) == [
        "#pragma aie_layout(x, 0, 16:4224, 22:192, 192:1)", "#pragma aie_layout(z, 200, 20:192, 16:4224, 160:1)"]
    add = ["L", 64, 16, 8, 8, 128, 2, 2, 8, 1, 4, 1, 0, 7, 7, 4, 10, 147456, 1024, 32, 512, 1280]
    assert c3.instance_pragmas(text, "aiednn_conv3x3p", add) == [
        "#pragma aie_layout(x, 0, 64:1280, 10:128, 128:1)", "#pragma aie_layout(z, 136, 8:128, 16:1280, 64:1)",
        "#pragma aie_layout(res, 136, 32:32, 16:1280, 32:1)"]


def test_no_function_over_200_lines():
    assert kernel().count("\n") + 1 <= 200


def to_p8(chw, zp, wpad, rows=None):
    c, h, w = chw.shape
    img = np.full((c // 8, rows or h + 2, wpad, 8), zp, np.int8)
    img[:, 1:h + 1, 1:w + 1, :] = chw.reshape(c // 8, 8, h, w).transpose(0, 2, 3, 1)
    return img


def synth(path, add, cin=32, cout=32, h=16, w=16, shift=7, seed=5):
    """A shift_relu layer; the reference is explicit taps on the unpadded tensors, no library code."""
    rng = np.random.default_rng(seed + add)
    weight = rng.integers(-20, 21, (cout, cin, 3, 3)).astype(np.int8)
    bias = rng.integers(-2000, 2000, cout).astype(np.int32)
    x = rng.integers(-128, 128, (cin, h, w)).astype(np.int8)
    a = rng.integers(-128, 128, (cout, h, w)).astype(np.int8)
    xp = np.pad(x.astype(np.int64), ((0, 0), (1, 1), (1, 1)))
    acc = np.zeros((cout, h, w), np.int64)
    for co in range(cout):
        for dy in range(3):
            for dx in range(3):
                acc[co] += np.tensordot(weight[co, :, dy, dx].astype(np.int64), xp[:, dy:dy + h, dx:dx + w], axes=1)
    v = np.maximum(np.clip((acc + bias[:, None, None] + (1 << (shift - 1))) >> shift, -128, 127), 0)
    if add:
        v = np.maximum(np.clip(v + a, -128, 127), 0)
    wpad = -(-(w + 2) // 8) * 8
    d = dict(kind="conv", name=f"synth{add}", k=3, s=1, groups=1, add=add, rq="shift_relu", weight=weight, bias=bias,
             shift=shift, relu=1, in_p8=to_p8(x, 0, wpad), out_p8=to_p8(v.astype(np.int8), 0, wpad),
             out_chw=v.astype(np.int8))
    if add:
        d["add_p8"] = to_p8(a, 0, wpad)
    np.savez(path, **d)


def run_gen(tmp_path, descs):
    (tmp_path / "layers.json").write_text(json.dumps(descs))
    out = tmp_path / "gen"
    gen = subprocess.run([sys.executable, str(GEN), "--out", str(out), "--layers", str(tmp_path / "layers.json")],
                         capture_output=True, text=True)
    return out, gen


def run_emu(out):
    return subprocess.run([sys.executable, str(EMU), str(out)], capture_output=True, text=True)


def test_third_model_pass_form(tmp_path):
    descs = []
    for add in (0, 1):
        synth(tmp_path / f"s{add}.npz", add)
        descs.append({"name": f"s{add}", "npz": str(tmp_path / f"s{add}.npz"), "n": 2, "form": "pass"})
    synth(tmp_path / "m.npz", 1, cin=16, cout=32, h=14, w=14)           # 14 x 14: run 16 x 16, masked
    descs.append({"name": "m14", "npz": str(tmp_path / "m.npz"), "n": 2, "form": "pass"})
    synth(tmp_path / "t.npz", 0, cin=16, cout=32, h=40, w=40)           # five-tile groups, one row per pass
    descs.append({"name": "t40", "npz": str(tmp_path / "t.npz"), "n": 2, "form": "pass", "knobs": {"RPP": 1}})
    out, gen = run_gen(tmp_path, descs)
    assert gen.returncode == 0, gen.stdout + gen.stderr
    assert "valid 14 x 14" in gen.stdout and "TG 5" in gen.stdout and "RPP 4" in gen.stdout
    emu = run_emu(out)
    assert emu.returncode == 0, emu.stdout + emu.stderr
    assert emu.stdout.count("EMU PASS") == 4
    # negative control: the same program without the valid-region mask must fail on the masked layer only
    prog = out / "conv3x3_prog.cc"
    text = prog.read_text()
    assert text.count("#if VR < NR || VW < W") == 1
    prog.write_text(text.replace("#if VR < NR || VW < W", "#if 0"))
    emu = run_emu(out)
    assert emu.returncode != 0 and "EMU FAIL m14" in emu.stdout and emu.stdout.count("EMU PASS") == 3


def test_wrong_golden_is_refused(tmp_path):
    npz = tmp_path / "s.npz"
    synth(npz, 0)
    d = dict(np.load(npz))
    d["out_p8"] = d["out_p8"].copy()
    d["out_p8"][0, 3, 3, 0] ^= 1
    np.savez(npz, **d)
    _, gen = run_gen(tmp_path, [{"name": "s", "npz": str(npz), "n": 2, "form": "pass"}])
    assert gen.returncode != 0 and "formula differs from out_p8" in gen.stdout + gen.stderr


def test_parts_and_rules(tmp_path):
    npz = tmp_path / "big.npz"
    synth(npz, 0, cin=16, cout=256, h=8, w=8)
    try:
        c3p.PassLayer("big", str(npz))
        raise AssertionError("a layer with 8 output planes per mesh column must need `part`")
    except c3.LayerError as e:
        assert "part" in str(e)
    lay = c3p.PassLayer("big", str(npz), part=1)
    assert (lay.parts, lay.co, lay.opc, lay.tg, lay.rpp, lay.rowb) == (2, 16, 4, 1, 2, 2)
    assert lay.targs()[:13] == ["big", 2, 16, 8, 8, 128, 2, 2, 1, 1, 1, 0, 0]
    assert c3p.tile_group(20) == (3, 20) and c3p.tile_group(80) == (5, 80) and c3p.tile_group(14) == (1, 16)


def test_one_block_round_is_laid_as_copies(tmp_path):
    """The weight buffer the host allocates is the stream in the plan's DDR order. A column whose round is one
    block (one output plane per column, NQ 1: yolo26m layers 5 / 7) is laid as one copy per load of a core and
    image; a round of several blocks is laid once. The generated test row and the chain member carry that size
    and a guard behind the buffer."""
    from aiednn.engine import chain_member as cm
    one, two = tmp_path / "one.npz", tmp_path / "two.npz"
    synth(one, 0, cin=32, cout=32, h=40, w=40)
    synth(two, 0, cin=32, cout=64, h=40, w=40)
    a = c3p.PassLayer("one", str(one), knobs={"RPP": 1, "NQ": 1})
    assert a.opc * a.nq == 1 and a.wcopies == a.nrow == 10
    assert a.w_ddr_bytes() == c3.MESH * a.wcf * 10 and f"{a.w_ddr_bytes()}L" in a.test_row("arr")
    b = c3p.PassLayer("two", str(two), knobs={"RPP": 1, "NQ": 1})
    assert b.opc == 2 and b.wcopies == 1 and b.w_ddr_bytes() == c3.MESH * b.wcf
    text = cm.test_text(a, "9")
    assert f"#define TPLM_WBYTES {a.w_ddr_bytes()}L" in text and "TPLM_WBYTES + TPLM_WGUARD" in text
    hdr = (REPO / "example" / "aiednn" / "conv3x3_band_test.h").read_text()
    assert "l->wbytes + C3T_WGUARD" in hdr and "wrote past its" in hdr
