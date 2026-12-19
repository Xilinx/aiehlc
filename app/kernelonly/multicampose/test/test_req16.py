# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Two-stage requantize (yolo_quant.set_req16) on a layer with far-apart channel scales.

A BN-folded conv with near-dead channels (HRNet) made the calibration-range S1 so large that one LSB of the
first stage was hundreds of output LSB: the board stayed bit-exact against an integer model that had lost
the float model (keypoint AP 0.47 -> 0.00). These tests need no checkpoint."""
import pathlib, sys

import numpy as np
import pytest

REPO = pathlib.Path(__file__).resolve().parents[4]
sys.path.insert(0, str(REPO / "app/kernelonly/yolo"))
torch = pytest.importorskip("torch")
import yolo_graph as yg  # noqa: E402
import yolo_quant as yq  # noqa: E402


def wide_graph(seed=3):
    """conv 3x3 (8 channels: weight scales 1 .. 1/3000, the last one near-dead with a large bias) -> conv 1x1."""
    r = np.random.default_rng(seed)
    g = yg.Graph()
    x = g.new((3, 16, 16), "in")
    g.inputs = [x]
    scale = np.array([1, 0.5, 0.2, 0.05, 0.01, 0.002, 1 / 3000, 1e-7])
    w = r.normal(0, 1, (8, 3, 3, 3)) * scale[:, None, None, None]
    b = r.normal(0, 0.05, 8) * scale
    b[7] = 0.8
    a = g.add_op("conv", (8, 16, 16), "c", ins=[x], w=w, b=b, k=3, s=1, groups=1, act=None, relu=True, name="wide")
    w2 = r.normal(0, 1, (4, 8, 1, 1))
    o = g.add_op("conv", (4, 16, 16), "c", ins=[a], w=w2, b=np.zeros(4), k=1, s=1, groups=1, act=None, name="mix")
    g.outputs = [o]
    imgs = [r.uniform(0, 1, (3, 16, 16)) for _ in range(5)]
    return g, imgs


def build(step):
    old = yq.REQ16_STEP
    yq.REQ16_STEP = step
    try:
        g, imgs = wide_graph()
        return yq.build_qmodel(g, imgs[1:], yg.run_float), imgs[0]
    finally:
        yq.REQ16_STEP = old


def test_wide_layer_is_replanned_and_follows_the_float_model():
    qm, img = build(1.0)
    steps = [yq.req16_step(d) for d in qm.prep.values()]
    assert max(steps) <= 0.51, steps
    c, t, _ = yq.quant_check(qm, img, yg.run_float)
    assert c > 0.99, (c, t)


def test_calibration_range_rule_alone_is_coarse_here():
    """What the export did before: the step of the wide layer is far above one output LSB."""
    qm, img = build(0.0)
    assert max(yq.req16_step(d) for d in qm.prep.values()) > 8
    good, _ = build(1.0)
    cb, cg = yq.quant_check(qm, img, yg.run_float)[0], yq.quant_check(good, img, yg.run_float)[0]
    assert cb < 0.95 < cg, (cb, cg)


def test_saturated_first_stage_means_saturated_output():
    """req16_exact_s1: for any accumulator, two stages == one stage within the first rounding."""
    qm, _ = build(1.0)
    d = next(d for d in qm.prep.values() if d["wq"].shape[1] == 3)
    S, S1 = int(d["S"]), d["S1"]
    r = np.random.default_rng(5)
    acc = np.concatenate([r.integers(-2**31, 2**31, 4000), r.integers(-70000, 70000, 4000), [2**31 - 1, -2**31]])
    for M in d["M"]:
        a = torch.from_numpy(acc)
        one = yq.sat8(yq.rshift_round(a * int(M), S))
        t = torch.clamp(yq.rshift_round(a, S1), -32768, 32767)
        two = yq.sat8(yq.rshift_round(t * int(M), S - S1))
        assert int((one - two).abs().max()) <= 1, int(M)
