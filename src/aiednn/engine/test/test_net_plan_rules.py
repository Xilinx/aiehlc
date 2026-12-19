###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The padded copy of a layer file (src/aiednn/engine/gen/net_split.py view) and the rule planner
(net_plan_rules.py): channel counts the 3x3 kernels cannot take run on zero-weight pad channels whose golden
value is the layer's own formula; the rules never read a layer index and agree with yolo26m's recorded plan."""
import pathlib
import sys

import numpy as np

REPO = pathlib.Path(__file__).resolve().parents[4]
GEN = REPO / "src" / "aiednn" / "engine" / "gen"
FAMILY = REPO / "src" / "aiednn" / "engine" / "family"
sys.path.insert(0, str(GEN))
sys.path.insert(0, str(FAMILY))
import net_json  # noqa: E402
import net_plan_rules  # noqa: E402
import net_split  # noqa: E402


def layer(cin, cout, k=3, add=0, act=1, nr=4, w=8, add_blk=0, seed=1):
    """A layer file's arrays (the schema of app/kernelonly/yolo/gen/ref_layers.py) with random tensors; the golden
    planes are made by the 3x3 family's own formula."""
    import inst_c3_gen_data as c3
    rng = np.random.default_rng(seed)
    cb, co, wpad = -(-cin // 8), -(-cout // 8), -(-(w + 2) // 8) * 8
    zin, zout, zadd = -7, 5, -3

    def p8(planes, zp, real):
        img = np.full((planes, nr + 2, wpad, 8), zp, np.int8)
        img[:, 1:nr + 1, 1:w + 1, :] = rng.integers(-100, 100, (planes, nr, w, 8))
        for c in range(real, planes * 8):          # the channels of the last plane past the tensor's own
            img[c // 8, :, :, c % 8] = zp
        return img

    d = dict(kind=np.str_("conv"), k=np.int64(k), s=np.int64(1), groups=np.int64(1), add=np.int64(add),
             has_act=np.int64(act), in_zp=np.int64(zin), out_zp=np.int64(zout), shift_S=np.int64(20),
             shift_S1=np.int64(6), weight=rng.integers(-20, 20, (cout, cin, k, k)).astype(np.int8),
             bias_B=rng.integers(-500, 500, cout).astype(np.int32), mult_M=rng.integers(8000, 16000, cout).astype(np.int16),
             silu_lut=rng.integers(-128, 127, 256).astype(np.int8), in_p8=p8(cb, zin, cin),
             in_chw=np.zeros((cin, nr, w), np.int8), out_chw=np.zeros((cout, nr, w), np.int8),
             out_p8=p8(co, zout, cout))
    if add:
        d.update(add_p8=p8(co, zadd, cout), add_chw=np.zeros((cout, nr, w), np.int8), add_zp=np.int64(zadd),
                 add_Av=np.int64(9000), add_Aa=np.int64(16384), add_C=np.int64(1000), add_SH=np.int64(14),
                 add_blk=np.int64(add_blk))
    return d, c3


class Files(dict):
    """A dict with the `files` attribute of an open npz."""
    @property
    def files(self):
        return list(self)


def test_view_identity_for_whole_planes():
    d, _ = layer(32, 32)
    assert net_split.view_arrays(Files(d)) is None
    d, _ = layer(32, 51, k=1)                      # 1x1: the family pads the output itself (INST_CO_PAD)
    assert net_split.view_arrays(Files(d)) is None


def test_planes_rules():
    assert [net_split.pad_planes(c) for c in (1, 2, 4, 5, 8, 11, 16, 17, 32, 33)] == [4, 4, 4, 8, 8, 16, 16, 32, 32, 64]
    assert [net_split.in_planes(c, 3) for c in (1, 2, 4, 11, 16)] == [4, 4, 4, 12, 16]
    assert net_split.in_planes(11, 1) == 11


def test_view_pads_channels_and_golden_matches_formula():
    for cin, cout, add in ((16, 8, 0), (8, 16, 1), (85, 85, 0), (64, 85, 1)):
        d, c3 = layer(cin, cout, add=add, add_blk=2)
        v = net_split.view_arrays(Files(d))
        cb, co = v["in_p8"].shape[0], v["out_p8"].shape[0]
        assert cb == net_split.in_planes(-(-cin // 8), 3) and co == net_split.pad_planes(-(-cout // 8))
        assert v["weight"].shape == (co * 8, cb * 8, 3, 3) and not v["weight"][cout:].any() and not v["weight"][:, cin:].any()
        assert np.array_equal(v["weight"][:cout, :cin], d["weight"]) and int(v["out_planes_real"]) == -(-cout // 8)
        assert not add or int(v["add_blk"]) == 0
        nr, w = d["out_chw"].shape[1:]
        addend = None if not add else (v["add_p8"], int(d["add_Av"]), int(d["add_Aa"]), int(d["add_C"]), int(d["add_SH"]))
        got = c3.formula(v["in_p8"], v["weight"].astype(np.int64), v["bias_B"].astype(np.int64),
                         v["mult_M"].astype(np.int64), d["silu_lut"].astype(np.int64), 20, 6, 1, cb, co, nr, w,
                         v["in_p8"].shape[2], addend)
        # every channel past the layer's own gives the pad value the copy's golden planes hold
        assert (got[cout:] == int(v["pad_value"])).all()
        pad = v["out_p8"][-(-cout // 8):, 1:nr + 1, 1:w + 1, :]
        assert pad.size and (pad == int(v["pad_value"])).all()


def test_rules_agree_with_yolo26m_and_plan_new_status():
    net = net_json.load(str(REPO / "app" / "kernelonly" / "yolo" / "gen" / net_json.DEFAULT_FILE))
    recs, g2t = net.recipes(), net.g2_tables()
    same = 0
    for L in net.layers:
        n = L["index"]
        tabs = {name: tab[n] for name, tab in g2t.items() if n in tab}
        same += net_plan_rules.planned_family(L)[0] == net_plan_rules.single_family(recs[n], tabs)
        assert net_plan_rules.plan_layer(L)[0]["status"] == "new"
    assert same >= 96, f"the rules pick the recorded family for {same} of {len(net.layers)} yolo26m layers (was 96)"


def test_c3_knobs_rules():
    def f(cin, cout, nr, w, add=False):
        L = {"op": "conv", "geometry": {"in": [cin, nr, w], "out": [cout, nr, w], "k": 3, "s": 1, "act": "silu"},
             "inputs": [{"tensor": 0}] + ([{"tensor": 1, "role": "add"}] if add else [])}
        return net_plan_rules.facts(L)
    assert net_plan_rules.c3_knobs(f(8, 16, 96, 160, True))[0] == 2      # the port buffers of a core (pose layer 4)
    assert net_plan_rules.c3_knobs(f(85, 85, 48, 80))[0] == 3            # 12 planes in three segments of 4
    assert net_plan_rules.c3_knobs(f(128, 128, 8, 8, True))[:2] == (2, 2)   # a weight block of at most 8 KB
    assert net_plan_rules.c3_knobs(f(64, 64, 80, 80))[:2] == (2, 5)      # 64 channels at 80 px (yolo26m layer 15)


def test_generic_family_rules():
    """The any-geometry families' knobs from geometry alone (no layer file at hand: NET_NPZ_DIR is not read)."""
    def dw(c, nr, w, add=False, act=True):
        L = {"op": "dwconv", "geometry": {"in": [c, nr, w], "out": [c, nr, w], "k": 3, "s": 1,
                                          "act": "silu" if act else None},
             "inputs": [{"tensor": 0}] + ([{"tensor": 1, "role": "add"}] if add else [])}
        return net_plan_rules.facts(L)
    k = net_plan_rules.dw_g_knobs
    assert k(dw(64, 48, 80))["DWG_RPS"] == 8                       # a store block within 6144 B (pose 89)
    assert k(dw(128, 24, 40))["DWG_RPS"] == 12 and "S1_TRI" not in k(dw(128, 24, 40))
    assert k(dw(256, 12, 20))["S1_TRI"] == 1                        # the three-chain row form at 20 px
    add = k(dw(128, 12, 20, add=True, act=False))
    assert (add["DW_ADD"], add["DW_NOACT"], add["DW_ADD_RING"], add["DWG_RPS"]) == (1, 1, 4, 12)
    assert net_plan_rules.dw_g_serve(dw(64, 48, 80)) == "" and net_plan_rules.dw_g_serve(dw(48, 48, 80))
    s2 = {"op": "conv", "geometry": {"in": [3, 384, 640], "out": [16, 192, 320], "k": 3, "s": 2, "act": "silu"},
          "inputs": [{"tensor": 0}]}
    assert net_plan_rules.classify(net_plan_rules.facts(s2)) == "stem"
    assert net_plan_rules.s2_serve(net_plan_rules.facts(s2)) == ""


def test_template_knobs_of_the_multicampose_networks():
    """A narrow 1x1 whose first port slots do not fit the upper half of the core's data memory (or that leaves no
    room for the statics) takes fewer rows per output block; nothing else gets a knob."""
    gen = REPO / "app" / "kernelonly" / "multicampose" / "gen"
    pose = net_json.load(str(gen / "yolo26n_pose.net.json"))
    assert net_plan_rules.template_knobs(pose.layers) == {"46": {"ROWB": 3}, "56": {"ROWB": 4}}
    hrnet = net_json.load(str(gen / "hrnet_w32_128.net.json"))
    assert net_plan_rules.template_knobs(hrnet.layers) == {}
    fams = {net_plan_rules.planned_family(L)[0] for L in pose.layers + hrnet.layers}
    assert fams == {"aiednn_s2", "at_g", "inst_c3q", "inst_cv", "inst_w", "inst_wa", "p8dw_g", "p8mp", "p8up2"}
