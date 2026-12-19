###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The aiednn conv3x3 stride-2 template kernels (conv2d/conv3x3_s2_kernel.cc pass form, conv3x3_s2_row_kernel.cc
row form; src/aiednn/engine/conv3x3_s2.py).

- two other arithmetics than the yolo engine's, on synthetic layers described by nothing but a descriptor (the
  golden computed here with explicit taps): the TVM / QNN policy `q31` on a 20-px layer with 2 output planes per
  mesh column and three rows per core (a row pair and an odd last row), `q31` on a 24-px layer with 4 planes per
  column and an odd input plane count (G 1, aligned 64-byte stores), `shift_relu` with 8 planes per column and one
  row per core -- all through the generator and the x86 emulation in ONE program (three instances of one text);
- the row form on synthetic layers: `q31` at 40 px (five tiles, G 4 GH 2 XP 4: the ring wraps across rows),
  `shift_relu` at 36 px with three input planes (G 1, the last tile stores 32 bytes) and at 20 px by knob (three
  tiles, G 4 XP 2);
- the weight stream order against explicit indexing; the template's layout pragmas give each instance its layout;
- the any form (conv2d/conv3x3_s2_any_kernel.cc) on synthetic layers outside the two measured forms: `q31` at
  16 px with one output plane per mesh column, a 3-channel `shift_relu` stem with two output planes (px strips),
  `shift_relu` at 8 px with the fused add, a 4-px layer by knobs (G 1, TG 1, ROWB 1), `q31` at 96 px (the input
  row by row) -- one program, x86 emulation;
