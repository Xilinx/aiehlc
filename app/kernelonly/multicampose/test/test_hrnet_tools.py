# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Task 0.1: HRNet-W32 export at any input size + the shared crop/decode helpers."""
import json, os, pathlib, subprocess, sys
import numpy as np
import pytest

HERE = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HERE / "tools"))
CKPT = os.environ.get("HRNET_CKPT", "")


def test_geometry_square_box_is_1to1():
    from hrnet_common import Geometry
    g = Geometry(128, 128)
    c, s = g.box_cs([10, 20, 40, 100])          # tall box -> widened to 1:1, then x1.25
    assert np.allclose(c, [30, 70]) and np.allclose(s, [125, 125])


def test_geometry_256x192_matches_mmpose_rule():
    from hrnet_common import Geometry
    g = Geometry(256, 192)
    c, s = g.box_cs([0, 0, 30, 100])
    assert np.allclose(s, [75 * 1.25, 100 * 1.25])


def test_decode_peak_maps_back():
    from hrnet_common import Geometry
    g = Geometry(128, 128)
    hm = np.zeros((17, 32, 32), np.float32); hm[:, 8, 16] = 1.0
    kp, mv = g.decode(hm, np.array([64., 64.], np.float32), np.array([128., 128.], np.float32))
    assert np.allclose(kp[:, 0], 64.0) and np.allclose(kp[:, 1], 32.0) and np.allclose(mv, 1.0)


@pytest.mark.skipif(not os.path.exists(CKPT), reason="mmpose checkpoint not on this host")
def test_export_128_shapes(tmp_path):
    subprocess.run([sys.executable, str(HERE / "tools" / "hrnet_export.py"), CKPT, str(tmp_path),
                    "--hw", "128", "128"], check=True)
    meta = json.loads((tmp_path / "hrnet_w32_128x128.json").read_text())
    assert meta["input"] == [1, 3, 128, 128] and meta["output"] == [1, 17, 32, 32]
    assert meta["ort_vs_torch_maxabs"] < 1e-4
