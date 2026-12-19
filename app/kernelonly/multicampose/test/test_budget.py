# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Task 0.3: the budget arithmetic, and the MAC count of a real HRNet export when one is given."""
import os, pathlib, sys
import pytest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "tools"))
from budget import budget  # noqa: E402


def test_budget_arithmetic():
    b = budget(yolo_gmac=3.0, hrnet_gmac=2.0, cams=15, fps=25, rois=4, engine_tmacs=1.0, cols_per_engine=5)
    assert b["yolo_gmac_per_tick"] == 45.0 and b["hrnet_gmac_per_tick"] == 120.0
    assert abs(b["total_tmacs"] - 165.0 * 25 / 1e3) < 1e-9
    assert b["yolo_engines"] == 2 and b["hrnet_engines"] == 3 and b["columns"] == 25


@pytest.mark.skipif(not os.environ.get("HRNET_ONNX_256x192"), reason="set HRNET_ONNX_256x192 to an export")
def test_hrnet_256x192_gmac_matches_zoo():
    b = budget(hrnet=os.environ["HRNET_ONNX_256x192"])
    assert abs(b["hrnet_gmac"] - 7.645) < 0.05      # zoo measurement (2026-11-23)
