###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The network description file (src/aiednn/engine/gen/net_json.py, doc/plan/gennet_generalize.md section 7): the
canonical text round trip, what the reader refuses (missing field, unknown operator, wrong layer index, unknown
table), and that the drivers' tables are the content of yolo26m's file."""
import copy
import json
import pathlib
import subprocess
import sys

import pytest

REPO = pathlib.Path(__file__).resolve().parents[4]
GEN = REPO / "src" / "aiednn" / "engine" / "gen"
sys.path.insert(0, str(GEN))
import net_json  # noqa: E402

YOLO = REPO / "app" / "kernelonly" / "yolo" / "gen" / net_json.DEFAULT_FILE


def small():
    """A two-layer description: a conv and a conv with a fused add."""
    def layer(i, cin, cout, inputs, out):
        return {"index": i, "name": f"m.{i}", "op": "conv",
                "geometry": {"in": [cin, 8, 8], "out": [cout, 8, 8], "k": 1, "s": 1, "act": None},
                "quant": {"scheme": "s8_lut", "in": {"scale": 0.5, "zp": -1}, "out": {"scale": 0.25, "zp": 3},
                          "constants": {"shift_S": 22, "weight": {"array": "weight", "dtype": "int8", "shape": [cout, cin, 1, 1]}}},
                "inputs": inputs, "outputs": [{"tensor": out, "plane": 0}]}
    return {"format": net_json.FORMAT, "name": "small",
            "data": {"parameters": {"kind": "npz per layer", "file": "layer{index:03d}.npz", "dir_env": "NET_NPZ_DIR"}},
            "description": {"input": {"buf": 0}, "outputs": [{"buf": 2}],
                            "tensors": [{"id": 0, "name": "x"}, {"id": 1, "name": "a"}, {"id": 2, "name": "b"}],
                            "layers": [layer(0, 8, 16, [{"tensor": 0, "plane": 0}], 1),
                                       layer(1, 16, 16, [{"tensor": 1, "plane": 0}, {"tensor": 0, "plane": 0, "role": "add"}], 2)]},
            "plan": {"recipes": {"0": {"cls": "conv1x1-narrow", "family": "inst_cv", "rule": "cv_sweep", "explicit": {"B": 2, "A": 1},
                                       "env": {}, "status": "pass", "us": 10.5},
                                 "1": {"cls": "conv1x1-narrow", "status": "open", "open_reason": "not run", "add": "no"}},
                     "tables": {"OVERRIDES": {"1": {"INST_XPATH": 1}, "0": {"K": 0x7FC00}},
                                "ENV_DROP": {"0": ["AIEHLC_PLAN_INPLACE"]},
                                "LEG_OVERLAY": {"1": {"conv": {"family": "inst_w", "explicit": {}}, "add": {"defs_args": ["ADD_N=20"]}}}},
                     "chain": {"LAYER_DEFINE_PATCH": {"1": {"RING_X": 2}}, "KEEP_CHAIN_FORM": [1]}}}


def test_text_round_trip(tmp_path):
    doc = small()
    path = tmp_path / "small.net.json"
    net_json.dump(doc, str(path))
    text = path.read_text()
    assert json.loads(text) == doc
    assert net_json.dumps(json.loads(text)) == text            # the canonical text is a fixed point
    lines = text.split("\n")
    assert sum(1 for line in lines if line.lstrip().startswith('{"index": ')) == 2   # one layer per line
    net = net_json.load(str(path))
    assert net.name == "small" and len(net.layers) == 2


def test_tables_and_recipes_of_a_description():
    net = net_json.Net(small())
    g2 = net.g2_tables()
    assert set(g2) == set(net_json.G2_LAYER_TABLES)
    assert g2["OVERRIDES"] == {1: {"INST_XPATH": 1}, 0: {"K": 523264}} and list(g2["OVERRIDES"]) == [1, 0]  # file order kept
    assert g2["OVERLAY"] == {} and g2["ENV_DROP"] == {0: ["AIEHLC_PLAN_INPLACE"]}
    assert g2["LEG_OVERLAY"][1]["add"] == {"defs_args": ["ADD_N=20"]}
    assert net.g3_tables() == {"LAYER_DEFINE_PATCH": {1: {"RING_X": 2}}, "KEEP_CHAIN_FORM": {1}}
    rec = net.recipes()
    assert list(rec) == [0, 1]
    # the description gives name / shape / add; a field the plan states itself wins (layer 1: add "no")
    assert (rec[0]["layer_name"], rec[0]["shape"], rec[0]["add"]) == ("m.0", "8->16, 8x8", "no")
    assert (rec[1]["layer_name"], rec[1]["shape"], rec[1]["add"]) == ("m.1", "16->16, 8x8", "no")
    assert list(rec[0]) == sorted(rec[0]) and list(rec[0]["explicit"]) == ["B", "A"]   # entry keys sorted, knob order kept
    rec[0]["explicit"]["B"] = 99                              # the accessors hand out copies
    g2["OVERRIDES"][0]["K"] = 1
    assert net.recipes()[0]["explicit"]["B"] == 2 and net.g2_tables()["OVERRIDES"][0]["K"] == 523264


def test_install_fills_the_tables_in_place():
    net = net_json.Net(small())
    g = {name: {"old": 1} for name in net_json.G2_LAYER_TABLES}
    alias = g["OVERRIDES"]
    net_json.install_g2(g, net)
    assert alias is g["OVERRIDES"] and alias == {1: {"INST_XPATH": 1}, 0: {"K": 523264}} and g["WR_KNOBS"] == {}
    g3 = {"LAYER_DEFINE_PATCH": {7: {}}, "KEEP_CHAIN_FORM": {5}}
    net_json.install_g3(g3, net)
    assert g3 == {"LAYER_DEFINE_PATCH": {1: {"RING_X": 2}}, "KEEP_CHAIN_FORM": {1}}


def _broken(edit):
    doc = small()
    edit(doc)
    return doc


@pytest.mark.parametrize("edit, message", [
    (lambda d: d.pop("plan"), "missing field 'plan'"),
    (lambda d: d["description"].pop("tensors"), "missing field 'tensors'"),
    (lambda d: d["description"]["layers"][1].pop("geometry"), r"layers\[1\]: missing field 'geometry'"),
    (lambda d: d["description"]["layers"][0]["geometry"].pop("k"), r"layers\[0\].geometry: missing field 'k'"),
    (lambda d: d["description"]["layers"][0]["quant"].pop("scheme"), "missing field 'scheme'"),
    (lambda d: d["plan"]["recipes"].pop("1"), "plan.recipes: missing field '1'"),
    (lambda d: d["plan"]["recipes"]["0"].pop("status"), r"plan.recipes\[0\]: missing field 'status'"),
    (lambda d: d["description"]["layers"][1].update(op="conv9x9"), r"layers\[1\]: unknown operator 'conv9x9'"),
    (lambda d: d["description"]["layers"][0]["quant"].update(scheme="q99"), "unknown scheme 'q99'"),
    (lambda d: d["description"]["layers"][1].update(index=5), r"layers\[1\]: wrong layer index 5"),
    (lambda d: d["plan"]["tables"]["OVERRIDES"].update({"2": {}}), "plan.tables.OVERRIDES: wrong layer index 2"),
    (lambda d: d["plan"]["recipes"].update({"7": {"status": "open"}}), "plan.recipes: wrong layer index 7"),
    (lambda d: d["plan"]["chain"]["KEEP_CHAIN_FORM"].append(9), "plan.chain.KEEP_CHAIN_FORM: wrong layer index 9"),
    (lambda d: d["plan"]["tables"]["OVERRIDES"].update({"01": {}}), "key '01' is not a layer index"),
    (lambda d: d["plan"]["tables"].update(MY_KNOBS={}), "unknown table 'MY_KNOBS'"),
    (lambda d: d["description"]["layers"][0]["inputs"][0].update(tensor=3), "tensor 3 is not in description.tensors"),
    (lambda d: d.update(format="aiehlc-net/0"), "format 'aiehlc-net/0'"),
])
def test_reader_refuses(edit, message):
    with pytest.raises(net_json.NetError, match=message):
        net_json.Net(_broken(edit))


def test_file_errors_name_the_file(tmp_path):
    with pytest.raises(net_json.NetError, match="cannot read"):
        net_json.load(str(tmp_path / "none.net.json"))
    bad = tmp_path / "bad.net.json"
    bad.write_text("{ not json")
    with pytest.raises(net_json.NetError, match="bad.net.json: not JSON"):
        net_json.load(str(bad))
    doc = small()
    doc["description"]["layers"][0]["op"] = "fft"
    bad.write_text(json.dumps(doc))
    with pytest.raises(net_json.NetError, match=r"bad.net.json: description.layers\[0\]: unknown operator 'fft'"):
        net_json.load(str(bad))


def test_yolo26m_file_is_canonical_and_complete():
    text = YOLO.read_text()
    doc = json.loads(text)
    assert net_json.dumps(doc) == text
    net = net_json.Net(copy.deepcopy(doc))
    assert net.name == "yolo26m" and len(net.layers) == 123 and sorted(net.recipes()) == list(range(123))
    assert set(doc["plan"]["tables"]) == set(net_json.G2_LAYER_TABLES)
    assert set(doc["plan"]["chain"]) == set(net_json.G3_LAYER_TABLES)
    assert {L["op"] for L in net.layers} == {"conv", "dwconv", "maxpool", "upsample", "attention"}
    # no large constants, no site paths: arrays are names inside the layer's parameter file
    assert max(len(line) for line in text.split("\n")) < 4000 and "/scratch" not in text and "/home" not in text


def test_drivers_tables_are_the_file():
    """net_gen2 / net_gen3 / net_recipes, imported in a fresh interpreter, hold the file's content; net_desc --check
    knows every table."""
    code = ("import json, sys; sys.path.insert(0, sys.argv[1])\n"
            "import net_gen2 as g2, net_gen3 as g3, net_recipes as r, net_json\n"
            "net = net_json.default()\n"
            "assert r.RECIPES == net.recipes() and len(r.RECIPES) == 123\n"
            "for k, v in net.g2_tables().items(): assert getattr(g2, k) == v and list(getattr(g2, k)) == list(v), k\n"
            "for k, v in net.g3_tables().items(): assert getattr(g3, k) == v, k\n"
            "print('same', sum(len(v) for v in net.g2_tables().values()))\n")
    p = subprocess.run([sys.executable, "-c", code, str(GEN)], capture_output=True, text=True)
    assert p.returncode == 0 and p.stdout.strip() == "same 311", p.stderr[-2000:]
    p = subprocess.run([sys.executable, str(GEN / "net_desc.py"), "--check"], capture_output=True, text=True)
    assert p.returncode == 0 and "yolo26m.net.json: 123 layers" in p.stdout, p.stdout + p.stderr[-2000:]
