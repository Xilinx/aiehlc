###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""--ddr-lean (net_gen3.DDR_LEAN_ENV): the member forms that move fewer bytes through DDR per image.

inst_wv (family/inst_wv_defs.py, INSTW_DDR_LEAN): on synthetic layer descriptors (geometry only)
- without the switch the define line is what it was (no INSTW_WONCE / INSTW_XINT for a layer without an entry);
- a layer whose ROWS weight copies exceed what a column's MemTile keeps takes the one held round (WONCE), a layer
  whose stream is kept anyway does not; the input rows lose their pad columns (XINT) when W is a multiple of 8;
- a knob typed in the environment wins over the rule."""
import pathlib
import subprocess
import sys

import numpy as np

REPO = pathlib.Path(__file__).resolve().parents[4]
DEFS = REPO / "src" / "aiednn" / "engine" / "family" / "inst_wv_defs.py"
sys.path.insert(0, str(REPO / "src" / "aiednn" / "engine" / "gen"))
LAYER = 200   # no PER_LAYER entry: the family's default knobs


def descriptor(tmp, cin, cout, px):
    """A stride-1 1x1 conv descriptor with the fields inst_wv_defs.geometry reads."""
    np.savez(tmp / f"layer{LAYER:03d}.npz", layer_index=LAYER, kind="conv", name="synthetic", k=1, s=1, add=0, groups=1,
             has_act=1, in_chw=np.zeros((cin, px, px), np.int8), out_chw=np.zeros((cout, px, px), np.int8))
    return str(tmp)


def defines(layers, **env):
    import os
    e = {k: v for k, v in os.environ.items() if not k.startswith("INSTW_")}
    e.update(env)
    p = subprocess.run([sys.executable, str(DEFS), str(LAYER), layers], env=e, capture_output=True, text=True)
    assert p.returncode == 0, p.stderr
    return dict(t.split("=") for t in p.stdout.split() if "=" in t)


def test_default_line_has_no_lean_knob(tmp_path):
    d = defines(descriptor(tmp_path, 384, 256, 80))
    assert "INSTW_WONCE" not in d and "INSTW_XINT" not in d


def test_weights_larger_than_the_memtile_are_held_once(tmp_path):
    layers = descriptor(tmp_path, 384, 256, 80)        # 20 rows x 8 planes x 3072 B = 491520 B + the window: not kept
    d = defines(layers, INSTW_DDR_LEAN="1")
    assert d["INSTW_WONCE"] == "1" and d["INSTW_XINT"] == "1"
    base = defines(layers)
    assert {k: v for k, v in d.items() if k not in ("INSTW_WONCE", "INSTW_XINT")} == base


def test_a_kept_stream_stays_as_it_is(tmp_path):
    layers = descriptor(tmp_path, 384, 64, 80)         # 20 rows x 2 planes x 3072 B: kept in the MemTile
    d = defines(layers, INSTW_DDR_LEAN="1")
    assert "INSTW_WONCE" not in d and d["INSTW_XINT"] == "1"


def test_pad_columns_stay_when_the_row_is_not_whole_tiles(tmp_path):
    d = defines(descriptor(tmp_path, 512, 64, 20), INSTW_DDR_LEAN="1")   # 20 px: 2.5 tiles per row
    assert "INSTW_XINT" not in d


def test_a_typed_knob_wins(tmp_path):
    layers = descriptor(tmp_path, 384, 256, 80)
    d = defines(layers, INSTW_DDR_LEAN="1", INSTW_WONCE="0", INSTW_XINT="0", INSTW_RING_W="7")   # 161 chunks = 7 x 23
    assert "INSTW_WONCE" not in d and "INSTW_XINT" not in d


def test_generator_switch_names_the_family_switch():
    import net_gen3
    assert net_gen3.DDR_LEAN_ENV == {"INSTW_DDR_LEAN": "1"}


def test_pass_rows_rise_only_at_the_same_nq(tmp_path):
    """conv3x3_pass.lean_rows on synthetic layers: RPP rises where the x block fits at the given NQ and launch group;
    a layer that would need more passes, a layer with the fused add and a layer at RPP = its rows keep their knobs."""
    sys.path.insert(0, str(REPO / "src"))
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
    from aiednn.engine import conv3x3_pass as c3p
    from test_conv3x3_pass import synth
    small, wide, add = tmp_path / "small.npz", tmp_path / "wide.npz", tmp_path / "add.npz"
    synth(small, 0, cin=64, cout=64, h=40, w=40)           # 8 planes, 10 rows per core: the yolo head layer's shape
    pinned = {"NQ": 1, "ROWB": 5, "RPP": 1, "TG": 5}
    got = c3p.lean_rows("small", str(small), 16, pinned)
    assert got == {"NQ": 1, "ROWB": 10, "RPP": 2, "TG": 5}
    lay, ref = c3p.PassLayer("small", str(small), 16, got), c3p.PassLayer("small", str(small), 16, pinned)
    assert lay.est <= c3p.CORE_BYTES and lay.n == ref.n and lay.nq == ref.nq
    assert c3p.lean_rows("small", str(small), 16, got) == got                   # nothing left to raise
    synth(wide, 0, cin=64, cout=64, h=80, w=80)            # 80 px: RPP 2 does not fit at NQ 2
    pinned = {"NQ": 2, "ROWB": 10, "RPP": 1, "TG": 5}
    assert c3p.lean_rows("wide", str(wide), 16, pinned) == pinned
    synth(add, 1, cin=64, cout=64, h=40, w=40)
    pinned = {"NQ": 2, "ROWB": 5, "RPP": 1, "TG": 5}
    assert c3p.lean_rows("add", str(add), 16, pinned) == pinned