- negative controls: a wrong golden is refused; a wrong weight byte fails the emulation; layers the template does
  not take are refused with the reason; the kernel is under 200 lines."""
import json
import pathlib
import re
import subprocess
import sys

import numpy as np
import pytest

REPO = pathlib.Path(__file__).resolve().parents[4]
sys.path.insert(0, str(REPO / "src"))
from aiednn.engine import conv3x3_band as c3  # noqa: E402
from aiednn.engine import conv3x3_s2 as s2  # noqa: E402

SRC = REPO / "src" / "aiednn" / "engine" / "conv2d" / "conv3x3_s2_kernel.cc"
GEN = REPO / "example" / "aiednn" / "gen_conv3x3.py"
EMU = REPO / "src" / "aiednn" / "engine" / "test" / "emu_conv3x3.py"


def to_p8(chw, zp, wpad):
    c, h, w = chw.shape
    img = np.full((c // 8, h + 2, wpad, 8), zp, np.int8)
    img[:, 1:h + 1, 1:w + 1, :] = chw.reshape(c // 8, 8, h, w).transpose(0, 2, 3, 1)
    return img


def synth(path, rq="q31", cin=16, cout=64, ho=12, wo=20, seed=5, k=3, s=2, add=0):
    """A stride-2 3x3 layer; the reference is explicit taps over the zero-point padded input, no library code."""
    rng = np.random.default_rng(seed)
    weight = rng.integers(-20, 21, (cout, cin, k, k)).astype(np.int8)
    bias = rng.integers(-2000, 2000, cout).astype(np.int32)
    h, w, zp = s * ho, s * wo, -3
    x = rng.integers(-128, 128, (cin, h, w)).astype(np.int8)
    xp = np.pad(x.astype(np.int64), ((0, 0), (1, 1), (1, 1)), constant_values=zp)
    acc = np.zeros((cout, ho, wo), np.int64)
    for co in range(cout):
        for dy in range(k):
            for dx in range(k):
                acc[co] += np.tensordot(weight[co, :, dy, dx].astype(np.int64), xp[:, dy:dy + s * ho:s, dx:dx + s * wo:s], axes=1)
    acc += bias[:, None, None]
    d = dict(kind="conv", name="synth_s2", k=k, s=s, groups=1, add=add, rq=rq, weight=weight)
    if rq == "q31":
        mult = rng.integers(1 << 30, (1 << 31) - 1, cout).astype(np.int64)
        shift = rng.integers(11, 14, cout).astype(np.int64)
        sh = (shift + 31)[:, None, None]
        v = np.clip(((acc * mult[:, None, None] + (np.int64(1) << (sh - 1))) >> sh) + 7, 0, 255) - 128
        d.update(bias_q=bias, mult_q31=mult.astype(np.int32), shift_q31=shift.astype(np.int32), c0=7, cmb=np.zeros(8, np.int64))
        zo = -128
    else:
        v = np.maximum(np.clip((acc + (1 << 10)) >> 11, -128, 127), 0)
        d.update(bias=bias, shift=11, relu=1)
        zo = 0
        if add:   # the fused add of the shift_relu policy: max(sat8(v + a), 0)
            a = rng.integers(-128, 128, (cout, ho, wo)).astype(np.int8)
            v = np.maximum(np.clip(v + a.astype(np.int64), -128, 127), 0)
            d.update(add_p8=to_p8(a, zo, -(-(wo + 2) // 8) * 8), add_chw=a)
    v = v.astype(np.int8)
    cpad = -(-cin // 8) * 8   # a stem: the plane's missing channels hold anything (their weights are zero)
    xpl = np.concatenate([x, rng.integers(-128, 128, (cpad - cin, h, w)).astype(np.int8)])
    d.update(in_p8=to_p8(xpl, zp, -(-(w + 2) // 8) * 8), out_p8=to_p8(v, zo, -(-(wo + 2) // 8) * 8), out_chw=v)
    np.savez(path, **d)


def run_gen(tmp_path, descs):
    (tmp_path / "layers.json").write_text(json.dumps(descs))
    out = tmp_path / "gen"
    gen = subprocess.run([sys.executable, str(GEN), "--out", str(out), "--layers", str(tmp_path / "layers.json")],
                         capture_output=True, text=True)
    return out, gen


def run_emu(out):
    return subprocess.run([sys.executable, str(EMU), str(out)], capture_output=True, text=True)


def test_other_models_through_the_emulation(tmp_path):
    synth(tmp_path / "a.npz")                                               # q31, 20 px, OPC 2, pair + odd row
    synth(tmp_path / "b.npz", cin=24, cout=128, ho=8, wo=24, seed=6)        # q31, 24 px, OPC 4, G 1
    synth(tmp_path / "c.npz", rq="shift_relu", cout=256, ho=4, seed=7)      # shift_relu, OPC 8, one row per core
    descs = [{"name": n, "npz": str(tmp_path / f"{n[0]}.npz"), "n": 2, "form": "s2"} for n in ("a20", "b24", "c20")]
    out, gen = run_gen(tmp_path, descs)
    assert gen.returncode == 0, gen.stdout + gen.stderr
    assert "3 kernel instance(s), 1 kernel text(s)" in gen.stdout and gen.stdout.count("q31, stride-2 pass form") == 2
    assert "G 1 RING_X 2 OUTGO 1" in gen.stdout and "OUTGO 0" in gen.stdout      # b24: odd planes; c20: one block per image
    prog = (out / "conv3x3_prog.cc").read_text()
    assert '#include "conv3x3_s2.h"' in prog and '#include "conv3x3_s2_test.h"' in prog and "s2t_passes" in prog
    emu = run_emu(out)
    assert emu.returncode == 0, emu.stdout + emu.stderr
    assert emu.stdout.count("EMU PASS") == 3
    # negative control: one weight byte of the first layer changed -> that layer fails, the others pass
    data = out / "a20_data.h"
    text = data.read_text()
    m = re.search(r"a20_w\[\d+\] = \{\n\s+(-?\d+),", text)
    data.write_text(text[:m.start(1)] + str(int(m.group(1)) ^ 64) + text[m.end(1):])
    emu = run_emu(out)
    assert emu.returncode != 0 and "EMU FAIL a20" in emu.stdout and emu.stdout.count("EMU PASS") == 2


def test_row_form_through_the_emulation(tmp_path):
    synth(tmp_path / "a.npz", cin=64, cout=64, ho=8, wo=40, seed=8)                     # q31, 40 px: G 4 GH 2 XP 4
    synth(tmp_path / "b.npz", rq="shift_relu", cin=24, cout=128, ho=4, wo=36, seed=9)   # 36 px, 3 input planes: G 1
    synth(tmp_path / "c.npz", rq="shift_relu", cin=32, cout=64, ho=8, seed=10)          # 20 px as a row form by knob
    descs = [{"name": "a40", "npz": str(tmp_path / "a.npz"), "n": 2, "form": "s2"},
             {"name": "b36", "npz": str(tmp_path / "b.npz"), "n": 2, "form": "s2"},
             {"name": "c20", "npz": str(tmp_path / "c.npz"), "n": 2, "form": "s2", "knobs": {"WALK": "row"}}]
    out, gen = run_gen(tmp_path, descs)
    assert gen.returncode == 0, gen.stdout + gen.stderr
    assert "row form G 4 GH 2 XP 4" in gen.stdout and "row form G 1 GH 1 XP 1" in gen.stdout and "row form G 4 GH 1 XP 2" in gen.stdout
    assert "3 kernel instance(s), 1 kernel text(s)" in gen.stdout
    emu = run_emu(out)
    assert emu.returncode == 0, emu.stdout + emu.stderr
    assert emu.stdout.count("EMU PASS") == 3
    lay = s2.Conv3x3S2Layer("a", str(tmp_path / "a.npz"))
    text = (SRC.parent / "conv3x3_s2_row_kernel.cc").read_text()
    assert lay.kernel == "aiednn_conv3x3s2r" and c3.instance_pragmas(text, lay.kernel, lay.targs()) == lay.layout_pragmas()
    wt, ws = np.load(tmp_path / "a.npz")["weight"], lay.weight_stream().reshape(4, 1, 2, 2, 4, 9, 8, 8)
    for pm, ob, h, g, tap, k, n in ((0, 0, 0, 0, 0, 0, 0), (3, 1, 1, 3, 8, 7, 7), (2, 0, 1, 2, 5, 3, 6)):
        assert ws[pm, 0, ob, h, g, tap, k, n] == wt[8 * (2 * pm + ob) + n, 8 * (4 * h + g) + k, tap // 3, tap % 3]
    assert "AIEHLC_HALO_INPUT_WINDOW=1" not in lay.build_env()             # two slots of a 3-row block fit the window


def test_weight_stream_records_and_pragmas(tmp_path):
    synth(tmp_path / "a.npz")
    lay = s2.Conv3x3S2Layer("a", str(tmp_path / "a.npz"))
    assert (lay.cb, lay.co, lay.opc, lay.nr, lay.w, lay.g, lay.nrow, lay.n, lay.nv) == (2, 8, 2, 12, 20, 2, 3, 20, 2)
    wt, ws = np.load(tmp_path / "a.npz")["weight"], lay.weight_stream().reshape(4, 1, 2, 2, 9, 8, 8)
    for pm, ob, g, tap, k, n in ((0, 0, 0, 0, 0, 0), (3, 1, 1, 8, 7, 7), (2, 0, 1, 5, 3, 6), (1, 1, 0, 2, 4, 1)):
        assert ws[pm, 0, ob, g, tap, k, n] == wt[8 * (2 * pm + ob) + n, 8 * g + k, tap // 3, tap % 3]
    assert lay.w_ddr_bytes() == ws.size and lay.param_records().shape == (4, lay.policy.psz(2))
    assert c3.instance_pragmas(SRC.read_text(), "aiednn_conv3x3s2", lay.targs()) == lay.layout_pragmas() == [
        "#pragma aie_layout(x, 0, 26:384, 2:9984, 384:1)", "#pragma aie_layout(z, 200, 12:192, 8:2688, 160:1)"]
    assert "AIEHLC_HALO_INPUT_WINDOW=1" not in lay.build_env() and "AIEHLC_OUTGO=1" in lay.build_env()
    synth(tmp_path / "t.npz", ho=20)           # five rows per core: two slots of an 11-row x block pass the window
    assert "AIEHLC_HALO_INPUT_WINDOW=1" in s2.Conv3x3S2Layer("t", str(tmp_path / "t.npz")).build_env()
    capped = s2.Conv3x3S2Layer("a", str(tmp_path / "a.npz"), knobs={"OUTGO": 0})
    assert capped.n == 20 and "AIEHLC_OUTGO=1" not in capped.build_env()    # 3 blocks per image: 21 images fit 64
    assert s2.Conv3x3S2Layer("a", str(tmp_path / "a.npz"), 40, {"OUTGO": 0}).n == 21


def test_wrong_golden_is_refused(tmp_path):
    npz = tmp_path / "s.npz"
    synth(npz)
    d = dict(np.load(npz))
    d["out_p8"] = d["out_p8"].copy()
    d["out_p8"][0, 3, 3, 0] ^= 1
    np.savez(npz, **d)
    with pytest.raises(c3.LayerError, match="formula differs from out_p8 in 1 values"):
        s2.Conv3x3S2Layer("s", str(npz), 2).images()


def test_any_form_through_the_emulation(tmp_path):
    synth(tmp_path / "a.npz", cin=32, cout=32, ho=4, wo=16, seed=11)                    # q31, OPC 1, two tiles
    synth(tmp_path / "b.npz", rq="shift_relu", cin=3, cout=16, ho=8, wo=32, seed=12)    # stem, 2 planes: px strips
    synth(tmp_path / "c.npz", rq="shift_relu", cin=16, cout=64, ho=8, wo=8, seed=13, add=1)   # the fused add
    synth(tmp_path / "d.npz", rq="shift_relu", cin=16, cout=64, ho=4, wo=4, seed=14)    # 4 px: a 32-byte tile
    descs = [{"name": n, "npz": str(tmp_path / f"{n[0]}.npz"), "n": 2, "form": "s2"} for n in ("a16", "b32", "c8")]
    descs.append({"name": "d4", "npz": str(tmp_path / "d.npz"), "n": 2, "form": "s2", "knobs": {"G": 1, "TG": 1, "ROWB": 1}})
    synth(tmp_path / "e.npz", cin=16, cout=32, ho=8, wo=96, seed=15)                    # rows too long for a block of three
    descs.append({"name": "e96", "npz": str(tmp_path / "e.npz"), "n": 2, "form": "s2"})
    out, gen = run_gen(tmp_path, descs)
    assert gen.returncode == 0, gen.stdout + gen.stderr
    assert gen.stdout.count("stride-2 any form") == 5 and "5 kernel instance(s), 1 kernel text(s)" in gen.stdout
    assert "4 px strips of 8 px G 1 TG 1 XALL 2" in gen.stdout and "shift_relu + add, stride-2 any form G 2 TG 1 XALL 1 ROWB 2" in gen.stdout
    assert "q31, stride-2 any form G 1 TG 4 XALL 2 ROWB 2 RING_X 2" in gen.stdout     # e96: every input row once
    prog = (out / "conv3x3_prog.cc").read_text()
    assert '#include "conv3x3_s2a_test.h"' in prog and "(x, w, res, z);" in prog
    emu = run_emu(out)
    assert emu.returncode == 0, emu.stdout + emu.stderr
    assert emu.stdout.count("EMU PASS") == 5
    lay = s2.Conv3x3S2Layer("b", str(tmp_path / "b.npz"))
    text = (SRC.parent / "conv3x3_s2_any_kernel.cc").read_text()
    assert lay.kernel == "aiednn_conv3x3s2a" and c3.instance_pragmas(text, lay.kernel, lay.targs()) == lay.layout_pragmas()
    assert (lay.pxs, lay.opc, lay.wc, lay.cb, lay.xall, lay.ring_x) == (4, 2, 8, 1, 2, 1)   # 17 input rounds per image
    ws, wt = lay.weight_stream().reshape(4, 1, 2, 1, 9, 8, 8), np.load(tmp_path / "b.npz")["weight"]
    for pm, ob, tap, k, n in ((0, 0, 0, 0, 0), (3, 1, 8, 2, 7), (2, 0, 5, 1, 6)):
        assert ws[pm, 0, ob, 0, tap, k, n] == wt[8 * ob + n, k, tap // 3, tap % 3]
    assert not ws[:, :, :, :, :, 3:, :].any()                              # the channels the stem does not have
    # negative control: one row of the add layer's addend changed (interior row 1 of plane 0) -> that layer fails
    data = out / "c8_data.h"
    text = data.read_text()
    m = re.search(r"c8_as\[\d+\] = \{\n(?:[^\n]*\n){8}((?:[^\n]*\n){8})", text)
    row = re.sub(r"-?\d+", lambda v: str(int(v.group(0)) ^ 64), m.group(1))
    data.write_text(text[:m.start(1)] + row + text[m.end(1):])
    emu = run_emu(out)
    assert emu.returncode != 0 and "EMU FAIL c8" in emu.stdout and emu.stdout.count("EMU PASS") == 4


def test_any_form_takes_the_other_geometries(tmp_path):
    npz = tmp_path / "s.npz"
    synth(npz, wo=16)                          # two tiles: outside the pass / row forms
    lay = s2.Conv3x3S2Layer("s", str(npz))
    assert (lay.walk, lay.tg, lay.rowb, lay.outgo, lay.n) == ("any", 2, 3, 0, 20) and lay.build_env() == ()
    synth(npz, cout=32)                        # one output plane per mesh column
    assert s2.Conv3x3S2Layer("s", str(npz)).opc == 1
    synth(npz)                                 # a layer of the pass form stays one; the knob asks for the any form
    assert s2.Conv3x3S2Layer("s", str(npz)).walk == "pass"
    lay = s2.Conv3x3S2Layer("s", str(npz), knobs={"WALK": "any", "ROWB": 1})
    assert (lay.walk, lay.tg, lay.outgo) == ("any", 3, 1) and "AIEHLC_OUTGO=1" in lay.build_env()
    synth(npz, rq="shift_relu", cin=8, cout=32, ho=4, wo=16)    # one input plane, one plane per column: a round of
    lay = s2.Conv3x3S2Layer("s", str(npz))                      # one weight block -> px strips (4 blocks)
    assert (lay.pxs, lay.opc, lay.wc) == (4, 4, 4)


def test_layers_the_template_does_not_take(tmp_path):
    npz = tmp_path / "s.npz"
    synth(npz, ho=10)
    with pytest.raises(c3.LayerError, match="rows must split"):
        s2.Conv3x3S2Layer("s", str(npz))
    synth(npz, wo=18)
    with pytest.raises(c3.LayerError, match="the px be a multiple of 4"):
        s2.Conv3x3S2Layer("s", str(npz))
    synth(npz, rq="shift_relu", cin=3, cout=16, ho=8, wo=32, add=1)
    with pytest.raises(c3.LayerError, match="fused add is not a form of the px-strip walk"):
        s2.Conv3x3S2Layer("s", str(npz))
    synth(npz, cin=24)
    with pytest.raises(c3.LayerError, match="G 2: it must divide the 3 input planes"):
        s2.Conv3x3S2Layer("s", str(npz), knobs={"G": 2})
    synth(npz)
    with pytest.raises(c3.LayerError, match=r"knob\(s\) \['RPP'\]"):
        s2.Conv3x3S2Layer("s", str(npz), knobs={"RPP": 1})
    with pytest.raises(c3.LayerError, match="XP <= G GH"):
        s2.Conv3x3S2Layer("s", str(npz), knobs={"WALK": "row", "G": 1, "XP": 2})
    with pytest.raises(c3.LayerError, match=r"knob\(s\) \['XP'\]"):
        s2.Conv3x3S2Layer("s", str(npz), knobs={"XP": 2})
    synth(npz, cin=64, cout=64, ho=8, wo=40)
    with pytest.raises(c3.LayerError, match="pass \\(rows of three tiles\\) or row"):
        s2.Conv3x3S2Layer("s", str(npz), knobs={"WALK": "pass"})
    d = dict(np.load(npz))
    d["s"] = 1
    np.savez(npz, **d)
    with pytest.raises(c3.LayerError, match="not a 3x3 stride-2 conv"):
        s2.Conv3x3S2Layer("s", str(npz))


def test_no_function_over_200_lines():
    for f in (SRC, SRC.parent / "conv3x3_s2_row_kernel.cc", SRC.parent / "conv3x3_s2_any_kernel.cc"):
        text = f.read_text()
        assert text[text.index("\ntemplate <"):].count("\n") <= 200, f
    micro = (REPO / "src" / "aiednn" / "engine" / "micro" / "conv3x3_s2.h").read_text()
    for body in re.split(r"\n__attribute__\(\(always_inline\)\)", micro)[1:]:
        assert body[:body.index("\n}\n")].count("\n") <= 200


def test_member_takes_the_program_column(tmp_path):
    """A stride-2 template member of a program: the default column is a literal (files as before); --col0 of the
    program reaches it as the build define the family members read (INST_COL0)."""
    from aiednn.engine import chain_member as cm
    synth(tmp_path / "a.npz", rq="shift_relu", cin=16, cout=64, ho=8, wo=8, seed=13)
    n = cm.s2_group_cap("5", str(tmp_path / "a.npz"), 20)
    texts = {}
    for col0, sub in ((None, "d"), (12, "c")):
        (tmp_path / sub).mkdir()
        place = {} if col0 is None else {"col0": col0}
        test, defs, env, lay = cm.write_member("5", str(tmp_path / "a.npz"), str(tmp_path / sub), n, family=cm.S2_OWN, **place)
        assert defs == ({} if col0 is None else {cm.COL0_DEFINE: 12})
        texts[sub] = {f.name: f.read_text() for f in (tmp_path / sub).iterdir()}
    col = cm.PARTITION[0]
    assert f"device.partition({{{col} - 1, {col} + TPLS_MESH - 1," in texts["d"][test]
    assert "device.partition({INST_COL0 - 1, INST_COL0 + TPLS_MESH - 1," in texts["c"][test]
    assert texts["c"][test] == texts["d"][test].replace(f"{{{col} - 1, {col} + TPLS", "{INST_COL0 - 1, INST_COL0 + TPLS")
    assert all(texts["c"][f] == texts["d"][f] for f in texts["d"] if f != test)   # only the test's partition line differs
